#ifndef _WIN32
#include <X11/XKBlib.h>
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/cursorfont.h>
#include <X11/keysym.h>
#include <X11/extensions/XShm.h>
#include <X11/extensions/XTest.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <climits>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <mutex>
#include <thread>

#include "net.hpp"
#include "platform.hpp"

namespace hexdesk {

void platform_init() { XInitThreads(); }

static Display* open_display() {
    Display* d = XOpenDisplay(nullptr);
    if (!d) throw std::runtime_error("can't open the X11 display (DISPLAY variable? Wayland session?)");
    return d;
}

static const struct { int sc, ev; } EXT_KEYS[] = {
    {0xE01C, 96}, {0xE01D, 97}, {0xE035, 98}, {0xE037, 99}, {0xE038, 100}, {0xE047, 102},
    {0xE048, 103}, {0xE049, 104}, {0xE04B, 105}, {0xE04D, 106}, {0xE04F, 107}, {0xE050, 108},
    {0xE051, 109}, {0xE052, 110}, {0xE053, 111}, {0xE05B, 125}, {0xE05C, 126}, {0xE05D, 127},
};
static int sc_to_evdev(int sc) {
    if (sc >= 1 && sc <= 88) return sc;
    for (auto& k : EXT_KEYS) if (k.sc == sc) return k.ev;
    return 0;
}
static int evdev_to_sc(int ev) {
    if (ev >= 1 && ev <= 88) return ev;
    for (auto& k : EXT_KEYS) if (k.ev == ev) return k.sc;
    return 0;
}

class X11Capturer : public Capturer {
public:
    X11Capturer() {
        d = open_display();
        root = DefaultRootWindow(d);
        int s = DefaultScreen(d);
        r = {0, 0, DisplayWidth(d, s), DisplayHeight(d, s)};
        if (XShmQueryExtension(d)) {
            img = XShmCreateImage(d, DefaultVisual(d, s), DefaultDepth(d, s), ZPixmap, nullptr, &shm, r.w, r.h);
            if (img) {
                shm.shmid = shmget(IPC_PRIVATE, (size_t)img->bytes_per_line * img->height, IPC_CREAT | 0600);
                shm.shmaddr = img->data = (char*)shmat(shm.shmid, nullptr, 0);
                shm.readOnly = False;
                if (shm.shmaddr != (char*)-1 && XShmAttach(d, &shm)) {
                    XSync(d, False);
                    shmctl(shm.shmid, IPC_RMID, nullptr);
                    use_shm = true;
                } else {
                    XDestroyImage(img);
                    img = nullptr;
                }
            }
        }
    }
    ~X11Capturer() override {
        if (use_shm) {
            XShmDetach(d, &shm);
            XDestroyImage(img);
            shmdt(shm.shmaddr);
        }
        XCloseDisplay(d);
    }
    int grab(Frame& f, int) override {
        XImage* im = img;
        if (use_shm) {
            if (!XShmGetImage(d, root, img, 0, 0, AllPlanes)) return -1;
        } else {
            im = XGetImage(d, root, 0, 0, r.w, r.h, AllPlanes, ZPixmap);
            if (!im) return -1;
        }
        if (f.w != r.w || f.h != r.h) f.resize(r.w, r.h);
        if (im->bits_per_pixel == 32) {
            for (int y = 0; y < r.h; y++)
                memcpy(&f.px[(size_t)y * r.w], im->data + (size_t)y * im->bytes_per_line, (size_t)r.w * 4);
        } else {
            for (int y = 0; y < r.h; y++)
                for (int x = 0; x < r.w; x++) {
                    unsigned long p = XGetPixel(im, x, y);
                    auto ch = [&](unsigned long mask) {
                        if (!mask) return 0u;
                        int shift = 0;
                        while (!(mask & 1)) { mask >>= 1; shift++; }
                        return (unsigned)(((p >> shift) & mask) * 255 / mask);
                    };
                    f.px[(size_t)y * r.w + x] = ch(im->red_mask) << 16 | ch(im->green_mask) << 8 | ch(im->blue_mask);
                }
        }
        if (!use_shm) XDestroyImage(im);
        return 1;
    }
    Rect rect() const override { return r; }
    const char* name() const override { return use_shm ? "X11-SHM" : "X11"; }
private:
    Display* d;
    Window root;
    Rect r;
    XImage* img = nullptr;
    XShmSegmentInfo shm{};
    bool use_shm = false;
};

std::unique_ptr<Capturer> Capturer::create(const Rect&, bool) { return std::make_unique<X11Capturer>(); }

std::vector<Rect> list_screens() {
    Display* d = open_display();
    int s = DefaultScreen(d);
    Rect r{0, 0, DisplayWidth(d, s), DisplayHeight(d, s)};
    XCloseDisplay(d);
    return {r};
}

int input_hold() { return 0; }
static bool never_secure() { return false; }
bool (*secure_desktop)() = never_secure;
bool process_is_admin() { return false; }
bool admin_hands(const Rect&, const std::string&, const std::string&, const std::atomic<bool>&, std::function<void()>, Hands&, std::string&) { return false; }
bool admin_hands_lost(const Injector*) { return false; }
int run_admin_helper(const std::string&, uint32_t) { return 2; }
const wchar_t* admin_verb = L"";

std::unique_ptr<SharedPointer> SharedPointer::create(const std::string&, const std::string&, std::function<void()>) { return nullptr; }

class X11Injector : public Injector {
public:
    explicit X11Injector(const Rect& m) : mon(m) {
        d = open_display();
        int a, b, c, e;
        if (!XTestQueryExtension(d, &a, &b, &c, &e))
            throw std::runtime_error("the XTest extension is missing: this PC can't be controlled");
    }
    ~X11Injector() override { XCloseDisplay(d); }
    void set_screen(const Rect& m) override { mon = m; }
    void move(int nx, int ny) override {
        int x = mon.x + (int)((long)nx * (mon.w - 1) / 65535), y = mon.y + (int)((long)ny * (mon.h - 1) / 65535);
        XTestFakeMotionEvent(d, -1, x, y, CurrentTime);
        XFlush(d);
    }
    void button(int b, bool down) override {
        static const int map[] = {0, 1, 2, 3, 8, 9};
        if (b < 1 || b > 5) return;
        XTestFakeButtonEvent(d, (unsigned)map[b], down, CurrentTime);
        XFlush(d);
        track(buttons_down, b, down);
    }
    void wheel(int dx, int dy) override {
        acc_y += dy;
        acc_x += dx;
        auto click = [&](unsigned b) {
            XTestFakeButtonEvent(d, b, True, CurrentTime);
            XTestFakeButtonEvent(d, b, False, CurrentTime);
        };
        while (acc_y >= 120) { click(4); acc_y -= 120; }
        while (acc_y <= -120) { click(5); acc_y += 120; }
        while (acc_x >= 120) { click(7); acc_x -= 120; }
        while (acc_x <= -120) { click(6); acc_x += 120; }
        XFlush(d);
    }
    void key(int sc, bool down) override {
        int ev = sc_to_evdev(sc);
        if (!ev) return;
        XTestFakeKeyEvent(d, (unsigned)(ev + 8), down, CurrentTime);
        XFlush(d);
        track(keys_down, sc, down);
    }
private:
    Display* d;
    Rect mon;
    int acc_x = 0, acc_y = 0;
};

std::unique_ptr<Injector> Injector::create(const Rect& r) { return std::make_unique<X11Injector>(r); }

int cursor_shape() { return 0; }

static std::string uri_encode(const std::string& path) {
    static const char* hex = "0123456789ABCDEF";
    std::string o = "file://";
    for (unsigned char c : path) {
        if (isalnum(c) || strchr("/-_.~", c)) o += (char)c;
        else { o += '%'; o += hex[c >> 4]; o += hex[c & 15]; }
    }
    return o;
}

static std::string uri_decode(const std::string& u) {
    std::string o;
    for (size_t i = 0; i < u.size(); i++) {
        if (u[i] == '%' && i + 2 < u.size() && isxdigit((unsigned char)u[i + 1]) && isxdigit((unsigned char)u[i + 2])) {
            o += (char)strtol(u.substr(i + 1, 2).c_str(), nullptr, 16);
            i += 2;
        } else {
            o += u[i];
        }
    }
    return o;
}

class ClipOwner {
public:
    static ClipOwner& get() {
        static ClipOwner* c = new ClipOwner();
        return *c;
    }
    void set(const std::string& text, const std::vector<std::string>& files) {
        {
            std::lock_guard<std::mutex> lk(mu);
            text_ = text;
            files_ = files;
            pending = true;
        }
        char b = 1;
        if (write(wake[1], &b, 1) < 0) {}
    }
    bool owns() const { return owning; }
private:
    Display* d;
    Window w;
    int wake[2];
    std::mutex mu;
    std::string text_;
    std::vector<std::string> files_;
    bool pending = false;
    std::atomic<bool> owning{false};
    Atom CLIPBOARD, TARGETS, UTF8, TEXT, PLAIN, PLAIN_UTF8, URI_LIST, GNOME;

    ClipOwner() {
        d = open_display();
        w = XCreateSimpleWindow(d, DefaultRootWindow(d), 0, 0, 1, 1, 0, 0, 0);
        CLIPBOARD = XInternAtom(d, "CLIPBOARD", False);
        TARGETS = XInternAtom(d, "TARGETS", False);
        UTF8 = XInternAtom(d, "UTF8_STRING", False);
        TEXT = XInternAtom(d, "TEXT", False);
        PLAIN = XInternAtom(d, "text/plain", False);
        PLAIN_UTF8 = XInternAtom(d, "text/plain;charset=utf-8", False);
        URI_LIST = XInternAtom(d, "text/uri-list", False);
        GNOME = XInternAtom(d, "x-special/gnome-copied-files", False);
        if (pipe(wake) != 0) throw std::runtime_error("pipe");
        std::thread([this] { loop(); }).detach();
    }
    void loop() {
        for (;;) {
            while (XPending(d)) {
                XEvent ev;
                XNextEvent(d, &ev);
                if (ev.type == SelectionRequest) serve(ev.xselectionrequest);
                else if (ev.type == SelectionClear) owning = false;
            }
            bool p;
            { std::lock_guard<std::mutex> lk(mu); p = pending; pending = false; }
            if (p) {
                XSetSelectionOwner(d, CLIPBOARD, w, CurrentTime);
                owning = XGetSelectionOwner(d, CLIPBOARD) == w;
                XFlush(d);
            }
            pollfd fds[2] = {{ConnectionNumber(d), POLLIN, 0}, {wake[0], POLLIN, 0}};
            poll(fds, 2, 1000);
            if (fds[1].revents & POLLIN) { char b[64]; if (read(wake[0], b, sizeof b) < 0) {} }
        }
    }
    void serve(const XSelectionRequestEvent& r) {
        XSelectionEvent ev{};
        ev.type = SelectionNotify;
        ev.requestor = r.requestor;
        ev.selection = r.selection;
        ev.target = r.target;
        ev.time = r.time;
        Atom prop = r.property != None ? r.property : r.target;
        std::string text;
        std::vector<std::string> files;
        { std::lock_guard<std::mutex> lk(mu); text = text_; files = files_; }
        auto put = [&](Atom type, const std::string& s) {
            XChangeProperty(d, r.requestor, prop, type, 8, PropModeReplace, (const unsigned char*)s.data(), (int)s.size());
            ev.property = prop;
        };
        if (r.target == TARGETS) {
            std::vector<Atom> t = {TARGETS, UTF8, XA_STRING, TEXT, PLAIN, PLAIN_UTF8};
            if (!files.empty()) { t.push_back(URI_LIST); t.push_back(GNOME); }
            XChangeProperty(d, r.requestor, prop, XA_ATOM, 32, PropModeReplace, (const unsigned char*)t.data(), (int)t.size());
            ev.property = prop;
        } else if (!files.empty() && (r.target == URI_LIST || r.target == GNOME)) {
            std::string s = r.target == GNOME ? "copy" : "";
            for (auto& f : files) {
                if (r.target == GNOME) s += "\n" + uri_encode(f);
                else s += uri_encode(f) + "\r\n";
            }
            put(r.target, s);
        } else if (r.target == UTF8 || r.target == XA_STRING || r.target == TEXT || r.target == PLAIN || r.target == PLAIN_UTF8) {
            std::string s = text;
            if (!files.empty()) { s.clear(); for (auto& f : files) s += (s.empty() ? "" : "\n") + f; }
            put(r.target == TEXT ? UTF8 : r.target, s);
        }
        XSendEvent(d, r.requestor, False, 0, (XEvent*)&ev);
        XFlush(d);
    }
};

static bool read_selection(const char* target_name, std::string& out) {
    Display* d = XOpenDisplay(nullptr);
    if (!d) return false;
    Window w = XCreateSimpleWindow(d, DefaultRootWindow(d), 0, 0, 1, 1, 0, 0, 0);
    Atom clip = XInternAtom(d, "CLIPBOARD", False), target = XInternAtom(d, target_name, False);
    Atom prop = XInternAtom(d, "HEXDESK_SEL", False), incr = XInternAtom(d, "INCR", False);
    bool ok = false;
    if (XGetSelectionOwner(d, clip) != None) {
        XConvertSelection(d, clip, target, prop, w, CurrentTime);
        XFlush(d);
        double end = now_s() + 1.0;
        XEvent ev;
        while (now_s() < end) {
            if (XCheckTypedWindowEvent(d, w, SelectionNotify, &ev)) {
                if (ev.xselection.property != None) {
                    Atom type;
                    int fmt;
                    unsigned long n, after;
                    unsigned char* data = nullptr;
                    if (XGetWindowProperty(d, w, prop, 0, LONG_MAX / 4, True, AnyPropertyType, &type, &fmt, &n, &after,
                                           &data) == Success && type != incr && data && fmt == 8) {
                        out.assign((const char*)data, n);
                        ok = true;
                    }
                    if (data) XFree(data);
                }
                break;
            }
            pollfd p{ConnectionNumber(d), POLLIN, 0};
            poll(&p, 1, 20);
        }
    }
    XDestroyWindow(d, w);
    XCloseDisplay(d);
    return ok;
}

bool clipboard_get_text(std::string& out) {
    return read_selection("UTF8_STRING", out) || read_selection("STRING", out);
}

bool clipboard_set_text(const std::string& text) {
    ClipOwner::get().set(text, {});
    return true;
}

uint32_t clipboard_sequence() { return 0; }

bool clipboard_get_files(std::vector<std::string>& paths) {
    paths.clear();
    std::string s;
    if (!read_selection("text/uri-list", s) && !read_selection("x-special/gnome-copied-files", s)) return false;
    for (auto line : split(s, '\n')) {
        line = trim(line);
        if (line.rfind("file://", 0) != 0) continue;
        std::string rest = line.substr(7);
        size_t slash = rest.find('/');
        if (slash == std::string::npos) continue;
        paths.push_back(uri_decode(rest.substr(slash)));
    }
    return !paths.empty();
}

bool clipboard_set_files(const std::vector<std::string>& paths) {
    ClipOwner::get().set("", paths);
    return true;
}

bool ask_permissions(const std::string& title, const std::string& message, int perms) {
    static std::mutex mu;
    std::lock_guard<std::mutex> lk(mu);
    if (!isatty(0)) return false;
    auto lines = split(message, '\n');
    printf("\n=== %s: access request ===\n%s wants to %s this PC (%s, verification %s%s%s)\n", title.c_str(),
           lines.size() > 0 ? lines[0].c_str() : "?", (perms & P_INPUT) ? "control" : "see", lines.size() > 1 ? lines[1].c_str() : "?",
           lines.size() > 2 ? lines[2].c_str() : "?", lines.size() > 3 ? ", " : "", lines.size() > 3 ? lines[3].c_str() : "");
    printf("  If you accept, they get: %s.\n  Accept? [y/N] ", perms_text(perms).c_str());
    fflush(stdout);
    std::string a;
    std::getline(std::cin, a);
    return !a.empty() && tolower((unsigned char)a[0]) == 'y';
}

class X11Viewer : public ViewerWindow {
public:
    X11Viewer(const std::string& title, const ViewerCallbacks& c) : cb(c) {
        d = open_display();
        int s = DefaultScreen(d);
        int W = DisplayWidth(d, s) * 85 / 100, H = DisplayHeight(d, s) * 85 / 100;
        win = XCreateSimpleWindow(d, DefaultRootWindow(d), 0, 0, W, H, 0, BlackPixel(d, s), BlackPixel(d, s));
        XSelectInput(d, win, KeyPressMask | KeyReleaseMask | ButtonPressMask | ButtonReleaseMask | PointerMotionMask |
                                 StructureNotifyMask | ExposureMask | FocusChangeMask);
        wm_delete = XInternAtom(d, "WM_DELETE_WINDOW", False);
        XSetWMProtocols(d, win, &wm_delete, 1);
        Bool sup;
        XkbSetDetectableAutoRepeat(d, True, &sup);
        gc = XCreateGC(d, win, 0, nullptr);
        shm_ok = XShmQueryExtension(d);
        static const unsigned shapes[] = {XC_left_ptr, XC_xterm, XC_watch, XC_crosshair, XC_bottom_right_corner,
                                          XC_bottom_left_corner, XC_sb_h_double_arrow, XC_sb_v_double_arrow,
                                          XC_fleur, XC_X_cursor, XC_hand2, XC_watch};
        for (int i = 0; i < 12; i++) cursors[i] = XCreateFontCursor(d, shapes[i]);
        char zero = 0;
        Pixmap pm = XCreateBitmapFromData(d, win, &zero, 1, 1);
        XColor black{};
        blank = XCreatePixmapCursor(d, pm, pm, &black, &black, 0, 0);
        XFreePixmap(d, pm);
        if (pipe(wake) != 0) throw std::runtime_error("pipe");
        fcntl(wake[1], F_SETFL, O_NONBLOCK);
        this->title = title;
        title_dirty = true;
        XMapWindow(d, win);
        XFlush(d);
    }
    ~X11Viewer() override {
        free_back();
        XCloseDisplay(d);
        close_fd(wake[0]);
        close_fd(wake[1]);
    }
    void run() override {
        bool running = true;
        while (running && !quit) {
            while (XPending(d)) {
                XEvent ev;
                XNextEvent(d, &ev);
                if (!handle(ev)) { running = false; break; }
            }
            if (!running) break;
            if (title_dirty.exchange(false)) {
                std::string t;
                { std::lock_guard<std::mutex> lk(mu); t = banner.empty() ? title : banner + "  -  " + title; }
                XStoreName(d, win, t.c_str());
                Atom net_name = XInternAtom(d, "_NET_WM_NAME", False), utf8 = XInternAtom(d, "UTF8_STRING", False);
                XChangeProperty(d, win, net_name, utf8, 8, PropModeReplace, (const unsigned char*)t.data(), (int)t.size());
            }
            if (cursor_dirty.exchange(false)) {
                int id = peer_busy ? 9 : cursor_id.load();
                XDefineCursor(d, win, id == CURSOR_HIDDEN ? blank : cursors[id < 12 ? id : 0]);
            }
            if (dirty.exchange(false)) draw();
            XFlush(d);
            pollfd fds[2] = {{ConnectionNumber(d), POLLIN, 0}, {wake[0], POLLIN, 0}};
            if (!XPending(d)) poll(fds, 2, 500);
            if (fds[1].revents & POLLIN) { char b[256]; if (read(wake[0], b, sizeof b) < 0) {} }
        }
        if (cb.closed) cb.closed();
    }
    void present(const Frame& f) override {
        {
            std::lock_guard<std::mutex> lk(mu);
            if (src.w != f.w || src.h != f.h) src.resize(f.w, f.h);
            memcpy(src.px.data(), f.px.data(), f.px.size() * 4);
        }
        dirty = true;
        poke();
    }
    void set_title(const std::string& t) override {
        { std::lock_guard<std::mutex> lk(mu); title = t; }
        title_dirty = true;
        poke();
    }
    void set_cursor(int shape) override { cursor_id = shape; cursor_dirty = true; poke(); }
    void set_screens(int, int) override {}
    void set_peer_cursor(const std::string& name, bool visible, int nx, int ny, bool busy) override {
        {
            std::lock_guard<std::mutex> lk(mu);
            peer_name.clear();
            for (size_t i = 0; i < name.size(); i++) {
                unsigned char c = (unsigned char)name[i];
                if (c < 0x80) peer_name += (char)c;
                else if ((c == 0xC2 || c == 0xC3) && i + 1 < name.size()) peer_name += (char)(((c & 3) << 6) | (name[++i] & 0x3F));
                else if (c >= 0xC0) peer_name += '?';
            }
            peer_on = visible;
            peer_nx = nx;
            peer_ny = ny;
        }
        peer_busy = busy;
        cursor_dirty = true;
        dirty = true;
        poke();
    }
    void set_sound(int) override {}
    void set_banner(const std::string& t, bool) override {
        { std::lock_guard<std::mutex> lk(mu); banner = t; }
        title_dirty = true;
        poke();
    }
    void set_overlay(const std::string&) override {}
    void close() override { quit = true; poke(); }

private:
    ViewerCallbacks cb;
    Display* d;
    Window win;
    GC gc;
    Atom wm_delete;
    int wake[2] = {-1, -1};
    std::mutex mu;
    Frame src;
    std::string title, banner;
    std::atomic<bool> dirty{false}, title_dirty{false}, cursor_dirty{false}, quit{false};
    std::atomic<int> cursor_id{0};
    std::string peer_name;
    bool peer_on = false;
    int peer_nx = 0, peer_ny = 0;
    std::atomic<bool> peer_busy{false};
    Cursor cursors[12], blank;
    bool shm_ok = false, fullscreen = false;
    XImage* back = nullptr;
    XShmSegmentInfo shm{};
    bool back_shm = false;
    int bw = 0, bh = 0;
    int lx = 0, ly = 0, lw = 1, lh = 1;
    std::vector<int> swallowed;
    ThreadPool pool;

    static void close_fd(int f) { if (f >= 0) ::close(f); }
    void poke() { char b = 1; if (write(wake[1], &b, 1) < 0) {} }

    void free_back() {
        if (!back) return;
        if (back_shm) { XShmDetach(d, &shm); XDestroyImage(back); shmdt(shm.shmaddr); }
        else XDestroyImage(back);
        back = nullptr;
    }
    void ensure_back(int W, int H) {
        if (back && bw == W && bh == H) return;
        free_back();
        int s = DefaultScreen(d);
        bw = W; bh = H;
        back_shm = false;
        if (shm_ok) {
            back = XShmCreateImage(d, DefaultVisual(d, s), DefaultDepth(d, s), ZPixmap, nullptr, &shm, W, H);
            if (back) {
                shm.shmid = shmget(IPC_PRIVATE, (size_t)back->bytes_per_line * H, IPC_CREAT | 0600);
                shm.shmaddr = back->data = (char*)shmat(shm.shmid, nullptr, 0);
                shm.readOnly = False;
                if (shm.shmaddr != (char*)-1 && XShmAttach(d, &shm)) {
                    XSync(d, False);
                    shmctl(shm.shmid, IPC_RMID, nullptr);
                    back_shm = true;
                    return;
                }
                XDestroyImage(back);
                back = nullptr;
            }
        }
        char* data = (char*)malloc((size_t)W * H * 4);
        back = XCreateImage(d, DefaultVisual(d, s), DefaultDepth(d, s), ZPixmap, 0, data, W, H, 32, 0);
    }

    void draw() {
        XWindowAttributes wa;
        XGetWindowAttributes(d, win, &wa);
        int W = wa.width, H = wa.height;
        if (W < 2 || H < 2) return;
        ensure_back(W, H);
        if (!back || back->bits_per_pixel != 32) return;
        std::lock_guard<std::mutex> lk(mu);
        if (src.w <= 0) return;
        double s = std::min((double)W / src.w, (double)H / src.h);
        lw = std::max(1, (int)(src.w * s)); lh = std::max(1, (int)(src.h * s));
        lx = (W - lw) / 2; ly = (H - lh) / 2;
        const int stride = back->bytes_per_line / 4;
        uint32_t* dst = (uint32_t*)back->data;
        std::vector<int> x0(lw), fx(lw);
        for (int x = 0; x < lw; x++) {
            double sx = (x + 0.5) * src.w / lw - 0.5;
            if (sx < 0) sx = 0;
            x0[x] = std::min((int)sx, src.w - 1);
            fx[x] = (int)((sx - x0[x]) * 256);
        }
        const int bands = 16;
        pool.parallel_for(bands, [&](int band, int) {
            int ya = H * band / bands, yb = H * (band + 1) / bands;
            for (int y = ya; y < yb; y++) {
                uint32_t* row = dst + (size_t)y * stride;
                if (y < ly || y >= ly + lh) { memset(row, 0, (size_t)W * 4); continue; }
                memset(row, 0, (size_t)lx * 4);
                memset(row + lx + lw, 0, (size_t)(W - lx - lw) * 4);
                double sy = (y - ly + 0.5) * src.h / lh - 0.5;
                if (sy < 0) sy = 0;
                int y0 = std::min((int)sy, src.h - 1), y1 = std::min(y0 + 1, src.h - 1);
                int fy = (int)((sy - y0) * 256);
                const uint32_t* r0 = &src.px[(size_t)y0 * src.w];
                const uint32_t* r1 = &src.px[(size_t)y1 * src.w];
                for (int x = 0; x < lw; x++) {
                    int a = x0[x], b = std::min(a + 1, src.w - 1), f = fx[x];
                    uint32_t p00 = r0[a], p01 = r0[b], p10 = r1[a], p11 = r1[b], out = 0;
                    for (int sh = 0; sh < 24; sh += 8) {
                        int c0 = ((p00 >> sh) & 255) * (256 - f) + ((p01 >> sh) & 255) * f;
                        int c1 = ((p10 >> sh) & 255) * (256 - f) + ((p11 >> sh) & 255) * f;
                        out |= (uint32_t)(((c0 * (256 - fy) + c1 * fy) >> 16) & 255) << sh;
                    }
                    row[lx + x] = out;
                }
            }
        });
        if (back_shm) XShmPutImage(d, win, gc, back, 0, 0, 0, 0, W, H, False);
        else XPutImage(d, win, gc, back, 0, 0, 0, 0, W, H);
        if (peer_on) draw_peer();
    }

    void draw_peer() {
        int s = DefaultScreen(d);
        int x = lx + (int)((long)peer_nx * (lw - 1) / 65535), y = ly + (int)((long)peer_ny * (lh - 1) / 65535);
        static const short shape[8][2] = {{0, 0}, {0, 16}, {4, 13}, {7, 19}, {10, 18}, {7, 12}, {12, 12}, {0, 0}};
        XPoint p[8];
        for (int i = 0; i < 8; i++) { p[i].x = (short)(x + shape[i][0]); p[i].y = (short)(y + shape[i][1]); }
        XSetForeground(d, gc, BlackPixel(d, s));
        XFillPolygon(d, win, gc, p, 7, Nonconvex, CoordModeOrigin);
        XSetForeground(d, gc, WhitePixel(d, s));
        XDrawLines(d, win, gc, p, 8, CoordModeOrigin);
        if (!peer_font) peer_font = XQueryFont(d, XGContextFromGC(gc));
        int tw = peer_font ? XTextWidth(peer_font, peer_name.data(), (int)peer_name.size()) : (int)peer_name.size() * 6;
        XSetForeground(d, gc, BlackPixel(d, s));
        XFillRectangle(d, win, gc, x + 13, y + 17, (unsigned)(tw + 12), 18);
        XSetForeground(d, gc, WhitePixel(d, s));
        XDrawString(d, win, gc, x + 19, y + 30, peer_name.data(), (int)peer_name.size());
    }
    XFontStruct* peer_font = nullptr;

    void to_norm(int x, int y, int& nx, int& ny) {
        double fxn = (double)(x - lx) / (lw > 1 ? lw - 1 : 1), fyn = (double)(y - ly) / (lh > 1 ? lh - 1 : 1);
        nx = (int)(65535 * std::min(1.0, std::max(0.0, fxn)));
        ny = (int)(65535 * std::min(1.0, std::max(0.0, fyn)));
    }

    void toggle_fullscreen() {
        fullscreen = !fullscreen;
        XEvent e{};
        e.xclient.type = ClientMessage;
        e.xclient.window = win;
        e.xclient.message_type = XInternAtom(d, "_NET_WM_STATE", False);
        e.xclient.format = 32;
        e.xclient.data.l[0] = 2;
        e.xclient.data.l[1] = (long)XInternAtom(d, "_NET_WM_STATE_FULLSCREEN", False);
        e.xclient.data.l[3] = 1;
        XSendEvent(d, DefaultRootWindow(d), False, SubstructureRedirectMask | SubstructureNotifyMask, &e);
        if (fullscreen) XGrabKeyboard(d, win, True, GrabModeAsync, GrabModeAsync, CurrentTime);
        else XUngrabKeyboard(d, CurrentTime);
    }

    bool handle(XEvent& ev) {
        int nx, ny;
        switch (ev.type) {
            case Expose: case ConfigureNotify: dirty = true; break;
            case MotionNotify:
                to_norm(ev.xmotion.x, ev.xmotion.y, nx, ny);
                if (cb.mouse_move) cb.mouse_move(nx, ny);
                break;
            case ButtonPress: case ButtonRelease: {
                bool down = ev.type == ButtonPress;
                unsigned b = ev.xbutton.button;
                to_norm(ev.xbutton.x, ev.xbutton.y, nx, ny);
                if (b >= 4 && b <= 7) {
                    if (down && cb.wheel) cb.wheel(b == 6 ? -120 : b == 7 ? 120 : 0, b == 4 ? 120 : b == 5 ? -120 : 0);
                    break;
                }
                int pb = b == 1 ? 1 : b == 2 ? 2 : b == 3 ? 3 : b == 8 ? 4 : b == 9 ? 5 : 0;
                if (!pb) break;
                if (cb.mouse_move) cb.mouse_move(nx, ny);
                if (cb.mouse_button) cb.mouse_button(pb, down);
                break;
            }
            case KeyPress: case KeyRelease: {
                bool down = ev.type == KeyPress;
                int sc = evdev_to_sc((int)ev.xkey.keycode - 8);
                if (!sc) break;
                unsigned st = ev.xkey.state;
                if (down && (st & ControlMask) && (st & Mod1Mask) && (st & ShiftMask)) {
                    KeySym ks = XLookupKeysym(&ev.xkey, 0);
                    bool used = true;
                    if (ks == XK_f || ks == XK_F) toggle_fullscreen();
                    else if (ks == XK_q || ks == XK_Q) return false;
                    else if (sc >= 0x02 && sc <= 0x04) { if (cb.shortcut) cb.shortcut(sc - 1); }
                    else if (ks == XK_e || ks == XK_E) { if (cb.shortcut) cb.shortcut(4); }
                    else used = false;
                    if (used) { swallowed.push_back(sc); break; }
                }
                if (!down) {
                    auto it = std::find(swallowed.begin(), swallowed.end(), sc);
                    if (it != swallowed.end()) { swallowed.erase(it); break; }
                }
                if (cb.key) cb.key(sc, down);
                break;
            }
            case FocusOut:
                if (cb.focus_lost) cb.focus_lost();
                break;
            case ClientMessage:
                if ((Atom)ev.xclient.data.l[0] == wm_delete) return false;
                break;
        }
        return true;
    }
};

std::unique_ptr<ViewerWindow> ViewerWindow::create(const std::string& title, const ViewerCallbacks& cb) {
    return std::make_unique<X11Viewer>(title, cb);
}

}
#endif
