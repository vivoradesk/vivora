// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

// FileTransferEngine (VIV-39): two engines over a simulated lossy,
// reordering link.  Checks byte-exact delivery both ways at once, resume
// from a part file, refusal, cancel, and file-name sanitising.

#include "common/protocol/file_transfer.h"

#include <algorithm>
#include <cstdio>
#include <iterator>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <random>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using vivora::protocol::FileTransferEngine;
using Event = FileTransferEngine::Event;

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

namespace {

struct Link {
    struct Pkt { int64_t at; std::vector<uint8_t> data; };
    std::deque<Pkt> q;
    std::mt19937 rng{1234};
    double loss = 0.0;
    int64_t delay_ms = 5;
    int64_t jitter_ms = 0;
    void push(const std::vector<uint8_t>& d, int64_t now) {
        std::uniform_real_distribution<double> u(0.0, 1.0);
        if (u(rng) < loss) return;
        const int64_t j = jitter_ms ? static_cast<int64_t>(rng() % (jitter_ms + 1)) : 0;
        q.push_back({now + delay_ms + j, d});
    }
    // Deliver everything due (in arrival-time order, so jitter reorders).
    template <class F> void deliver(int64_t now, F f) {
        std::stable_sort(q.begin(), q.end(), [](const Pkt& a, const Pkt& b) { return a.at < b.at; });
        while (!q.empty() && q.front().at <= now) {
            auto d = std::move(q.front().data);
            q.pop_front();
            f(d);
        }
    }
};

struct Pair {
    Link ab, ba;
    int64_t now = 0;
    FileTransferEngine a{[this](const std::vector<uint8_t>& d) { ab.push(d, now); }};
    FileTransferEngine b{[this](const std::vector<uint8_t>& d) { ba.push(d, now); }};
    std::vector<Event> ev_a, ev_b;
    void step(int64_t ms = 1) {
        now += ms;
        ab.deliver(now, [&](const std::vector<uint8_t>& d) { b.on_packet(d.data(), d.size(), now); });
        ba.deliver(now, [&](const std::vector<uint8_t>& d) { a.on_packet(d.data(), d.size(), now); });
        a.tick(now);
        b.tick(now);
        for (auto& e : a.take_events()) ev_a.push_back(e);
        for (auto& e : b.take_events()) ev_b.push_back(e);
    }
    void run_until_idle(int64_t max_ms) {
        for (int64_t t = 0; t < max_ms && (a.active() || b.active()); ++t) step();
    }
};

std::string make_file(const fs::path& p, size_t size, uint32_t seed) {
    std::mt19937 rng(seed);
    std::string data(size, '\0');
    for (auto& c : data) c = static_cast<char>(rng());
    std::ofstream(p, std::ios::binary).write(data.data(), static_cast<std::streamsize>(data.size()));
    return data;
}

std::string read_file(const std::string& utf8) {
    std::ifstream f(fs::u8path(utf8), std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), {});
}

const Event* find(const std::vector<Event>& v, Event::Type t, bool incoming) {
    for (auto& e : v) if (e.type == t && e.incoming == incoming) return &e;
    return nullptr;
}

} // namespace

static void test_both_ways_lossy(const fs::path& root) {
    const fs::path src = root / "src", in_a = root / "in_a", in_b = root / "in_b";
    fs::create_directories(src);
    const std::string big   = make_file(src / "big.bin", 3 * 1024 * 1024 + 17, 1);
    const std::string small = make_file(src / "small.txt", 5000, 2);

    Pair p;
    p.ab.loss = p.ba.loss = 0.05;
    p.ab.jitter_ms = p.ba.jitter_ms = 4;
    p.a.set_receive_dir(in_a.u8string()); p.a.set_allow_receive(true);
    p.b.set_receive_dir(in_b.u8string()); p.b.set_allow_receive(true);

    CHECK(p.a.send_file((src / "big.bin").u8string(), p.now) != 0);
    CHECK(p.b.send_file((src / "small.txt").u8string(), p.now) != 0);
    p.run_until_idle(120000);
    CHECK(!p.a.active() && !p.b.active());

    const Event* got_b = find(p.ev_b, Event::Completed, true);
    const Event* got_a = find(p.ev_a, Event::Completed, true);
    CHECK(got_b && read_file(got_b->path) == big);
    CHECK(got_a && read_file(got_a->path) == small);
    CHECK(find(p.ev_a, Event::Completed, false) != nullptr);
    CHECK(find(p.ev_b, Event::Completed, false) != nullptr);
    std::printf("  3 MiB at 5%% loss both ways: %lld ms simulated\n",
                static_cast<long long>(p.now));

    // Same name again: lands as "big (1).bin", the first stays.
    Pair q;
    q.b.set_receive_dir(in_b.u8string()); q.b.set_allow_receive(true);
    q.a.send_file((src / "big.bin").u8string(), q.now);
    q.run_until_idle(60000);
    const Event* again = find(q.ev_b, Event::Completed, true);
    CHECK(again && fs::u8path(again->path).filename().u8string() == "big (1).bin");
}

static void test_resume(const fs::path& root) {
    const fs::path src = root / "src2", dst = root / "dst2";
    fs::create_directories(src);
    const std::string data = make_file(src / "resume.bin", 2 * 1024 * 1024, 3);

    uint64_t got_before = 0;
    {
        Pair p;
        p.b.set_receive_dir(dst.u8string()); p.b.set_allow_receive(true);
        const uint32_t id = p.a.send_file((src / "resume.bin").u8string(), p.now);
        // Part-way: stop once a third of the file has been sent.
        FileTransferEngine::SendStats st;
        for (int i = 0; i < 4000; ++i) {
            p.step();
            if (p.a.send_stats(id, st) && st.sent_bytes > data.size() / 3) break;
        }
        p.b.cancel_all("session ended");               // part file stays
        p.a.cancel_all("session ended");
        for (auto& e : fs::directory_iterator(dst))
            if (e.path().extension() == ".vivora-part") got_before = fs::file_size(e.path());
    }
    CHECK(got_before > 0 && got_before < data.size());

    Pair p;
    p.b.set_receive_dir(dst.u8string()); p.b.set_allow_receive(true);
    p.a.send_file((src / "resume.bin").u8string(), p.now);
    p.run_until_idle(60000);
    const Event* started = find(p.ev_a, Event::Started, false);
    CHECK(started && started->done > 0);              // resumed, not from zero
    const Event* done = find(p.ev_b, Event::Completed, true);
    CHECK(done && read_file(done->path) == data);
    // No part file left behind.
    for (auto& e : fs::directory_iterator(dst))
        CHECK(e.path().extension() != ".vivora-part");
}

static void test_refused_and_cancel(const fs::path& root) {
    const fs::path src = root / "src3";
    fs::create_directories(src);
    make_file(src / "x.bin", 500000, 4);

    Pair p;   // b does not allow receiving
    p.b.set_receive_dir((root / "dst3").u8string());
    p.a.send_file((src / "x.bin").u8string(), p.now);
    p.run_until_idle(5000);
    const Event* f = find(p.ev_a, Event::Failed, false);
    CHECK(f && f->error.find("not allowed") != std::string::npos);

    Pair q;
    q.b.set_receive_dir((root / "dst3").u8string()); q.b.set_allow_receive(true);
    const uint32_t id = q.a.send_file((src / "x.bin").u8string(), q.now);
    for (int i = 0; i < 50; ++i) q.step();
    q.a.cancel(id, false);
    q.run_until_idle(5000);
    CHECK(find(q.ev_a, Event::Cancelled, false) != nullptr);
    CHECK(find(q.ev_b, Event::Cancelled, true) != nullptr);
    CHECK(!q.a.active() && !q.b.active());

    std::string err;
    CHECK(q.a.send_file((root / "nope.bin").u8string(), q.now, &err) == 0 && !err.empty());
}

static void test_empty_file(const fs::path& root) {
    const fs::path src = root / "src4";
    fs::create_directories(src);
    make_file(src / "empty.txt", 0, 5);
    Pair p;
    p.b.set_receive_dir((root / "dst4").u8string()); p.b.set_allow_receive(true);
    p.a.send_file((src / "empty.txt").u8string(), p.now);
    p.run_until_idle(5000);
    const Event* d = find(p.ev_b, Event::Completed, true);
    CHECK(d && fs::file_size(fs::u8path(d->path)) == 0);
    CHECK(find(p.ev_a, Event::Completed, false) != nullptr);
}

static void test_sanitize() {
    CHECK(FileTransferEngine::sanitize_name("../../etc/passwd") == "passwd");
    CHECK(FileTransferEngine::sanitize_name("C:\\Windows\\evil.exe") == "evil.exe");
    CHECK(FileTransferEngine::sanitize_name("a<b>c:d.txt") == "a_b_c_d.txt");
    CHECK(FileTransferEngine::sanitize_name("CON.txt") == "_CON.txt");
    CHECK(FileTransferEngine::sanitize_name("trailing. . ") == "trailing");
    CHECK(FileTransferEngine::sanitize_name("") == "file");
    CHECK(FileTransferEngine::sanitize_name("..") == "file");
    CHECK(FileTransferEngine::sanitize_name(std::string(300, 'x') + ".pdf").size() <= 180);
    const std::string cyr = "\xD0\x9E\xD1\x82\xD1\x87\xD1\x91\xD1\x82.docx";   // UTF-8 name kept
    CHECK(FileTransferEngine::sanitize_name(cyr) == cyr);
}

// Throughput on a simulated LAN (VIV-194).  The link has a bandwidth cap
// with a drop-tail queue, one-way delay and jitter (jitter reorders); the
// engines are ticked every `tick_ms`, as the session loops do, while packets
// arrive every millisecond.  Prints MB/s; returns it for the checks.
static double bench(const fs::path& root, const char* label, double link_mbps,
                    int64_t delay_ms, int64_t jitter_ms, double loss, int64_t tick_ms,
                    double video_mbps = 0, size_t size = 48u << 20, int64_t air_ms = 0) {
    const fs::path src = root / "bench", dst = root / "bench_in";
    fs::create_directories(src);
    if (!fs::exists(src / "b.bin") || fs::file_size(src / "b.bin") != size)
        make_file(src / "b.bin", size, 9);
    struct Q {
        struct P { int64_t at; std::vector<uint8_t> d; };
        std::deque<P> wire;            // in flight, by arrival time
        double  bytes_per_ms;
        int64_t free_at = 0;           // when the bottleneck is next idle (us)
        size_t  queue_cap_us;          // drop-tail: max queueing delay
        int64_t delay, jitter; double loss;
        // Wi-Fi-like delay: wanders between 0 and air_max and now and then
        // jumps (contention, power save), but keeps packets in order -- so
        // whole stretches of acks come late, not single ones.
        int64_t air_max = 0, air = 0, last_at = 0;
        std::mt19937 rng{77};
        void push(const std::vector<uint8_t>& d, int64_t now_ms) {
            const int64_t now_us = now_ms * 1000;
            if (free_at < now_us) free_at = now_us;
            if (static_cast<size_t>(free_at - now_us) > queue_cap_us) return;   // queue full
            free_at += static_cast<int64_t>((d.size() + 40) / bytes_per_ms * 1000.0);
            std::uniform_real_distribution<double> u(0.0, 1.0);
            if (u(rng) < loss) return;
            const int64_t j = jitter ? static_cast<int64_t>(rng() % (jitter + 1)) : 0;
            int64_t at = free_at / 1000 + delay + j;
            if (air_max) {
                if (rng() % 300 == 0) air = static_cast<int64_t>(rng() % (air_max + 1));
                else air = std::clamp<int64_t>(air + static_cast<int64_t>(rng() % 3) - 1, 0, air_max);
                at = std::max(at + air, last_at);
                last_at = at;
            }
            wire.push_back({at, d});
        }
        void deliver(int64_t now, const std::function<void(const std::vector<uint8_t>&)>& f) {
            std::stable_sort(wire.begin(), wire.end(), [](const P& a, const P& b) { return a.at < b.at; });
            while (!wire.empty() && wire.front().at <= now) { auto d = std::move(wire.front().d); wire.pop_front(); f(d); }
        }
    };
    const double bpm = link_mbps * 1e6 / 8 / 1000;
    Q ab{{}, bpm, 0, 20000, delay_ms, jitter_ms, loss};
    Q ba{{}, bpm, 0, 20000, delay_ms, jitter_ms, 0.0};
    ab.air_max = ba.air_max = air_ms;
    int64_t now = 0;
    FileTransferEngine a([&](const std::vector<uint8_t>& d) { ab.push(d, now); });
    FileTransferEngine b([&](const std::vector<uint8_t>& d) { ba.push(d, now); });
    b.set_receive_dir(dst.u8string()); b.set_allow_receive(true);
    a.send_file((src / "b.bin").u8string(), now);
    uint64_t done = 0;
    double vq_sum = 0, vq_max = 0; int64_t vq_n = 0;
    while (now < 120000 && (a.active() || b.active())) {
        ++now;
        ab.deliver(now, [&](const std::vector<uint8_t>& d) { b.on_packet(d.data(), d.size(), now); });
        ba.deliver(now, [&](const std::vector<uint8_t>& d) { a.on_packet(d.data(), d.size(), now); });
        if (video_mbps > 0) {
            // A constant video stream on the same bottleneck: how long its
            // packets wait in the queue the transfer builds.
            const double q = std::max<int64_t>(0, ab.free_at - now * 1000) / 1000.0;
            vq_sum += q; vq_max = std::max(vq_max, q); ++vq_n;
            ab.push(std::vector<uint8_t>(static_cast<size_t>(video_mbps * 1e6 / 8 / 1000), 0), now);
        }
        if (now % tick_ms == 0) { a.tick(now); b.tick(now); }
        for (auto& e : a.take_events()) done = std::max(done, e.done);
        b.take_events();
    }
    const double mbs = static_cast<double>(size) / 1e6 / (static_cast<double>(now) / 1000.0);
    std::printf("  %-48s %7.1f MB/s (%lld ms)%s", label, mbs, static_cast<long long>(now),
                a.active() ? "  UNFINISHED" : "");
    if (vq_n) std::printf("  video queue avg %.1f / max %.1f ms", vq_sum / vq_n, vq_max);
    std::printf("\n");
    std::error_code ec; fs::remove_all(dst, ec);
    return mbs;
}

static void test_throughput(const fs::path& root) {
    std::printf("throughput:\n");
    bench(root, "1 Gbit, 1 ms, tick 1 ms",              1000, 1, 0, 0.0, 1);
    bench(root, "1 Gbit, 1 ms, tick 16 ms",             1000, 1, 0, 0.0, 16);
    bench(root, "1 Gbit, 1 ms, tick 33 ms",             1000, 1, 0, 0.0, 33);
    bench(root, "Wi-Fi 300 Mbit, 10 ms, jitter 15, tick 16", 300, 10, 15, 0.0, 16);
    bench(root, "Wi-Fi 300 Mbit, 10 ms, jitter 15, 0.5% loss", 300, 10, 15, 0.005, 16);
    bench(root, "Wi-Fi 300 Mbit + 30 Mbit video, tick 1",  300, 10, 15, 0.005, 1, 30);
    bench(root, "Wi-Fi 300 Mbit + 30 Mbit video, tick 4",  300, 10, 15, 0.005, 4, 30);
    bench(root, "1 Gbit + 30 Mbit video, tick 16",       1000, 1, 0, 0.0, 16, 30);
    bench(root, "Wi-Fi 300 Mbit + 30 Mbit video, tick 16", 300, 10, 15, 0.005, 16, 30);
    bench(root, "100 Mbit + 30 Mbit video, tick 16",      100, 2, 0, 0.0, 16, 30, 16u << 20);
    // What a real home Wi-Fi did on the VIV-194 retest: 7 ms floor, smoothed
    // RTT around 25 ms, 1-2% resent.
    bench(root, "Wi-Fi wandering delay 0-25 ms, 1.5% loss", 300, 3, 0, 0.015, 2, 0, 48u << 20, 25);
    bench(root, "  same + 20 Mbit video, tick 2",          300, 3, 0, 0.015, 2, 20, 48u << 20, 25);
}

int main() {
    const fs::path root = fs::temp_directory_path() / ("vivora_ft_test_" + std::to_string(std::random_device{}()));
    fs::create_directories(root);
    test_sanitize();
    test_both_ways_lossy(root);
    test_resume(root);
    test_refused_and_cancel(root);
    test_empty_file(root);
    test_throughput(root);
    std::error_code ec;
    fs::remove_all(root, ec);
    if (g_fail) { std::printf("%d check(s) failed\n", g_fail); return 1; }
    std::printf("file_transfer_test: all passed\n");
    return 0;
}
