#ifdef _WIN32
#include "ui_win.hpp"

#include <atomic>
#include <cmath>
#include <cstdlib>
#include <thread>

#include "platform.hpp"
#include "util.hpp"

namespace hexdesk {

namespace {

const UINT WM_REFRESH = WM_APP + 1;
const int HOTKEY_STOP = 1;

class WinPointer;
std::atomic<WinPointer*> g_pointer{nullptr};

struct Tag {
    HWND h = nullptr;
    bool shown = false;
    ui::PointerSprite sprite;

    void create() {
        static std::once_flag reg;
        std::call_once(reg, [] {
            WNDCLASSW wc{};
            wc.lpfnWndProc = DefWindowProcW;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpszClassName = L"HexdeskPointer";
            RegisterClassW(&wc);
        });
        h = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                            L"HexdeskPointer", L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        SetWindowDisplayAffinity(h, 0x11);
    }
    void show(const std::wstring& name, bool arrow, bool active, POINT p) {
        MONITORINFO mi{sizeof mi};
        GetMonitorInfoW(MonitorFromPoint(p, MONITOR_DEFAULTTONEAREST), &mi);
        bool redrawn = sprite.update(name, ui::window_dpi(h) / 96.0f, arrow, active, p, mi.rcMonitor);
        RECT r = sprite.at(p);
        if (redrawn) {
            POINT to{r.left, r.top}, zero{0, 0};
            SIZE size = sprite.size();
            BLENDFUNCTION bf{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
            UpdateLayeredWindow(h, nullptr, &to, &size, sprite.dc(), &zero, 0, &bf, ULW_ALPHA);
        }
        SetWindowPos(h, HWND_TOPMOST, r.left, r.top, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOREDRAW | (shown ? 0 : SWP_SHOWWINDOW));
        shown = true;
    }
    void hide() {
        if (shown) ShowWindow(h, SW_HIDE);
        shown = false;
    }
};

const DWORD UP_FLAG[6] = {0, MOUSEEVENTF_LEFTUP, MOUSEEVENTF_MIDDLEUP, MOUSEEVENTF_RIGHTUP, MOUSEEVENTF_XUP, MOUSEEVENTF_XUP};

class WinPointer : public SharedPointer {
public:
    WinPointer(const std::string& local_name, const std::string& remote_name, std::function<void()> stop)
        : names{widen(local_name), widen(remote_name)}, on_stop(std::move(stop)) {
        ui::init();
        GetCursorPos(&pos[Turns::LOCAL]);
        HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        th = std::thread([this, ready] { loop(ready); });
        WaitForSingleObject(ready, 5000);
        CloseHandle(ready);
    }
    ~WinPointer() override {
        PostThreadMessageW(tid, WM_QUIT, 0, 0);
        th.join();
        if (stopper.joinable()) stopper.join();
        give_back();
    }

    void allow_remote(bool on) override {
        if (allowed.exchange(on) == on) return;
        if (!on) {
            give_back();
            std::lock_guard<std::mutex> lk(mu);
            remote_seen = false;
        }
        refresh();
    }
    Turns::Result remote_move(int x, int y) override {
        int dx = Turns::SHAKE, dy = 0;
        {
            std::lock_guard<std::mutex> lk(mu);
            if (remote_seen) { dx = x - pos[Turns::REMOTE].x; dy = y - pos[Turns::REMOTE].y; }
            pos[Turns::REMOTE] = {x, y};
            remote_seen = true;
        }
        Turns::Result r = took(turns.move(Turns::REMOTE, dx, dy, now_s()));
        refresh();
        return r;
    }
    Turns::Result remote_button(int b, bool down) override { return took(turns.press(Turns::REMOTE, b, down, now_s())); }
    Turns::Result remote_wheel() override { return took(turns.use(Turns::REMOTE, now_s())); }
    void remote_hide() override {
        { std::lock_guard<std::mutex> lk(mu); remote_seen = false; }
        refresh();
    }
    void local(int& x, int& y, bool& busy) override {
        POINT p;
        std::lock_guard<std::mutex> lk(mu);
        if (turns.owner() == Turns::LOCAL && GetCursorPos(&p)) pos[Turns::LOCAL] = p;
        x = pos[Turns::LOCAL].x;
        y = pos[Turns::LOCAL].y;
        busy = allowed && turns.busy(Turns::LOCAL, now_s());
    }
    bool remote_has_it() override { return turns.owner() == Turns::REMOTE; }

private:
    Turns turns;
    std::wstring names[2];
    std::function<void()> on_stop;
    std::atomic<bool> allowed{false}, pending{false};
    std::mutex mu;
    POINT pos[2] = {{0, 0}, {0, 0}};
    bool remote_seen = false;
    std::thread th, stopper;
    DWORD tid = 0;
    HHOOK hook = nullptr;
    Tag tags[2];

    Turns::Result took(Turns::Result r) {
        if (r == Turns::TOOK) {
            { std::lock_guard<std::mutex> lk(mu); GetCursorPos(&pos[Turns::LOCAL]); }
            release_dropped();
            refresh();
        }
        return r;
    }
    void release_dropped() {
        unsigned d = turns.take_dropped();
        for (int b = 1; b <= 5; b++) if (d & (1u << b)) inject(UP_FLAG[b], b >= 4 ? b - 3 : 0);
    }
    void give_back() {
        bool away = turns.owner() == Turns::REMOTE;
        turns.reset();
        POINT to;
        { std::lock_guard<std::mutex> lk(mu); to = pos[Turns::LOCAL]; }
        if (away) SetCursorPos(to.x, to.y);
    }
    void refresh() {
        if (!pending.exchange(true)) PostThreadMessageW(tid, WM_REFRESH, 0, 0);
    }

    void loop(HANDLE ready) {
        tid = GetCurrentThreadId();
        MSG m;
        PeekMessageW(&m, nullptr, 0, 0, PM_NOREMOVE);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        for (auto& t : tags) t.create();
        g_pointer = this;
        hook = SetWindowsHookExW(WH_MOUSE_LL, &WinPointer::mouse_hook, GetModuleHandleW(nullptr), 0);
        RegisterHotKey(nullptr, HOTKEY_STOP, MOD_CONTROL | MOD_ALT | MOD_SHIFT | 0x4000, 'Q');
        SetTimer(nullptr, 0, 100, nullptr);
        SetEvent(ready);
        while (GetMessageW(&m, nullptr, 0, 0) > 0) {
            if (m.message == WM_REFRESH) { pending = false; show(); }
            else if (m.message == WM_TIMER && !m.hwnd) { check_buttons(); show(); }
            else if (m.message == WM_HOTKEY) {
                if (on_stop && !stopper.joinable()) stopper = std::thread(on_stop);
            }
            else DispatchMessageW(&m);
        }
        if (hook) UnhookWindowsHookEx(hook);
        g_pointer = nullptr;
        UnregisterHotKey(nullptr, HOTKEY_STOP);
        for (auto& t : tags) DestroyWindow(t.h);
    }

    void check_buttons() {
        for (int vk : {VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2})
            if (GetAsyncKeyState(vk) < 0) return;
        turns.release_all(Turns::LOCAL);
    }

    void show() {
        POINT l, r;
        bool seen;
        {
            std::lock_guard<std::mutex> lk(mu);
            l = pos[Turns::LOCAL];
            r = pos[Turns::REMOTE];
            seen = remote_seen && allowed;
        }
        const bool away = allowed && turns.owner() == Turns::REMOTE;
        const double now = now_s();
        auto update = [&](Turns::Who w, bool visible, POINT p, bool arrow) {
            if (visible) tags[w].show(names[w], arrow, turns.busy(w, now), p);
            else tags[w].hide();
        };
        update(Turns::REMOTE, seen, r, !away);
        update(Turns::LOCAL, away, l, true);
    }

    static bool ours(const MSLLHOOKSTRUCT* e) {
#ifdef HD_POINTER_TEST
        if (e->dwExtraInfo == HD_POINTER_TEST) return false;
#endif
        return (e->flags & LLMHF_INJECTED) != 0;
    }
    static LRESULT CALLBACK mouse_hook(int code, WPARAM wp, LPARAM lp) {
        WinPointer* p = g_pointer;
        auto* e = (const MSLLHOOKSTRUCT*)lp;
        if (code == HC_ACTION && p && p->allowed && !ours(e) && p->physical(wp, *e)) return 1;
        return CallNextHookEx(nullptr, code, wp, lp);
    }

    static void inject(DWORD flags, DWORD data) {
        if (GetSystemMetrics(SM_SWAPBUTTON)) {
            const DWORD L = MOUSEEVENTF_LEFTDOWN | MOUSEEVENTF_LEFTUP, R = MOUSEEVENTF_RIGHTDOWN | MOUSEEVENTF_RIGHTUP;
            if (flags & L) flags <<= 2; else if (flags & R) flags >>= 2;
        }
        INPUT in{};
        in.type = INPUT_MOUSE;
        in.mi.dwFlags = flags;
        in.mi.mouseData = data;
        SendInput(1, &in, sizeof in);
    }

    void back_to_local() {
        POINT to;
        { std::lock_guard<std::mutex> lk(mu); to = pos[Turns::LOCAL]; }
        release_dropped();
        SetCursorPos(to.x, to.y);
        refresh();
    }

    bool physical(WPARAM msg, const MSLLHOOKSTRUCT& e) {
        const double now = now_s();
        if (msg == WM_MOUSEMOVE) {
            POINT cur{0, 0};
            GetCursorPos(&cur);
            const bool touch = (e.dwExtraInfo & 0xFFFFFF00) == 0xFF515700;
            if (touch && turns.owner() == Turns::REMOTE) { std::lock_guard<std::mutex> lk(mu); cur = pos[Turns::LOCAL]; }
            const int dx = e.pt.x - cur.x, dy = e.pt.y - cur.y;
            Turns::Result r = turns.move(Turns::LOCAL, dx, dy, now);
            if (r == Turns::KEPT) return false;
            {
                std::lock_guard<std::mutex> lk(mu);
                POINT& l = pos[Turns::LOCAL];
                l = inside({l.x + dx, l.y + dy});
            }
            if (r == Turns::TOOK) back_to_local();
            else refresh();
            return true;
        }
        static const DWORD DOWN_FLAG[6] = {0, MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_MIDDLEDOWN, MOUSEEVENTF_RIGHTDOWN, MOUSEEVENTF_XDOWN, MOUSEEVENTF_XDOWN};
        static const int KEY[6] = {0, VK_LBUTTON, VK_MBUTTON, VK_RBUTTON, VK_XBUTTON1, VK_XBUTTON2};
        int button = 0;
        bool down = false;
        DWORD wheel = 0;
        switch (msg) {
            case WM_LBUTTONDOWN: down = true; [[fallthrough]];
            case WM_LBUTTONUP: button = 1; break;
            case WM_MBUTTONDOWN: down = true; [[fallthrough]];
            case WM_MBUTTONUP: button = 2; break;
            case WM_RBUTTONDOWN: down = true; [[fallthrough]];
            case WM_RBUTTONUP: button = 3; break;
            case WM_XBUTTONDOWN: down = true; [[fallthrough]];
            case WM_XBUTTONUP: button = HIWORD(e.mouseData) == XBUTTON2 ? 5 : 4; break;
            case WM_MOUSEWHEEL: wheel = MOUSEEVENTF_WHEEL; break;
            case WM_MOUSEHWHEEL: wheel = MOUSEEVENTF_HWHEEL; break;
            default: return false;
        }
        Turns::Result r = button ? turns.press(Turns::LOCAL, button, down, now) : turns.use(Turns::LOCAL, now);
        if (r == Turns::KEPT) return false;
        if (r == Turns::REFUSED) {
            int key = button == 1 || button == 3 ? KEY[GetSystemMetrics(SM_SWAPBUTTON) ? 4 - button : button] : KEY[button];
            bool stuck = button && !down && GetAsyncKeyState(key) < 0 && !turns.held(Turns::REMOTE, button);
            return !stuck;
        }
        back_to_local();
        if (button) inject(DOWN_FLAG[button], button >= 4 ? button - 3 : 0);
        else inject(wheel, (DWORD)(int)(short)HIWORD(e.mouseData));
        return true;
    }
    static POINT inside(POINT p) {
        MONITORINFO mi{sizeof mi};
        if (!GetMonitorInfoW(MonitorFromPoint(p, MONITOR_DEFAULTTONEAREST), &mi)) return p;
        const RECT& r = mi.rcMonitor;
        return {std::max(r.left, std::min(r.right - 1, p.x)), std::max(r.top, std::min(r.bottom - 1, p.y))};
    }
};

}

std::unique_ptr<SharedPointer> SharedPointer::create(const std::string& local_name, const std::string& remote_name,
                                                     std::function<void()> on_stop) {
    return std::make_unique<WinPointer>(local_name, remote_name, std::move(on_stop));
}

}
#endif
