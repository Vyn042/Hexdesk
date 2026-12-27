#include "host.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "files.hpp"
#include "transfer.hpp"
#include "udp.hpp"
#include "platform.hpp"
#include "sound.hpp"
#include "codec.hpp"

namespace hexdesk {

static std::string items_text(size_t n) { return std::to_string(n) + (n == 1 ? " item" : " items"); }

class Session : public std::enable_shared_from_this<Session> {
public:
    Session(SecureChannel* c, Hello h, std::string p, HostServer::Notify n, int granted, bool paste, std::string me)
        : ch(c), hello(std::move(h)), peer(std::move(p)), my_name(std::move(me)), notify(std::move(n)), perms(granted & P_ALL), autopaste(paste),
          ask_windows((granted & P_ADMIN) != 0), rx(received_dir()) {
        base_q = hello.quality == Q_SPEED ? 2 : 0;
        quality = hello.quality;
    }
    ~Session() { delete ch; }

    void stop() {
        running = false;
        try { ch->send(M_BYE); } catch (...) {}
        ch->close();
    }

    static constexpr double WAIT_BACK = 60;
    bool owns(const SecureChannel& fresh, const Bytes& ask) const { return ch->is_mine(fresh, ask); }
    bool resume(std::unique_ptr<SecureChannel> fresh, const Bytes& ask) { return ch->resume(std::move(fresh), ask); }
    bool waiting_for(const PeerId& id) const { return !ch->up() && id.valid() && id == hello.id; }
    void link_state(bool up) {
        if (!up) {
            {
                std::lock_guard<std::mutex> lk(act_mu);
                if (inj) inj->release_all();
                if (pointer) pointer->remote_hide();
                mouse_x = mouse_y = -1;
            }
            notify("lost", hello.name);
            return;
        }
        {
            std::lock_guard<std::mutex> lk(ack_mu);
            acked_id = sent_id;
            send_times.clear();
            rtts.clear();
        }
        need_full = true;
        resend_pointer = true;
        resend_state = true;
        notify("back", hello.name);
    }

    void ask_admin() {
        std::lock_guard<std::mutex> lk(admin_mu);
        if (admin_busy) return;
        if (!running || admin_on) { notify("admin", admin_state()); return; }
        if (admin_thread.joinable()) admin_thread.join();
        admin_busy = true;
        admin_thread = std::thread([this] {
            Hands h;
            std::string err;
            const bool ok = admin_hands(shown_rect(), my_name, hello.name, running, [this] { stop_soon = true; }, h, err);
            if (ok && running) take_hands(std::move(h), true);
            admin_busy = false;
            if (!running) return;
            if (!err.empty()) notify("warn", err);
            notify("admin", admin_state());
        });
    }

    void run() {
        std::unique_ptr<Capturer> cap;
        try {
            screens = list_screens();
            cap = Capturer::create(screens.at(0), secure_desktop());
            shown = cap->rect();
            auto injector = Injector::create(shown);
            auto two = SharedPointer::create(my_name, hello.name, [this] { stop(); });
            std::lock_guard<std::mutex> lk(act_mu);
            inj = std::move(injector);
            pointer = std::shared_ptr<SharedPointer>(std::move(two));
            if (pointer) pointer->allow_remote(allowed(P_INPUT));
        } catch (std::exception& e) {
            notify("warn", std::string("The screen can't be captured: ") + e.what());
            try { ch->send(M_BYE); } catch (...) {}
            return;
        }
        first_seq = clipboard_sequence();
        clip_seq = first_seq.load();
        send_perms();
        try {
            Writer w;
            w.str16(cap->name()).u16((uint16_t)cap->rect().w).u16((uint16_t)cap->rect().h);
            ch->send(M_INFO, w.b);
            send_screens();
        } catch (...) {
            return;
        }
        std::thread rt([this] { recv_loop(); });
        std::thread ct([this] { cursor_loop(); });
        try {
            video_loop(cap);
        } catch (...) {
        }
        running = false;
        ch->close();
        rt.join();
        ct.join();
        if (out_thread.joinable()) out_thread.join();
        rx.abort();
        update_sound();
        let_go();
    }

    void settle() {
        std::lock_guard<std::mutex> lk(admin_mu);
        if (admin_thread.joinable()) admin_thread.join();
        let_go();
    }

    std::atomic<bool> running{true};
    std::string viewer_name() const { return hello.name; }

private:
    SecureChannel* ch;
    Hello hello;
    std::string peer, my_name;
    HostServer::Notify notify;
    const int perms;
    bool autopaste;
    bool ask_windows;
    std::mutex act_mu;
    std::unique_ptr<Injector> inj;
    std::shared_ptr<SharedPointer> pointer;
    std::shared_ptr<SharedPointer> get_pointer() { std::lock_guard<std::mutex> lk(act_mu); return pointer; }
    void let_go() {
        std::shared_ptr<SharedPointer> done;
        std::lock_guard<std::mutex> lk(act_mu);
        eyes.reset();
        if (inj) inj->release_all();
        done = std::move(pointer);
    }

    std::mutex admin_mu;
    std::thread admin_thread;
    std::atomic<bool> admin_on{false}, admin_busy{false}, stop_soon{false};
    Hands local_hands() {
        Hands h;
        h.inj = Injector::create(shown_rect());
        h.pointer = SharedPointer::create(my_name, hello.name, [this] { stop(); });
        return h;
    }
    std::shared_ptr<SecureView> eyes;
    std::atomic<bool> has_eyes{false};
    std::atomic<bool> seeing_secure{false};
    std::shared_ptr<SecureView> secure_view() {
        std::lock_guard<std::mutex> lk(act_mu);
        return eyes && !eyes->lost() ? eyes : nullptr;
    }
    std::string admin_state() { return !admin_on ? "0" : secure_view() ? "2" : "1"; }
    void take_hands(Hands h, bool admin) {
        std::shared_ptr<SharedPointer> old;
        std::unique_ptr<Injector> old_inj;
        std::shared_ptr<SecureView> old_eyes;
        {
            std::lock_guard<std::mutex> lk(act_mu);
            if (inj) inj->release_all();
            old = std::move(pointer);
            old_inj = std::move(inj);
            inj = std::move(h.inj);
            inj->set_screen(shown_rect());
            old_eyes = std::move(eyes);
            eyes = std::move(h.secure);
            has_eyes = eyes != nullptr;
            mouse_x = mouse_y = -1;
            admin_on = admin;
        }
        old.reset();
        old_inj.reset();
        std::lock_guard<std::mutex> lk(act_mu);
        pointer = std::shared_ptr<SharedPointer>(std::move(h.pointer));
        if (pointer) pointer->allow_remote(allowed(P_INPUT));
    }
    bool forbidden_window() const {
        static const bool self = process_is_admin();
        return self && !admin_on && input_hold() == HOLD_ADMIN;
    }

    std::mutex sound_mu;
    std::unique_ptr<SoundCapture> sound;
    std::atomic<bool> want_sound{false}, roomy{false};
    void update_sound() {
        std::lock_guard<std::mutex> lk(sound_mu);
        const bool on = running && want_sound && allowed(P_SOUND);
        if (on && !sound)
            sound = SoundCapture::start([this](const int16_t* pcm) {
                if (!running || !ch->up()) return;
                try { ch->send(M_SOUND, sound_pack(pcm, SOUND_FRAME, roomy)); } catch (...) {}
            });
        else if (!on) sound.reset();
    }
    int mouse_x = -1, mouse_y = -1;

    std::vector<Rect> screens;
    int screen = 0;
    std::atomic<int> want_screen{-1};
    std::atomic<bool> resend_pointer{false}, resend_state{false};
    std::mutex shown_mu;
    Rect shown;
    Rect shown_rect() { std::lock_guard<std::mutex> lk(shown_mu); return shown; }

    void send_screens() {
        uint8_t b[2] = {(uint8_t)std::min<size_t>(screens.size(), 255), (uint8_t)screen};
        ch->send(M_SCREENS, b, 2);
    }
    bool follow_screens(std::unique_ptr<Capturer>& cap, double& checked) {
        int want = want_screen.exchange(-1);
        double now = now_s();
        if (want < 0 && now - checked < 1.0) return false;
        checked = now;
        std::vector<Rect> list = list_screens();
        if (list.empty()) return false;
        const bool changed = !(list == screens);
        const Rect cur = shown_rect();
        int next = want;
        if (next < 0 || next >= (int)list.size()) {
            next = screen < (int)list.size() ? screen : 0;
            for (size_t i = 0; i < list.size(); i++) if (list[i] == cur) next = (int)i;
        }
        screens = list;
        screen = next;
        if (changed || want >= 0) {
            send_screens();
            resend_pointer = true;
        }
        if (list[next] == cur) return false;
        cap.reset();
        cap = Capturer::create(list[next], secure_desktop());
        { std::lock_guard<std::mutex> lk(shown_mu); shown = list[next]; }
        std::lock_guard<std::mutex> lk(act_mu);
        inj->set_screen(list[next]);
        mouse_x = mouse_y = -1;
        if (pointer) pointer->remote_hide();
        return true;
    }

    void mouse_move(int x, int y) {
        if (x == mouse_x && y == mouse_y) return;
        mouse_x = x;
        mouse_y = y;
        if (pointer) {
            Rect r = shown_rect();
            int px = r.x + (int)std::lround(x * (r.w - 1) / 65535.0), py = r.y + (int)std::lround(y * (r.h - 1) / 65535.0);
            if (pointer->remote_move(px, py) == Turns::REFUSED) return;
        }
        inj->move(x, y);
    }
    bool my_turn(Turns::Result r) {
        if (r == Turns::TOOK && mouse_x >= 0) inj->move(mouse_x, mouse_y);
        return r != Turns::REFUSED;
    }
    FileReceiver rx;
    uint32_t cur_tid = 0;

    void send_perms() {
        uint8_t b = (uint8_t)perms;
        try { ch->send(M_PERMS, &b, 1); } catch (...) {}
    }
    bool allowed(int p) const { return (perms & p) != 0; }

    std::mutex ack_mu;
    uint32_t sent_id = 0, acked_id = 0;
    std::vector<std::pair<uint32_t, double>> send_times;
    std::vector<double> rtts;
    double min_rtt = 0.02;
    std::atomic<bool> need_full{true};
    std::atomic<int> base_q{0}, quality{Q_AUTO};
    std::string last_clip;
    std::mutex clip_mu;

    void video_loop(std::unique_ptr<Capturer>& cap) {
        ScreenEncoder enc;
        int calm = 0;
        Frame frame;
        Bytes payload;
        bool have = false;
        int screen_before = 0;
        int q = base_q;
        const double began = now_s();
        double last_change = began, stat_t = began, min_rtt_reset = began, screens_t = began;
        int slots = 0, throttled = 0, frames = 0;
        uint64_t last_bytes = ch->bytes_sent;
        const int fps = 60;
        const double interval = 1.0 / fps;
        while (running) {
            const double t0 = now_s();
            if (!ch->up()) {
                stat_t = now_s();
                slots = throttled = frames = 0;
                last_bytes = ch->bytes_sent;
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
                continue;
            }
            if (ask_windows && (sent_id || now_s() - began > 3)) {
                ask_windows = false;
                ask_admin();
            }
            auto eyes = has_eyes && secure_desktop() ? secure_view() : nullptr;
            if (seeing_secure != (eyes != nullptr)) {
                seeing_secure = eyes != nullptr;
                have = false;
                need_full = true;
                resend_pointer = true;
                if (eyes) {
                    screen_before = screen;
                    if (screen) want_screen = 0;
                } else if (screen_before && !screen) want_screen = screen_before;
            }
            if (follow_screens(cap, screens_t)) {
                have = false;
                need_full = true;
            }
            int limit;
            uint32_t inflight;
            {
                std::lock_guard<std::mutex> lk(ack_mu);
                inflight = sent_id - acked_id;
                limit = std::max(3, (int)std::ceil(min_rtt * fps) + 2);
            }
            slots++;
            if ((int)inflight >= limit) {
                throttled++;
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                continue;
            }
            int r = eyes ? eyes->grab(frame) : cap->grab(frame, (int)(interval * 1000));
            if (r < 0) { std::this_thread::sleep_for(std::chrono::milliseconds(100)); continue; }
            bool got = false;
            int qq = std::max((int)base_q, q);
            if (quality == Q_BEST) qq = std::min(qq, 1);
            if (r == 1 || (have && need_full)) {
                have = true;
                bool full = need_full.exchange(false);
                got = enc.encode(frame, qq, full, false, payload);
                if (got) last_change = now_s();
            } else if (have && enc.has_lossy() && now_s() - last_change > 0.15) {
                got = enc.encode(frame, 0, false, true, payload);
            }
            if (got) {
                uint32_t fid;
                {
                    std::lock_guard<std::mutex> lk(ack_mu);
                    fid = ++sent_id;
                    send_times.push_back({fid, now_s()});
                }
                Writer w;
                w.u32(fid);
                w.raw(payload.data(), payload.size());
                ch->send(M_VIDEO, w.b);
                frames++;
            }
            const double tn = now_s();
            if (tn - stat_t >= 1.0) {
                double avg = min_rtt;
                {
                    std::lock_guard<std::mutex> lk(ack_mu);
                    if (!rtts.empty()) {
                        avg = 0;
                        for (double x : rtts) avg += x;
                        avg /= rtts.size();
                    }
                    rtts.clear();
                }
                double qdelay = avg - min_rtt, ratio = (double)throttled / std::max(1, slots);
                int qmax = quality == Q_BEST ? 1 : 4;
                if ((qdelay > 0.06 || ratio > 0.2) && q < qmax) q++;
                else if (qdelay < 0.02 && ratio < 0.02 && q > base_q) q--;
                calm = qdelay < 0.02 && ratio < 0.02 && q == 0 ? calm + 1 : 0;
                roomy = calm >= 5;
                uint64_t sent = ch->bytes_sent - last_bytes;
                last_bytes = ch->bytes_sent;
                char b[96];
                snprintf(b, sizeof b, "%.0f fps, %.1f Mbit/s", frames / (tn - stat_t), sent * 8 / 1e6 / (tn - stat_t));
                notify("stats", b);
                stat_t = tn; slots = throttled = frames = 0;
                if (tn - min_rtt_reset > 10) { std::lock_guard<std::mutex> lk(ack_mu); min_rtt = avg; min_rtt_reset = tn; }
            }
            if (r != 1) continue;
            double spare = interval - (now_s() - t0);
            if (spare > 0.001 && (eyes || strcmp(cap->name(), "DXGI") != 0))
                std::this_thread::sleep_for(std::chrono::microseconds((int)(spare * 1e6)));
        }
    }

    void cursor_loop() {
        int last = -1, last_hold = 0;
        Bytes sent;
        for (int n = 0; running; n++) {
            if (stop_soon) { stop(); break; }
            try {
                auto pointer = get_pointer();
                if (admin_on && n % 30 == 0) {
                    bool lost;
                    { std::lock_guard<std::mutex> lk(act_mu); lost = admin_hands_lost(inj.get()); }
                    if (lost && !admin_busy) {
                        pointer.reset();
                        take_hands(local_hands(), false);
                        notify("admin", "0");
                        continue;
                    }
                }
                if (resend_state.exchange(false)) { last = -1; last_hold = -1; }
                if (n % 15 == 0) {
                    int hold = input_hold();
                    if (hold == HOLD_ADMIN && admin_on) hold = HOLD_NONE;
                    if (hold == HOLD_SECURE && secure_view()) hold = HOLD_NONE;
                    if (hold != last_hold) {
                        uint8_t b = (uint8_t)hold;
                        ch->send(M_HOLD, &b, 1);
                        last_hold = hold;
                        notify("hold", std::to_string(hold));
                    }
                }
                if (pointer) {
                    int x, y;
                    bool busy;
                    pointer->local(x, y, busy);
                    Rect r = shown_rect();
                    bool here = r.contains(x, y) && !seeing_secure;
                    Writer w;
                    w.u8((uint8_t)((here ? PC_VISIBLE : 0) | (busy ? PC_BUSY : 0)));
                    w.u16((uint16_t)(here && r.w > 1 ? (x - r.x) * 65535ll / (r.w - 1) : 0));
                    w.u16((uint16_t)(here && r.h > 1 ? (y - r.y) * 65535ll / (r.h - 1) : 0));
                    if (resend_pointer.exchange(false) || w.b != sent) { ch->send(M_PEER_CURSOR, w.b); sent = w.b; }
                }
                if (n % 3 == 0) {
                    int s = seeing_secure || (pointer && !pointer->remote_has_it()) ? 0 : cursor_shape();
                    if (s != last) {
                        uint8_t b = (uint8_t)s;
                        ch->send(M_CURSOR, &b, 1);
                        last = s;
                    }
                    watch_clipboard();
                }
            } catch (...) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
        }
    }

    std::mutex seq_mu;
    std::atomic<uint32_t> clip_seq{0}, first_seq{0};
    std::atomic<double> remote_action{0}, copy_key_at{0};
    bool remote_ctrl = false;
    std::mutex out_mu;
    std::vector<SendEntry> out_list;
    uint64_t out_total = 0;
    uint32_t out_id = 0, next_out = 1;
    std::thread out_thread;
    std::atomic<bool> out_busy{false}, cancel_out{false};

    void watch_clipboard() {
        double now = now_s();
        std::unique_lock<std::mutex> lq(seq_mu);
        uint32_t seq = clipboard_sequence();
        bool copied;
        if (seq) {
            copied = seq != clip_seq.load() && now - remote_action < 2.0;
            clip_seq = seq;
        } else {
            double k = copy_key_at;
            copied = k > 0 && now - k > 0.3;
            if (copied) copy_key_at = 0;
        }
        lq.unlock();
        if (!copied || !allowed(P_FILES) || !allowed(P_INPUT) || out_busy) return;
        std::vector<std::string> paths;
        if (!clipboard_get_files(paths)) return;
        std::vector<SendEntry> list;
        uint64_t total = 0;
        std::string err;
        if (!collect_files(paths, list, total, err)) return;
        Writer w;
        {
            std::lock_guard<std::mutex> lk(out_mu);
            out_list = std::move(list);
            out_total = total;
            out_id = FROM_HOST | next_out++;
            w.u32(out_id).u32((uint32_t)out_list.size()).u64(total);
        }
        try { ch->send(M_FILE_OFFER, w.b); } catch (...) {}
    }

    void start_out(uint32_t id) {
        if (out_busy || !allowed(P_FILES)) return;
        std::vector<SendEntry> list;
        uint64_t total;
        {
            std::lock_guard<std::mutex> lk(out_mu);
            if (!id || id != out_id) return;
            out_id = 0;
            list = std::move(out_list);
            total = out_total;
        }
        if (out_thread.joinable()) out_thread.join();
        out_busy = true;
        cancel_out = false;
        notify("files", hello.name + " is copying " + items_text(list.size()) + " from this PC (" + fmt_size(total) + ")");
        out_thread = std::thread([this, id, total, list = std::move(list)] {
            try {
                send_entries(*ch, id, list, total, [this] { return !running || cancel_out; });
            } catch (...) {
            }
            out_busy = false;
        });
    }

    void file_status(uint32_t id, bool ok, const std::string& text) {
        Writer w;
        w.u32(id).u8(ok ? 0 : 1).str16(text.substr(0, 1000));
        try { ch->send(M_FILE_STATUS, w.b); } catch (...) {}
    }

    void recv_loop() {
        Bytes b;
        try {
            while (running) {
                uint8_t t = ch->recv(b);
                Reader r(b);
                switch (t) {
                    case M_ACK: {
                        uint32_t fid = r.u32();
                        double now = now_s();
                        std::lock_guard<std::mutex> lk(ack_mu);
                        if (fid > acked_id && fid <= sent_id) acked_id = fid;
                        while (!send_times.empty() && send_times.front().first <= fid) {
                            if (send_times.front().first == fid) {
                                double rtt = now - send_times.front().second;
                                rtts.push_back(rtt);
                                if (rtt < min_rtt) min_rtt = rtt;
                            }
                            send_times.erase(send_times.begin());
                        }
                        break;
                    }
                    case M_MOUSE_MOVE: {
                        int x = r.u16(), y = r.u16();
                        std::lock_guard<std::mutex> lk(act_mu);
                        if (allowed(P_INPUT)) mouse_move(x, y);
                        break;
                    }
                    case M_MOUSE_BTN: {
                        int bt = r.u8();
                        bool down = r.u8() != 0;
                        std::lock_guard<std::mutex> lk(act_mu);
                        if (down && forbidden_window()) break;
                        if (!allowed(P_INPUT) || (pointer && !my_turn(pointer->remote_button(bt, down)))) break;
                        inj->button(bt, down);
                        if (!down) remote_action = now_s();
                        break;
                    }
                    case M_WHEEL: {
                        int dx = r.i16(), dy = r.i16();
                        std::lock_guard<std::mutex> lk(act_mu);
                        if (allowed(P_INPUT) && !forbidden_window() && (!pointer || my_turn(pointer->remote_wheel()))) inj->wheel(dx, dy);
                        break;
                    }
                    case M_KEY: {
                        int sc = r.u16();
                        bool down = r.u8() != 0;
                        std::lock_guard<std::mutex> lk(act_mu);
                        if (!allowed(P_INPUT) || (down && forbidden_window())) break;
                        inj->key(sc, down);
                        if (sc == 0x1D || sc == 0xE01D) remote_ctrl = down;
                        if (down && remote_ctrl && (sc == 0x2E || sc == 0x2D)) {
                            remote_action = now_s();
                            copy_key_at = now_s();
                        }
                        break;
                    }
                    case M_PING: ch->send(M_PONG, b); break;
                    case M_REFRESH: need_full = true; break;
                    case M_SCREEN: want_screen = r.u8(); break;
                    case M_SOUND_ON: want_sound = r.u8() != 0; update_sound(); break;
                    case M_QUALITY: {
                        int qn = r.u8() % 3;
                        quality = qn;
                        base_q = qn == Q_SPEED ? 2 : 0;
                        need_full = true;
                        break;
                    }
                    case M_CLIP_TEXT: {
                        if (!allowed(P_CLIPBOARD)) break;
                        std::string s((const char*)b.data(), b.size());
                        { std::lock_guard<std::mutex> lk(clip_mu); last_clip = s; }
                        std::lock_guard<std::mutex> lq(seq_mu);
                        clipboard_set_text(s);
                        clip_seq = clipboard_sequence();
                        break;
                    }
                    case M_CLIP_REQUEST: {
                        if (!allowed(P_CLIPBOARD)) break;
                        uint32_t seq = clipboard_sequence();
                        if (seq && seq == first_seq) break;
                        std::string s;
                        if (clipboard_get_text(s) && !s.empty() && s.size() < (8u << 20)) {
                            std::lock_guard<std::mutex> lk(clip_mu);
                            if (s != last_clip) {
                                last_clip = s;
                                ch->send(M_CLIP_TEXT, (const uint8_t*)s.data(), s.size());
                            }
                        }
                        break;
                    }
                    case M_FILE_BEGIN: {
                        uint32_t id = r.u32(), count = r.u32();
                        uint64_t total = r.u64();
                        std::string err;
                        std::lock_guard<std::mutex> lk(act_mu);
                        cur_tid = id;
                        if (!allowed(P_FILES)) file_status(id, false, "This PC does not accept files.");
                        else if (!rx.begin(id, count, total, err)) file_status(id, false, err);
                        else notify("files", "Receiving " + items_text(count) + ", " + fmt_size(total) + "\xE2\x80\xA6");
                        break;
                    }
                    case M_FILE_ENTRY: case M_FILE_DATA: case M_FILE_END: {
                        std::vector<std::string> items;
                        std::string err;
                        std::lock_guard<std::mutex> lk(act_mu);
                        std::string root = rx.root();
                        Rx res = receive_file_message(rx, t, b, items, err);
                        if (res == Rx::failed) file_status(cur_tid, false, err);
                        if (res != Rx::finished) break;
                        if (autopaste && allowed(P_INPUT) && !secure_desktop()) {
                            {
                                std::lock_guard<std::mutex> lq(seq_mu);
                                clipboard_set_files(items);
                                clip_seq = clipboard_sequence();
                            }
                            inj->paste();
                            file_status(cur_tid, true, items_text(items.size()) + " pasted");
                        } else {
                            file_status(cur_tid, true, items_text(items.size()) + " received");
                        }
                        notify("files", "Files received in " + root);
                        break;
                    }
                    case M_FILE_CANCEL: {
                        if (r.u32() & FROM_HOST) { cancel_out = true; break; }
                        std::lock_guard<std::mutex> lk(act_mu);
                        rx.abort();
                        break;
                    }
                    case M_FILE_PULL: start_out(r.u32()); break;
                    case M_BYE: running = false; break;
                }
            }
        } catch (...) {
        }
        running = false;
        ch->close();
    }
};

HostServer::HostServer(Config& c, Notify n, bool aa, int p, bool lo)
    : cfg(c), notify(std::move(n)), auto_accept(aa), port(p), loopback(lo) {}

HostServer::~HostServer() {
    running = false;
    std::unique_lock<std::mutex> lk(tasks->mu);
    tasks->closed = true;
    while (tasks->active > 0) {
        lk.unlock();
        disconnect();
        lk.lock();
        tasks->cv.wait_for(lk, std::chrono::milliseconds(200), [&] { return tasks->active == 0; });
    }
}

void HostServer::start() {
    if (!tasks->enter()) return;
    std::thread([this, t = tasks] { listen_loop(); t->leave(); }).detach();
}

void HostServer::attach_udp(std::shared_ptr<UdpHub> hub) {
    hub->set_listener([this, t = tasks](std::shared_ptr<RudpConn> c) {
        if (!t->enter()) { c->close(); return; }
        try { handle(Link(c), c->peer().str()); } catch (...) {}
        t->leave();
    });
}

void HostServer::disconnect() {
    std::shared_ptr<Session> s;
    { std::lock_guard<std::mutex> lk(mu); s = session; }
    if (s) s->stop();
}

bool HostServer::busy() const { std::lock_guard<std::mutex> lk(mu); return session && session->running; }

int HostServer::default_perms() const {
    return (cfg.get("perm_input", "1") == "1" ? P_INPUT : 0) | (cfg.get("perm_clip", "1") == "1" ? P_CLIPBOARD : 0) |
           (cfg.get("perm_files", "1") == "1" ? P_FILES : 0) |
           (sound_supported() && cfg.get("perm_sound", "1") == "1" ? P_SOUND : 0);
}

void HostServer::ask_session_admin() {
    std::shared_ptr<Session> s;
    { std::lock_guard<std::mutex> lk(mu); s = session; }
    if (s && s->running) s->ask_admin();
}

static uint32_t ip_of(const std::string& peer) {
    unsigned a = 0, b = 0, c = 0, d = 0;
    if (sscanf(peer.c_str(), "%u.%u.%u.%u", &a, &b, &c, &d) != 4) return 0;
    return a << 24 | b << 16 | c << 8 | d;
}

std::shared_ptr<void> HostServer::Door::enter(const std::shared_ptr<Door>& door, uint32_t ip) {
    std::lock_guard<std::mutex> lk(door->mu);
    if (door->in.size() >= STRANGERS || door->in.count(ip) >= STRANGERS_EACH) return nullptr;
    door->in.insert(ip);
    return std::shared_ptr<void>(door.get(), [door, ip](void*) {
        std::lock_guard<std::mutex> lk(door->mu);
        door->in.erase(door->in.find(ip));
    });
}

void HostServer::listen_loop() {
    Socket srv;
    try {
        srv = Socket::listen_on(port, loopback);
    } catch (std::exception&) {
        notify("port", "Port " + std::to_string(port) + " is already in use: no connection by IP address.");
        return;
    }
    while (running) {
        std::string peer;
        if (!srv.wait_readable(200)) continue;
        try {
            Link c(srv.accept(&peer));
            c.seat = Door::enter(door, ip_of(peer));
            if (!c.seat) continue;
            if (!tasks->enter()) break;
            std::thread([this, peer, t = tasks](Link s) {
                try { handle(std::move(s), peer); } catch (...) {}
                t->leave();
            }, std::move(c)).detach();
        } catch (...) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }
}

void HostServer::handle(Link s, std::string peer) {
    uint32_t ip = ip_of(peer);
    double now = now_s();
    bool ignored = false;
    {
        std::lock_guard<std::mutex> lk(mu);
        size_t mine = 0, all = 0;
        for (auto it = refusals.begin(); it != refusals.end();) {
            auto& r = it->second;
            r.erase(std::remove_if(r.begin(), r.end(), [&](double t) { return now - t >= 600; }), r.end());
            if (it->first == ip) mine = r.size();
            all += r.size();
            it = r.empty() ? refusals.erase(it) : std::next(it);
        }
        ignored = mine >= 3 || all >= 8;
        if (ignored && !session) return;
    }
    s.set_deadline(now + STRANGER_TIME);
    Hello hello;
    std::string sas;
    Bytes ask;
    SecureChannel* ch = nullptr;
    try {
        ch = host_handshake(std::move(s), hello, sas, &ask);
    } catch (...) {
        return;
    }
    ch->link()->set_deadline(0);
    if (!ask.empty()) {
        std::unique_ptr<SecureChannel> fresh(ch);
        std::shared_ptr<Session> cur;
        { std::lock_guard<std::mutex> lk(mu); cur = session; }
        if (cur && cur->running && cur->owns(*fresh, ask)) cur->resume(std::move(fresh), ask);
        else try { fresh->send(M_REJECT); } catch (...) {}
        return;
    }
    if (ignored) { delete ch; return; }
    {
        std::shared_ptr<Session> cur;
        { std::lock_guard<std::mutex> lk(mu); cur = session; }
        if (cur && cur->waiting_for(hello.id)) {
            cur->stop();
            for (int i = 0; i < 60 && busy(); i++) std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }
    auto reject = [&](const std::string& why) {
        try { ch->send(M_REJECT, (const uint8_t*)why.data(), why.size()); } catch (...) {}
        delete ch;
    };
    if (busy()) { reject("This PC is already in a session."); return; }
    const int perms = default_perms() | (full_access ? P_ADMIN : 0);
    if (!auto_accept) {
        bool other;
        { std::lock_guard<std::mutex> lk(mu); other = asking; asking = true; }
        if (other) { reject("Another request is already waiting."); return; }
        Person known;
        const bool met = people && people->get(hello.id, known);
        bool ok = false, gone = false;
        try { reveal_code(*ch); } catch (std::exception&) { gone = true; }
        if (!gone) ok = ask_permissions("hexdesk", hello.name + "\n" + peer + "\n" + sas + (met ? "\naccepted before" : ""), perms);
        {
            std::lock_guard<std::mutex> lk(mu);
            asking = false;
            if (!ok && !gone) refusals[ip].push_back(now_s());
        }
        if (gone) { delete ch; return; }
        if (!ok) {
            notify("refused", hello.name);
            reject("The other person declined.");
            return;
        }
    }
    std::shared_ptr<Session> sess;
    {
        std::lock_guard<std::mutex> lk(mu);
        if (!(session && session->running)) {
            sess = std::make_shared<Session>(ch, hello, peer, notify, perms, cfg.get("autopaste", "1") == "1",
                                             display_name(cfg));
            session = sess;
        }
    }
    if (!sess) { reject("This PC is already in a session."); return; }
    try {
        const uint32_t caps = CAP_RESUME | (sound_supported() ? CAP_SOUND : 0);
        ch->set_recv_timeout(0);
        send_auth_ok(*ch, display_name(cfg), caps, people ? &people->me() : nullptr);
        if (hello.caps & CAP_RESUME) ch->survive(Session::WAIT_BACK, [p = sess.get()](bool up) { p->link_state(up); });
    } catch (...) {
        std::lock_guard<std::mutex> lk(mu);
        session.reset();
        return;
    }
    if (people) people->met(hello.id, hello.name, "");
    notify("session", hello.name + " (" + peer + ")");
    try {
        sess->run();
    } catch (...) {
    }
    {
        std::lock_guard<std::mutex> lk(mu);
        if (session == sess) session.reset();
    }
    notify("session_end", hello.name);
    sess->settle();
}

}
