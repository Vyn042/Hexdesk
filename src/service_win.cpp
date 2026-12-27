#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#include <aclapi.h>
#include <objbase.h>
#include <sddl.h>
#include <shellapi.h>
#include <shlobj.h>

#include <algorithm>
#include <vector>

#include "platform.hpp"
#include "util.hpp"
#include "wire_win.hpp"

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")

namespace hexdesk {

namespace {

const wchar_t* const NAME = L"HexdeskEcrans";

struct Sc {
    SC_HANDLE h;
    explicit Sc(SC_HANDLE x) : h(x) {}
    ~Sc() { if (h) CloseServiceHandle(h); }
    operator SC_HANDLE() const { return h; }
};

std::wstring self_path() {
    wchar_t b[1024];
    DWORD n = GetModuleFileNameW(nullptr, b, 1024);
    return n && n < 1024 ? b : L"";
}
std::wstring home_dir() {
    PWSTR p = nullptr;
    std::wstring s;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_ProgramFiles, 0, nullptr, &p))) s = std::wstring(p) + L"\\hexdesk";
    CoTaskMemFree(p);
    return s;
}

bool is_system(HANDLE token) {
    BYTE user[256], sys[SECURITY_MAX_SID_SIZE];
    DWORD n = 0, m = sizeof sys;
    return GetTokenInformation(token, TokenUser, user, sizeof user, &n) && CreateWellKnownSid(WinLocalSystemSid, nullptr, sys, &m) &&
           EqualSid(((TOKEN_USER*)user)->User.Sid, sys);
}

bool wait_stopped(SC_HANDLE s, int ms) {
    SERVICE_STATUS st{};
    for (; ms > 0; ms -= 100, Sleep(100)) if (QueryServiceStatus(s, &st) && st.dwCurrentState == SERVICE_STOPPED) return true;
    return false;
}

std::wstring desktop_name(HDESK d) {
    wchar_t n[64] = L"";
    GetUserObjectInformationW(d, UOI_NAME, n, sizeof n, nullptr);
    return n;
}

bool start_service(const std::string& pipe) {
    Sc scm(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT));
    Sc s(scm ? OpenServiceW(scm, NAME, SERVICE_START | SERVICE_QUERY_STATUS) : nullptr);
    if (!s) return false;
    const std::wstring p = widen(pipe), me = std::to_wstring(GetCurrentProcessId());
    LPCWSTR args[2] = {p.c_str(), me.c_str()};
    for (int i = 0; i < 25; i++) {
        if (StartServiceW(s, 2, args)) return true;
        if (GetLastError() != ERROR_SERVICE_ALREADY_RUNNING) return false;
        Sleep(200);
    }
    return false;
}

}

bool (*secure_launch)(const std::string& pipe) = start_service;

static bool take_service();

std::shared_ptr<Wire> open_eyes(DWORD owner, uint32_t section, uint32_t size, const Rect& r, int& why) {
    const bool real = secure_launch == start_service;
    why = 0;
    if (real && !process_is_admin()) return nullptr;
    why = -1;
    if (real && !take_service()) return nullptr;
    auto w = std::make_shared<Wire>();
    const std::string name = new_pipe_name();
    if (!w->serve(name, L"D:P(A;;GA;;;SY)(A;;GA;;;BA)") || !secure_launch(name)) return nullptr;
    DWORD pid = 0;
    if (!w->wait_client(nullptr, 10000, pid)) return nullptr;
    Writer q;
    q.u8(OP_HELLO).u32((uint32_t)r.x).u32((uint32_t)r.y).u32((uint32_t)r.w).u32((uint32_t)r.h).u32(owner).u32(section).u32(size);
    Wire::Answer a;
    if (!w->ask(q.b, a, 5000) || a.r != 1) return nullptr;
    return w;
}

int run_secure_worker(const std::string& name, uint32_t helper) {
    int why = 0;
    HANDLE pipe = join_pipe(name, helper, why);
    if (pipe == INVALID_HANDLE_VALUE) return why;
    const std::wstring mine = desktop_name(GetThreadDesktop(GetCurrentThreadId()));
    auto shown = [&] {
        HDESK d = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
        if (!d) return false;
        const bool same = _wcsicmp(desktop_name(d).c_str(), mine.c_str()) == 0;
        CloseDesktop(d);
        return same;
    };
    Rect screen;
    std::unique_ptr<Injector> hand;
    std::unique_ptr<Capturer> cap;
    Frame f;
    HANDLE section = nullptr;
    uint8_t* view = nullptr;
    size_t size = 0;
    std::atomic<bool> stop{false};
    answer_all(pipe, stop, [&](int op, int a, int b, int c, int d, Reader& q, Wire::Answer& o) {
        if (op == OP_HELLO && !hand) {
            const DWORD owner = q.u32();
            const uint32_t h = q.u32();
            size = q.u32();
            DWORD s1 = 0, s2 = 1;
            if (!ProcessIdToSessionId(owner, &s1) || !ProcessIdToSessionId(GetCurrentProcessId(), &s2) || s1 != s2) return;
            HANDLE p = OpenProcess(PROCESS_DUP_HANDLE, FALSE, owner);
            if (p) DuplicateHandle(p, (HANDLE)(uintptr_t)h, GetCurrentProcess(), &section, FILE_MAP_WRITE, FALSE, 0);
            if (p) CloseHandle(p);
            view = section ? (uint8_t*)MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, size) : nullptr;
            screen = Rect{a, b, c, d};
            if (view) hand = Injector::create(screen);
            o.r = hand != nullptr;
            return;
        }
        if (!hand) return;
        if (op == OP_SCREEN) {
            screen = Rect{a, b, c, d};
            hand->set_screen(screen);
            cap.reset();
            return;
        }
        if (!shown()) { cap.reset(); o.r = -1; return; }
        switch (op) {
            case OP_SEE:
                if (!cap) cap = Capturer::create(screen);
                o.r = cap->grab(f, 10);
                if (o.r != 1) break;
                if (f.px.size() * 4 > size) { o.r = -1; break; }
                memcpy(view, f.px.data(), f.px.size() * 4);
                o.x = f.w;
                o.y = f.h;
                break;
            case OP_MOVE: hand->move(a, b); break;
            case OP_BUTTON: hand->button(a, b != 0); break;
            case OP_WHEEL: hand->wheel(a, b); break;
            case OP_KEY: hand->key(a, b != 0); break;
        }
    });
    if (hand) hand->release_all();
    if (view) UnmapViewOfFile(view);
    if (section) CloseHandle(section);
    CloseHandle(pipe);
    return 0;
}

namespace {

SERVICE_STATUS_HANDLE g_status = nullptr;
HANDLE g_stop = nullptr;

void report(DWORD state, DWORD error = 0) {
    SERVICE_STATUS s{};
    s.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    s.dwCurrentState = state;
    s.dwControlsAccepted = state == SERVICE_RUNNING ? SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN : 0;
    s.dwWin32ExitCode = error;
    s.dwWaitHint = 5000;
    SetServiceStatus(g_status, &s);
}

DWORD WINAPI on_control(DWORD c, DWORD, void*, void*) {
    if (c == SERVICE_CONTROL_STOP || c == SERVICE_CONTROL_SHUTDOWN) SetEvent(g_stop);
    return NO_ERROR;
}

void enable(HANDLE token, const wchar_t* privilege) {
    TOKEN_PRIVILEGES p{1, {}};
    p.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    if (LookupPrivilegeValueW(nullptr, privilege, &p.Privileges[0].Luid)) AdjustTokenPrivileges(token, FALSE, &p, 0, nullptr, nullptr);
}

DWORD serve_session(const std::wstring& pipe, DWORD helper) {
    if (pipe.rfind(L"hexdesk-", 0) != 0 || pipe.size() > 64) return ERROR_INVALID_PARAMETER;
    for (wchar_t c : pipe) if (!iswalnum(c) && c != L'-') return ERROR_INVALID_PARAMETER;
    DWORD session = 0;
    if (!helper || !ProcessIdToSessionId(helper, &session) || !session) return ERROR_INVALID_PARAMETER;
    HANDLE mine = nullptr, token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ADJUST_PRIVILEGES, &mine)) return GetLastError();
    enable(mine, SE_TCB_NAME);
    enable(mine, SE_ASSIGNPRIMARYTOKEN_NAME);
    enable(mine, SE_INCREASE_QUOTA_NAME);
    DWORD err = 0;
    if (!DuplicateTokenEx(mine, MAXIMUM_ALLOWED, nullptr, SecurityIdentification, TokenPrimary, &token) ||
        !SetTokenInformation(token, TokenSessionId, &session, sizeof session)) err = GetLastError();
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION lim{};
    lim.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (job) SetInformationJobObject(job, JobObjectExtendedLimitInformation, &lim, sizeof lim);
    const std::wstring exe = self_path();
    std::wstring cmd = L"\"" + exe + L"\" --secure-screen " + pipe + L" " + std::to_wstring(helper);
    wchar_t desk[] = L"winsta0\\Winlogon";
    STARTUPINFOW si{sizeof si};
    si.lpDesktop = desk;
    PROCESS_INFORMATION pi{};
    if (!err && !CreateProcessAsUserW(token, exe.c_str(), &cmd[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr,
                                      home_dir().c_str(), &si, &pi)) err = GetLastError();
    if (!err) {
        if (job && AssignProcessToJobObject(job, pi.hProcess)) {
            ResumeThread(pi.hThread);
            HANDLE wait[2] = {pi.hProcess, g_stop};
            WaitForMultipleObjects(2, wait, FALSE, INFINITE);
        } else {
            err = GetLastError();
            TerminateProcess(pi.hProcess, 1);
        }
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    if (job) CloseHandle(job);
    if (token) CloseHandle(token);
    CloseHandle(mine);
    return err;
}

void WINAPI service_main(DWORD argc, LPWSTR* argv) {
    g_stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_status = RegisterServiceCtrlHandlerExW(NAME, on_control, nullptr);
    if (!g_status) return;
    report(SERVICE_RUNNING);
    DWORD err = argc >= 2 ? serve_session(argv[argc - 2], wcstoul(argv[argc - 1], nullptr, 10)) : ERROR_INVALID_PARAMETER;
    report(SERVICE_STOPPED, err);
}

}

int run_secure_service() {
    HANDLE t = nullptr;
    const bool ok = OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t) && is_system(t);
    if (t) CloseHandle(t);
    if (!ok) return 5;
    wchar_t name[] = L"HexdeskEcrans";
    SERVICE_TABLE_ENTRYW table[] = {{name, service_main}, {nullptr, nullptr}};
    return StartServiceCtrlDispatcherW(table) ? 0 : 1;
}

static bool remove_service(SC_HANDLE scm) {
    Sc s(OpenServiceW(scm, NAME, SERVICE_STOP | SERVICE_QUERY_STATUS | DELETE));
    if (!s) return GetLastError() == ERROR_SERVICE_DOES_NOT_EXIST;
    SERVICE_STATUS st{};
    if (ControlService(s, SERVICE_CONTROL_STOP, &st) || GetLastError() != ERROR_SERVICE_NOT_ACTIVE) wait_stopped(s, 8000);
    return DeleteService(s) || GetLastError() == ERROR_SERVICE_MARKED_FOR_DELETE;
}

static void delete_program() {
    const std::wstring dir = home_dir(), exe = dir + L"\\hexdesk.exe";
    if (_wcsicmp(self_path().c_str(), exe.c_str()) == 0) return;
    for (int i = 0; i < 30; i++, Sleep(100))
        if (DeleteFileW(exe.c_str()) || GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND) break;
    RemoveDirectoryW(dir.c_str());
}

static bool install_service() {
    Sc scm(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT | SC_MANAGER_CREATE_SERVICE));
    if (!scm || !remove_service(scm)) return false;
    const std::wstring dir = home_dir(), exe = dir + L"\\hexdesk.exe", self = self_path();
    if (dir.empty() || self.empty()) return false;
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;0x1200a9;;;BU)", SDDL_REVISION_1, &sd, nullptr)) return false;
    SECURITY_ATTRIBUTES sa{sizeof sa, sd, FALSE};
    CreateDirectoryW(dir.c_str(), &sa);
    const DWORD at = GetFileAttributesW(dir.c_str());
    PACL dacl = nullptr;
    BOOL present = FALSE, defaulted = FALSE;
    bool ok = at != INVALID_FILE_ATTRIBUTES && (at & FILE_ATTRIBUTE_DIRECTORY) && !(at & FILE_ATTRIBUTE_REPARSE_POINT) &&
              GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted) &&
              SetNamedSecurityInfoW((LPWSTR)dir.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
                                    nullptr, nullptr, dacl, nullptr) == ERROR_SUCCESS;
    LocalFree(sd);
    if (!ok) return false;
    if (_wcsicmp(self.c_str(), exe.c_str()) != 0) {
        ok = false;
        for (int i = 0; i < 30 && !ok; i++) if (!(ok = CopyFileW(self.c_str(), exe.c_str(), FALSE) != 0)) Sleep(100);
        if (!ok) return false;
        DeleteFileW((exe + L":Zone.Identifier").c_str());
    }
    SC_HANDLE made = nullptr;
    const std::wstring line = L"\"" + exe + L"\" --service";
    for (int i = 0; i < 30 && !made; i++) {
        made = CreateServiceW(scm, NAME, L"hexdesk (protected screens)", SERVICE_CHANGE_CONFIG | DELETE, SERVICE_WIN32_OWN_PROCESS,
                              SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL, line.c_str(), nullptr, nullptr, nullptr, nullptr, nullptr);
        if (!made && GetLastError() != ERROR_SERVICE_MARKED_FOR_DELETE) break;
        if (!made) Sleep(100);
    }
    Sc s(made);
    if (!s) return false;
    wchar_t text[] = L"Lets the person you accepted in hexdesk see and use the protected screens of Windows (permission prompts, lock screen). "
                     L"Installed when a session starts, removed when it ends.";
    SERVICE_DESCRIPTIONW desc{text};
    ChangeServiceConfig2W(s, SERVICE_CONFIG_DESCRIPTION, &desc);
    wchar_t need[] = L"SeTcbPrivilege\0SeAssignPrimaryTokenPrivilege\0SeIncreaseQuotaPrivilege\0SeChangeNotifyPrivilege\0";
    SERVICE_REQUIRED_PRIVILEGES_INFOW priv{need};
    return ChangeServiceConfig2W(s, SERVICE_CONFIG_REQUIRED_PRIVILEGES_INFO, &priv) != 0;
}

static HANDLE g_turn = nullptr;

static bool take_service() {
    if (g_turn) return false;
    g_turn = CreateMutexW(nullptr, FALSE, L"Global\\hexdesk-ecrans-proteges");
    const DWORD got = g_turn ? WaitForSingleObject(g_turn, 15000) : WAIT_FAILED;
    if (got == WAIT_OBJECT_0 || got == WAIT_ABANDONED) return install_service();
    if (g_turn) CloseHandle(g_turn);
    g_turn = nullptr;
    return false;
}

void close_eyes() {
    if (!g_turn) return;
    {
        Sc scm(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT));
        if (scm && remove_service(scm)) delete_program();
    }
    ReleaseMutex(g_turn);
    CloseHandle(g_turn);
    g_turn = nullptr;
}

}
#endif
