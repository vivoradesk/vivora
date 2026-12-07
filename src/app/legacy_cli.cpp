// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "app/legacy_cli.h"
#include "app/host_loop.h"
#include "app/view_loop.h"
#include "common/crypto/access_password.h"
#include "common/crypto/host_identity.h"
#include "common/utils/log.h"
#if defined(VIVORA_WINDOWS) || defined(VIVORA_MACOS) || defined(VIVORA_LINUX)
#define VIVORA_HAVE_GUI 1
#endif
#ifdef VIVORA_HAVE_GUI
#include "app/gui/wake_on_lan.h"
#include <QString>
#include <QStringList>
#endif
#include "host/encode/video_encoder.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#ifdef VIVORA_WINDOWS
// winsock_socket.h must come first — it includes winsock2.h which must
// precede any windows.h inclusion to avoid winsock.h/winsock2.h clash.
#include "common/net/winsock_socket.h"
#include "app/windows_host_platform.h"
#include "app/windows_view_platform.h"
#include "app/win_service/agent.h"
#include "app/win_service/machine_store.h"
#include "app/win_service/provisioning.h"
#include "app/win_service/service.h"
#include <shellapi.h>   // CommandLineToArgvW: UTF-8 argv (VIV-39)
#endif

#ifdef VIVORA_MACOS
#include "app/mac_host_platform.h"
#include "app/mac_view_platform.h"
#endif

#ifdef VIVORA_LINUX
#include "app/linux_view_platform.h"
#include "app/linux_host_platform.h"
#endif

namespace vivora {

// Match a long-form flag with an attached value: both "--flag VALUE" (next
// argv) and "--flag=VALUE" (single argv with '=') are accepted.  Returns the
// value pointer, or nullptr if the current argv doesn't match the flag.
// Advances `i` past the value when the next argv is consumed.
static const char* flag_value(const char* name, char** argv, int argc, int& i) {
    const char* a = argv[i];
    size_t nlen = std::strlen(name);
    if (std::strncmp(a, name, nlen) == 0) {
        if (a[nlen] == '=') return a + nlen + 1;
        if (a[nlen] == '\0' && i + 1 < argc) return argv[++i];
    }
    return nullptr;
}

// Set by CMake from project(VERSION); the fallback only matters if someone
// compiles this translation unit outside the project's build.
#ifndef VIVORA_VERSION
#define VIVORA_VERSION "0.0.0"
#endif

static void print_usage(const char* prog) {
    // Version from the build, not a literal: the About dialog used to
    // carry its own copy and they would have drifted at 0.1.1.
    std::printf("Vivora v%s — low-latency remote desktop\n\n", VIVORA_VERSION);
    std::printf("Usage:\n");
    std::printf("  %s                             Launch GUI (default)\n", prog);
    std::printf("  %s --host [options]            Headless: start hosting\n", prog);
    std::printf("  %s --view IP [options]         Headless: connect to a host\n", prog);
#ifdef VIVORA_HAVE_GUI
    std::printf("  %s --wake MAC[,MAC] [--broadcast IP[,IP]]\n"
                "                                 Send a Wake-on-LAN packet from this machine\n", prog);
    std::printf("  %s --wake-info                 Show this machine's wake MACs and LAN broadcasts\n", prog);
#endif
    std::printf("\nOptions:\n");
    std::printf("  --port PORT       UDP port (default 9876)\n");
    std::printf("  --display N       Display index to capture (host, default 0)\n");
    std::printf("  --bitrate Mbps    Manual encoder bitrate; default is auto from resolution\n");
    std::printf("  --encoder NAME    Force encoder backend: auto|amf|nvenc|qsv|vaapi (default auto)\n");
    std::printf("  --codec NAME      Video codec: h264|hevc (default hevc)\n");
    std::printf("  --stun-server HP  STUN \"host:port\" for reflexive-address discovery\n");
    std::printf("                    (default stun.l.google.com:19302 — use --no-stun to disable)\n");
    std::printf("  --no-stun         Disable STUN discovery (LAN-only)\n");
    std::printf("  --host-key HEX    (view) Host's Curve25519 public key, 64 hex chars\n");
    std::printf("  --rendezvous HP   Rendezvous server \"host:port\"\n");
    std::printf("  --peer HEX        (view) Peer host's pubkey / memorable code\n");
    std::printf("  --view-only       (view) Watch only: send no input or clipboard\n");
    std::printf("  --send-file PATH  (view) Send a file to the host once connected (repeatable)\n");
    std::printf("  --receive-dir DIR (host) Where files from viewers go (default: Downloads)\n");
    std::printf("  --relay HP        Relay server \"host:port\"\n");
    std::printf("  --relay-session HEX  64-char hex shared 32-byte session id\n");
    std::printf("  --license PATH    95-byte license token file (Pro relay)\n");
    std::printf("\nUnattended access (a viewer with the password needs no approval):\n");
    std::printf("  --set-access-password    (host) Read a new password from stdin and save it\n");
    std::printf("  --clear-access-password  (host) Turn password access off\n");
#ifdef VIVORA_WINDOWS
    std::printf("  --machine                With either of the two above: the password of\n");
    std::printf("                           the Vivora service (elevated prompt)\n");
#endif
    std::printf("  --password-file PATH     (view) Connect with the password in this file\n");
    std::printf("                           (or set VIVORA_ACCESS_PASSWORD); with\n");
    std::printf("                           --set-access-password, read it from the file\n");
#ifdef VIVORA_WINDOWS
    std::printf("\nWindows service (run elevated):\n");
    std::printf("  %s --install-service [host options]   Host as a service: sign-in\n", prog);
    std::printf("                    screen, UAC prompts and administrator windows\n");
    std::printf("  %s --uninstall-service\n", prog);
#endif
}

// Reads the first line of `path`, without the line ending.
static bool read_first_line(const char* path, std::string& out) {
    FILE* fp = std::fopen(path, "rb");
    if (!fp) return false;
    char buf[1024];
    const bool ok = std::fgets(buf, sizeof(buf), fp) != nullptr;
    std::fclose(fp);
    if (!ok) return false;
    out = buf;
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    return true;
}

// --set-access-password / --clear-access-password (VIV-151).  The password
// comes from stdin, never argv, so it stays out of shell history and process
// listings.  Applies to the per-user host key; a running host picks it up on
// its next start.  `password_file` (optional) replaces stdin: the GUI starts
// an elevated copy for the service's password (VIV-184), and an elevated
// process cannot be handed a pipe.
static int manage_access_password(bool set, const std::string& host_key_path,
                                  const char* password_file) {
    vivora::crypto::KeyPair id;
    if (!vivora::crypto::load_or_create_host_identity(id, host_key_path)) {
        std::fprintf(stderr, "Error: cannot load the host key\n");
        return 1;
    }
    const std::string path = vivora::crypto::access_psk_path_for(host_key_path);
    if (!set) {
        if (!vivora::crypto::clear_access_psk(path)) {
            std::fprintf(stderr, "Error: cannot remove %s\n", path.c_str());
            return 1;
        }
        std::printf("Password access is off.\n");
        return 0;
    }
    std::string pw;
    if (password_file) {
        if (!read_first_line(password_file, pw)) {
            std::fprintf(stderr, "Error: cannot read %s\n", password_file);
            return 1;
        }
    } else {
        std::fprintf(stderr, "New access password: ");
        char buf[1024];
        if (!std::fgets(buf, sizeof(buf), stdin)) {
            std::fprintf(stderr, "\nError: no password on stdin\n");
            return 1;
        }
        pw = buf;
        std::memset(buf, 0, sizeof(buf));
        while (!pw.empty() && (pw.back() == '\n' || pw.back() == '\r')) pw.pop_back();
    }
    if (pw.size() < vivora::crypto::MIN_ACCESS_PASSWORD_LEN) {
        std::fprintf(stderr, "Error: use at least %zu characters\n",
                     vivora::crypto::MIN_ACCESS_PASSWORD_LEN);
        return 1;
    }
    uint8_t psk[vivora::crypto::ACCESS_PSK_SIZE];
    const bool ok = vivora::crypto::derive_access_psk(pw, id.public_key, psk)
                 && vivora::crypto::save_access_psk(path, id.public_key, psk);
    std::fill(pw.begin(), pw.end(), '\0');
    std::memset(psk, 0, sizeof(psk));
    if (!ok) {
        std::fprintf(stderr, "Error: cannot save %s\n", path.c_str());
        return 1;
    }
    std::printf("Password access is on.\n");
    return 0;
}

int run_legacy_cli(int argc, char** argv) {
#ifdef VIVORA_WINDOWS
    // VIV-150 service verbs.  Checked first: they take the host options that
    // follow them as-is and hand them on to the agent.
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--install-service") == 0)   return win::install_service(argc, argv);
        if (std::strcmp(argv[i], "--uninstall-service") == 0) return win::uninstall_service();
        if (std::strcmp(argv[i], "--service") == 0)           return win::run_service();
    }
    bool mode_agent = false;
#endif
#ifdef VIVORA_HAVE_GUI
    // VIV-153 Wake-on-LAN helpers.  Handled before everything else: neither
    // needs a session, a key or a display.
    {
        const char* wake = nullptr;
        const char* bcast = nullptr;
        bool info = false;
        for (int i = 1; i < argc; ++i) {
            const char* v = nullptr;
            if (std::strcmp(argv[i], "--wake-info") == 0) info = true;
            else if ((v = flag_value("--wake", argv, argc, i)) != nullptr) wake = v;
            else if ((v = flag_value("--broadcast", argv, argc, i)) != nullptr) bcast = v;
        }
        if (info) {
            const auto wi = gui::collectWakeInfo();
            std::printf("MACs:       %s\n", wi.macs.join(", ").toUtf8().constData());
            std::printf("Broadcasts: %s\n", wi.broadcasts.join(", ").toUtf8().constData());
            return 0;
        }
        if (wake) {
            const QStringList macs = QString::fromUtf8(wake).split(',', Qt::SkipEmptyParts);
            const QStringList bcs  = bcast ? QString::fromUtf8(bcast).split(',', Qt::SkipEmptyParts)
                                           : gui::collectWakeInfo().broadcasts;
            const int sent = gui::sendWakePackets(macs, bcs);
            std::printf("Sent %d magic packet(s) to %s and 255.255.255.255\n", sent,
                        bcs.join(", ").toUtf8().constData());
            return sent > 0 ? 0 : 1;
        }
    }
#endif

#ifdef VIVORA_WINDOWS
    // The CRT hands us argv in the ANSI code page, which turns a path like
    // "Отчёт.pdf" into "?????.pdf".  Rebuild it as UTF-8 from the wide
    // command line; every path we open goes through UTF-8 (std::filesystem
    // u8path) from here on (VIV-39 --send-file / --receive-dir).
    std::vector<std::string> utf8_storage;
    std::vector<char*>       utf8_argv;
    {
        int wargc = 0;
        LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
        if (wargv && wargc == argc) {
            utf8_storage.reserve(static_cast<size_t>(wargc));
            for (int k = 0; k < wargc; ++k) {
                const int n = WideCharToMultiByte(CP_UTF8, 0, wargv[k], -1, nullptr, 0, nullptr, nullptr);
                std::string u(n > 0 ? static_cast<size_t>(n - 1) : 0, '\0');
                if (n > 1) WideCharToMultiByte(CP_UTF8, 0, wargv[k], -1, u.data(), n, nullptr, nullptr);
                utf8_storage.push_back(std::move(u));
            }
            for (auto& u : utf8_storage) utf8_argv.push_back(u.data());
            utf8_argv.push_back(nullptr);
            argv = utf8_argv.data();
        }
        if (wargv) LocalFree(wargv);
    }
#endif
    uint16_t port = 9876;
    const char* host_ip = nullptr;
    bool mode_host = false;
    bool mode_view = false;
    uint32_t display_index = 0;
    uint32_t manual_bitrate_bps = 0;
    vivora::EncoderKind encoder_kind = vivora::EncoderKind::Auto;
    vivora::VideoCodec  codec = vivora::VideoCodec::HEVC;
    bool codec_explicit = false;
    const char* stun_server = "stun.l.google.com:19302";
    const char* host_key_hex = nullptr;
    const char* rendezvous_server = nullptr;
    const char* peer_pubkey_hex = nullptr;
    const char* relay_server = nullptr;
    const char* relay_session_hex = nullptr;
    const char* license_file = nullptr;
    const char* password_file = nullptr;
    int access_action = 0;   // 1 = set, 2 = clear
    bool access_machine = false;   // VIV-152: the service's password, not this user's
    bool        view_only    = false;   // VIV-153
    std::vector<std::string> send_files;      // VIV-39 (view)
    const char* receive_dir  = nullptr;        // VIV-39 (host)

    for (int i = 1; i < argc; ++i) {
        const char* v = nullptr;
        if (std::strcmp(argv[i], "--host") == 0) {
            mode_host = true;
#ifdef VIVORA_WINDOWS
        } else if (std::strcmp(argv[i], "--agent") == 0) {
            mode_host = true;
            mode_agent = true;
#endif
        } else if ((v = flag_value("--display", argv, argc, i)) != nullptr) {
            display_index = static_cast<uint32_t>(std::atoi(v));
        } else if ((v = flag_value("--bitrate", argv, argc, i)) != nullptr) {
            manual_bitrate_bps = static_cast<uint32_t>(std::atoi(v)) * 1'000'000u;
        } else if ((v = flag_value("--encoder", argv, argc, i)) != nullptr) {
            if      (std::strcmp(v, "auto")  == 0) encoder_kind = vivora::EncoderKind::Auto;
            else if (std::strcmp(v, "amf")   == 0) encoder_kind = vivora::EncoderKind::Amf;
            else if (std::strcmp(v, "nvenc") == 0) encoder_kind = vivora::EncoderKind::Nvenc;
            else if (std::strcmp(v, "qsv")   == 0) encoder_kind = vivora::EncoderKind::Qsv;
            else if (std::strcmp(v, "vaapi") == 0) encoder_kind = vivora::EncoderKind::Vaapi;
            else {
                std::fprintf(stderr, "Error: --encoder must be one of: auto, amf, nvenc, qsv, vaapi\n");
                return 1;
            }
        } else if ((v = flag_value("--codec", argv, argc, i)) != nullptr) {
            if      (std::strcmp(v, "h264") == 0 || std::strcmp(v, "avc")  == 0)
                codec = vivora::VideoCodec::H264;
            else if (std::strcmp(v, "hevc") == 0 || std::strcmp(v, "h265") == 0)
                codec = vivora::VideoCodec::HEVC;
            else {
                std::fprintf(stderr, "Error: --codec must be h264 or hevc\n");
                return 1;
            }
            codec_explicit = true;
        } else if (std::strcmp(argv[i], "--view") == 0) {
            mode_view = true;
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                host_ip = argv[++i];
            }
        } else if ((v = flag_value("--port", argv, argc, i)) != nullptr) {
            port = static_cast<uint16_t>(std::atoi(v));
        } else if ((v = flag_value("--stun-server", argv, argc, i)) != nullptr) {
            stun_server = v;
        } else if (std::strcmp(argv[i], "--no-stun") == 0) {
            stun_server = nullptr;
        } else if ((v = flag_value("--host-key", argv, argc, i)) != nullptr) {
            host_key_hex = v;
        } else if ((v = flag_value("--rendezvous", argv, argc, i)) != nullptr) {
            rendezvous_server = v;
        } else if ((v = flag_value("--peer", argv, argc, i)) != nullptr) {
            peer_pubkey_hex = v;
        } else if ((v = flag_value("--relay", argv, argc, i)) != nullptr) {
            relay_server = v;
        } else if ((v = flag_value("--relay-session", argv, argc, i)) != nullptr) {
            relay_session_hex = v;
        } else if ((v = flag_value("--license", argv, argc, i)) != nullptr) {
            license_file = v;
        } else if ((v = flag_value("--password-file", argv, argc, i)) != nullptr) {
            password_file = v;
        } else if (std::strcmp(argv[i], "--set-access-password") == 0) {
            access_action = 1;
        } else if (std::strcmp(argv[i], "--clear-access-password") == 0) {
            access_action = 2;
        } else if (std::strcmp(argv[i], "--machine") == 0) {
            access_machine = true;
        } else if (std::strcmp(argv[i], "--view-only") == 0) {
            view_only = true;
        } else if ((v = flag_value("--send-file", argv, argc, i)) != nullptr) {
            send_files.emplace_back(v);
        } else if ((v = flag_value("--receive-dir", argv, argc, i)) != nullptr) {
            receive_dir = v;
        } else if (std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0) {
            print_usage(argv[0]);
            return 0;
        }
    }

    if (mode_host && mode_view) {
        std::fprintf(stderr, "Error: cannot use --host and --view together\n");
        return 1;
    }
    if (access_action) {
        std::string key_path;   // empty = this user's host key
#ifdef VIVORA_WINDOWS
        if (access_machine) {
            // The service's key lives in the locked-down machine directory;
            // re-asserting its ACL needs an elevated prompt, which is exactly
            // the check wanted here.  A running service picks the change up
            // within a couple of seconds.
            if (!win::ensure_machine_dir()) {
                std::fprintf(stderr, "Error: the machine password needs an elevated "
                                     "(administrator) prompt\n");
                return 1;
            }
            key_path = win::machine_path("host_key");
        }
#else
        if (access_machine) {
            std::fprintf(stderr, "Error: --machine is for the Windows service\n");
            return 1;
        }
#endif
        const int rc = manage_access_password(access_action == 1, key_path, password_file);
#ifdef VIVORA_WINDOWS
        // Tell non-admin readers (the GUI's Settings) whether the service now
        // has a password.  The running service would also notice within a
        // couple of seconds; this makes it immediate.
        if (rc == 0 && access_machine) win::publish_access_password_state(access_action == 1);
#endif
        return rc;
    }

    if (mode_host) {
#ifdef VIVORA_WINDOWS
        vivora::net::WinsockInit wsa;
        if (!wsa.ok) {
            vivora::log::error("HOST", "Failed to init Winsock");
            return 1;
        }
        // Must come before the platform: DXGI duplication only works from
        // the desktop that currently has input, which at boot is Winlogon.
        win::AgentContext agent;
        if (mode_agent && !agent.begin()) return 1;
        WindowsHostPlatform platform;
        if (!platform.init(manual_bitrate_bps, encoder_kind, codec,
                           /*stream_fps=*/60, display_index)) return 1;
#endif
#ifdef VIVORA_MACOS
        MacHostPlatform platform;
        if (!platform.init(display_index, manual_bitrate_bps, codec)) return 1;
#endif
#ifdef VIVORA_LINUX
        vivora::VideoCodec linux_codec = codec;
        if (!codec_explicit && codec == vivora::VideoCodec::HEVC) {
            linux_codec = vivora::VideoCodec::H264;
            vivora::log::info("HOST",
                "Defaulting to H.264 on Linux host — pass --codec hevc to force HEVC vaapi.");
        }
        LinuxHostPlatform platform;
        if (!platform.init(manual_bitrate_bps, linux_codec, encoder_kind)) return 1;
#endif
        vivora::HostLoopConfig lcfg;
        lcfg.port = port;
        lcfg.manual_bitrate_bps = manual_bitrate_bps;
        lcfg.encoder_kind = encoder_kind;
#ifdef VIVORA_LINUX
        lcfg.codec = linux_codec;
#else
        lcfg.codec = codec;
#endif
        lcfg.stun_server = stun_server;
        lcfg.rendezvous_server = rendezvous_server;
        lcfg.relay_server = relay_server;
        lcfg.relay_session_hex = relay_session_hex;
        lcfg.license_file = license_file;
#ifdef VIVORA_WINDOWS
        if (mode_agent) agent.apply(lcfg);
#endif
        if (receive_dir) lcfg.file_receive_dir = receive_dir;   // VIV-39
        // Test hook: a CLI host has no approval gate and lets everyone in.
        // VIVORA_TEST_NOBODY_THERE=wait holds each viewer in "waiting for
        // someone to accept" with nobody to accept; =service refuses at once
        // the way the Windows service does.  Exercises the viewers' password
        // prompt (VIV-196) without a person at the host.
        if (const char* t = std::getenv("VIVORA_TEST_NOBODY_THERE")) {
            auto gate = std::make_shared<vivora::host::HostApprovalGate>();
            if (std::strcmp(t, "service") == 0) {
                std::weak_ptr<vivora::host::HostApprovalGate> weak = gate;
                gate->set_callback([weak](uint64_t key, const std::string&, const std::string&,
                                          const std::string&, const std::string&, bool) {
                    if (auto g = weak.lock())
                        g->set_state(key, vivora::host::ApprovalState::PasswordRequired);
                });
            }
            lcfg.approval_gate = gate;
            vivora::log::warn("HOST", "VIVORA_TEST_NOBODY_THERE=%s: nobody accepts connections", t);
        }
        // Test hook: a CLI host has no system clipboard.  VIVORA_TEST_CLIPBOARD
        // puts "<value> #n" on the viewers' clipboards every 5 s and logs
        // what they send, so the phone apps' clipboard (VIV-172) can be
        // checked end to end without a desktop session.
        if (const char* t = std::getenv("VIVORA_TEST_CLIPBOARD")) {
            auto bridge = std::make_shared<vivora::ClipboardBridge>();
            lcfg.clipboard = bridge;
            std::thread([bridge, text = std::string(t)] {
                for (int n = 1;; ++n) {
                    for (int i = 0; i < 10; ++i) {
                        vivora::protocol::ClipboardMessage in;
                        if (bridge->take_inbound(in))
                            vivora::log::info("HOST", "test clipboard from viewer: %.*s",
                                              static_cast<int>(in.data.size()),
                                              reinterpret_cast<const char*>(in.data.data()));
                        std::this_thread::sleep_for(std::chrono::milliseconds(500));
                    }
                    vivora::protocol::ClipboardMessage out;
                    out.mime = vivora::protocol::ClipboardMessage::text_mime();
                    const std::string s = text + " #" + std::to_string(n);
                    out.data.assign(s.begin(), s.end());
                    bridge->push_outbound(std::move(out));
                }
            }).detach();
            vivora::log::warn("HOST", "VIVORA_TEST_CLIPBOARD set: fake clipboard traffic");
        }
        // Test hook: a CLI host has no chat window.  VIVORA_TEST_CHAT=echo
        // answers each viewer line with "echo: <line>" and logs it, so the
        // phone apps' chat can be checked end to end.
        if (std::getenv("VIVORA_TEST_CHAT")) {
            auto chat = std::make_shared<vivora::ChatBridge>();
            lcfg.chat = chat;
            std::thread([chat] {
                for (;;) {
                    for (auto& in : chat->take_inbound()) {
                        vivora::log::info("HOST", "test chat from %s: %s", in.from.c_str(), in.text.c_str());
                        chat->push_outbound("echo: " + in.text);
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(200));
                }
            }).detach();
            vivora::log::warn("HOST", "VIVORA_TEST_CHAT set: echoing viewer chat");
        }
        return vivora::run_host_loop(platform, lcfg);
    }

    if (mode_view) {
        if (!host_ip && !(rendezvous_server && peer_pubkey_hex)) {
            std::fprintf(stderr,
                "Error: --view requires either an IP address, "
                "or --rendezvous + --peer\n");
            return 1;
        }
        if (!host_ip) host_ip = "0.0.0.0";
#ifdef VIVORA_WINDOWS
        vivora::net::WinsockInit wsa;
        if (!wsa.ok) {
            vivora::log::error("VIEW", "Failed to init Winsock");
            return 1;
        }
        WindowsViewPlatform platform;
        if (!platform.init(argc, argv, host_ip, port)) return 1;
#endif
#ifdef VIVORA_MACOS
        MacViewPlatform platform;
        if (!platform.init(host_ip, port)) return 1;
#endif
#ifdef VIVORA_LINUX
        LinuxViewPlatform platform;
        if (!platform.init(argc, argv, host_ip, port)) return 1;
#endif
        vivora::ViewLoopConfig vcfg;
        vcfg.host_ip = host_ip;
        vcfg.port = port;
        vcfg.stun_server = stun_server;
        vcfg.host_key_hex = host_key_hex;
        vcfg.rendezvous_server = rendezvous_server;
        vcfg.peer_pubkey_hex = peer_pubkey_hex;
        vcfg.relay_server = relay_server;
        vcfg.relay_session_hex = relay_session_hex;
        vcfg.license_file = license_file;
        if (password_file) {
            if (!read_first_line(password_file, vcfg.access_password)) {
                std::fprintf(stderr, "Error: cannot read %s\n", password_file);
                return 1;
            }
        } else if (const char* pw = std::getenv("VIVORA_ACCESS_PASSWORD")) {
            vcfg.access_password = pw;
        }
        vcfg.view_only = view_only;
        vcfg.send_files = send_files;
        return vivora::run_view_loop(platform, vcfg);
    }

    print_usage(argv[0]);
    return 0;
}

} // namespace vivora
