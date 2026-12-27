#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#include <objbase.h>
#include <sddl.h>
#include <shellapi.h>

#include <algorithm>
#include <atomic>
#include <mutex>

#include "net.hpp"
#include "platform.hpp"
#include "util.hpp"
#include "wire_win.hpp"

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")

namespace hexdesk {

std::wstring image_of(DWORD pid) {
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!p) return L"";
    wchar_t buf[1024];
    DWORD n = 1024;
    std::wstring s = QueryFullProcessImageNameW(p, 0, buf, &n) ? std::wstring(buf, n) : L"";
    CloseHandle(p);
    return s;
}

Wire::~Wire() {
    if (pipe != INVALID_HANDLE_VALUE) CloseHandle(pipe);
    CloseHandle(ev);
}

bool Wire::ask(const Bytes& q, Answer& a, DWORD timeout) {
    bool stop = false;
    {
        std::lock_guard<std::mutex> lk(mu);
        if (dead) return false;
        OVERLAPPED ov{};
        ov.hEvent = ev;
        ResetEvent(ev);
        BYTE out[32];
        DWORD n = 0;
        BOOL ok = TransactNamedPipe(pipe, (void*)q.data(), (DWORD)q.size(), out, sizeof out, &n, &ov);
        if (!ok && GetLastError() == ERROR_IO_PENDING) {
            if (WaitForSingleObject(ev, timeout) != WAIT_OBJECT_0) CancelIoEx(pipe, &ov);
            ok = GetOverlappedResult(pipe, &ov, &n, TRUE);
        }
        if (!ok || n != 15) { dead = true; return false; }
        Reader r(out, n);
        a.r = (int)r.u32();
        a.x = (int)r.u32();
        a.y = (int)r.u32();
        a.busy = r.u8() != 0;
        a.has = r.u8() != 0;
        stop = r.u8() != 0 && !stopped.exchange(true);
    }
    if (stop && on_stop) on_stop();
    return true;
}

Wire::Answer Wire::ask(Op op, int a, int b, int c, int d, DWORD timeout) {
    Writer w;
    w.u8(op).u32((uint32_t)a).u32((uint32_t)b).u32((uint32_t)c).u32((uint32_t)d);
    Answer r;
    if (!ask(w.b, r, timeout)) r.r = -1;
    return r;
}

std::string new_pipe_name() {
    uint8_t id[16];
    random_bytes(id, sizeof id);
    std::string name = "hexdesk-";
    for (uint8_t b : id) { char h[3]; snprintf(h, sizeof h, "%02x", b); name += h; }
    return name;
}

bool Wire::serve(const std::string& name, const std::wstring& guard) {
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, FALSE};
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(guard.c_str(), SDDL_REVISION_1, &sa.lpSecurityDescriptor, nullptr)) return false;
    pipe = CreateNamedPipeW((L"\\\\.\\pipe\\" + widen(name)).c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE | FILE_FLAG_OVERLAPPED,
                            PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_REJECT_REMOTE_CLIENTS, 1, 4096, 4096, 0, &sa);
    LocalFree(sa.lpSecurityDescriptor);
    return pipe != INVALID_HANDLE_VALUE;
}

bool Wire::wait_client(HANDLE process, DWORD ms, DWORD& pid) {
    OVERLAPPED ov{};
    ov.hEvent = ev;
    ResetEvent(ev);
    bool ok = ConnectNamedPipe(pipe, &ov) || GetLastError() == ERROR_PIPE_CONNECTED;
    if (!ok && GetLastError() == ERROR_IO_PENDING) {
        HANDLE wait[2] = {ev, process};
        ok = WaitForMultipleObjects(process ? 2 : 1, wait, FALSE, ms) == WAIT_OBJECT_0;
        if (!ok) CancelIoEx(pipe, &ov);
        DWORD n;
        ok = GetOverlappedResult(pipe, &ov, &n, TRUE) && ok;
    }
    ULONG p = 0;
    ok = ok && GetNamedPipeClientProcessId(pipe, &p);
    pid = p;
    return ok;
}

HANDLE join_pipe(const std::string& name, DWORD server_pid, int& why) {
    why = 2;
    if (name.rfind("hexdesk-", 0) != 0 || name.find_first_of("\\/") != std::string::npos) return INVALID_HANDLE_VALUE;
    HANDLE pipe = CreateFileW((L"\\\\.\\pipe\\" + widen(name)).c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                              SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
    if (pipe == INVALID_HANDLE_VALUE) return pipe;
    ULONG server = 0;
    if (!GetNamedPipeServerProcessId(pipe, &server) || server != server_pid) {
        why = 3;
        CloseHandle(pipe);
        return INVALID_HANDLE_VALUE;
    }
    DWORD mode = PIPE_READMODE_MESSAGE;
    SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr);
    return pipe;
}

void answer_all(HANDLE pipe, const std::atomic<bool>& stop, const std::function<void(int, int, int, int, int, Reader&, Wire::Answer&)>& handle) {
    BYTE buf[2048];
    DWORD n = 0;
    while (ReadFile(pipe, buf, sizeof buf, &n, nullptr) && n) {
        Wire::Answer o;
        try {
            Reader q(buf, n);
            const int op = q.u8(), a = (int)q.u32(), b = (int)q.u32(), c = (int)q.u32(), d = (int)q.u32();
            handle(op, a, b, c, d, q, o);
        } catch (std::exception&) {
            break;
        }
        Writer w;
        w.u32((uint32_t)o.r).u32((uint32_t)o.x).u32((uint32_t)o.y).u8(o.busy).u8(o.has).u8(stop);
        if (!WriteFile(pipe, w.b.data(), (DWORD)w.b.size(), &n, nullptr)) break;
    }
}

namespace {

DWORD integrity_of(HANDLE process) {
    HANDLE t = nullptr;
    if (!OpenProcessToken(process, TOKEN_QUERY, &t)) return 0;
    BYTE buf[256];
    DWORD n = 0, rid = 0;
    if (GetTokenInformation(t, TokenIntegrityLevel, buf, sizeof buf, &n)) {
        PSID sid = ((TOKEN_MANDATORY_LABEL*)buf)->Label.Sid;
        rid = *GetSidSubAuthority(sid, *GetSidSubAuthorityCount(sid) - 1);
    }
    CloseHandle(t);
    return rid;
}

bool admin_window(HWND w) {
    static std::mutex mu;
    static DWORD last_pid = 0;
    static bool last = false;
    DWORD pid = 0;
    if (!w || !GetWindowThreadProcessId(w, &pid) || !pid || pid == GetCurrentProcessId()) return false;
    std::lock_guard<std::mutex> lk(mu);
    if (pid == last_pid) return last;
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!p) return false;
    DWORD il = integrity_of(p);
    const bool denied = !il;
    CloseHandle(p);
    last_pid = pid;
    return last = denied || il >= SECURITY_MANDATORY_HIGH_RID;
}

class FarPointer : public SharedPointer {
public:
    explicit FarPointer(std::shared_ptr<Wire> w) : wire(std::move(w)) {}
    static Turns::Result turn(const Wire::Answer& a) { return a.r < 0 ? Turns::REFUSED : (Turns::Result)a.r; }
    void allow_remote(bool on) override { wire->ask(OP_ALLOW, on); }
    Turns::Result remote_move(int x, int y) override { return turn(wire->ask(OP_RMOVE, x, y)); }
    Turns::Result remote_button(int b, bool down) override { return turn(wire->ask(OP_RBUTTON, b, down)); }
    Turns::Result remote_wheel() override { return turn(wire->ask(OP_RWHEEL)); }
    void remote_hide() override { wire->ask(OP_HIDE); }
    void local(int& x, int& y, bool& busy) override {
        auto a = wire->ask(OP_LOCAL);
        x = a.x;
        y = a.y;
        busy = a.busy;
    }
    bool remote_has_it() override { return wire->ask(OP_LOCAL).has; }
    std::shared_ptr<Wire> wire;
};

class FarEyes : public SecureView {
public:
    FarEyes(std::shared_ptr<Wire> w, HANDLE sec, const uint8_t* v, size_t n) : wire(std::move(w)), section(sec), view(v), size(n) {}
    ~FarEyes() override { UnmapViewOfFile(view); CloseHandle(section); }
    int grab(Frame& f) override {
        std::lock_guard<std::mutex> lk(mu);
        auto a = wire->ask(OP_SEE, 0, 0, 0, 0, 5000);
        if (a.r < -1) gone = true;
        if (a.r != 1) return a.r < 0 ? -1 : 0;
        if (a.x <= 0 || a.y <= 0 || a.x > 16384 || a.y > 16384 || (size_t)a.x * a.y * 4 > size) return -1;
        if (f.w != a.x || f.h != a.y) f.resize(a.x, a.y);
        memcpy(f.px.data(), view, (size_t)a.x * a.y * 4);
        return 1;
    }
    bool lost() const override { return gone || wire->dead; }
private:
    std::shared_ptr<Wire> wire;
    HANDLE section;
    const uint8_t* view;
    size_t size;
    std::atomic<bool> gone{false};
    std::mutex mu;
};

std::wstring pipe_guard() {
    HANDLE t = nullptr;
    std::wstring s;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t)) return s;
    BYTE buf[256];
    DWORD n = 0;
    LPWSTR sid = nullptr;
    if (GetTokenInformation(t, TokenUser, buf, sizeof buf, &n) && ConvertSidToStringSidW(((TOKEN_USER*)buf)->User.Sid, &sid)) {
        s = std::wstring(L"D:P(A;;GA;;;") + sid + L")(A;;GA;;;BA)";
        LocalFree(sid);
    }
    CloseHandle(t);
    return s;
}

}

const wchar_t* admin_verb = L"runas";

bool process_is_admin() {
    static const bool yes = integrity_of(GetCurrentProcess()) >= SECURITY_MANDATORY_HIGH_RID;
    return yes;
}

static bool real_secure_desktop() {
    HDESK d = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!d) return true;
    wchar_t name[64] = L"";
    GetUserObjectInformationW(d, UOI_NAME, name, sizeof name, nullptr);
    CloseDesktop(d);
    return _wcsicmp(name, L"Winlogon") == 0;
}
bool (*secure_desktop)() = real_secure_desktop;

int input_hold() {
    if (secure_desktop()) return HOLD_SECURE;
    POINT p;
    if (admin_window(GetForegroundWindow())) return HOLD_ADMIN;
    if (GetCursorPos(&p) && admin_window(GetAncestor(WindowFromPoint(p), GA_ROOT))) return HOLD_ADMIN;
    return HOLD_NONE;
}

bool admin_hands_lost(const Injector* inj) {
    auto* f = dynamic_cast<const FarInjector*>(inj);
    return f && f->wire->dead;
}

static HWND asking_window() {
    for (HWND w = nullptr; (w = FindWindowExW(nullptr, w, L"HexdeskMain", nullptr));) {
        DWORD pid = 0;
        GetWindowThreadProcessId(w, &pid);
        if (pid != GetCurrentProcessId()) continue;
        SetForegroundWindow(w);
        return w;
    }
    return GetConsoleWindow();
}

bool admin_hands(const Rect& screen, const std::string& local_name, const std::string& remote_name,
                 const std::atomic<bool>& wanted, std::function<void()> on_stop, Hands& out, std::string& err) {
    const std::string without = "Administrator programs stay out of reach: ";
    const std::string name = new_pipe_name();
    auto wire = std::make_shared<Wire>();
    wire->on_stop = std::move(on_stop);
    if (!wire->serve(name, pipe_guard())) { err = without + "the helper can't be started."; return false; }

    wchar_t self[1024];
    GetModuleFileNameW(nullptr, self, 1024);
    std::wstring args = L"--admin-helper " + widen(name) + L" " + std::to_wstring(GetCurrentProcessId());
    HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    SHELLEXECUTEINFOW ex{sizeof ex};
    ex.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    ex.hwnd = asking_window();
    ex.lpVerb = admin_verb;
    ex.lpFile = self;
    ex.lpParameters = args.c_str();
    ex.nShow = SW_HIDE;
    const BOOL started = ShellExecuteExW(&ex);
    const DWORD why = GetLastError();
    if (SUCCEEDED(co)) CoUninitialize();
    if (!started || !ex.hProcess) {
        err = without + (why == ERROR_CANCELLED ? "Windows was not confirmed." : "Windows did not start the helper.");
        return false;
    }
    if (!wanted) { CloseHandle(ex.hProcess); return false; }
    DWORD client = 0;
    bool ok = wire->wait_client(ex.hProcess, 15000, client) && client == GetProcessId(ex.hProcess);
    CloseHandle(ex.hProcess);
    Writer w;
    w.u8(OP_HELLO).u32((uint32_t)screen.x).u32((uint32_t)screen.y).u32((uint32_t)screen.w).u32((uint32_t)screen.h).str16(local_name).str16(remote_name);
    Wire::Answer a;
    if (!ok || !wire->ask(w.b, a, 8000) || a.r != 1) { err = without + "the helper did not answer."; return false; }
    out.inj = std::make_unique<FarInjector>(wire);
    out.pointer = std::make_unique<FarPointer>(wire);

    size_t size = 3840 * 2160 * 4;
    for (auto& r : list_screens()) size = std::max(size, (size_t)r.w * r.h * 4);
    HANDLE sec = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, (DWORD)size, nullptr);
    const uint8_t* view = sec ? (const uint8_t*)MapViewOfFile(sec, FILE_MAP_READ, 0, 0, size) : nullptr;
    if (!view) { if (sec) CloseHandle(sec); return true; }
    auto eyes = std::make_shared<FarEyes>(wire, sec, view, size);
    const int r = wire->ask(OP_EYES, (int)(uint32_t)(uintptr_t)sec, (int)size, 0, 0, 60000).r;
    if (r == 1) out.secure = eyes;
    else if (r) err = "The protected screens of Windows stay out of reach.";
    return true;
}

int run_admin_helper(const std::string& name, uint32_t parent) {
    int why = 0;
    HANDLE pipe = join_pipe(name, parent, why);
    if (pipe == INVALID_HANDLE_VALUE) return why;
    if (image_of(parent).empty() || _wcsicmp(image_of(parent).c_str(), image_of(GetCurrentProcessId()).c_str()) != 0) { CloseHandle(pipe); return 3; }
    std::unique_ptr<Injector> near_hand;
    std::unique_ptr<FarInjector> far_hand;
    std::unique_ptr<SharedPointer> ptr;
    std::shared_ptr<Wire> eyes;
    Rect screen;
    bool secure = false;
    std::atomic<bool> stop{false};
    answer_all(pipe, stop, [&](int op, int a, int b, int c, int d, Reader& q, Wire::Answer& o) {
        if (op == OP_HELLO && !near_hand) {
            std::string me = clean_name(q.str16()), other = clean_name(q.str16());
            screen = Rect{a, b, c, d};
            near_hand = Injector::create(screen);
            ptr = SharedPointer::create(me, other, [&stop] { stop = true; });
            o.r = near_hand && ptr;
            return;
        }
        if (!near_hand || !ptr) return;
        if (op == OP_EYES) {
            if (!eyes) eyes = open_eyes(parent, (uint32_t)a, (uint32_t)b, screen, o.r);
            if (eyes) { far_hand = std::make_unique<FarInjector>(eyes); o.r = 1; }
            return;
        }
        const bool now = eyes && !eyes->dead && secure_desktop();
        if (now != secure) {
            secure = now;
            if (now) { near_hand->hand_over(*far_hand); ptr->remote_hide(); }
            else far_hand->hand_over(*near_hand);
        }
        Injector& hand = secure ? (Injector&)*far_hand : *near_hand;
        switch (op) {
            case OP_SEE: {
                if (!eyes || eyes->dead) { o.r = -2; break; }
                auto s = eyes->ask(OP_SEE, 0, 0, 0, 0, 4000);
                o.r = eyes->dead ? -2 : s.r;
                o.x = s.x;
                o.y = s.y;
                break;
            }
            case OP_MOVE: hand.move(a, b); break;
            case OP_BUTTON: hand.button(a, b != 0); break;
            case OP_WHEEL: hand.wheel(a, b); break;
            case OP_KEY: hand.key(a, b != 0); break;
            case OP_SCREEN:
                screen = Rect{a, b, c, d};
                near_hand->set_screen(screen);
                if (far_hand) far_hand->set_screen(screen);
                break;
            case OP_ALLOW: ptr->allow_remote(a != 0); break;
            case OP_RMOVE: o.r = secure ? Turns::KEPT : ptr->remote_move(a, b); break;
            case OP_RBUTTON: o.r = secure ? Turns::KEPT : ptr->remote_button(a, b != 0); break;
            case OP_RWHEEL: o.r = secure ? Turns::KEPT : ptr->remote_wheel(); break;
            case OP_HIDE: ptr->remote_hide(); break;
            case OP_LOCAL: ptr->local(o.x, o.y, o.busy); o.has = secure || ptr->remote_has_it(); break;
        }
    });
    if (far_hand && !eyes->dead) far_hand->release_all();
    if (near_hand) near_hand->release_all();
    ptr.reset();
    CloseHandle(pipe);
    far_hand.reset();
    eyes.reset();
    close_eyes();
    return 0;
}

}
#endif
