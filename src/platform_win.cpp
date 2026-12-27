#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "net.hpp"
#include "platform.hpp"
#include "ui_win.hpp"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "comdlg32.lib")

using Microsoft::WRL::ComPtr;

namespace hexdesk {

void platform_init() {
    typedef BOOL(WINAPI * SetCtx)(HANDLE);
    auto f = (SetCtx)GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetProcessDpiAwarenessContext");
    if (!f || !f((HANDLE)-4)) SetProcessDPIAware();
    typedef UINT(WINAPI * TBP)(UINT);
    if (HMODULE w = LoadLibraryW(L"winmm.dll"))
        if (auto tbp = (TBP)GetProcAddress(w, "timeBeginPeriod")) tbp(1);
}

static BOOL CALLBACK add_screen(HMONITOR m, HDC, LPRECT, LPARAM out) {
    MONITORINFO mi{sizeof mi};
    if (GetMonitorInfoW(m, &mi)) {
        const RECT& r = mi.rcMonitor;
        auto& v = *(std::vector<std::pair<bool, Rect>>*)out;
        v.push_back({(mi.dwFlags & MONITORINFOF_PRIMARY) != 0, {r.left, r.top, r.right - r.left, r.bottom - r.top}});
    }
    return TRUE;
}

std::vector<Rect> list_screens() {
    std::vector<std::pair<bool, Rect>> v;
    EnumDisplayMonitors(nullptr, nullptr, add_screen, (LPARAM)&v);
    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) {
        if (a.first != b.first) return a.first;
        return a.second.x != b.second.x ? a.second.x < b.second.x : a.second.y < b.second.y;
    });
    std::vector<Rect> out;
    for (auto& e : v) out.push_back(e.second);
    return out;
}

class DxgiCapturer : public Capturer {
public:
    explicit DxgiCapturer(const Rect& screen) : r(screen) {}
    bool init() {
        dup.Reset(); ctx.Reset(); dev.Reset(); staging.Reset();
        ComPtr<IDXGIFactory1> fac;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&fac)))) return false;
        ComPtr<IDXGIAdapter1> ad;
        for (UINT i = 0; fac->EnumAdapters1(i, &ad) != DXGI_ERROR_NOT_FOUND; i++) {
            ComPtr<IDXGIOutput> out;
            for (UINT j = 0; ad->EnumOutputs(j, &out) != DXGI_ERROR_NOT_FOUND; j++) {
                DXGI_OUTPUT_DESC d;
                out->GetDesc(&d);
                const RECT& o = d.DesktopCoordinates;
                if (!d.AttachedToDesktop || !(Rect{o.left, o.top, o.right - o.left, o.bottom - o.top} == r)) continue;
                D3D_FEATURE_LEVEL fl;
                if (FAILED(D3D11CreateDevice(ad.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0,
                                             D3D11_SDK_VERSION, &dev, &fl, &ctx)))
                    return false;
                ComPtr<IDXGIOutput1> o1;
                if (FAILED(out.As(&o1)) || FAILED(o1->DuplicateOutput(dev.Get(), &dup))) return false;
                first = true;
                return true;
            }
        }
        return false;
    }
    int grab(Frame& f, int timeout_ms) override {
        if (!dup && !init()) { Sleep(200); return -1; }
        DXGI_OUTDUPL_FRAME_INFO info;
        ComPtr<IDXGIResource> res;
        HRESULT hr = dup->AcquireNextFrame(first ? 150 : (UINT)timeout_ms, &info, &res);
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
            if (!first) return 0;
            first = false;
            return snapshot(f) ? 1 : 0;
        }
        if (FAILED(hr)) { dup.Reset(); return -1; }
        if (info.LastPresentTime.QuadPart == 0 && !first) {
            dup->ReleaseFrame();
            return 0;
        }
        first = false;
        ComPtr<ID3D11Texture2D> tex;
        res.As(&tex);
        D3D11_TEXTURE2D_DESC d;
        tex->GetDesc(&d);
        if (!staging || sw != (int)d.Width || sh != (int)d.Height) {
            D3D11_TEXTURE2D_DESC s = d;
            s.Usage = D3D11_USAGE_STAGING;
            s.BindFlags = 0;
            s.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            s.MiscFlags = 0;
            s.MipLevels = 1;
            s.ArraySize = 1;
            staging.Reset();
            if (FAILED(dev->CreateTexture2D(&s, nullptr, &staging))) { dup->ReleaseFrame(); return -1; }
            sw = (int)d.Width; sh = (int)d.Height;
        }
        ctx->CopyResource(staging.Get(), tex.Get());
        dup->ReleaseFrame();
        D3D11_MAPPED_SUBRESOURCE m;
        if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) return -1;
        if (f.w != sw || f.h != sh) f.resize(sw, sh);
        for (int y = 0; y < sh; y++)
            memcpy(&f.px[(size_t)y * sw], (const uint8_t*)m.pData + (size_t)y * m.RowPitch, (size_t)sw * 4);
        ctx->Unmap(staging.Get(), 0);
        return 1;
    }
    Rect rect() const override { return r; }
    const char* name() const override { return "DXGI"; }
private:
    bool snapshot(Frame& f) {
        HDC screen = GetDC(nullptr), mem = CreateCompatibleDC(screen);
        BITMAPINFO bi{};
        bi.bmiHeader = {sizeof(BITMAPINFOHEADER), r.w, -r.h, 1, 32, BI_RGB};
        void* bits = nullptr;
        HBITMAP bmp = CreateDIBSection(mem, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        bool ok = false;
        if (bmp && bits) {
            HGDIOBJ old = SelectObject(mem, bmp);
            ok = BitBlt(mem, 0, 0, r.w, r.h, screen, r.x, r.y, SRCCOPY | CAPTUREBLT) != 0;
            GdiFlush();
            if (ok) {
                if (f.w != r.w || f.h != r.h) f.resize(r.w, r.h);
                memcpy(f.px.data(), bits, (size_t)r.w * r.h * 4);
            }
            SelectObject(mem, old);
        }
        if (bmp) DeleteObject(bmp);
        DeleteDC(mem);
        ReleaseDC(nullptr, screen);
        return ok;
    }
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<IDXGIOutputDuplication> dup;
    ComPtr<ID3D11Texture2D> staging;
    int sw = 0, sh = 0;
    bool first = true;
    Rect r;
};

class GdiCapturer : public Capturer {
public:
    explicit GdiCapturer(const Rect& s) : r(s) {
        screen = GetDC(nullptr);
        mem = CreateCompatibleDC(screen);
        BITMAPINFO bi{};
        bi.bmiHeader = {sizeof(BITMAPINFOHEADER), r.w, -r.h, 1, 32, BI_RGB};
        bmp = CreateDIBSection(mem, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        SelectObject(mem, bmp);
    }
    ~GdiCapturer() override {
        DeleteObject(bmp);
        DeleteDC(mem);
        ReleaseDC(nullptr, screen);
    }
    int grab(Frame& f, int) override {
        if (!BitBlt(mem, 0, 0, r.w, r.h, screen, r.x, r.y, SRCCOPY | CAPTUREBLT)) return -1;
        GdiFlush();
        if (f.w != r.w || f.h != r.h) f.resize(r.w, r.h);
        memcpy(f.px.data(), bits, (size_t)r.w * r.h * 4);
        return 1;
    }
    Rect rect() const override { return r; }
    const char* name() const override { return "GDI"; }
private:
    Rect r;
    HDC screen, mem;
    HBITMAP bmp;
    void* bits = nullptr;
};

std::unique_ptr<Capturer> Capturer::create(const Rect& screen, bool patient) {
    auto d = std::make_unique<DxgiCapturer>(screen);
    if (d->init() || patient) return d;
    return std::make_unique<GdiCapturer>(screen);
}

class WinInjector : public Injector {
public:
    explicit WinInjector(const Rect& r) : mon(r) {}
    void set_screen(const Rect& r) override { mon = r; }
    void move(int nx, int ny) override {
        double x = mon.x + nx * (mon.w - 1) / 65535.0, y = mon.y + ny * (mon.h - 1) / 65535.0;
        int vl = GetSystemMetrics(SM_XVIRTUALSCREEN), vt = GetSystemMetrics(SM_YVIRTUALSCREEN);
        int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN), vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
        INPUT in{};
        in.type = INPUT_MOUSE;
        in.mi.dwExtraInfo = REMOTE_INPUT;
        in.mi.dx = (LONG)((x - vl) * 65535.0 / (vw > 1 ? vw - 1 : 1) + 0.5);
        in.mi.dy = (LONG)((y - vt) * 65535.0 / (vh > 1 ? vh - 1 : 1) + 0.5);
        in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
        SendInput(1, &in, sizeof in);
    }
    void button(int b, bool down) override {
        INPUT in{};
        in.type = INPUT_MOUSE;
        in.mi.dwExtraInfo = REMOTE_INPUT;
        const int asked = b;
        if ((b == 1 || b == 3) && GetSystemMetrics(SM_SWAPBUTTON)) b = 4 - b;
        switch (b) {
            case 1: in.mi.dwFlags = down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP; break;
            case 2: in.mi.dwFlags = down ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP; break;
            case 3: in.mi.dwFlags = down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP; break;
            case 4: case 5:
                in.mi.dwFlags = down ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP;
                in.mi.mouseData = b == 4 ? XBUTTON1 : XBUTTON2;
                break;
            default: return;
        }
        SendInput(1, &in, sizeof in);
        track(buttons_down, asked, down);
    }
    void wheel(int dx, int dy) override {
        INPUT in[2]{};
        int n = 0;
        if (dy) { in[n].type = INPUT_MOUSE; in[n].mi.dwFlags = MOUSEEVENTF_WHEEL; in[n].mi.mouseData = (DWORD)dy; n++; }
        if (dx) { in[n].type = INPUT_MOUSE; in[n].mi.dwFlags = MOUSEEVENTF_HWHEEL; in[n].mi.mouseData = (DWORD)dx; n++; }
        for (auto& i : in) i.mi.dwExtraInfo = REMOTE_INPUT;
        if (n) SendInput(n, in, sizeof(INPUT));
    }
    void key(int sc, bool down) override {
        INPUT in{};
        in.type = INPUT_KEYBOARD;
        in.ki.dwExtraInfo = REMOTE_INPUT;
        in.ki.wScan = (WORD)(sc & 0xFF);
        in.ki.dwFlags = KEYEVENTF_SCANCODE | (down ? 0 : KEYEVENTF_KEYUP) |
                        ((sc & 0xFF00) == 0xE000 ? KEYEVENTF_EXTENDEDKEY : 0);
        SendInput(1, &in, sizeof in);
        track(keys_down, sc, down);
    }
private:
    Rect mon;
};

std::unique_ptr<Injector> Injector::create(const Rect& r) { return std::make_unique<WinInjector>(r); }

static const LPCWSTR CURSOR_IDS[] = {IDC_ARROW, IDC_IBEAM, IDC_WAIT, IDC_CROSS, IDC_SIZENWSE, IDC_SIZENESW,
                                     IDC_SIZEWE, IDC_SIZENS, IDC_SIZEALL, IDC_NO, IDC_HAND, IDC_APPSTARTING};

int cursor_shape() {
    static HCURSOR handles[12] = {nullptr};
    if (!handles[0])
        for (int i = 0; i < 12; i++) handles[i] = LoadCursorW(nullptr, CURSOR_IDS[i]);
    CURSORINFO ci{sizeof ci};
    if (!GetCursorInfo(&ci)) return 0;
    if (!(ci.flags & CURSOR_SHOWING)) return CURSOR_HIDDEN;
    for (int i = 0; i < 12; i++) if (ci.hCursor == handles[i]) return i;
    return 0;
}

struct Clip {
    HWND w;
    bool open = false;
    Clip() {
        w = CreateWindowExW(0, L"STATIC", L"hexdesk-clip", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
        for (int i = 0; i < 20 && !(open = OpenClipboard(w) != 0); i++) Sleep(15);
    }
    ~Clip() {
        if (open) CloseClipboard();
        if (w) DestroyWindow(w);
    }
};

uint32_t clipboard_sequence() { return GetClipboardSequenceNumber(); }

bool clipboard_get_text(std::string& out) {
    Clip clip;
    if (!clip.open) return false;
    bool ok = false;
    if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
        if (auto* p = (const wchar_t*)GlobalLock(h)) {
            size_t n = GlobalSize(h) / sizeof(wchar_t);
            size_t len = wcsnlen(p, n);
            out = narrow(std::wstring(p, len));
            ok = true;
            GlobalUnlock(h);
        }
    }
    return ok;
}

static bool set_clip(UINT fmt, const void* data, size_t n, bool empty_first) {
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, n);
    if (!g) return false;
    memcpy(GlobalLock(g), data, n);
    GlobalUnlock(g);
    if (empty_first) EmptyClipboard();
    if (!SetClipboardData(fmt, g)) { GlobalFree(g); return false; }
    return true;
}

bool clipboard_set_text(const std::string& text) {
    std::wstring w = widen(text);
    Clip clip;
    if (!clip.open) return false;
    bool ok = set_clip(CF_UNICODETEXT, w.c_str(), (w.size() + 1) * sizeof(wchar_t), true);
    return ok;
}

bool clipboard_get_files(std::vector<std::string>& paths) {
    paths.clear();
    if (!IsClipboardFormatAvailable(CF_HDROP)) return false;
    Clip clip;
    if (!clip.open) return false;
    if (HANDLE h = GetClipboardData(CF_HDROP)) {
        HDROP d = (HDROP)h;
        UINT n = DragQueryFileW(d, 0xFFFFFFFF, nullptr, 0);
        for (UINT i = 0; i < n; i++) {
            UINT len = DragQueryFileW(d, i, nullptr, 0);
            std::wstring s(len + 1, L'\0');
            DragQueryFileW(d, i, &s[0], len + 1);
            s.resize(len);
            paths.push_back(narrow(s));
        }
    }
    return !paths.empty();
}

bool clipboard_set_files(const std::vector<std::string>& paths) {
    std::wstring list;
    for (auto& p : paths) { list += widen(p); list += L'\0'; }
    list += L'\0';
    std::vector<uint8_t> buf(sizeof(DROPFILES) + list.size() * sizeof(wchar_t));
    auto* df = (DROPFILES*)buf.data();
    df->pFiles = sizeof(DROPFILES);
    df->fWide = TRUE;
    memcpy(buf.data() + sizeof(DROPFILES), list.data(), list.size() * sizeof(wchar_t));
    Clip clip;
    if (!clip.open) return false;
    bool ok = set_clip(CF_HDROP, buf.data(), buf.size(), true);
    DWORD effect = DROPEFFECT_COPY;
    set_clip(RegisterClipboardFormatW(L"Preferred DropEffect"), &effect, sizeof effect, false);
    return ok;
}

namespace {
using namespace ui;
const int CONSENT_SECONDS = 60;
struct ConsentState {
    int perms = 0, result = -1, seconds_left = CONSENT_SECONDS, pressed = 0;
    float s = 0;
    std::unique_ptr<Fonts> f;
    Hover hover;
    ULONGLONG shown = 0;
    std::wstring name, where, sas;
    bool met = false;
    struct HitR { Gdiplus::RectF r; int id; };
    std::vector<HitR> hits;
};
enum { CH_ALLOW = 1, CH_REFUSE };
const float CW_ = 380, CH_ = 328;

std::wstring consent_gives(int perms) {
    if (!(perms & P_ADMIN)) return L"If you accept, they get: " + widen(perms_text(perms)) + L".";
    const std::wstring all = L"If you accept, they can see and use everything on this PC: programs, files, clipboard and sound.";
    return process_is_admin() ? all : all + L" Windows will ask you to confirm.";
}

void consent_paint(HWND h, ConsentState* st) {
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    RECT rc;
    GetClientRect(h, &rc);
    {
        Canvas cv(dc, rc.right, rc.bottom);
        Gdiplus::Graphics& g = *cv.g;
        const float s = st->s;
        const Fonts& f = *st->f;
        auto R = [s](float x, float y, float w, float hh) { return rect(s, x, y, w, hh); };
        auto spot = [st](const Gdiplus::RectF& r, int id) { st->hits.push_back({r, id}); return st->hover.of(id); };
        st->hits.clear();
        g.Clear(C(col::bg));
        stroke_round(g, Gdiplus::RectF(0, 0, (float)rc.right, (float)rc.bottom), 0, col::edge);
        avatar(g, R(20, 20, 44, 44), st->name, f.name);
        text(g, st->name, f.name, R(76, 18, 284, 24), col::white);
        text(g, (st->perms & P_INPUT) ? L"wants to control this PC" : L"wants to see this PC", f.sm, R(76, 46, 160, 18), col::muted);
        if (st->met) pill(g, 360 * s, 43 * s, L"Accepted before", f.tag, col::ok, s);
        tile(g, R(20, 80, 186, 46), L"Address", f.tiny, st->where, f.mono_sm, s);
        tile(g, R(214, 80, 146, 46), L"Verification", f.tiny, st->sas, f.digits, s);
        card(g, R(20, 138, 340, 78), s);
        paragraph(g, consent_gives(st->perms), f.sm, R(36, 138, 308, 78), col::soft, LEFT);
        const Gdiplus::RectF no = R(20, 228, 165, 46), yes = R(195, 228, 165, 46);
        button(g, no, L"Decline", f.strong, spot(no, CH_REFUSE), PLAIN, s);
        button(g, yes, L"Accept", f.strong, spot(yes, CH_ALLOW), PRIMARY, s);
        const Gdiplus::RectF bar = R(20, 290, 340, 4);
        fill_round(g, bar, bar.Height / 2, col::off);
        fill_round(g, Gdiplus::RectF(bar.X, bar.Y, bar.Width * st->seconds_left / CONSENT_SECONDS, bar.Height), bar.Height / 2, col::muted);
        text(g, L"Declined automatically in " + std::to_wstring(st->seconds_left) + L" s", f.tiny, R(20, 299, 340, 18), col::muted, CENTER);
    }
    EndPaint(h, &ps);
}

int consent_hit(ConsentState* st, LPARAM at) {
    for (auto& hr : st->hits) if (hr.r.Contains((float)(short)LOWORD(at), (float)(short)HIWORD(at))) return hr.id;
    return 0;
}

bool consent_by_hand(const ConsentState* st) {
    return (uintptr_t)GetMessageExtraInfo() != REMOTE_INPUT && GetTickCount64() - st->shown > 600;
}

LRESULT CALLBACK consent_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = (ConsentState*)GetWindowLongPtrW(h, GWLP_USERDATA);
    if (msg == WM_NCCREATE) {
        st = (ConsentState*)((CREATESTRUCTW*)lp)->lpCreateParams;
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)st);
    }
    if (!st) return DefWindowProcW(h, msg, wp, lp);
    auto aim = [&](int id) { if (st->hover.aim(id)) { SetTimer(h, 2, 15, nullptr); InvalidateRect(h, nullptr, FALSE); } };
    switch (msg) {
        case WM_PAINT: consent_paint(h, st); return 0;
        case WM_ERASEBKGND: return 1;
        case WM_NCHITTEST: {
            POINT pt{(short)LOWORD(lp), (short)HIWORD(lp)};
            ScreenToClient(h, &pt);
            return consent_hit(st, MAKELPARAM(pt.x, pt.y)) ? HTCLIENT : HTCAPTION;
        }
        case WM_MOUSEMOVE: {
            TRACKMOUSEEVENT t{sizeof t, TME_LEAVE, h, 0};
            TrackMouseEvent(&t);
            aim(consent_hit(st, lp));
            return 0;
        }
        case WM_MOUSELEAVE: aim(0); return 0;
        case WM_SETCURSOR:
            if (LOWORD(lp) == HTCLIENT && st->hover.over()) { SetCursor(LoadCursorW(nullptr, IDC_HAND)); return TRUE; }
            break;
        case WM_LBUTTONDOWN: st->pressed = consent_by_hand(st) ? consent_hit(st, lp) : 0; return 0;
        case WM_LBUTTONUP: {
            const int id = consent_hit(st, lp);
            if (id && id == st->pressed && consent_by_hand(st)) st->result = id == CH_ALLOW;
            st->pressed = 0;
            return 0;
        }
        case WM_KEYDOWN:
            if (!consent_by_hand(st) || (lp & (1 << 30))) return 0;
            if (wp == VK_RETURN) st->result = 1;
            else if (wp == VK_ESCAPE) st->result = 0;
            return 0;
        case WM_TIMER:
            if (wp == 2) { if (!st->hover.step()) KillTimer(h, 2); }
            else if (--st->seconds_left <= 0) st->result = 0;
            InvalidateRect(h, nullptr, FALSE);
            return 0;
        case WM_CLOSE: st->result = 0; return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

HWND consent_open(ConsentState& st, const std::string& message, int perms) {
    ui::init();
    static std::once_flag reg;
    HINSTANCE inst = GetModuleHandleW(nullptr);
    std::call_once(reg, [inst] {
        WNDCLASSEXW wc{sizeof wc};
        wc.lpfnWndProc = consent_proc;
        wc.hInstance = inst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = CreateSolidBrush(CR(col::bg));
        wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
        wc.lpszClassName = L"HexdeskConsent";
        RegisterClassExW(&wc);
    });
    st.perms = perms;
    auto lines = split(message, '\n');
    lines.resize(4);
    st.name = widen(lines[0].empty() ? "Someone" : lines[0]);
    st.where = widen(lines[1].substr(0, lines[1].find(':')));
    st.sas = widen(lines[2]);
    st.met = !lines[3].empty();
    if (st.s <= 0) st.s = window_dpi(nullptr) / 96.0f;
    st.f = std::make_unique<Fonts>(st.s);
    RECT wa;
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    const int W = (int)std::lround(CW_ * st.s), H = (int)std::lround(CH_ * st.s);
    HWND h = CreateWindowExW(WS_EX_TOPMOST | WS_EX_APPWINDOW, L"HexdeskConsent", L"hexdesk \u2014 access request",
                             WS_POPUP | WS_SYSMENU, wa.left + (wa.right - wa.left - W) / 2,
                             wa.top + (wa.bottom - wa.top - H) / 2, W, H, nullptr, nullptr, inst, &st);
    if (h) dress(h);
    return h;
}
}

bool ask_permissions(const std::string&, const std::string& message, int perms) {
    ConsentState st;
    HWND h = consent_open(st, message, perms);
    if (!h) return false;
    SetTimer(h, 1, 1000, nullptr);
    st.shown = GetTickCount64();
    ShowWindow(h, SW_SHOW);
    SetForegroundWindow(h);
    SetFocus(h);
    FLASHWINFO fw{sizeof fw, h, FLASHW_ALL | FLASHW_TIMERNOFG, 0, 0};
    FlashWindowEx(&fw);
    MessageBeep(MB_ICONQUESTION);
    MSG m;
    while (st.result < 0 && GetMessageW(&m, nullptr, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    KillTimer(h, 1);
    DestroyWindow(h);
    return st.result == 1;
}

class WinViewer;
static std::atomic<WinViewer*> g_viewer{nullptr};
static const UINT WM_HD_CURSOR = WM_APP + 1, WM_HD_TITLE = WM_APP + 2, WM_HD_PEER = WM_APP + 3;

class WinViewer : public ViewerWindow {
public:
    WinViewer(const std::string& title, const ViewerCallbacks& c) : cb(c) {
        static bool reg = false;
        HINSTANCE inst = GetModuleHandleW(nullptr);
        if (!reg) {
            WNDCLASSEXW wc{sizeof wc};
            wc.style = CS_DBLCLKS;
            wc.lpfnWndProc = &WinViewer::proc;
            wc.hInstance = inst;
            wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
            wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
            wc.lpszClassName = L"HexdeskViewer";
            RegisterClassExW(&wc);
            reg = true;
        }
        RECT wa;
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
        int w = (wa.right - wa.left) * 85 / 100, h = (wa.bottom - wa.top) * 85 / 100;
        hwnd = CreateWindowExW(WS_EX_ACCEPTFILES, L"HexdeskViewer", widen(title).c_str(), WS_OVERLAPPEDWINDOW,
                               wa.left + (wa.right - wa.left - w) / 2, wa.top + (wa.bottom - wa.top - h) / 2, w, h,
                               nullptr, nullptr, inst, this);
        ui::dress(hwnd);
        cursor = LoadCursorW(nullptr, IDC_ARROW);
        g_viewer = this;
        hook = SetWindowsHookExW(WH_KEYBOARD_LL, &WinViewer::kbhook, inst, 0);
        ShowWindow(hwnd, SW_SHOW);
        SetForegroundWindow(hwnd);
    }
    ~WinViewer() override {
        if (hook) UnhookWindowsHookEx(hook);
        g_viewer = nullptr;
        if (IsWindow(hwnd)) DestroyWindow(hwnd);
        free_buffers();
    }
    void run() override {
        MSG m;
        while (GetMessageW(&m, nullptr, 0, 0) > 0) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
    }
    void present(const Frame& f) override {
        {
            std::lock_guard<std::mutex> lk(mu);
            if (bw != f.w || bh != f.h) { bw = f.w; bh = f.h; buf.resize(f.px.size()); }
            memcpy(buf.data(), f.px.data(), f.px.size() * 4);
            fresh = true;
        }
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    void set_title(const std::string& t) override {
        { std::lock_guard<std::mutex> lk(mu); title = t; }
        PostMessageW(hwnd, WM_HD_TITLE, 0, 0);
    }
    void set_cursor(int shape) override {
        cursor_id = shape;
        PostMessageW(hwnd, WM_HD_CURSOR, 0, 0);
    }
    void set_overlay(const std::string& t) override {
        {
            std::lock_guard<std::mutex> lk(mu);
            if (overlay == widen(t)) return;
            overlay = widen(t);
        }
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    void set_screens(int count, int current) override {
        {
            std::lock_guard<std::mutex> lk(mu);
            if (screens == count && screen == current) return;
            if (screen != current) peer_on = false;
            screens = count;
            screen = current;
        }
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    void set_peer_cursor(const std::string& name, bool visible, int nx, int ny, bool busy) override {
        {
            std::lock_guard<std::mutex> lk(mu);
            peer_name = widen(name);
            peer_on = visible;
            peer_nx = nx;
            peer_ny = ny;
        }
        peer_busy = busy;
        if (!peer_pending.exchange(true)) PostMessageW(hwnd, WM_HD_PEER, 0, 0);
    }
    void set_sound(int state) override {
        {
            std::lock_guard<std::mutex> lk(mu);
            if (sound == state) return;
            sound = state;
        }
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    void set_banner(const std::string& t, bool small_one) override {
        {
            std::lock_guard<std::mutex> lk(mu);
            if (banner == widen(t) && banner_small == small_one) return;
            banner = widen(t);
            banner_small = small_one;
        }
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    void close() override { PostMessageW(hwnd, WM_CLOSE, 0, 0); }

private:
    ViewerCallbacks cb;
    int sound = 0;
    RECT sound_rc{0, 0, 0, 0};
    bool sound_hover = false;
    std::wstring banner;
    bool banner_small = false;
    RECT banner_rc{0, 0, 0, 0};
    bool in_sound(int x, int y) {
        std::lock_guard<std::mutex> lk(mu);
        return sound && inside(sound_rc, x, y);
    }
    std::wstring overlay;
    RECT overlay_rc{0, 0, 0, 0};
    bool overlay_hover = false;
    bool ui_click = false;

    int screens = 1, screen = 0;
    RECT screens_rc{0, 0, 0, 0};
    std::vector<RECT> screen_cells;
    int screen_hover = -1;

    std::wstring peer_name;
    bool peer_on = false;
    int peer_nx = 0, peer_ny = 0;
    std::atomic<bool> peer_busy{false}, peer_pending{false};
    ui::PointerSprite peer;
    RECT peer_rc{0, 0, 0, 0};

    static bool inside(const RECT& r, int x, int y) { return x >= r.left && x < r.right && y >= r.top && y < r.bottom; }
    bool in_overlay(int x, int y) {
        std::lock_guard<std::mutex> lk(mu);
        return !overlay.empty() && inside(overlay_rc, x, y);
    }
    int screen_at(int x, int y) {
        std::lock_guard<std::mutex> lk(mu);
        for (size_t i = 0; i < screen_cells.size(); i++) if (inside(screen_cells[i], x, y)) return (int)i;
        return -1;
    }
    bool on_buttons(int x, int y) {
        if (in_overlay(x, y) || in_sound(x, y)) return true;
        std::lock_guard<std::mutex> lk(mu);
        return inside(screens_rc, x, y);
    }

    void pick_files() {
        std::vector<wchar_t> buf(65536, 0);
        OPENFILENAMEW of{sizeof of};
        of.hwndOwner = hwnd;
        of.lpstrFile = buf.data();
        of.nMaxFile = (DWORD)buf.size();
        of.lpstrTitle = L"Send files";
        of.Flags = OFN_ALLOWMULTISELECT | OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR;
        HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        BOOL chosen = GetOpenFileNameW(&of);
        if (SUCCEEDED(co)) CoUninitialize();
        if (!chosen) return;
        std::vector<std::string> paths;
        std::wstring first = buf.data();
        const wchar_t* p = buf.data() + first.size() + 1;
        if (!*p) {
            paths.push_back(narrow(first));
        } else {
            for (; *p; p += wcslen(p) + 1) paths.push_back(narrow(first + L"\\" + p));
        }
        if (cb.files_dropped && !paths.empty()) cb.files_dropped(paths);
    }

    std::unique_ptr<ui::Fonts> ofonts;
    float ofonts_s = 0;

    void layout_buttons(HDC dc, float s, int W) {
        ui::init();
        if (!ofonts || ofonts_s != s) { ofonts = std::make_unique<ui::Fonts>(s); ofonts_s = s; }
        Gdiplus::Graphics measure(dc);
        const int y = (int)(10 * s);
        overlay_rc = screens_rc = sound_rc = banner_rc = RECT{0, 0, 0, 0};
        int left = (int)(10 * s);
        if (!overlay.empty()) {
            overlay_rc = RECT{left, y, left + (int)(ui::text_width(measure, overlay, ofonts->sm) + 44 * s), y + (int)(28 * s)};
            left = overlay_rc.right + (int)(8 * s);
        }
        if (sound) {
            sound_rc = RECT{left, y, left + (int)(ui::text_width(measure, L"Sound", ofonts->sm) + 44 * s), y + (int)(28 * s)};
            left = sound_rc.right + (int)(8 * s);
        }
        if (!banner.empty()) {
            RECT rc;
            GetClientRect(hwnd, &rc);
            const ui::Type& f = banner_small ? ofonts->sm : ofonts->strong;
            const int w = std::min(W, (int)(ui::text_width(measure, banner, f) + (banner_small ? 28 : 48) * s)), h = (int)((banner_small ? 30 : 52) * s);
            const int top = banner_small ? rc.bottom - h - (int)(14 * s) : (rc.bottom - h) / 2;
            banner_rc = RECT{(W - w) / 2, top, (W + w) / 2, top + h};
        }
        screen_cells.clear();
        if (screens < 2) return;
        const int pad = (int)(3 * s), h = (int)(28 * s);
        int cell = 0;
        for (int i = 0; i < screens; i++)
            cell = std::max(cell, (int)(ui::text_width(measure, screen_label(i), ofonts->sm) + 24 * s));
        const int w = cell * screens + 2 * pad;
        int x = std::max((W - w) / 2, left);
        screens_rc = RECT{x, y, x + w, y + h};
        for (int i = 0; i < screens; i++)
            screen_cells.push_back(RECT{x + pad + i * cell, y + pad, x + pad + (i + 1) * cell, y + h - pad});
    }
    static std::wstring screen_label(int i) { return L"Screen " + std::to_wstring(i + 1); }
    static Gdiplus::RectF RF(const RECT& r) {
        return Gdiplus::RectF((float)r.left, (float)r.top, (float)(r.right - r.left), (float)(r.bottom - r.top));
    }

    void draw_buttons(HDC dc, float s) {
        Gdiplus::Graphics g(dc);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAlias);
        namespace col = ui::col;
        auto chip = [&](const RECT& at, const char* shape, const std::wstring& label, bool lit, bool hover) {
            const Gdiplus::RectF r = RF(at);
            ui::box(g, r, 9 * s, hover ? col::btn_hi : col::card, hover ? col::btn_line_hi : col::btn_line);
            ui::icon(g, shape, Gdiplus::RectF(r.X + 9 * s, r.Y, 15 * s, r.Height), std::round(15 * s), lit ? col::white : col::faint);
            ui::text(g, label, ofonts->sm, Gdiplus::RectF(r.X + 31 * s, r.Y, r.Width - 35 * s, r.Height),
                     hover ? col::white : lit ? col::soft : col::muted);
        };
        if (overlay_rc.right > overlay_rc.left) chip(overlay_rc, ui::ico::upload, overlay, true, overlay_hover);
        if (sound) chip(sound_rc, sound == 2 ? ui::ico::sound : ui::ico::mute, L"Sound", sound == 2, sound_hover);
        if (!banner.empty()) {
            ui::box(g, RF(banner_rc), (banner_small ? 9 : 12) * s, col::card, col::btn_line);
            ui::text(g, banner, banner_small ? ofonts->sm : ofonts->strong, RF(banner_rc), banner_small ? col::soft : col::white, ui::CENTER);
        }
        if (screen_cells.empty()) return;
        ui::box(g, RF(screens_rc), 9 * s, col::card, col::btn_line);
        for (int i = 0; i < (int)screen_cells.size(); i++)
            ui::segment(g, RF(screen_cells[i]), screen_label(i), ofonts->sm, i == screen, i == screen_hover ? 1.0f : 0.0f, s);
    }

    bool place_peer(RECT& rc) {
        if (!peer_on || bw <= 0 || peer_name.empty()) return false;
        ui::init();
        POINT p{lx + (int)(peer_nx * (double)(lw - 1) / 65535 + 0.5), ly + (int)(peer_ny * (double)(lh - 1) / 65535 + 0.5)};
        RECT area{lx, ly, lx + lw, ly + lh};
        peer.update(peer_name, ui::window_dpi(hwnd) / 96.0f, true, peer_busy, p, area);
        rc = peer.at(p);
        return true;
    }

    HDC img_dc = nullptr, all_dc = nullptr;
    HBITMAP img_bmp = nullptr, all_bmp = nullptr;
    HGDIOBJ img_old = nullptr, all_old = nullptr;
    int cw = 0, ch = 0;
    bool fresh = false;

    void free_buffers() {
        if (img_bmp) { SelectObject(img_dc, img_old); DeleteObject(img_bmp); DeleteDC(img_dc); }
        if (all_bmp) { SelectObject(all_dc, all_old); DeleteObject(all_bmp); DeleteDC(all_dc); }
        img_bmp = all_bmp = nullptr;
    }
    bool ensure_buffers(HDC dc, int W, int H) {
        if (img_bmp && all_bmp && cw == W && ch == H) return true;
        free_buffers();
        cw = W;
        ch = H;
        fresh = true;
        img_dc = CreateCompatibleDC(dc);
        all_dc = CreateCompatibleDC(dc);
        img_bmp = CreateCompatibleBitmap(dc, W, H);
        all_bmp = CreateCompatibleBitmap(dc, W, H);
        img_old = SelectObject(img_dc, img_bmp);
        all_old = SelectObject(all_dc, all_bmp);
        return img_bmp && all_bmp;
    }

    void hover_buttons(int x, int y) {
        const bool over = in_overlay(x, y), snd = in_sound(x, y);
        const int cell = screen_at(x, y);
        if (over == overlay_hover && cell == screen_hover && snd == sound_hover) return;
        overlay_hover = over;
        sound_hover = snd;
        InvalidateRect(hwnd, &sound_rc, FALSE);
        screen_hover = cell;
        InvalidateRect(hwnd, &overlay_rc, FALSE);
        InvalidateRect(hwnd, &screens_rc, FALSE);
        if (over || snd || cell >= 0) { TRACKMOUSEEVENT t{sizeof t, TME_LEAVE, hwnd, 0}; TrackMouseEvent(&t); }
    }

    HWND hwnd = nullptr;
    HHOOK hook = nullptr;
    std::mutex mu;
    std::vector<uint32_t> buf;
    int bw = 0, bh = 0;
    int lx = 0, ly = 0, lw = 1, lh = 1;
    std::string title;
    std::atomic<int> cursor_id{0};
    HCURSOR cursor;
    bool fullscreen = false;
    WINDOWPLACEMENT wp{sizeof wp};
    std::vector<int> swallowed;
    int buttons = 0;

    void to_norm(int x, int y, int& nx, int& ny) {
        double fx = (double)(x - lx) / (lw > 1 ? lw - 1 : 1), fy = (double)(y - ly) / (lh > 1 ? lh - 1 : 1);
        nx = (int)(65535 * (fx < 0 ? 0 : fx > 1 ? 1 : fx));
        ny = (int)(65535 * (fy < 0 ? 0 : fy > 1 ? 1 : fy));
    }

    void toggle_fullscreen() {
        DWORD style = GetWindowLongW(hwnd, GWL_STYLE);
        if (!fullscreen) {
            MONITORINFO mi{sizeof mi};
            GetWindowPlacement(hwnd, &wp);
            GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY), &mi);
            SetWindowLongW(hwnd, GWL_STYLE, style & ~WS_OVERLAPPEDWINDOW);
            SetWindowPos(hwnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                         mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        } else {
            SetWindowLongW(hwnd, GWL_STYLE, style | WS_OVERLAPPEDWINDOW);
            SetWindowPlacement(hwnd, &wp);
            SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        }
        fullscreen = !fullscreen;
    }

    void paint() {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        RECT rc;
        GetClientRect(hwnd, &rc);
        int W = rc.right, H = rc.bottom;
        std::lock_guard<std::mutex> lk(mu);
        if (W > 0 && H > 0 && ensure_buffers(dc, W, H)) {
            if (fresh) {
                fresh = false;
                HBRUSH black = (HBRUSH)GetStockObject(BLACK_BRUSH);
                if (bw > 0) {
                    double s = (double)W / bw < (double)H / bh ? (double)W / bw : (double)H / bh;
                    lw = std::max(1, (int)(bw * s)); lh = std::max(1, (int)(bh * s));
                    lx = (W - lw) / 2; ly = (H - lh) / 2;
                    BITMAPINFO bi{};
                    bi.bmiHeader = {sizeof(BITMAPINFOHEADER), bw, -bh, 1, 32, BI_RGB};
                    SetStretchBltMode(img_dc, lw < bw ? HALFTONE : COLORONCOLOR);
                    SetBrushOrgEx(img_dc, 0, 0, nullptr);
                    StretchDIBits(img_dc, lx, ly, lw, lh, 0, 0, bw, bh, buf.data(), &bi, DIB_RGB_COLORS, SRCCOPY);
                    RECT bars[4] = {{0, 0, W, ly}, {0, ly + lh, W, H}, {0, ly, lx, ly + lh}, {lx + lw, ly, W, ly + lh}};
                    for (auto& b : bars) if (b.right > b.left && b.bottom > b.top) FillRect(img_dc, &b, black);
                } else {
                    FillRect(img_dc, &rc, black);
                }
            }
            const bool dim = !banner.empty() && !banner_small;
            const RECT u = dim ? rc : ps.rcPaint;
            BitBlt(all_dc, u.left, u.top, u.right - u.left, u.bottom - u.top, img_dc, u.left, u.top, SRCCOPY);
            const float s = ui::window_dpi(hwnd) / 96.0f;
            layout_buttons(all_dc, s, W);
            RECT x, p;
            const bool has_peer = place_peer(p);
            if (has_peer && IntersectRect(&x, &p, &u)) {
                BLENDFUNCTION bf{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
                SIZE z = peer.size();
                GdiAlphaBlend(all_dc, p.left, p.top, z.cx, z.cy, peer.dc(), 0, 0, z.cx, z.cy, bf);
            }
            peer_rc = has_peer ? p : RECT{0, 0, 0, 0};
            if (dim) {
                Gdiplus::Graphics g(all_dc);
                Gdiplus::SolidBrush shade(ui::C(ui::col::bg, 150));
                g.FillRectangle(&shade, 0, 0, W, H);
            }
            if (IntersectRect(&x, &overlay_rc, &u) || IntersectRect(&x, &screens_rc, &u) || IntersectRect(&x, &sound_rc, &u) ||
                IntersectRect(&x, &banner_rc, &u)) draw_buttons(all_dc, s);
            GdiFlush();
            BitBlt(dc, u.left, u.top, u.right - u.left, u.bottom - u.top, all_dc, u.left, u.top, SRCCOPY);
        }
        EndPaint(hwnd, &ps);
    }

    void move_peer() {
        peer_pending = false;
        RECT old, now{0, 0, 0, 0};
        {
            std::lock_guard<std::mutex> lk(mu);
            old = peer_rc;
            place_peer(now);
        }
        if (old.right > old.left) InvalidateRect(hwnd, &old, FALSE);
        if (now.right > now.left) InvalidateRect(hwnd, &now, FALSE);
        refresh_cursor();
    }
    HCURSOR current_cursor() { return peer_busy ? LoadCursorW(nullptr, IDC_NO) : cursor; }
    HCURSOR shown_cursor = nullptr;
    void refresh_cursor() {
        HCURSOR want = current_cursor();
        if (want == shown_cursor) return;
        POINT pt;
        GetCursorPos(&pt);
        if (WindowFromPoint(pt) != hwnd || !ScreenToClient(hwnd, &pt) || on_buttons(pt.x, pt.y)) return;
        shown_cursor = want;
        SetCursor(want);
    }

    bool local_shortcut(WPARAM vk) {
        bool combo = GetKeyState(VK_CONTROL) < 0 && GetKeyState(VK_MENU) < 0 && GetKeyState(VK_SHIFT) < 0;
        if (!combo) return false;
        if (vk == 'F') toggle_fullscreen();
        else if (vk == 'Q') close();
        else if (vk == 'E') { if (cb.shortcut) cb.shortcut(4); }
        else if (vk >= '1' && vk <= '3') { if (cb.shortcut) cb.shortcut((int)(vk - '0')); }
        else return false;
        return true;
    }

    void key_msg(WPARAM vk, LPARAM lp, bool down) {
        int sc = (int)((lp >> 16) & 0xFF);
        if (lp & (1 << 24)) sc |= 0xE000;
        if (vk == VK_NUMLOCK) sc = 0x45;
        if (vk == VK_PAUSE || sc == 0) return;
        if (down && local_shortcut(vk)) { swallowed.push_back(sc); return; }
        if (!down) {
            for (auto it = swallowed.begin(); it != swallowed.end(); ++it)
                if (*it == sc) { swallowed.erase(it); return; }
        }
        if (cb.key) cb.key(sc, down);
    }

    static LRESULT CALLBACK kbhook(int code, WPARAM wp, LPARAM lp) {
        WinViewer* v = g_viewer;
        if (code == HC_ACTION && v && GetForegroundWindow() == v->hwnd) {
            auto* k = (KBDLLHOOKSTRUCT*)lp;
            bool alt = (k->flags & LLKHF_ALTDOWN) != 0;
            bool ctrl = GetAsyncKeyState(VK_CONTROL) < 0;
            bool grab = k->vkCode == VK_LWIN || k->vkCode == VK_RWIN || (alt && k->vkCode == VK_TAB) ||
                        (alt && k->vkCode == VK_ESCAPE) || (ctrl && k->vkCode == VK_ESCAPE);
            if (grab && !(k->flags & LLKHF_INJECTED)) {
                int sc = (int)k->scanCode | ((k->flags & LLKHF_EXTENDED) ? 0xE000 : 0);
                bool down = !(k->flags & LLKHF_UP);
                if (v->cb.key) v->cb.key(sc, down);
                return 1;
            }
        }
        return CallNextHookEx(nullptr, code, wp, lp);
    }

    static LRESULT CALLBACK proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
        WinViewer* v = (WinViewer*)GetWindowLongPtrW(h, GWLP_USERDATA);
        if (msg == WM_NCCREATE) {
            v = (WinViewer*)((CREATESTRUCTW*)lp)->lpCreateParams;
            SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)v);
            v->hwnd = h;
        }
        if (!v) return DefWindowProcW(h, msg, wp, lp);
        int nx, ny;
        switch (msg) {
            case WM_PAINT: v->paint(); return 0;
            case WM_ERASEBKGND: return 1;
            case WM_SIZE: InvalidateRect(h, nullptr, FALSE); return 0;
            case WM_MOUSEMOVE: {
                const int x = (short)LOWORD(lp), y = (short)HIWORD(lp);
                v->hover_buttons(x, y);
                if (!(wp & MK_LBUTTON)) v->ui_click = false;
                if (v->buttons == 0 && (v->ui_click || v->on_buttons(x, y))) return 0;
                v->to_norm(x, y, nx, ny);
                if (v->cb.mouse_move) v->cb.mouse_move(nx, ny);
                return 0;
            }
            case WM_MOUSELEAVE: v->hover_buttons(-1, -1); return 0;
            case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_RBUTTONDOWN: case WM_RBUTTONUP:
            case WM_MBUTTONDOWN: case WM_MBUTTONUP: case WM_XBUTTONDOWN: case WM_XBUTTONUP:
            case WM_LBUTTONDBLCLK: case WM_RBUTTONDBLCLK: case WM_MBUTTONDBLCLK: case WM_XBUTTONDBLCLK: {
                int b = (msg <= WM_LBUTTONDBLCLK) ? 1 : (msg <= WM_RBUTTONDBLCLK) ? 3 : (msg <= WM_MBUTTONDBLCLK) ? 2
                        : (GET_XBUTTON_WPARAM(wp) == XBUTTON1 ? 4 : 5);
                bool down = msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN || msg == WM_MBUTTONDOWN ||
                            msg == WM_XBUTTONDOWN || msg == WM_LBUTTONDBLCLK || msg == WM_RBUTTONDBLCLK ||
                            msg == WM_MBUTTONDBLCLK || msg == WM_XBUTTONDBLCLK;
                const int x = (short)LOWORD(lp), y = (short)HIWORD(lp);
                if (down && v->buttons == 0 && v->on_buttons(x, y)) {
                    if (b != 1) return msg >= WM_XBUTTONDOWN ? TRUE : 0;
                    v->ui_click = true;
                    const int s = v->screen_at(x, y);
                    if (s >= 0) { if (v->cb.select_screen) v->cb.select_screen(s); }
                    else if (v->in_sound(x, y)) { if (v->cb.toggle_sound) v->cb.toggle_sound(); }
                    else if (v->in_overlay(x, y) && (!v->cb.overlay_click || !v->cb.overlay_click())) v->pick_files();
                    return 0;
                }
                if (b == 1 && !down && v->ui_click) { v->ui_click = false; return 0; }
                v->to_norm(x, y, nx, ny);
                if (v->cb.mouse_move) v->cb.mouse_move(nx, ny);
                if (v->cb.mouse_button) v->cb.mouse_button(b, down);
                v->buttons += down ? 1 : -1;
                if (down) SetCapture(h); else if (v->buttons <= 0) { v->buttons = 0; ReleaseCapture(); }
                return msg >= WM_XBUTTONDOWN ? TRUE : 0;
            }
            case WM_MOUSEWHEEL:
                if (v->cb.wheel) v->cb.wheel(0, GET_WHEEL_DELTA_WPARAM(wp));
                return 0;
            case WM_MOUSEHWHEEL:
                if (v->cb.wheel) v->cb.wheel(GET_WHEEL_DELTA_WPARAM(wp), 0);
                return 0;
            case WM_KEYDOWN: case WM_SYSKEYDOWN: v->key_msg(wp, lp, true); return 0;
            case WM_KEYUP: case WM_SYSKEYUP: v->key_msg(wp, lp, false); return 0;
            case WM_SYSCHAR: case WM_CHAR: return 0;
            case WM_KILLFOCUS: if (v->cb.focus_lost) v->cb.focus_lost(); return 0;
            case WM_SETCURSOR:
                v->shown_cursor = nullptr;
                if (LOWORD(lp) != HTCLIENT) break;
                if (v->overlay_hover || v->sound_hover || v->screen_hover >= 0) { SetCursor(LoadCursorW(nullptr, IDC_HAND)); return TRUE; }
                SetCursor(v->shown_cursor = v->current_cursor());
                return TRUE;
            case WM_HD_CURSOR: {
                int id = v->cursor_id;
                v->cursor = id == CURSOR_HIDDEN ? nullptr : LoadCursorW(nullptr, CURSOR_IDS[id < 12 ? id : 0]);
                v->refresh_cursor();
                return 0;
            }
            case WM_HD_PEER: v->move_peer(); return 0;
            case WM_HD_TITLE: {
                std::string t;
                { std::lock_guard<std::mutex> lk(v->mu); t = v->title; }
                SetWindowTextW(h, widen(t).c_str());
                return 0;
            }
            case WM_DROPFILES: {
                HDROP d = (HDROP)wp;
                std::vector<std::string> paths;
                UINT n = DragQueryFileW(d, 0xFFFFFFFF, nullptr, 0);
                for (UINT i = 0; i < n; i++) {
                    UINT len = DragQueryFileW(d, i, nullptr, 0);
                    std::wstring s(len + 1, L'\0');
                    DragQueryFileW(d, i, &s[0], len + 1);
                    s.resize(len);
                    paths.push_back(narrow(s));
                }
                DragFinish(d);
                if (v->cb.files_dropped && !paths.empty()) v->cb.files_dropped(paths);
                return 0;
            }
            case WM_CLOSE:
                DestroyWindow(h);
                return 0;
            case WM_DESTROY:
                if (v->cb.closed) v->cb.closed();
                PostQuitMessage(0);
                return 0;
        }
        return DefWindowProcW(h, msg, wp, lp);
    }
};

std::unique_ptr<ViewerWindow> ViewerWindow::create(const std::string& title, const ViewerCallbacks& cb) {
    return std::make_unique<WinViewer>(title, cb);
}

}
#endif
