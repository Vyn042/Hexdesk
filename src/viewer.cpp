#include "viewer.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <memory>
#include <mutex>
#include <thread>

#include "code.hpp"
#include "codec.hpp"
#include "files.hpp"
#include "net.hpp"
#include "platform.hpp"
#include "rendezvous.hpp"
#include "sound.hpp"
#include "transfer.hpp"
#include "udp.hpp"

namespace hexdesk {

namespace {

const int SC_LCTRL = 0x1D, SC_RCTRL = 0xE01D, SC_V = 0x2F, SC_C = 0x2E, SC_X = 0x2D;

using Status = std::function<void(const std::string&, const std::string&)>;

struct ViewerSession {
    SecureChannel* ch = nullptr;
    std::unique_ptr<ViewerWindow> win;
    std::atomic<bool> running{true};
    std::string host_name, capture = "?", sas;
    int quality = Q_AUTO;
    std::atomic<int> perms{P_ALL};
    std::atomic<int> screens{1}, screen{0};
    void show_screen(int i) {
        if (i < 0 || i >= screens || i == screen) return;
        screen = i;
        win->set_screens(screens, i);
        Writer w;
        w.u8((uint8_t)i);
        send(M_SCREEN, w.b);
    }
    bool can(int p) const { return (perms.load() & p) != 0 && (p != P_INPUT || ch->up()); }
    ScreenDecoder dec;
    Status status;

    uint32_t host_caps = 0;
    std::atomic<bool> sound_on{false};
    std::mutex sound_mu;
    std::unique_ptr<SoundPlayer> player;
    std::vector<int16_t> pcm;
    bool can_listen() const { return (host_caps & CAP_SOUND) && sound_supported() && can(P_SOUND); }
    void apply_sound() {
        const bool on = sound_on && can_listen();
        {
            std::lock_guard<std::mutex> lk(sound_mu);
            if (on && !player) player = SoundPlayer::start();
            if (!on) player.reset();
        }
        win->set_sound(!can_listen() ? 0 : on ? 2 : 1);
        uint8_t b = on;
        try { ch->send(M_SOUND_ON, &b, 1); } catch (...) {}
    }

    std::atomic<int> hold{HOLD_NONE};
    void show_state() {
        if (!ch->up()) win->set_banner("Connection lost. Reconnecting\xE2\x80\xA6", false);
        else if (hold == HOLD_SECURE)
            win->set_banner(host_name + " has to answer on their PC: Windows hides this screen from you.", true);
        else if (hold == HOLD_ADMIN && can(P_INPUT))
            win->set_banner("Administrator window: " + host_name + " can allow it in hexdesk.", true);
        else win->set_banner("", false);
    }
    void link_state(bool up) {
        if (!up) {
            forget_pressed = true;
        } else {
            send(M_REFRESH);
            rtt = -1;
        }
        show_state();
    }

    std::atomic<uint64_t> shown{0};
    std::atomic<double> rtt{-1};
    std::atomic<double> clip_request_at{0};
    double last_refresh = 0;
    bool perms_seen = false;
    std::atomic<bool> gave_up{false};
    std::vector<int> pressed;
    bool swallow_v_up = false;
    std::string last_clip;
    std::mutex clip_mu;
    std::thread sender;
    std::atomic<bool> sending{false}, cancel_send{false};
    std::atomic<uint64_t> send_done{0}, send_total{0};
    std::atomic<double> sent_until{0};
    std::string sent_word = "Sent";
    static constexpr uint64_t AUTO_RECEIVE = 200ull << 20;
    FileReceiver rx{received_dir()};
    std::atomic<double> copy_key{0}, right_click{0}, left_click{0};
    bool just_copied() const {
        double now = now_s();
        return now - copy_key < 5 || (now - right_click < 30 && now - left_click < 5);
    }
    std::atomic<uint32_t> offer_id{0}, wanted{0};
    std::atomic<double> wanted_until{0};
    std::atomic<uint64_t> offer_total{0}, recv_done{0}, recv_total{0};
    uint32_t offer_count = 0;
    std::atomic<uint32_t> remote_seq{0};
    std::vector<std::string> received_items;

    bool remote_copy_is_newer() const {
        uint32_t now = clipboard_sequence();
        return now && now == remote_seq;
    }
    void pull(uint32_t id) {
        recv_done = 0;
        recv_total = offer_total.load();
        wanted_until = now_s() + 10;
        wanted = id;
        offer_id = 0;
        Writer w;
        w.u32(id);
        send(M_FILE_PULL, w.b);
    }
    void finished(const std::string& word) {
        std::lock_guard<std::mutex> lk(note_mu);
        sent_word = word;
        sent_until = now_s() + 4;
    }
    std::mutex note_mu;
    std::string note;
    double note_until = 0;
    uint32_t next_tid = 1;

    void send(uint8_t t, const Bytes& b) { try { ch->send(t, b); } catch (...) { running = false; } }
    void send(uint8_t t) { try { ch->send(t); } catch (...) { running = false; } }

    void set_note(const std::string& n, double secs = 6) {
        std::lock_guard<std::mutex> lk(note_mu);
        note = n;
        note_until = now_s() + secs;
    }

    bool ctrl_down() const {
        return std::find(pressed.begin(), pressed.end(), SC_LCTRL) != pressed.end() ||
               std::find(pressed.begin(), pressed.end(), SC_RCTRL) != pressed.end();
    }

    std::atomic<bool> forget_pressed{false};
    void key(int sc, bool down) {
        if (forget_pressed.exchange(false)) pressed.clear();
        if (down && sc == SC_V && ctrl_down()) {
            std::vector<std::string> files;
            bool theirs = remote_copy_is_newer();
            if (!theirs && clipboard_get_files(files)) {
                {
                    std::lock_guard<std::mutex> lk(clip_mu);
                    theirs = files == received_items;
                }
                if (!theirs) {
                    start_files(files);
                    swallow_v_up = true;
                    return;
                }
            }
            std::string text;
            if (!theirs && can(P_CLIPBOARD) && clipboard_get_text(text) && !text.empty()) {
                std::lock_guard<std::mutex> lk(clip_mu);
                if (text != last_clip) {
                    last_clip = text;
                    send(M_CLIP_TEXT, Bytes(text.begin(), text.end()));
                }
            }
        }
        if (!down && sc == SC_V && swallow_v_up) { swallow_v_up = false; return; }
        if (down && (sc == SC_C || sc == SC_X) && ctrl_down()) {
            copy_key = now_s();
            offer_id = 0;
            if (can(P_CLIPBOARD)) clip_request_at = now_s() + 0.35;
        }
        auto it = std::find(pressed.begin(), pressed.end(), sc);
        if (down && it == pressed.end()) pressed.push_back(sc);
        if (!down && it != pressed.end()) pressed.erase(it);
        if (!can(P_INPUT)) return;
        Writer w;
        w.u16((uint16_t)sc).u8(down ? 1 : 0);
        send(M_KEY, w.b);
    }

    void release_keys() {
        auto p = pressed;
        for (int sc : p) key(sc, false);
    }

    void start_files(const std::vector<std::string>& paths) {
        if (!can(P_FILES)) { set_note(host_name + " does not accept files."); return; }
        if (sending) { set_note("A transfer is already running."); return; }
        if (sender.joinable()) sender.join();
        sending = true;
        cancel_send = false;
        uint32_t tid = next_tid++;
        sender = std::thread([this, paths, tid] { send_files(paths, tid); });
    }

    void send_files(std::vector<std::string> paths, uint32_t tid) {
        std::vector<SendEntry> list;
        uint64_t total = 0;
        std::string err;
        if (!collect_files(paths, list, total, err)) { set_note("Could not send: " + err); sending = false; return; }
        send_total = total;
        send_done = 0;
        try {
            err = send_entries(*ch, tid, list, total, [this] { return cancel_send || !running; }, &send_done);
        } catch (...) {
            running = false;
        }
        if (!err.empty() && !cancel_send) set_note("Sending stopped: " + err);
        sending = false;
    }

    void file_message(uint8_t t, const Bytes& b) {
        uint32_t id = Reader(b).u32();
        if (!id || id != wanted) return;
        std::string err;
        std::vector<std::string> items;
        Rx res = Rx::more;
        if (t == M_FILE_BEGIN) {
            Reader r(b);
            r.u32();
            uint32_t count = r.u32();
            uint64_t total = r.u64();
            if (count != offer_count || total != recv_total) { err = "not what was announced"; res = Rx::failed; }
            else if (!rx.begin(id, count, total, err)) res = Rx::failed;
            wanted_until = 1e18;
        } else if (t == M_FILE_CANCEL) {
            err = "cancelled";
            res = Rx::failed;
        } else {
            res = receive_file_message(rx, t, b, items, err);
            recv_done = rx.received();
        }
        if (res == Rx::failed) {
            wanted = 0;
            rx.abort();
            if (t != M_FILE_CANCEL) { Writer w; w.u32(id); send(M_FILE_CANCEL, w.b); }
            set_note("Receiving stopped: " + err);
            finished("Stopped");
        } else if (res == Rx::finished) {
            wanted = 0;
            {
                std::lock_guard<std::mutex> lk(clip_mu);
                received_items = items;
            }
            clipboard_set_files(items);
            remote_seq = clipboard_sequence();
            set_note("Files ready: paste them on your PC with Ctrl+V", 8);
            finished("Ready to paste");
        }
    }

    void net_loop() {
        Bytes b;
        try {
            while (running) {
                uint8_t t = ch->recv(b);
                Reader r(b);
                switch (t) {
                    case M_VIDEO: {
                        uint32_t fid = r.u32();
                        if (dec.apply(b.data() + 4, b.size() - 4)) {
                            win->present(dec.frame);
                            shown++;
                        } else if (now_s() - last_refresh > 1) {
                            last_refresh = now_s();
                            send(M_REFRESH);
                        }
                        Writer a;
                        a.u32(fid);
                        send(M_ACK, a.b);
                        break;
                    }
                    case M_SOUND: {
                        std::lock_guard<std::mutex> lk(sound_mu);
                        if (player && sound_unpack(b.data(), b.size(), pcm)) player->play(pcm.data(), (int)pcm.size() / 2);
                        break;
                    }
                    case M_HOLD: hold = r.u8(); show_state(); break;
                    case M_CURSOR: if (!b.empty()) win->set_cursor(b[0]); break;
                    case M_PEER_CURSOR: {
                        int f = r.u8(), x = r.u16(), y = r.u16();
                        win->set_peer_cursor(host_name, (f & PC_VISIBLE) != 0, x, y, (f & PC_BUSY) != 0);
                        break;
                    }
                    case M_SCREENS: {
                        int n = r.u8(), cur = r.u8();
                        if (n < 1 || cur >= n) break;
                        screens = n;
                        screen = cur;
                        win->set_screens(n, cur);
#ifndef _WIN32
                        if (n > 1) set_note("screen " + std::to_string(cur + 1) + "/" + std::to_string(n) + ": Ctrl+Alt+Shift+E to switch", 10);
#endif
                        break;
                    }
                    case M_PONG: rtt = now_s() - r.f64(); break;
                    case M_INFO: capture = r.str16(); break;
                    case M_CLIP_TEXT: {
                        std::string s((const char*)b.data(), b.size());
                        { std::lock_guard<std::mutex> lk(clip_mu); last_clip = s; }
                        clipboard_set_text(s);
                        remote_seq = clipboard_sequence();
                        break;
                    }
                    case M_FILE_OFFER: {
                        uint32_t id = r.u32(), count = r.u32();
                        uint64_t total = r.u64();
                        if (!(id & FROM_HOST) || !can(P_FILES) || wanted) break;
                        offer_count = count;
                        offer_total = total;
                        remote_seq = clipboard_sequence();
                        if (total <= AUTO_RECEIVE && just_copied()) pull(id);
                        else offer_id = id;
                        break;
                    }
                    case M_FILE_BEGIN: case M_FILE_ENTRY: case M_FILE_DATA: case M_FILE_END: case M_FILE_CANCEL:
                        file_message(t, b);
                        break;
                    case M_FILE_STATUS: {
                        r.u32();
                        bool ok = r.u8() == 0;
                        std::string msg = r.str16();
                        if (!ok) cancel_send = true;
                        finished(ok ? "Sent" : "Refused");
                        set_note((ok ? "" : "Files refused: ") + msg, 10);
                        break;
                    }
                    case M_PERMS: {
                        int p = b.empty() ? 0 : (b[0] & P_ALL);
                        int old = perms.exchange(p);
                        if ((old & P_FILES) && !(p & P_FILES)) cancel_send = true;
                        if (!perms_seen || ((old ^ p) & P_SOUND)) apply_sound();
                        if (!perms_seen) { perms_seen = true; break; }
                        set_note("you now have: " + perms_text(p), 8);
                        break;
                    }
                    case M_BYE: running = false; break;
                }
            }
        } catch (...) {
        }
        gave_up = running && !ch->closed;
        running = false;
        win->close();
    }

    void tick_loop() {
        double last = now_s();
        uint64_t last_bytes = 0, last_shown = 0;
        while (running) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            double ca = clip_request_at;
            if (ca > 0 && now_s() >= ca) { clip_request_at = 0; if (can(P_CLIPBOARD)) send(M_CLIP_REQUEST); }
            if (wanted && now_s() > wanted_until) wanted = 0;
            if (sending && send_total)
                win->set_overlay("Sending " + std::to_string((int)(100.0 * send_done / send_total)) + "%");
            else if (wanted)
                win->set_overlay("Receiving " + std::to_string((int)(100.0 * recv_done / std::max<uint64_t>(1, recv_total))) + "%");
            else if (offer_id)
                win->set_overlay("Receive " + fmt_size(offer_total));
            else if (now_s() < sent_until) {
                std::string word;
                { std::lock_guard<std::mutex> lk(note_mu); word = sent_word; }
                win->set_overlay(word);
            }
            else
                win->set_overlay(can(P_FILES) ? "Send files" : "");
            double now = now_s();
            if (now - last < 1.0) continue;
            double dt = now - last;
            uint64_t bytes = ch->bytes_recv, sh = shown;
            double fps = (sh - last_shown) / dt, mbps = (bytes - last_bytes) * 8 / 1e6 / dt;
            last = now; last_bytes = bytes; last_shown = sh;
            Writer p;
            p.f64(now_s());
            send(M_PING, p.b);
            char t[256];
            double r = rtt;
            snprintf(t, sizeof t, "%s  \xC2\xB7  %.0f fps  \xC2\xB7  %s  \xC2\xB7  %.1f Mbit/s%s%s",
                     host_name.c_str(), fps, r >= 0 ? (std::to_string((int)(r * 1000)) + " ms").c_str() : "-", mbps,
                     sas.empty() ? "" : "  \xC2\xB7  verification ", sas.c_str());
            std::string title = t;
            {
                std::lock_guard<std::mutex> lk(note_mu);
                if (now < note_until) title += "  \xC2\xB7  " + note;
            }
            win->set_title(title);
        }
    }
};

}

namespace {

struct Route {
    Endpoint code;
    std::string host;
    int port = 0;
    PeerId person;
    std::shared_ptr<People> people;
    std::shared_ptr<Rendezvous> rv;
    int tries = 0;

    bool find(double seconds, const std::atomic<bool>* cancel) {
        Contact c;
        Endpoint e;
        if (!rv || !people || !people->contact(person, c)) return false;
        auto hub = default_hub();
        if (!rv->find(c, [hub] { return hub->public_endpoint(); }, seconds, cancel, e)) return false;
        code = e;
        return true;
    }
    Link again(const std::atomic<bool>& stop) {
        if (!host.empty()) return Link(Socket::connect_to(host, port, 3000));
        auto hub = default_hub();
        if (tries == 0) {
            hub->refresh();
            if (rv) rv->wake();
        }
        if (tries++ % 2 == 1) find(4, &stop);
        return Link(hub->connect(code, 4500, nullptr, &stop));
    }
};

}

static int show(SecureChannel* ch, const std::string& host_name, const ViewerParams& p, const std::string& sas, const HostInfo& info,
                std::shared_ptr<Route> route, const Status& status);

int run_viewer(const ViewerParams& p, const Status& status) {
    status("status", "Sending the request\xE2\x80\xA6");
    auto route = std::make_shared<Route>();
    route->people = p.people;
    route->rv = p.rendezvous;
    route->person = p.person;
    Person known;
    const bool by_person = p.person.valid() && p.people && p.people->get(p.person, known);
    const bool by_code = !by_person && decode_code(p.target, route->code);
    Link s;
    try {
        if (by_person) {
            if (!route->find(8, p.cancel)) {
                if (p.cancel && *p.cancel) throw NetError("cancelled");
                if (!decode_code(known.code, route->code)) throw NetError("not found");
            }
            s = connect_code(route->code, nullptr, p.cancel);
        } else if (by_code) {
            s = connect_code(route->code, [&] { status("waiting", ""); }, p.cancel);
        } else {
            parse_addr(p.target, DIRECT_PORT, route->host, route->port);
            s = Link(Socket::connect_to(route->host, route->port));
        }
    } catch (YieldError&) {
        status("yield", "");
        return 4;
    } catch (std::exception& e) {
        status("error", by_person ? known.name + " is not answering. Check that hexdesk is open on their PC."
                        : by_code ? std::string("No answer. Check the code, and that hexdesk is open on the other PC.")
                                  : std::string("Can't reach ") + p.target + ": " + e.what());
        return 2;
    }
    status("status", "Waiting for the other person to accept\xE2\x80\xA6");
    s.set_recv_timeout(90000);
    SecureChannel* ch = nullptr;
    std::string host_name, sas;
    HostInfo info;
    try {
        Hello h;
        h.name = p.name.empty() ? session_name() : clean_name(p.name);
        h.caps = CAP_RESUME | (sound_supported() ? CAP_SOUND : 0);
        ch = viewer_handshake(std::move(s), h, host_name, [&](const std::string& code) {
            sas = code;
            status("sas", code);
        }, p.people ? &p.people->me() : nullptr, &info, by_person ? &p.person : nullptr);
        ch->set_recv_timeout(0);
    } catch (AuthError& e) {
        status("refused", e.what());
        return 3;
    } catch (VersionError& e) {
        status("error", e.what());
        return 2;
    } catch (std::exception& e) {
        status("error", std::string("Connection interrupted: ") + e.what());
        return 2;
    }
    if (p.people && info.id.valid()) {
        p.people->met(info.id, host_name, route->host.empty() ? encode_code(route->code) : "");
        route->person = info.id;
    }
    return show(ch, host_name, p, sas, info, route, status);
}

static int show(SecureChannel* ch, const std::string& host_name, const ViewerParams& p, const std::string& sas, const HostInfo& info,
                std::shared_ptr<Route> route, const Status& status) {
    auto vs = std::make_unique<ViewerSession>();
    vs->ch = ch;
    vs->host_name = host_name;
    vs->sas = sas;
    vs->host_caps = info.caps;
    vs->sound_on = p.sound;
    vs->status = status;
    status("connected", vs->host_name);

    ViewerSession* v = vs.get();
    if (info.caps & CAP_RESUME)
        ch->survive(60, [v, route](bool up) { if (up) route->tries = 0; v->link_state(up); },
                    [route](const std::atomic<bool>& stop) { return route->again(stop); });
    ViewerCallbacks cb;
    cb.mouse_move = [v](int x, int y) {
        if (!v->can(P_INPUT)) return;
        Writer w;
        w.u16((uint16_t)x).u16((uint16_t)y);
        v->send(M_MOUSE_MOVE, w.b);
    };
    cb.mouse_button = [v](int b, bool d) {
        if (!v->can(P_INPUT)) return;
        Writer w;
        w.u8((uint8_t)b).u8(d ? 1 : 0);
        if (!d && b == 1) v->left_click = now_s();
        if (!d && b == 3) v->right_click = now_s();
        v->send(M_MOUSE_BTN, w.b);
    };
    cb.wheel = [v](int dx, int dy) {
        if (!v->can(P_INPUT)) return;
        Writer w;
        w.i16((int16_t)std::max(-32000, std::min(32000, dx))).i16((int16_t)std::max(-32000, std::min(32000, dy)));
        v->send(M_WHEEL, w.b);
    };
    cb.key = [v](int sc, bool d) { v->key(sc, d); };
    cb.select_screen = [v](int i) { v->show_screen(i); };
    cb.toggle_sound = [v] {
        v->sound_on = !v->sound_on;
        v->apply_sound();
        v->status("sound", v->sound_on ? "1" : "0");
    };
    cb.shortcut = [v](int a) {
        if (a == 4) { v->show_screen((v->screen + 1) % v->screens); return; }
        v->quality = a == 1 ? Q_SPEED : a == 3 ? Q_BEST : Q_AUTO;
        Writer w;
        w.u8((uint8_t)v->quality);
        v->send(M_QUALITY, w.b);
    };
    cb.overlay_click = [v] {
        uint32_t id = v->offer_id;
        if (id) v->pull(id);
        return id != 0 || v->wanted != 0;
    };
    cb.files_dropped = [v](const std::vector<std::string>& f) { v->start_files(f); };
    cb.focus_lost = [v] {
        v->release_keys();
        v->clip_request_at = now_s();
    };
    cb.closed = [v] { v->running = false; };
    try {
        v->win = ViewerWindow::create("hexdesk - " + v->host_name, cb);
    } catch (std::exception& e) {
        status("error", e.what());
        delete v->ch;
        return 2;
    }
    v->send(M_REFRESH);
    std::thread net([v] { v->net_loop(); });
    std::thread tick([v] { v->tick_loop(); });
    v->win->run();
    v->running = false;
    v->cancel_send = true;
    try { v->ch->send(M_BYE); } catch (...) {}
    v->ch->close();
    net.join();
    tick.join();
    if (v->sender.joinable()) v->sender.join();
    { std::lock_guard<std::mutex> lk(v->sound_mu); v->player.reset(); }
    v->win.reset();
    delete v->ch;
    v->ch = nullptr;
    if (v->gave_up) status("error", "The connection dropped and did not come back.");
    else status("closed", "Session ended");
    return 0;
}

}
