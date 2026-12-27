#ifdef _WIN32
#include "ui_win.hpp"

#include <commctrl.h>
#include <shellapi.h>

#include <atomic>
#include <ctime>
#include <thread>
#include <vector>

#include "code.hpp"
#include "host.hpp"
#include "nat.hpp"
#include "net.hpp"
#include "people.hpp"
#include "platform.hpp"
#include "rendezvous.hpp"
#include "udp.hpp"
#include "viewer.hpp"

#pragma comment(lib, "comctl32.lib")
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace hexdesk {

namespace {

using namespace ui;
using Gdiplus::Graphics;
using Gdiplus::RectF;

const UINT WM_HOST_EVENT = WM_APP + 10, WM_VIEWER_EVENT = WM_APP + 11, WM_SUBMIT = WM_APP + 12, WM_NET = WM_APP + 13;
const float WL = 380, HL = 440;
const float P = 14, IW = WL - 2 * P;
const float HEAD = 62;

enum Page { PG_HOME, PG_SETTINGS };
enum Timer { T_FLASH = 1, T_COPIED, T_FADE };
enum Hit {
    H_NONE, H_SETTINGS, H_BACK, H_MIN, H_CLOSE, H_COPY, H_CODE, H_NAME, H_CONNECT, H_CANCEL, H_DISCONNECT, H_ADMIN,
    H_PERSON = 100, H_FORGET = 120,
};

struct Ev { std::string kind, text; };
struct HitRect { RectF r; int id; };

struct Gui {
    HWND hwnd = nullptr, code_ed = nullptr, name_ed = nullptr;
    Config cfg;
    std::unique_ptr<HostServer> server;
    std::unique_ptr<PortOpener> opener;
    std::shared_ptr<UdpHub> hub;
    std::shared_ptr<Rendezvous> rv;
    std::shared_ptr<People> people;
    NatState nat;
    int dpi = 96;
    float s = 1;
    std::unique_ptr<Fonts> f;
    HFONT code_font = nullptr, name_font = nullptr;
    HBRUSH field_brush = nullptr;
    Page page = PG_HOME;
    Hover hover;
    int pressed = 0;
    bool tracking = false;
    std::vector<HitRect> hits;
    std::atomic<bool> viewer_running{false}, cancel{false};
    bool connecting = false;
    std::string status, sas;
    bool status_strong = false;
    bool session = false;
    std::string ses_name, ses_peer, ses_stats;
    int ses_hold = 0;
    bool ses_admin = false, ses_admin_wait = false, ses_lost = false;
    std::wstring flash;
    double copied_until = 0;
};
Gui* G = nullptr;

RectF R(float x, float y, float w, float h) { return rect(G->s, x, y, w, h); }
float S(float v) { return v * G->s; }
void hit(const RectF& r, int id) { G->hits.push_back({r, id}); }
float hv(int id) { return G->hover.of(id); }
void redraw() { InvalidateRect(G->hwnd, nullptr, FALSE); }
std::wstring W(const std::string& s) { return widen(s); }

void aim(int id) {
    if (G->hover.aim(id)) { SetTimer(G->hwnd, T_FADE, 15, nullptr); redraw(); }
}

std::string get_text(HWND h) {
    int n = GetWindowTextLengthW(h);
    std::wstring w(n + 1, L'\0');
    GetWindowTextW(h, &w[0], n + 1);
    w.resize(n);
    return narrow(w);
}

std::wstring short_paths(const std::string& t) {
    std::string d = downloads_dir(), s = t;
    size_t p = s.find(d);
    if (p != std::string::npos) s.replace(p, d.size(), "Downloads");
    return widen(s);
}

void show_flash(const std::wstring& t, int ms = 3500) {
    G->flash = t;
    SetTimer(G->hwnd, T_FLASH, ms, nullptr);
    redraw();
}

void post(UINT msg, const std::string& k, const std::string& t) {
    if (G && G->hwnd) PostMessageW(G->hwnd, msg, 0, (LPARAM) new Ev{k, t});
}

Endpoint my_endpoint(bool* internet = nullptr) {
    Endpoint pub = G->hub ? G->hub->public_endpoint() : Endpoint{};
    if (internet) *internet = true;
    if (G->nat.phase == NatState::OPEN) return Endpoint{G->nat.external_ip, G->nat.external_port};
    if (pub.valid()) return pub;
    if (internet) *internet = false;
    return Endpoint{G->nat.lan_ip ? G->nat.lan_ip : local_ipv4(), G->hub ? G->hub->port() : (uint16_t)DIRECT_PORT};
}
std::string my_code() { return encode_code(my_endpoint()); }

RectF code_field() { return R(P, 220, IW, 44); }
RectF name_field() { return R(P, 202, IW, 44); }

void save_name() {
    std::string n = clean_name(get_text(G->name_ed));
    if (n != get_text(G->name_ed)) SetWindowTextW(G->name_ed, W(n).c_str());
    if (n == G->cfg.get("name")) return;
    if (n.empty()) G->cfg.kv.erase("name");
    else G->cfg.kv["name"] = n;
    G->cfg.save();
}

void place_edit(HWND ed, HFONT font, const RectF& r, bool show) {
    HDC dc = GetDC(ed);
    HGDIOBJ old = SelectObject(dc, font);
    TEXTMETRICW tm;
    GetTextMetricsW(dc, &tm);
    SelectObject(dc, old);
    ReleaseDC(ed, dc);
    const int base = (int)std::lround(r.Y + (r.Height + 0.7f * (tm.tmHeight - tm.tmInternalLeading)) / 2);
    MoveWindow(ed, (int)(r.X + S(40)), base - tm.tmAscent, (int)(r.Width - S(54)), tm.tmHeight, TRUE);
    ShowWindow(ed, show ? SW_SHOWNA : SW_HIDE);
}
void place_edits() {
    place_edit(G->code_ed, G->code_font, code_field(), G->page == PG_HOME && !G->session);
    place_edit(G->name_ed, G->name_font, name_field(), G->page == PG_SETTINGS);
}

void make_fonts() {
    G->s = G->dpi / 96.0f;
    G->f = std::make_unique<Fonts>(G->s);
    auto set = [](HWND ed, HFONT& font, const wchar_t* family) {
        HFONT old = font;
        font = CreateFontW(-(int)std::lround(S(14)), 0, 0, 0, FW_MEDIUM, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, family);
        SendMessageW(ed, WM_SETFONT, (WPARAM)font, TRUE);
        SendMessageW(ed, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, 0);
        if (old) DeleteObject(old);
    };
    set(G->code_ed, G->code_font, faces().mono.name);
    set(G->name_ed, G->name_font, faces().medium.name);
}

void do_button(Graphics& g, const RectF& r, const std::wstring& label, int id, Look look, bool wide = true) {
    button(g, r, label, wide ? G->f->strong : G->f->strong_sm, hv(id), look, G->s);
    hit(r, id);
}
void do_icon(Graphics& g, float x, const char* shape, int id) {
    const RectF r = R(x, 17, 36, 36);
    icon_button(g, r, shape, hv(id), G->s);
    hit(r, id);
}
void label(Graphics& g, float y, const std::wstring& t) { text(g, t, G->f->sm, R(P + 2, y, IW, 18), col::dim); }

void draw_header(Graphics& g) {
    if (G->page == PG_SETTINGS) {
        do_icon(g, P - 6, ico::back, H_BACK);
        text(g, L"Settings", G->f->title, R(P + 38, 17, 200, 36), col::text);
    } else {
        logo(g, R(P, 14, 42, 42), S(12));
        text(g, L"hexdesk", G->f->title, R(P + 54, 14, 170, 42), col::text);
        do_icon(g, 246, ico::gear, H_SETTINGS);
        Gdiplus::SolidBrush line(C(col::card_line));
        g.FillRectangle(&line, R(288, 26, 1, 18));
    }
    do_icon(g, 296, ico::minimize, H_MIN);
    do_icon(g, 332, ico::close, H_CLOSE);
}

void draw_code(Graphics& g) {
    card(g, R(P, 68, IW, 118), G->s);
    bool internet;
    const std::wstring code = W(encode_code(my_endpoint(&internet)));
    const bool copied = now_s() < G->copied_until;
    text(g, copied ? L"Copied" : internet ? L"Your code" : L"Your code \u00B7 local network only, for now", G->f->sm,
         R(P + 16, 92, IW - 32, 18), copied ? col::ok : internet ? col::dim : col::warn, CENTER);
    const float w = text_width(g, L"0", G->f->code), x = S(WL / 2) - 5.5f * w;
    const RectF b(x - S(12), S(116), 11 * w + S(24), S(48));
    if (hv(H_COPY) > 0) fill_round(g, b, S(10), mix(col::card, col::btn_hi, hv(H_COPY)));
    text(g, code.substr(0, 5), G->f->code, RectF(x, b.Y, 6 * w, b.Height), col::white);
    text(g, L"-", G->f->code, RectF(x + 5 * w, b.Y, 2 * w, b.Height), col::faint);
    text(g, code.substr(6), G->f->code, RectF(x + 6 * w, b.Y, 6 * w, b.Height), col::white);
    hit(b, H_COPY);
}

void draw_connect(Graphics& g) {
    label(g, 198, L"Connect to another PC");
    field(g, code_field(), ico::screen, GetFocus() == G->code_ed, G->s);
    hit(code_field(), H_CODE);
    const RectF b = R(P, 274, IW, 46);
    if (!G->viewer_running) do_button(g, b, L"Connect", H_CONNECT, PRIMARY);
    else if (G->connecting) do_button(g, b, L"Cancel", H_CANCEL, PLAIN);
    else button(g, b, G->sas.empty() ? L"Connected" : L"Waiting\u2026", G->f->strong, 0, OFF, G->s);
}

std::wstring ago(int64_t when) {
    time_t now = time(nullptr), t = (time_t)when;
    tm a{}, b{};
    localtime_s(&a, &now);
    localtime_s(&b, &t);
    a.tm_hour = b.tm_hour = 12;
    a.tm_min = a.tm_sec = b.tm_min = b.tm_sec = 0;
    const int days = (int)std::lround(difftime(mktime(&a), mktime(&b)) / 86400);
    if (days <= 0) return L"today";
    if (days == 1) return L"yesterday";
    if (days < 30) return std::to_wstring(days) + L" days ago";
    wchar_t s[32];
    return std::wstring(s, wcsftime(s, 32, L"%b %d, %Y", &b));
}

void draw_foot(Graphics& g) {
    const auto list = G->people->list();
    const int n = (int)list.size(), over = G->hover.over();
    bool people = n > 0 && !G->viewer_running;
    std::wstring line = people ? L"Recent people" : L"";
    uint32_t c = col::muted;
    if (!G->status.empty()) { line = W(G->status); c = G->status_strong ? col::white : col::dim; }
    if (!G->flash.empty()) { line = G->flash; c = col::white; }
    if (people && paragraph(g, line, G->f->sm, R(0, 0, IW - 8, 0), 0) > S(40)) people = false;
    if (people && over >= H_PERSON) {
        const int i = over >= H_FORGET ? over - H_FORGET : over - H_PERSON;
        if (i < n) line = over >= H_FORGET ? L"Remove " + W(list[i].name)
                                           : L"Ask " + W(list[i].name) + L" for access \u00B7 " + ago(list[i].when);
        c = col::soft;
    }
    const bool sas = !G->sas.empty();
    paragraph(g, line, G->f->sm, R(P + 4, 327, IW - 8, people || sas ? 40.f : 100.f), c);
    if (sas) tile(g, R(P, 380, IW, 46), L"Verification", G->f->sm, W(G->sas), G->f->digits, G->s);
    if (!people) return;
    const float cell = 88, left = (WL - n * cell) / 2;
    for (int i = 0; i < n; i++) {
        const float x = left + i * cell, mid = x + cell / 2, k = std::min(1.0f, hv(H_PERSON + i) + hv(H_FORGET + i));
        avatar(g, R(mid - 19, 372, 38, 38), W(list[i].name), G->f->strong, k);
        text(g, W(list[i].name), G->f->tiny, R(x + 3, 411, cell - 6, 17), mix(col::muted, col::white, k), CENTER);
        hit(R(x, 368, cell, 62), H_PERSON + i);
        if (over != H_PERSON + i && over != H_FORGET + i) continue;
        const RectF cross = R(mid + 10, 367, 18, 18);
        box(g, cross, cross.Width / 2, mix(col::btn_hi, col::red_line, hv(H_FORGET + i)), col::btn_line_hi);
        icon(g, ico::close, cross, std::round(S(12)), mix(col::muted, col::white, hv(H_FORGET + i)), 2.4f);
        hit(R(mid + 7, 364, 24, 24), H_FORGET + i);
    }
}

void draw_session(Graphics& g) {
    const std::wstring who = W(G->ses_name);
    card(g, R(P, 68, IW, 188), G->s);
    pill(g, S(WL - P - 14), S(80), G->ses_lost ? L"Interrupted" : L"Live", G->f->tag, G->ses_lost ? col::warn : col::ok, G->s);
    avatar(g, R(WL / 2 - 36, 92, 72, 72), who, G->f->big);
    text(g, who, G->f->name, R(P + 16, 172, IW - 32, 24), col::white, CENTER);
    text(g, G->ses_lost ? L"reconnecting\u2026" : G->ses_admin ? L"has full control of this PC" : L"controls this PC",
         G->f->sm, R(P + 16, 196, IW - 32, 18), col::muted, CENTER);
    const std::string ip = G->ses_peer.substr(0, G->ses_peer.find(':'));
    text(g, W(ip) + (G->ses_stats.empty() || G->ses_lost ? L"" : L" \u00B7 " + W(G->ses_stats)), G->f->mono_sm,
         R(P + 16, 222, IW - 32, 17), col::faint, CENTER);

    const bool refused = !G->ses_admin && !G->ses_admin_wait;
    std::wstring note;
    uint32_t c = col::dim;
    if (!G->flash.empty()) { note = G->flash; c = col::white; }
    else if (G->ses_admin_wait) { note = L"Windows is asking you to confirm.\nChoose Yes to give full control."; c = col::white; }
    else if (refused && G->ses_hold == HOLD_ADMIN) note = L"An administrator program is on screen: " + who + L" can't use it.";
    else if (refused) note = who + L" can't use administrator programs.";
    else if (G->ses_hold == HOLD_SECURE) note = L"Windows is waiting for your answer: " + who + L" can't see that screen.";
    else { note = L"Ctrl+Alt+Shift+Q also ends the session."; c = col::muted; }
    paragraph(g, note, G->f->sm, R(P + 4, 266, IW - 8, refused ? 50.f : 104.f), c);
    if (refused) do_button(g, R(WL / 2 - 60, 326, 120, 36), L"Allow", H_ADMIN, PLAIN, false);
    do_button(g, R(P, 380, IW, 46), L"Disconnect", H_DISCONNECT, DANGER);
}

void draw_settings(Graphics& g) {
    std::string name = clean_name(get_text(G->name_ed));
    if (name.empty()) name = session_name();
    avatar(g, R(WL / 2 - 36, 84, 72, 72), W(name), G->f->big);
    label(g, 180, L"Your name");
    field(g, name_field(), ico::user, GetFocus() == G->name_ed, G->s);
    hit(name_field(), H_NAME);
    paragraph(g, L"The other person sees this name.", G->f->sm, R(P + 4, 254, IW - 8, 24), col::muted);
}

void paint(HDC hdc) {
    RECT rc;
    GetClientRect(G->hwnd, &rc);
    Canvas cv(hdc, rc.right, rc.bottom);
    Graphics& g = *cv.g;
    G->hits.clear();
    g.Clear(C(col::bg));
    stroke_round(g, RectF(0, 0, (float)rc.right, (float)rc.bottom), 0, col::edge);
    draw_header(g);
    if (G->page == PG_SETTINGS) {
        draw_settings(g);
    } else if (G->session) {
        draw_session(g);
    } else {
        draw_code(g);
        draw_connect(g);
        draw_foot(g);
    }
}

void set_page(Page p) {
    G->page = p;
    place_edits();
    SetFocus(G->hwnd);
    aim(0);
    redraw();
}

void listen_requests() {
    if (!G->rv) return;
    bool internet;
    Endpoint me = my_endpoint(&internet);
    G->rv->listen(internet ? me : Endpoint{});
}

void set_status(const std::string& t, bool strong = false) {
    G->status = t;
    G->status_strong = strong;
    redraw();
}

void launch(ViewerParams p) {
    G->viewer_running = true;
    G->connecting = true;
    G->cancel = false;
    p.name = display_name(G->cfg);
    p.sound = G->cfg.get("sound") == "1";
    p.people = G->people;
    p.rendezvous = G->rv;
    p.cancel = &G->cancel;
    std::thread([p] {
        run_viewer(p, [](const std::string& k, const std::string& t) { post(WM_VIEWER_EVENT, k, t); });
        post(WM_VIEWER_EVENT, "exit", "");
    }).detach();
}

void connect_person(const Person& who) {
    if (G->viewer_running) return;
    set_status("Sending the request to " + who.name + "\xE2\x80\xA6");
    ViewerParams p;
    p.person = who.id;
    launch(p);
}

void connect() {
    if (G->viewer_running) return;
    std::string code = trim(get_text(G->code_ed));
    if (code.empty()) { SetFocus(G->code_ed); return; }
    Endpoint target;
    if (!decode_code(code, target)) {
        set_status("This code is not valid: it has 10 characters, like 7KQ2M-X9PAZ.", true);
        return;
    }
    if (target == my_endpoint()) {
        set_status("That is your own code: paste the other person's.", true);
        return;
    }
    set_status("Sending the request\xE2\x80\xA6");
    ViewerParams p;
    p.target = code;
    launch(p);
}

void action(int id) {
    if (id >= H_PERSON) {
        const auto list = G->people->list();
        const size_t i = (size_t)(id >= H_FORGET ? id - H_FORGET : id - H_PERSON);
        if (i < list.size()) {
            if (id >= H_FORGET) G->people->forget(list[i].id);
            else connect_person(list[i]);
        }
        aim(0);
        redraw();
        return;
    }
    switch (id) {
        case H_SETTINGS: set_page(PG_SETTINGS); break;
        case H_BACK: set_page(PG_HOME); break;
        case H_MIN: ShowWindow(G->hwnd, SW_MINIMIZE); break;
        case H_CLOSE: PostMessageW(G->hwnd, WM_CLOSE, 0, 0); break;
        case H_CODE: SetFocus(G->code_ed); break;
        case H_NAME: SetFocus(G->name_ed); break;
        case H_COPY:
            if (!clipboard_set_text(my_code())) break;
            G->copied_until = now_s() + 1.6;
            SetTimer(G->hwnd, T_COPIED, 1700, nullptr);
            break;
        case H_CONNECT: connect(); break;
        case H_CANCEL: G->cancel = true; set_status("Cancelling\xE2\x80\xA6"); break;
        case H_DISCONNECT: if (G->server) G->server->disconnect(); break;
        case H_ADMIN:
            G->ses_admin_wait = true;
            if (G->server) G->server->ask_session_admin();
            break;
    }
    redraw();
}

int hit_at(int x, int y) {
    for (auto it = G->hits.rbegin(); it != G->hits.rend(); ++it)
        if (it->r.Contains((float)x, (float)y)) return it->id;
    return H_NONE;
}

LRESULT CALLBACK edit_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR) {
    const bool code = h == G->code_ed;
    if (msg == WM_KEYDOWN && (wp == VK_RETURN || wp == VK_ESCAPE)) {
        if (code && wp == VK_RETURN) PostMessageW(GetParent(h), WM_SUBMIT, 0, 0);
        else SetFocus(GetParent(h));
        return 0;
    }
    if (msg == WM_CHAR && (wp == '\r' || wp == '\t' || wp == VK_ESCAPE)) return 0;
    if (code && msg == WM_CHAR && wp >= 'a' && wp <= 'z') wp -= 32;
    return DefSubclassProc(h, msg, wp, lp);
}

void on_viewer_event(const Ev& e) {
    if (e.kind != "sas" && e.kind != "sound") G->sas.clear();
    if (e.kind == "exit") {
        G->viewer_running = false;
        G->connecting = false;
    } else if (e.kind == "waiting") {
        if (G->rv && G->rv->online()) {
            set_status("Request sent. If nothing shows up on the other PC, check that hexdesk is open there.");
        } else {
            std::string code = my_code();
            clipboard_set_text(code);
            set_status("The other PC can't be notified right now. Ask them to enter your code " + code + " (copied).", true);
        }
    } else if (e.kind == "yield") {
        set_status("The other person is connecting to you: accept their request.", true);
    } else if (e.kind == "sas") {
        G->connecting = false;
        G->sas = e.text;
        set_status("The other person sees your request. Waiting for them to accept.");
    } else if (e.kind == "connected") {
        G->connecting = false;
        set_status("Connected to " + e.text + ".");
    } else if (e.kind == "sound") {
        G->cfg.kv["sound"] = e.text;
        G->cfg.save();
    } else if (e.kind == "refused") {
        set_status("The other person declined.", true);
    } else if (e.kind == "closed") {
        set_status("Session ended.");
    } else if (e.kind == "error") {
        set_status(G->cancel ? std::string() : e.text, true);
    } else {
        set_status(e.text);
    }
}

void on_host_event(const Ev& e) {
    if (e.kind == "session") {
        G->session = true;
        size_t p = e.text.rfind(" (");
        G->ses_name = p == std::string::npos ? e.text : e.text.substr(0, p);
        G->ses_peer = p == std::string::npos ? "" : e.text.substr(p + 2, e.text.size() - p - 3);
        G->ses_stats.clear();
        G->ses_admin = G->ses_lost = false;
        G->ses_admin_wait = true;
        G->ses_hold = 0;
        set_page(PG_HOME);
    } else if (e.kind == "session_end") {
        G->session = false;
        place_edits();
        show_flash(L"Session ended.");
    } else if (e.kind == "lost") {
        G->ses_lost = true;
        if (G->hub) G->hub->refresh();
        if (G->rv) G->rv->wake();
    } else if (e.kind == "back") {
        G->ses_lost = false;
    } else if (e.kind == "admin") {
        G->ses_admin = e.text != "0";
        G->ses_admin_wait = false;
    } else if (e.kind == "hold") {
        G->ses_hold = atoi(e.text.c_str());
    } else if (e.kind == "stats") {
        G->ses_stats = e.text;
    } else if (e.kind == "files") {
        show_flash(short_paths(e.text), 6000);
    } else if (e.kind == "warn") {
        show_flash(W(e.text), 7000);
    }
}

LRESULT CALLBACK proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(h, &ps);
            paint(dc);
            EndPaint(h, &ps);
            return 0;
        }
        case WM_ERASEBKGND: return 1;
        case WM_NCCALCSIZE: if (wp) return 0; break;
        case WM_NCACTIVATE: return DefWindowProcW(h, msg, wp, -1);
        case WM_NCHITTEST: {
            POINT p{(short)LOWORD(lp), (short)HIWORD(lp)};
            ScreenToClient(h, &p);
            return p.y < S(HEAD) && !hit_at(p.x, p.y) ? HTCAPTION : HTCLIENT;
        }
        case WM_CTLCOLOREDIT: {
            HDC dc = (HDC)wp;
            SetTextColor(dc, CR(col::white));
            SetBkColor(dc, CR(col::card));
            return (LRESULT)G->field_brush;
        }
        case WM_COMMAND:
            if (HIWORD(wp) == EN_KILLFOCUS && (HWND)lp == G->name_ed) save_name();
            if (HIWORD(wp) == EN_SETFOCUS || HIWORD(wp) == EN_KILLFOCUS || HIWORD(wp) == EN_CHANGE) redraw();
            return 0;
        case WM_KEYDOWN:
            if (wp == VK_ESCAPE && G->page == PG_SETTINGS) set_page(PG_HOME);
            return 0;
        case WM_SUBMIT: connect(); return 0;
        case WM_NET:
            if (G->opener) {
                G->nat = G->opener->state();
                if (G->hub) G->hub->set_alias(G->nat.phase == NatState::OPEN ? Endpoint{G->nat.external_ip, G->nat.external_port}
                                                                              : Endpoint{});
            }
            listen_requests();
            redraw();
            return 0;
        case WM_MOUSEMOVE:
            if (!G->tracking) {
                TRACKMOUSEEVENT t{sizeof t, TME_LEAVE, h, 0};
                TrackMouseEvent(&t);
                G->tracking = true;
            }
            aim(hit_at((short)LOWORD(lp), (short)HIWORD(lp)));
            return 0;
        case WM_MOUSELEAVE:
            G->tracking = false;
            aim(0);
            return 0;
        case WM_SETCURSOR: {
            const int id = G->hover.over();
            if ((HWND)wp != h || LOWORD(lp) != HTCLIENT || !id) break;
            SetCursor(LoadCursorW(nullptr, id == H_CODE || id == H_NAME ? IDC_IBEAM : IDC_HAND));
            return TRUE;
        }
        case WM_LBUTTONDOWN: {
            const int id = hit_at((short)LOWORD(lp), (short)HIWORD(lp));
            G->pressed = 0;
            if ((uintptr_t)GetMessageExtraInfo() == REMOTE_INPUT && id != H_MIN && id != H_CLOSE) {
                show_flash(L"Only the person at this PC can use this window.");
                return 0;
            }
            G->pressed = id;
            SetFocus(h);
            SetCapture(h);
            return 0;
        }
        case WM_LBUTTONUP: {
            ReleaseCapture();
            const int id = hit_at((short)LOWORD(lp), (short)HIWORD(lp));
            if (id && id == G->pressed) action(id);
            G->pressed = 0;
            return 0;
        }
        case WM_TIMER:
            if (wp == T_FLASH) { KillTimer(h, T_FLASH); G->flash.clear(); }
            if (wp == T_COPIED) KillTimer(h, T_COPIED);
            if (wp == T_FADE && !G->hover.step()) KillTimer(h, T_FADE);
            redraw();
            return 0;
        case WM_DPICHANGED: {
            G->dpi = HIWORD(wp);
            make_fonts();
            RECT* r = (RECT*)lp;
            SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
            place_edits();
            redraw();
            return 0;
        }
        case WM_HOST_EVENT: {
            std::unique_ptr<Ev> e((Ev*)lp);
            on_host_event(*e);
            if (e->kind == "session") {
                if (IsIconic(h)) ShowWindow(h, SW_RESTORE);
                SetForegroundWindow(h);
            }
            redraw();
            return 0;
        }
        case WM_VIEWER_EVENT: {
            std::unique_ptr<Ev> e((Ev*)lp);
            on_viewer_event(*e);
            redraw();
            return 0;
        }
        case WM_CLOSE:
            save_name();
            ShowWindow(h, SW_HIDE);
            if (G->server) G->server->disconnect();
            if (G->opener) G->opener->stop();
            DestroyWindow(h);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

void create_window() {
    INITCOMMONCONTROLSEX icc{sizeof icc, ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);
    ui::init();
    G->field_brush = CreateSolidBrush(CR(col::card));
    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{sizeof wc};
    wc.lpfnWndProc = proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = CreateSolidBrush(CR(col::bg));
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.lpszClassName = L"HexdeskMain";
    RegisterClassExW(&wc);
    G->dpi = window_dpi(nullptr);
    G->s = G->dpi / 96.0f;
    RECT wa;
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    const int w = (int)std::lround(S(WL)), hh = (int)std::lround(S(HL));
    G->hwnd = CreateWindowExW(0, L"HexdeskMain", L"hexdesk", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN,
                              (wa.left + wa.right - w) / 2, (wa.top + wa.bottom - hh) / 2, w, hh, nullptr, nullptr, inst, nullptr);
    dress(G->hwnd);
    const MARGINS shadow{0, 0, 0, 1};
    DwmExtendFrameIntoClientArea(G->hwnd, &shadow);
    SetWindowPos(G->hwnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    const int real = window_dpi(G->hwnd);
    if (real != G->dpi) {
        G->dpi = real;
        G->s = real / 96.0f;
        SetWindowPos(G->hwnd, nullptr, 0, 0, (int)std::lround(S(WL)), (int)std::lround(S(HL)), SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
    auto edit = [inst](const std::wstring& value, const std::wstring& hint, int limit) {
        HWND ed = CreateWindowExW(0, L"EDIT", value.c_str(), WS_CHILD | ES_AUTOHSCROLL | WS_TABSTOP, 0, 0, 10, 10, G->hwnd, nullptr, inst, nullptr);
        SendMessageW(ed, EM_SETCUEBANNER, TRUE, (LPARAM)hint.c_str());
        SendMessageW(ed, EM_LIMITTEXT, limit, 0);
        SetWindowSubclass(ed, edit_proc, 1, 0);
        return ed;
    };
    G->code_ed = edit(L"", L"Paste their code", 40);
    G->name_ed = edit(W(G->cfg.get("name")), W(session_name()), 32);
    make_fonts();
    place_edits();
}

void start_network() {
    G->nat.lan_ip = local_ipv4();
    G->server = std::make_unique<HostServer>(G->cfg, [](const std::string& k, const std::string& t) { post(WM_HOST_EVENT, k, t); });
    G->server->people = G->people;
    G->server->full_access = true;
    G->server->start();
    try {
        G->hub = default_hub();
        G->hub->set_on_change([] { if (G && G->hwnd) PostMessageW(G->hwnd, WM_NET, 0, 0); });
        G->server->attach_udp(G->hub);
        G->rv = std::make_shared<Rendezvous>();
        attach_rendezvous(G->hub, G->rv);
        G->rv->set_contacts(G->people->contacts());
        G->people->on_change([] {
            if (!G || !G->hwnd) return;
            if (G->rv) G->rv->set_contacts(G->people->contacts());
            PostMessageW(G->hwnd, WM_NET, 0, 0);
        });
        listen_requests();
    } catch (std::exception&) {
    }
    G->opener = std::make_unique<PortOpener>(G->hub ? G->hub->port() : (uint16_t)DIRECT_PORT, [] {
        if (G && G->hwnd) PostMessageW(G->hwnd, WM_NET, 0, 0);
    });
    G->opener->start();
}

}

int run_gui() {
    G = new Gui();
    G->cfg = Config::load();
    G->people = std::make_shared<People>();
    create_window();
    start_network();
    ShowWindow(G->hwnd, SW_SHOW);
    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    ExitProcess(0);
}

}
#endif
