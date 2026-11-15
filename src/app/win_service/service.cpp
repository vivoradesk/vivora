// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#ifdef VIVORA_WINDOWS

#include "app/win_service/service.h"
#include "app/win_service/machine_store.h"
#include "common/crypto/host_identity.h"
#include "common/utils/log.h"

#include <windows.h>
#include <sddl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <wtsapi32.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace vivora::win {

const wchar_t* const kAgentStopEvent = L"Global\\VivoraAgentStop";

namespace {

constexpr const char*    TAG          = "Service";
constexpr const wchar_t* kServiceName = L"VivoraHost";
constexpr const wchar_t* kDisplayName = L"Vivora Host";

// ── small helpers ────────────────────────────────────────────────────────

std::wstring self_path() {
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        const DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0) return {};
        if (n < buf.size()) { buf.resize(n); return buf; }
        buf.resize(buf.size() * 2);
    }
}

std::wstring widen(const char* s) {
    const int n = MultiByteToWideChar(CP_ACP, 0, s, -1, nullptr, 0);
    std::wstring w(n > 0 ? n - 1 : 0, L'\0');
    if (n > 1) MultiByteToWideChar(CP_ACP, 0, s, -1, w.data(), n);
    return w;
}

// Quote one argument for CommandLineToArgvW / the CRT parser.
std::wstring quote_arg(const std::wstring& a) {
    if (!a.empty() && a.find_first_of(L" \t\"") == std::wstring::npos) return a;
    std::wstring out = L"\"";
    size_t slashes = 0;
    for (wchar_t c : a) {
        if (c == L'\\') { ++slashes; continue; }
        if (c == L'"') out.append(slashes * 2 + 1, L'\\');
        else           out.append(slashes, L'\\');
        slashes = 0;
        out.push_back(c);
    }
    out.append(slashes * 2, L'\\');
    out.push_back(L'"');
    return out;
}

// Everything on our own command line after |marker|, re-quoted.
std::wstring args_after(const wchar_t* marker) {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::wstring out;
    bool seen = false;
    for (int i = 1; argv && i < argc; ++i) {
        if (seen) { out += L' '; out += quote_arg(argv[i]); }
        else if (wcscmp(argv[i], marker) == 0) seen = true;
    }
    LocalFree(argv);
    return out;
}

std::wstring program_files_dir() {
    PWSTR p = nullptr;
    std::wstring out = L"C:\\Program Files";
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_ProgramFiles, 0, nullptr, &p))) out = p;
    CoTaskMemFree(p);
    return out + L"\\Vivora";
}

bool is_elevated() {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return false;
    TOKEN_ELEVATION e{};
    DWORD n = 0;
    const bool ok = GetTokenInformation(tok, TokenElevation, &e, sizeof(e), &n) && e.TokenIsElevated;
    CloseHandle(tok);
    return ok;
}

// VIV-152: the machine MSI owns the service and the binary, and records that
// under HKLM\SOFTWARE\Vivora\Machine.  The CLI verbs must not rewrite or
// delete what Windows Installer will later try to repair or remove.
bool installed_by_msi() {
    DWORD v = 0, size = sizeof(v);
    return RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Vivora\\Machine", L"InstalledByMsi",
                        RRF_RT_REG_DWORD | RRF_SUBKEY_WOW6464KEY, nullptr, &v, &size)
               == ERROR_SUCCESS
        && v != 0;
}

bool stop_and_wait(SC_HANDLE svc) {
    SERVICE_STATUS st{};
    ControlService(svc, SERVICE_CONTROL_STOP, &st);
    for (int i = 0; i < 100; ++i) {
        if (!QueryServiceStatus(svc, &st)) return false;
        if (st.dwCurrentState == SERVICE_STOPPED) return true;
        Sleep(100);
    }
    return false;
}

// ── service runtime state ─────────────────────────────────────────────────

SERVICE_STATUS_HANDLE g_status_handle = nullptr;
SERVICE_STATUS        g_status{};
HANDLE                g_stop    = nullptr;   // SCM asked us to stop
HANDLE                g_session = nullptr;   // a session logged on/off/switched

void report(DWORD state, DWORD exit_code = NO_ERROR) {
    g_status.dwServiceType  = SERVICE_WIN32_OWN_PROCESS;
    g_status.dwCurrentState = state;
    g_status.dwWin32ExitCode = exit_code;
    g_status.dwControlsAccepted = state == SERVICE_RUNNING
        ? SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN | SERVICE_ACCEPT_SESSIONCHANGE
        : 0;
    g_status.dwWaitHint = state == SERVICE_RUNNING || state == SERVICE_STOPPED ? 0 : 5000;
    if (g_status_handle) SetServiceStatus(g_status_handle, &g_status);
}

DWORD WINAPI control_handler(DWORD control, DWORD event, LPVOID, LPVOID) {
    switch (control) {
    case SERVICE_CONTROL_STOP:
    case SERVICE_CONTROL_SHUTDOWN:
        report(SERVICE_STOP_PENDING);
        SetEvent(g_stop);
        return NO_ERROR;
    case SERVICE_CONTROL_SESSIONCHANGE:
        log::info(TAG, "Session change event %lu", event);
        SetEvent(g_session);
        return NO_ERROR;
    case SERVICE_CONTROL_INTERROGATE:
        return NO_ERROR;
    default:
        return ERROR_CALL_NOT_IMPLEMENTED;
    }
}

// One running agent.
struct Agent {
    HANDLE process = nullptr;
    DWORD  session = 0xFFFFFFFF;
};

// The job kills every agent if the service itself dies, so a crashed service
// never leaves a SYSTEM process listening on the network unsupervised.
HANDLE make_kill_job() {
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (!job) return nullptr;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof(li));
    return job;
}

bool launch_agent(DWORD session, HANDLE job, Agent& out) {
    HANDLE self = nullptr, primary = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(),
                          TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ASSIGN_PRIMARY
                              | TOKEN_ADJUST_SESSIONID | TOKEN_ADJUST_DEFAULT,
                          &self)) {
        log::error(TAG, "OpenProcessToken: %lu", GetLastError());
        return false;
    }
    const BOOL dup = DuplicateTokenEx(self, MAXIMUM_ALLOWED, nullptr,
                                      SecurityIdentification, TokenPrimary, &primary);
    CloseHandle(self);
    if (!dup) {
        log::error(TAG, "DuplicateTokenEx: %lu", GetLastError());
        return false;
    }
    // Moving a token into another session needs SeTcbPrivilege, which
    // LocalSystem holds.
    if (!SetTokenInformation(primary, TokenSessionId, &session, sizeof(session))) {
        log::error(TAG, "SetTokenInformation(session %lu): %lu", session, GetLastError());
        CloseHandle(primary);
        return false;
    }

    const std::wstring exe = self_path();
    std::wstring cmd = quote_arg(exe) + L" --agent" + args_after(L"--service");
    std::wstring dir = exe.substr(0, exe.find_last_of(L'\\'));

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.lpDesktop = const_cast<wchar_t*>(L"winsta0\\default");
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessAsUserW(
        primary, exe.c_str(), cmd.data(), nullptr, nullptr, FALSE,
        CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED,
        nullptr, dir.c_str(), &si, &pi);
    CloseHandle(primary);
    if (!ok) {
        log::error(TAG, "CreateProcessAsUser(session %lu): %lu", session, GetLastError());
        return false;
    }
    // Into the job before it runs a single instruction.
    if (job && !AssignProcessToJobObject(job, pi.hProcess))
        log::warn(TAG, "AssignProcessToJobObject: %lu", GetLastError());
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    out.process = pi.hProcess;
    out.session = session;
    log::info(TAG, "Agent pid %lu started in session %lu", pi.dwProcessId, session);
    return true;
}

void stop_agent(Agent& a, HANDLE stop_event) {
    if (!a.process) return;
    SetEvent(stop_event);
    if (WaitForSingleObject(a.process, 5000) != WAIT_OBJECT_0) {
        log::warn(TAG, "Agent did not stop in 5 s; terminating");
        TerminateProcess(a.process, 1);
        WaitForSingleObject(a.process, 2000);
    }
    ResetEvent(stop_event);
    CloseHandle(a.process);
    a = Agent{};
}

void supervise() {
    // The agent opens this by name; only SYSTEM may signal or reset it.
    PSECURITY_DESCRIPTOR sd = nullptr;
    ConvertStringSecurityDescriptorToSecurityDescriptorW(
        L"D:P(A;;GA;;;SY)", SDDL_REVISION_1, &sd, nullptr);
    SECURITY_ATTRIBUTES sa{sizeof(sa), sd, FALSE};
    HANDLE agent_stop = CreateEventW(sd ? &sa : nullptr, TRUE, FALSE, kAgentStopEvent);
    if (sd) LocalFree(sd);
    HANDLE job = make_kill_job();

    Agent agent;
    DWORD backoff_ms = 1000;
    ULONGLONG started_at = 0;

    for (;;) {
        const DWORD active = WTSGetActiveConsoleSessionId();
        if (agent.process && agent.session != active) {
            log::info(TAG, "Console moved to session %lu; restarting agent", active);
            stop_agent(agent, agent_stop);
        }
        if (!agent.process && active != 0xFFFFFFFF) {
            if (launch_agent(active, job, agent)) started_at = GetTickCount64();
        }

        HANDLE waits[3] = {g_stop, g_session, agent.process};
        const DWORD n = agent.process ? 3 : 2;
        const DWORD r = WaitForMultipleObjects(n, waits, FALSE,
                                               agent.process ? INFINITE : backoff_ms);
        if (r == WAIT_OBJECT_0) break;                      // service stop
        if (r == WAIT_OBJECT_0 + 1) { ResetEvent(g_session); continue; }
        if (r == WAIT_OBJECT_0 + 2) {
            DWORD code = 0;
            GetExitCodeProcess(agent.process, &code);
            CloseHandle(agent.process);
            agent = Agent{};
            // A crash loop must not spin: back off up to 30 s, and reset
            // once an agent has stayed up for a minute.
            const ULONGLONG lived = GetTickCount64() - started_at;
            backoff_ms = lived > 60'000 ? 1000 : std::min<DWORD>(backoff_ms * 2, 30'000);
            log::warn(TAG, "Agent exited with code 0x%08lX after %llu ms; retry in %lu ms",
                      code, lived, backoff_ms);
            if (WaitForSingleObject(g_stop, backoff_ms) == WAIT_OBJECT_0) break;
        }
    }

    stop_agent(agent, agent_stop);
    if (job) CloseHandle(job);
    if (agent_stop) CloseHandle(agent_stop);
}

void WINAPI service_main(DWORD, LPWSTR*) {
    g_status_handle = RegisterServiceCtrlHandlerExW(kServiceName, control_handler, nullptr);
    if (!g_status_handle) return;
    report(SERVICE_START_PENDING);
    g_stop    = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_session = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    report(SERVICE_RUNNING);
    log::info(TAG, "Service running");
    // VIV-152: restart-on-failure, set here rather than by whoever installed
    // the service, so the CLI verb and the machine MSI end up the same.
    if (SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT)) {
        if (SC_HANDLE self = OpenServiceW(scm, kServiceName, SERVICE_CHANGE_CONFIG)) {
            SC_ACTION actions[3] = {{SC_ACTION_RESTART, 5000},
                                    {SC_ACTION_RESTART, 5000},
                                    {SC_ACTION_RESTART, 30000}};
            SERVICE_FAILURE_ACTIONSW fa{86400, nullptr, nullptr, 3, actions};
            if (!ChangeServiceConfig2W(self, SERVICE_CONFIG_FAILURE_ACTIONS, &fa))
                log::warn(TAG, "Could not set failure actions: %lu", GetLastError());
            CloseServiceHandle(self);
        }
        CloseServiceHandle(scm);
    }
    supervise();
    log::info(TAG, "Service stopped");
    report(SERVICE_STOPPED);
}

} // namespace

// ── public entry points ───────────────────────────────────────────────────

int run_service() {
    if (ensure_machine_dir())
        log::set_file(machine_path("service.log").c_str());
    SERVICE_TABLE_ENTRYW table[] = {
        {const_cast<wchar_t*>(kServiceName), service_main},
        {nullptr, nullptr},
    };
    if (!StartServiceCtrlDispatcherW(table)) {
        // ERROR_FAILED_SERVICE_CONTROLLER_CONNECT: started by hand, not by SCM.
        std::fprintf(stderr, "--service is started by Windows; use --install-service\n");
        return 1;
    }
    return 0;
}

int install_service(int argc, char** argv) {
    if (installed_by_msi()) {
        std::fprintf(stderr, "The Vivora service on this computer was set up by the Vivora "
                             "installer.\nChange or remove it through Apps & features (or "
                             "msiexec) instead.\n");
        return 1;
    }
    if (!is_elevated()) {
        std::fprintf(stderr, "Installing the service needs an elevated (administrator) prompt.\n");
        return 1;
    }
    if (!ensure_machine_dir()) {
        std::fprintf(stderr, "Could not create or secure %s\n", machine_dir().c_str());
        return 1;
    }

    // Keep the peer code: adopt this user's host key as the machine's, unless
    // the machine already has one.
    const std::string machine_key = machine_path("host_key");
    if (GetFileAttributesA(machine_key.c_str()) == INVALID_FILE_ATTRIBUTES) {
        const std::string user_key = crypto::default_host_key_path();
        if (CopyFileA(user_key.c_str(), machine_key.c_str(), TRUE))
            std::printf("Machine identity: copied from %s\n", user_key.c_str());
        else
            std::printf("Machine identity: none to copy; the service will create one\n");
    }

    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ALL_ACCESS);
    if (!scm) {
        std::fprintf(stderr, "OpenSCManager failed: %lu\n", GetLastError());
        return 1;
    }
    // An update replaces the binary, so stop the running copy first.
    if (SC_HANDLE old = OpenServiceW(scm, kServiceName, SERVICE_ALL_ACCESS)) {
        stop_and_wait(old);
        CloseServiceHandle(old);
    }

    // A service runs as SYSTEM, so its binary must sit where only
    // administrators can write. A per-user install or the portable zip lives
    // in a folder the user owns, and pointing the service there would hand
    // SYSTEM to anything running as that user. Copy ourselves instead.
    const std::wstring dir = program_files_dir();
    const std::wstring exe = dir + L"\\vivora.exe";
    CreateDirectoryW(dir.c_str(), nullptr);
    const std::wstring self = self_path();
    if (_wcsicmp(self.c_str(), exe.c_str()) != 0
        && !CopyFileW(self.c_str(), exe.c_str(), FALSE)) {
        std::fprintf(stderr, "Copying vivora.exe to Program Files failed: %lu\n", GetLastError());
        CloseServiceHandle(scm);
        return 1;
    }

    std::wstring bin = quote_arg(exe) + L" --service";
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--install-service") == 0) continue;
        bin += L' ';
        bin += quote_arg(widen(argv[i]));
    }

    SC_HANDLE svc = OpenServiceW(scm, kServiceName, SERVICE_ALL_ACCESS);
    if (svc) {
        ChangeServiceConfigW(svc, SERVICE_NO_CHANGE, SERVICE_AUTO_START,
                             SERVICE_NO_CHANGE, bin.c_str(), nullptr, nullptr,
                             nullptr, nullptr, nullptr, kDisplayName);
    } else {
        svc = CreateServiceW(scm, kServiceName, kDisplayName, SERVICE_ALL_ACCESS,
                             SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START,
                             SERVICE_ERROR_NORMAL, bin.c_str(),
                             nullptr, nullptr, nullptr, nullptr /*LocalSystem*/, nullptr);
    }
    if (!svc) {
        std::fprintf(stderr, "CreateService failed: %lu\n", GetLastError());
        CloseServiceHandle(scm);
        return 1;
    }

    SERVICE_DESCRIPTIONW desc{const_cast<wchar_t*>(
        L"Lets Vivora viewers reach this computer at the sign-in screen, "
        L"in UAC prompts and in administrator windows.")};
    ChangeServiceConfig2W(svc, SERVICE_CONFIG_DESCRIPTION, &desc);
    SC_ACTION actions[3] = {{SC_ACTION_RESTART, 5000},
                            {SC_ACTION_RESTART, 5000},
                            {SC_ACTION_RESTART, 30000}};
    SERVICE_FAILURE_ACTIONSW fa{86400, nullptr, nullptr, 3, actions};
    ChangeServiceConfig2W(svc, SERVICE_CONFIG_FAILURE_ACTIONS, &fa);

    const bool started = StartServiceW(svc, 0, nullptr)
                      || GetLastError() == ERROR_SERVICE_ALREADY_RUNNING;
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    std::printf("Service %s, binary %ls\n",
                started ? "installed and started" : "installed but did not start", exe.c_str());
    std::printf("Trusted viewers: %s (one public key per line)\n",
                machine_path("trusted_peers.txt").c_str());
    return started ? 0 : 1;
}

int uninstall_service() {
    if (installed_by_msi()) {
        std::fprintf(stderr, "The Vivora service on this computer was set up by the Vivora "
                             "installer.\nChange or remove it through Apps & features (or "
                             "msiexec) instead.\n");
        return 1;
    }
    if (!is_elevated()) {
        std::fprintf(stderr, "Removing the service needs an elevated (administrator) prompt.\n");
        return 1;
    }
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return 1;
    SC_HANDLE svc = OpenServiceW(scm, kServiceName, SERVICE_STOP | SERVICE_QUERY_STATUS | DELETE);
    if (!svc) {
        std::printf("Service is not installed.\n");
        CloseServiceHandle(scm);
        return 0;
    }
    stop_and_wait(svc);
    const bool ok = DeleteService(svc);
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    // Machine identity and trusted peers stay in ProgramData, so reinstalling
    // keeps the same peer code.
    const std::wstring exe = program_files_dir() + L"\\vivora.exe";
    DeleteFileW(exe.c_str());
    RemoveDirectoryW(program_files_dir().c_str());
    std::printf(ok ? "Service removed.\n" : "DeleteService failed: %lu\n", GetLastError());
    return ok ? 0 : 1;
}

} // namespace vivora::win

#endif // VIVORA_WINDOWS
