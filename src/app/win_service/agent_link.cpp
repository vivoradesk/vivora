// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#ifdef VIVORA_WINDOWS

#include "app/win_service/agent_link.h"
#include "app/service_link_protocol.h"
#include "common/utils/log.h"

#include <windows.h>
#include <sddl.h>

#include <vector>

namespace vivora::win {

namespace {
constexpr const char* TAG = "AgentLink";
constexpr DWORD kPollMs   = 100;
constexpr DWORD kWriteTimeoutMs = 2000;

std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

// String SID of the process on the other end of `pipe`, or empty.  From
// its process token, not by impersonation: a server may impersonate only
// after reading from the pipe, and we check before reading anything.
std::wstring client_sid(HANDLE pipe) {
    std::wstring out;
    ULONG pid = 0;
    if (!GetNamedPipeClientProcessId(pipe, &pid)) return out;
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) return out;
    HANDLE tok = nullptr;
    if (OpenProcessToken(proc, TOKEN_QUERY, &tok)) {
        DWORD need = 0;
        GetTokenInformation(tok, TokenUser, nullptr, 0, &need);
        std::vector<uint8_t> buf(need ? need : 1);
        if (need && GetTokenInformation(tok, TokenUser, buf.data(), need, &need)) {
            wchar_t* s = nullptr;
            if (ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(buf.data())->User.Sid, &s)) {
                out = s;
                LocalFree(s);
            }
        }
        CloseHandle(tok);
    }
    CloseHandle(proc);
    return out;
}

// Whether the pipe's client may read `path` itself: open it under their
// token, never ours.
bool client_can_read(HANDLE pipe, const std::string& path) {
    if (!ImpersonateNamedPipeClient(pipe)) return false;
    HANDLE f = CreateFileW(widen(path).c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    bool ok = false;
    if (f != INVALID_HANDLE_VALUE) {
        ok = GetFileType(f) == FILE_TYPE_DISK;   // not a device or another pipe
        CloseHandle(f);
    }
    RevertToSelf();
    return ok;
}

bool write_all(HANDLE pipe, const std::vector<uint8_t>& data) {
    OVERLAPPED ov{};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ov.hEvent) return false;
    DWORD written = 0;
    bool ok = WriteFile(pipe, data.data(), static_cast<DWORD>(data.size()), nullptr, &ov) != 0;
    if (!ok && GetLastError() == ERROR_IO_PENDING) {
        if (WaitForSingleObject(ov.hEvent, kWriteTimeoutMs) != WAIT_OBJECT_0) {
            CancelIoEx(pipe, &ov);   // the window stopped reading; give up on it
            GetOverlappedResult(pipe, &ov, &written, TRUE);
            CloseHandle(ov.hEvent);
            return false;
        }
        ok = true;
    }
    if (ok) ok = GetOverlappedResult(pipe, &ov, &written, TRUE) && written == data.size();
    CloseHandle(ov.hEvent);
    return ok;
}
} // namespace

AgentLink::AgentLink(std::shared_ptr<ChatBridge> chat, std::shared_ptr<FileBridge> files,
                     const std::atomic<int>* viewers)
    : chat_(std::move(chat)), files_(std::move(files)), viewers_(viewers) {}

AgentLink::~AgentLink() {
    stop_.store(true);
    if (thread_.joinable()) thread_.join();
}

std::wstring AgentLink::pipe_name(unsigned long session) {
    return L"\\\\.\\pipe\\vivora-agent-" + std::to_wstring(session);
}

void AgentLink::start(unsigned long session) {
    session_ = session;
    thread_ = std::thread([this] { run(); });
}

void AgentLink::post(svclink::Msg m) {
    std::lock_guard<std::mutex> lock(out_mu_);
    out_.push_back(std::move(m));
}

void AgentLink::set_user(const std::wstring& sid) {
    std::lock_guard<std::mutex> lock(mu_);
    sid_ = sid;
}

bool AgentLink::user_changed(const std::wstring& sid) {
    std::lock_guard<std::mutex> lock(mu_);
    return sid_ != sid;
}

void AgentLink::run() {
    const std::wstring name = pipe_name(session_);
    while (!stop_.load()) {
        std::wstring sid;
        {
            std::lock_guard<std::mutex> lock(mu_);
            sid = sid_;
        }
        if (sid.empty()) {             // nobody signed in: nobody to talk to
            if (files_) files_->take_events();   // progress nobody will see
            Sleep(500);
            continue;
        }

        // SYSTEM and the signed-in user, nobody else.  Owned by SYSTEM,
        // which is how the window tells our pipe from a squatter's.
        const std::wstring sddl = L"O:SYD:P(A;;GA;;;SY)(A;;GRGW;;;" + sid + L")";
        PSECURITY_DESCRIPTOR sd = nullptr;
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1,
                                                                  &sd, nullptr)) {
            log::error(TAG, "Bad pipe security descriptor (%lu)", GetLastError());
            Sleep(2000);
            continue;
        }
        SECURITY_ATTRIBUTES sa{sizeof(sa), sd, FALSE};
        HANDLE pipe = CreateNamedPipeW(
            name.c_str(),
            PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            1, 64 * 1024, 64 * 1024, 0, &sa);
        LocalFree(sd);
        if (pipe == INVALID_HANDLE_VALUE) {
            log::warn(TAG, "CreateNamedPipe failed (%lu); retrying", GetLastError());
            Sleep(2000);
            continue;
        }

        // Wait for the window, watching for stop and a change of user.
        OVERLAPPED ov{};
        ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        bool connected = false;
        if (ConnectNamedPipe(pipe, &ov)) connected = true;
        else if (GetLastError() == ERROR_PIPE_CONNECTED) connected = true;
        else if (GetLastError() == ERROR_IO_PENDING) {
            while (!stop_.load() && !user_changed(sid)) {
                // No window yet: file progress is stale by the time one
                // connects, so drop it.  Chat waits (the bridge keeps 256).
                if (files_) files_->take_events();
                if (WaitForSingleObject(ov.hEvent, kPollMs) == WAIT_OBJECT_0) {
                    DWORD n = 0;
                    connected = GetOverlappedResult(pipe, &ov, &n, FALSE) != 0;
                    break;
                }
            }
            if (!connected) {
                CancelIoEx(pipe, &ov);
                DWORD n = 0;
                GetOverlappedResult(pipe, &ov, &n, TRUE);
            }
        }
        CloseHandle(ov.hEvent);
        if (!connected && !stop_.load() && !user_changed(sid)) {
            log::warn(TAG, "ConnectNamedPipe failed (%lu); retrying", GetLastError());
            Sleep(1000);                // an error, not a stop or a new user: don't spin
        }

        if (connected) {
            if (client_sid(pipe) == sid) {
                log::info(TAG, "Vivora window of the signed-in user connected");
                {
                    // Anything queued while no window was there is stale.
                    std::lock_guard<std::mutex> lock(out_mu_);
                    out_.clear();
                }
                window_.store(true);
                serve(pipe, sid);
                window_.store(false);
                log::info(TAG, "Vivora window disconnected");
                // Whatever it was asked is now unanswerable (VIV-186).
                if (on_window_lost) on_window_lost();
            } else {
                log::warn(TAG, "Pipe client is not the signed-in user; dropped");
            }
            DisconnectNamedPipe(pipe);
        }
        CloseHandle(pipe);
    }
}

bool AgentLink::serve(void* pipe_v, const std::wstring& sid) {
    HANDLE pipe = static_cast<HANDLE>(pipe_v);
    svclink::Decoder dec;
    int last_viewers = -1;
    std::vector<uint8_t> rbuf(4096);
    OVERLAPPED rov{};
    rov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    bool reading = false;
    bool alive = true;

    auto send = [&](const svclink::Msg& m) {
        if (alive && !write_all(pipe, svclink::encode(m))) alive = false;
    };

    while (alive && !stop_.load() && !user_changed(sid)) {
        if (!reading) {
            ResetEvent(rov.hEvent);
            if (!ReadFile(pipe, rbuf.data(), static_cast<DWORD>(rbuf.size()), nullptr, &rov)
                && GetLastError() != ERROR_IO_PENDING) {
                break;                                  // the window went away
            }
            reading = true;
        }
        if (WaitForSingleObject(rov.hEvent, kPollMs) == WAIT_OBJECT_0) {
            reading = false;
            DWORD n = 0;
            if (!GetOverlappedResult(pipe, &rov, &n, FALSE)) break;
            dec.feed(rbuf.data(), n);
            svclink::Msg m;
            while (dec.next(m)) {
                switch (m.type) {
                case svclink::MsgType::ChatOut:
                    if (chat_ && !m.text.empty()) chat_->push_outbound(m.text);
                    break;
                case svclink::MsgType::FileSend:
                    if (files_ && client_can_read(pipe, m.path)) {
                        FileBridge::Command c;
                        c.type = FileBridge::Command::Send;
                        c.path = m.path;
                        files_->push_command(std::move(c));
                    } else {
                        log::warn(TAG, "Refused to send a file the user can't read");
                    }
                    break;
                case svclink::MsgType::ApprovalReply:
                    if (on_approval_reply)
                        on_approval_reply(m.client_key, m.incoming != 0, m.count);
                    break;
                case svclink::MsgType::FileCancel:
                    if (files_) {
                        FileBridge::Command c;
                        c.type       = FileBridge::Command::Cancel;
                        c.client_key = m.client_key;
                        c.id         = m.id;
                        c.incoming   = m.incoming != 0;
                        files_->push_command(std::move(c));
                    }
                    break;
                default:
                    break;
                }
            }
            if (dec.bad()) {
                log::warn(TAG, "Malformed message from the window; dropping it");
                break;
            }
        }

        // Out: approval questions, viewer count, chat, file events.
        {
            std::vector<svclink::Msg> out;
            {
                std::lock_guard<std::mutex> lock(out_mu_);
                out.swap(out_);
            }
            for (const auto& m : out) send(m);
        }
        const int v = viewers_ ? viewers_->load() : 0;
        if (v != last_viewers) {
            last_viewers = v;
            svclink::Msg m;
            m.type  = svclink::MsgType::Viewers;
            m.count = static_cast<uint32_t>(v < 0 ? 0 : v);
            send(m);
        }
        if (chat_) {
            for (auto& line : chat_->take_inbound()) {
                svclink::Msg m;
                m.type = svclink::MsgType::ChatIn;
                m.from = std::move(line.from);
                m.text = std::move(line.text);
                send(m);
            }
        }
        if (files_) {
            for (auto& he : files_->take_events()) {
                svclink::Msg m;
                m.type       = svclink::MsgType::FileEvent;
                m.client_key = he.client_key;
                m.from       = std::move(he.from);
                m.id         = he.ev.id;
                m.incoming   = he.ev.incoming ? 1 : 0;
                m.ev_type    = static_cast<uint8_t>(he.ev.type);
                m.size       = he.ev.size;
                m.done       = he.ev.done;
                m.name       = std::move(he.ev.name);
                m.path       = std::move(he.ev.path);
                m.error      = std::move(he.ev.error);
                send(m);
            }
        }
    }

    if (reading) {
        CancelIoEx(pipe, &rov);
        DWORD n = 0;
        GetOverlappedResult(pipe, &rov, &n, TRUE);
    }
    CloseHandle(rov.hEvent);
    return alive;
}

} // namespace vivora::win

#endif // VIVORA_WINDOWS
