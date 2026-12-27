#include "rendezvous.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>

#include "code.hpp"
#include "udp.hpp"

namespace hexdesk {

namespace {

const size_t MAX_PACKET = 4096;

std::string hex(const uint8_t* p, size_t n) {
    static const char* d = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < n; i++) { s += d[p[i] >> 4]; s += d[p[i] & 15]; }
    return s;
}

Bytes packet(uint8_t head, const Bytes& body) {
    Bytes out{head};
    size_t n = body.size();
    do {
        uint8_t b = (uint8_t)(n % 128);
        n /= 128;
        out.push_back((uint8_t)(b | (n ? 0x80 : 0)));
    } while (n);
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

}

Rendezvous::Brokers Rendezvous::public_brokers() {
    return {{"broker.emqx.io", 1883}, {"test.mosquitto.org", 1883}, {"broker.hivemq.com", 1883}};
}

Rendezvous::Rendezvous(const Brokers& brokers) {
    for (auto& b : brokers) {
        brokers_.push_back(std::make_unique<Broker>());
        brokers_.back()->host = b.first;
        brokers_.back()->port = b.second;
    }
    for (auto& b : brokers_) b->th = std::thread([this, p = b.get()] { loop(*p); });
}

Rendezvous::~Rendezvous() {
    stop_ = true;
    for (auto& b : brokers_) if (b->th.joinable()) b->th.join();
}

Rendezvous::Keys Rendezvous::derive(const Endpoint& code) {
    Writer w;
    w.u32(code.ip).u16(code.port);
    static const char salt[] = "fluiddesk rendezvous v1";
    uint8_t out[48];
    pbkdf2_sha256(std::string(w.b.begin(), w.b.end()), (const uint8_t*)salt, sizeof salt - 1, 50000, out, sizeof out);
    Keys k;
    k.topic = "fluiddesk/1/" + hex(out, 16);
    memcpy(k.key, out + 16, 32);
    return k;
}

void Rendezvous::listen(const Endpoint& me) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (me == me_) return;
        me_ = me;
    }
    Keys k{};
    if (me.valid()) k = derive(me);
    std::lock_guard<std::mutex> lk(mu_);
    if (me_ == me) mine_ = k;
}

void Rendezvous::on_knock(std::function<void(const Endpoint&)> f) {
    std::lock_guard<std::mutex> lk(mu_);
    on_knock_ = std::move(f);
}

bool Rendezvous::online() const {
    for (auto& b : brokers_) if (b->up) return true;
    return false;
}

void Rendezvous::knock(const Endpoint& target, const Endpoint& me) {
    if (!target.valid() || !me.valid()) return;
    Keys k;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (last_target_ == target) k = target_;
    }
    if (k.topic.empty()) {
        k = derive(target);
        std::lock_guard<std::mutex> lk(mu_);
        last_target_ = target;
        target_ = k;
    }
    Writer plain;
    uint8_t noise[8];
    random_bytes(noise, sizeof noise);
    plain.u8(1).u32(me.ip).u16(me.port).raw(noise, sizeof noise);
    publish(k, plain.b);
}

void Rendezvous::publish(const Keys& k, const Bytes& plain) {
    uint8_t nonce[12];
    random_bytes(nonce, sizeof nonce);
    Bytes sealed(plain.size() + 16);
    aead_seal(k.key, nonce, (const uint8_t*)k.topic.data(), k.topic.size(), plain.data(), plain.size(), sealed.data());
    Writer body;
    body.str16(k.topic).raw(nonce, sizeof nonce).raw(sealed.data(), sealed.size());
    Bytes pkt = packet(0x30, body.b);
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& b : brokers_)
        if (b->up && b->outbox.size() < 8) b->outbox.push_back(pkt);
}

static int64_t today() {
    using namespace std::chrono;
    return duration_cast<hours>(system_clock::now().time_since_epoch()).count() / 24;
}

Rendezvous::Keys Rendezvous::contact_keys(const Contact& c, const PeerId& sender, int64_t day) {
    Keys k;
    uint8_t t[16];
    std::string a = "fluiddesk contact v1 topic " + std::to_string(day), b = "fluiddesk contact v1 key";
    hkdf_sha256(c.pair, 32, sender.k, 32, (const uint8_t*)a.data(), a.size(), t, sizeof t);
    hkdf_sha256(c.pair, 32, sender.k, 32, (const uint8_t*)b.data(), b.size(), k.key, 32);
    k.topic = "fluiddesk/1/" + hex(t, 16);
    return k;
}

void Rendezvous::refresh_topics_locked() {
    day_ = today();
    inbox_.clear();
    for (size_t i = 0; i < contacts_.size(); i++)
        for (int d = -1; d <= 1; d++)
            inbox_.push_back({contact_keys(contacts_[i], contacts_[i].them, day_ + d), i});
}

void Rendezvous::set_contacts(const std::vector<Contact>& c) {
    std::lock_guard<std::mutex> lk(mu_);
    contacts_ = c;
    refresh_topics_locked();
}

bool Rendezvous::find(const Contact& who, const std::function<Endpoint()>& me, double seconds, const std::atomic<bool>* cancel, Endpoint& out) {
    uint8_t id[8];
    random_bytes(id, sizeof id);
    const std::string call((const char*)id, sizeof id);
    std::unique_lock<std::mutex> lk(mu_);
    bool known = false;
    for (auto& c : contacts_) known |= c.them == who.them;
    if (!known) { contacts_.push_back(who); refresh_topics_locked(); }
    answers_[call] = Endpoint{};
    double next = 0;
    bool ok = false;
    for (double end = now_s() + seconds; now_s() < end && !stop_ && !(cancel && *cancel);) {
        if (now_s() >= next && online()) {
            next = now_s() + 1.2;
            lk.unlock();
            Endpoint e = me();
            Writer w;
            w.u8(2).u32(e.ip).u16(e.port).raw(id, sizeof id);
            publish(contact_keys(who, who.me, today()), w.b);
            lk.lock();
        }
        cv_.wait_for(lk, std::chrono::milliseconds(100), [&] { return answers_[call].valid(); });
        if (answers_[call].valid()) { out = answers_[call]; ok = true; break; }
    }
    answers_.erase(call);
    return ok;
}

void Rendezvous::received_contact(const Inbox& in, const uint8_t* p, size_t n) {
    if (n < 28 + 15) return;
    Bytes plain(n - 28);
    if (!aead_open(in.k.key, p, (const uint8_t*)in.k.topic.data(), in.k.topic.size(), p + 12, n - 12, plain.data())) return;
    Reader r(plain);
    int type = r.u8();
    Endpoint from;
    from.ip = r.u32();
    from.port = r.u16();
    const std::string call((const char*)r.raw(8), 8);
    if (from.valid() && ((from.ip >> 28) >= 14 || (is_private_ipv4(from.ip) && !allow_local_))) return;
    std::function<void(const Endpoint&)> cb;
    Endpoint me;
    Contact who;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (type == 3) {
            auto it = answers_.find(call);
            if (it != answers_.end() && from.valid()) { it->second = from; cv_.notify_all(); }
            return;
        }
        if (type != 2 || in.contact >= contacts_.size() || !me_.valid()) return;
        double now = now_s();
        recent_.erase(std::remove_if(recent_.begin(), recent_.end(), [&](double t) { return now - t > 60; }), recent_.end());
        if (recent_.size() >= 60) return;
        recent_.push_back(now);
        cb = on_knock_;
        me = me_;
        who = contacts_[in.contact];
    }
    if (cb && from.valid()) cb(from);
    Writer w;
    w.u8(3).u32(me.ip).u16(me.port).raw(call.data(), 8);
    publish(contact_keys(who, who.me, today()), w.b);
}

void Rendezvous::wake() {
    for (auto& b : brokers_) b->check = true;
}

void Rendezvous::received(const std::string& topic, const uint8_t* p, size_t n) {
    Keys k;
    std::function<void(const Endpoint&)> cb;
    Inbox known;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto& i : inbox_) if (i.k.topic == topic) known = i;
    }
    if (!known.k.topic.empty()) { received_contact(known, p, n); return; }
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (topic.empty() || topic != mine_.topic) return;
        k = mine_;
        cb = on_knock_;
    }
    if (n < 12 + 16 + 7) return;
    Bytes plain(n - 28);
    if (!aead_open(k.key, p, (const uint8_t*)topic.data(), topic.size(), p + 12, n - 12, plain.data())) return;
    Reader r(plain);
    if (r.u8() != 1) return;
    Endpoint from;
    from.ip = r.u32();
    from.port = r.u16();
    if (!from.valid() || (from.ip >> 28) >= 14) return;
    if (is_private_ipv4(from.ip) && !allow_local_) return;
    {
        std::lock_guard<std::mutex> lk(mu_);
        double now = now_s();
        recent_.erase(std::remove_if(recent_.begin(), recent_.end(), [&](double t) { return now - t > 60; }), recent_.end());
        if (recent_.size() >= 40) return;
        recent_.push_back(now);
    }
    if (cb) cb(from);
}

void Rendezvous::loop(Broker& b) {
    double wait = 3;
    while (!stop_) {
        double t0 = now_s();
        try { session(b); } catch (...) {}
        b.up = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            b.outbox.clear();
        }
        if (now_s() - t0 > 60) wait = 3;
        for (double end = now_s() + wait; now_s() < end && !stop_;) {
            if (b.check.exchange(false)) { wait = 1; break; }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        wait = std::min(wait * 2, 120.0);
    }
}

void Rendezvous::session(Broker& b) {
    Socket s = Socket::connect_to(b.host, b.port, 5000);
    s.set_recv_timeout(8000);
    uint8_t id[8];
    random_bytes(id, sizeof id);
    Writer c;
    c.str16("MQTT").u8(4).u8(0x02).u16(60).str16("fd" + hex(id, sizeof id));
    Bytes hello = packet(0x10, c.b);
    s.send_all(hello.data(), hello.size());
    std::set<std::string> subscribed;
    uint16_t pid = 1;
    double last_tx = now_s(), last_rx = now_s(), answer_by = 0;
    auto send = [&](const Bytes& p) { s.send_all(p.data(), p.size()); last_tx = now_s(); };
    while (!stop_) {
        if (b.up) {
            std::vector<Bytes> out;
            std::set<std::string> want;
            {
                std::lock_guard<std::mutex> lk(mu_);
                out.swap(b.outbox);
                if (!mine_.topic.empty()) want.insert(mine_.topic);
                if (!contacts_.empty() && day_ != today()) refresh_topics_locked();
                for (auto& i : inbox_) want.insert(i.k.topic);
            }
            if (want != subscribed) {
                auto id = [&] { if (!pid) pid = 1; return pid++; };
                for (auto& t : subscribed) if (!want.count(t)) { Writer w; w.u16(id()).str16(t); send(packet(0xA2, w.b)); }
                for (auto& t : want) if (!subscribed.count(t)) { Writer w; w.u16(id()).str16(t).u8(0); send(packet(0x82, w.b)); }
                subscribed = want;
            }
            if (b.check.exchange(false)) { send(packet(0xC0, {})); answer_by = now_s() + 3; }
            for (auto& p : out) send(p);
            if (now_s() - last_tx > 25) send(packet(0xC0, {}));
        }
        if (now_s() - last_rx > 70 || (answer_by && now_s() > answer_by)) return;
        if (!s.wait_readable(150)) continue;
        uint8_t head, x;
        s.recv_all(&head, 1);
        size_t len = 0;
        for (int shift = 0;; shift += 7) {
            if (shift > 21) return;
            s.recv_all(&x, 1);
            len |= (size_t)(x & 127) << shift;
            if (!(x & 128)) break;
        }
        if (len > MAX_PACKET) return;
        Bytes body(len);
        if (len) s.recv_all(body.data(), len);
        last_rx = now_s();
        answer_by = 0;
        uint8_t type = head >> 4;
        if (type == 2) {
            if (body.size() < 2 || body[1] != 0) return;
            b.up = true;
        } else if (type == 3 && !(head & 0x07)) {
            Reader r(body);
            std::string topic = r.str16();
            size_t left = r.left();
            received(topic, r.raw(left), left);
        }
    }
}

void attach_rendezvous(const std::shared_ptr<UdpHub>& hub, const std::shared_ptr<Rendezvous>& rv) {
    std::weak_ptr<UdpHub> wh = hub;
    std::weak_ptr<Rendezvous> wr = rv;
    hub->set_knocker([wh, wr](const Endpoint& target) {
        auto h = wh.lock();
        auto r = wr.lock();
        if (h && r) r->knock(target, h->public_endpoint());
    });
    rv->on_knock([wh](const Endpoint& from) {
        if (auto h = wh.lock()) h->punch(from, 20);
    });
}

}
