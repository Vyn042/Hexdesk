#include "udp.hpp"

#include "nat.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

#ifdef _WIN32
#include <mstcpip.h>
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
#define CLOSESOCK closesocket
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#define CLOSESOCK ::close
#endif

namespace hexdesk {

namespace {

const uint8_t MAGIC[4] = {'F', 'D', 'U', '1'};
enum : uint8_t { T_PUNCH = 1, T_SYN = 2, T_SYNACK = 3, T_DATA = 4, T_ACK = 5, T_FIN = 6, T_YIELD = 7 };
const size_t MSS = 1160;
const size_t SEND_BUFFER = 4u << 20;
const size_t RECV_BUFFER = 16u << 20;
const size_t STRANGER_BUFFER = 64u << 10;

uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

Bytes header(uint8_t type, uint32_t id) {
    Writer w;
    w.raw(MAGIC, 4).u8(type).u32(id);
    return w.b;
}

sockaddr_in to_sa(const Endpoint& e) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(e.port);
    a.sin_addr.s_addr = htonl(e.ip);
    return a;
}

double rand01() {
    uint32_t r;
    random_bytes(&r, 4);
    return r / 4294967296.0;
}

}

void Link::send_all(const void* p, size_t n) { if (udp) udp->send_all(p, n); else tcp.send_all(p, n); }
void Link::recv_all(void* p, size_t n) {
    auto get = [&](void* to, size_t k) { if (udp) udp->recv_all(to, k); else tcp.recv_all(to, k); };
    if (!deadline_) { get(p, n); return; }
    for (size_t i = 0; i < n; i++) {
        const double left = deadline_ - now_s();
        if (left <= 0 || !wait_readable((int)(left * 1000) + 1)) throw NetError("timed out");
        get((uint8_t*)p + i, 1);
    }
}
void Link::set_recv_timeout(int ms) { if (udp) udp->set_recv_timeout(ms); else tcp.set_recv_timeout(ms); }
bool Link::wait_readable(int ms) { return udp ? udp->wait_readable(ms) : tcp.wait_readable(ms); }
size_t Link::backlog() const { return udp ? udp->backlog() : 0; }
double Link::rtt() const { return udp ? udp->rtt() : 0; }
double Link::queue_delay() const { return udp ? udp->queue_delay() : 0; }
void Link::set_patience(double s) { if (udp) udp->set_patience(s); }
std::string Link::peer() const { return udp ? udp->peer().str() : ""; }
void Link::shutdown_both() { if (udp) udp->close(); else tcp.shutdown_both(); }
void Link::trust() { seat.reset(); if (udp) udp->trust(); }
Link::~Link() { if (udp) udp->close(); }

UdpSock::~UdpSock() { if (s != HD_BAD_SOCK) CLOSESOCK(s); }

void UdpSock::send_to(const Endpoint& to, const uint8_t* p, size_t n) const {
    if (!to.valid()) return;
    sockaddr_in a = to_sa(to);
    sendto(s, (const char*)p, (int)n, 0, (sockaddr*)&a, sizeof a);
}

RudpConn::RudpConn(std::shared_ptr<UdpSock> sock, uint32_t id, Endpoint peer) : sock_(std::move(sock)), id_(id), peer_(peer) {
    last_rx_ = last_tx_ = now_s();
}
RudpConn::~RudpConn() {}

Endpoint RudpConn::peer() const {
    std::lock_guard<std::mutex> lk(mu_);
    return peer_;
}
bool RudpConn::alive() const {
    std::lock_guard<std::mutex> lk(mu_);
    return !dead_ && !closed_ && !peer_fin_;
}

size_t RudpConn::backlog() const {
    std::lock_guard<std::mutex> lk(mu_);
    return queued_;
}

double RudpConn::rtt() const {
    std::lock_guard<std::mutex> lk(mu_);
    return srtt_;
}

double RudpConn::queue_delay() const {
    std::lock_guard<std::mutex> lk(mu_);
    return sojourn_ > min_rtt_ ? sojourn_ - min_rtt_ : 0;
}

void RudpConn::raw_send(const Bytes& pkt) { sock_->send_to(peer_, pkt.data(), pkt.size()); }

void RudpConn::kill() {
    std::lock_guard<std::mutex> lk(mu_);
    dead_ = true;
    cv_.notify_all();
}

uint16_t RudpConn::rcv_window_locked() const {
    const size_t used = (rbuf_.size() - rpos_) + ooo_bytes_, all = stranger_ ? STRANGER_BUFFER : RECV_BUFFER;
    const size_t free_bytes = used >= all ? 0 : all - used;
    return (uint16_t)std::min<size_t>(65535, free_bytes / MSS);
}

static uint64_t sack_bits(uint32_t rcv_nxt, const std::map<uint32_t, Bytes>& ooo) {
    uint64_t bits = 0;
    for (auto it = ooo.upper_bound(rcv_nxt); it != ooo.end(); ++it) {
        uint32_t d = it->first - rcv_nxt - 1;
        if (d >= 64) break;
        bits |= 1ull << d;
    }
    return bits;
}

void RudpConn::transmit_locked(Seg& s, double now) {
    Writer w;
    w.raw(MAGIC, 4).u8(T_DATA).u32(id_).u32(s.seq).u32(rcv_nxt_).u16(rcv_window_locked()).u64(sack_bits(rcv_nxt_, ooo_));
    w.raw(s.data.data(), s.data.size());
    raw_send(w.b);
    s.sent = now;
    s.tx++;
    last_tx_ = now;
}

void RudpConn::send_ack_locked(double now) {
    Writer w;
    w.raw(MAGIC, 4).u8(T_ACK).u32(id_).u32(rcv_nxt_).u16(rcv_window_locked()).u64(sack_bits(rcv_nxt_, ooo_));
    raw_send(w.b);
    last_tx_ = now;
}

void RudpConn::flush_locked(double now) {
    if (peer_.port == 0 || dead_) return;
    for (auto& kv : inflight_) {
        if (kv.second.lost) continue;
        if (now - std::max(kv.second.sent, last_progress_) <= rto_) break;
        for (auto& k2 : inflight_)
            if (!k2.second.lost && now - k2.second.sent > rto_) { k2.second.lost = true; lost_++; }
        if (now - last_loss_ > std::max(srtt_, 0.05)) {
            ssthresh_ = std::max(cwnd_ / 2, 4.0);
            cwnd_ = ssthresh_;
            last_loss_ = now;
        }
        rto_ = std::min(rto_ * 1.5, 3.0);
        break;
    }
    const size_t wnd = std::max<uint32_t>(peer_wnd_, 1);
    const size_t limit = (size_t)std::max(1.0, std::min(cwnd_, (double)wnd));
    size_t pipe = inflight_.size() - lost_;
    if (lost_)
        for (auto& kv : inflight_) {
            if (!lost_ || pipe >= limit) break;
            if (!kv.second.lost) continue;
            kv.second.lost = false;
            lost_--;
            pipe++;
            transmit_locked(kv.second, now);
        }
    while (!unsent_.empty() && pipe < limit && inflight_.size() < wnd) {
        Seg s = std::move(unsent_.front());
        unsent_.pop_front();
        uint32_t q = s.seq;
        Seg& ref = inflight_[q] = std::move(s);
        transmit_locked(ref, now);
        pipe++;
    }
}

void RudpConn::process_ack_locked(uint32_t ack, uint16_t wnd, uint64_t sack, double now) {
    peer_wnd_ = wnd;
    size_t newly = 0;
    auto sample = [&](const Seg& s) {
        if (s.lost) lost_--;
        sojourn_ += (now - s.born - sojourn_) / 8;
        if (s.tx != 1) return;
        double r = now - s.sent;
        min_rtt_ = std::min(min_rtt_, r);
        if (srtt_ == 0) { srtt_ = r; rttvar_ = r / 2; }
        else { rttvar_ = 0.75 * rttvar_ + 0.25 * std::fabs(srtt_ - r); srtt_ = 0.875 * srtt_ + 0.125 * r; }
        rto_ = std::min(3.0, std::max(0.05, srtt_ + 4 * rttvar_ + 0.01));
    };
    while (!inflight_.empty() && inflight_.begin()->first < ack) {
        Seg& s = inflight_.begin()->second;
        sample(s);
        queued_ -= s.data.size();
        inflight_.erase(inflight_.begin());
        newly++;
    }
    uint32_t max_sacked = 0;
    for (int i = 0; i < 64; i++) {
        if (!((sack >> i) & 1)) continue;
        uint32_t q = ack + 1 + (uint32_t)i;
        auto it = inflight_.find(q);
        if (it != inflight_.end()) {
            sample(it->second);
            queued_ -= it->second.data.size();
            inflight_.erase(it);
            newly++;
        }
        max_sacked = q;
    }
    if (max_sacked) {
        bool loss = false;
        for (auto& kv : inflight_) {
            if (kv.first >= max_sacked) break;
            Seg& s = kv.second;
            if (++s.dup >= 3 && !s.lost && now - s.sent > std::max(srtt_, 0.005)) {
                s.dup = 0;
                s.lost = true;
                lost_++;
                loss = true;
            }
        }
        if (loss && now - last_loss_ > std::max(srtt_, 0.02)) {
            ssthresh_ = std::max(cwnd_ / 2, 4.0);
            cwnd_ = ssthresh_;
            last_loss_ = now;
        }
    }
    for (size_t i = 0; i < newly; i++) cwnd_ += cwnd_ < ssthresh_ ? 1.0 : 1.0 / cwnd_;
    cwnd_ = std::min(cwnd_, 4096.0);
    if (newly) {
        last_progress_ = now;
        cv_.notify_all();
    }
}

void RudpConn::on_packet(uint8_t type, const uint8_t* p, size_t n, double now) {
    std::lock_guard<std::mutex> lk(mu_);
    last_rx_ = now;
    if (type == T_DATA && n >= 18) {
        uint32_t seq = be32(p), ack = be32(p + 4);
        uint16_t wnd = (uint16_t)(p[8] << 8 | p[9]);
        uint64_t sack = (uint64_t)be32(p + 10) << 32 | be32(p + 14);
        process_ack_locked(ack, wnd, sack, now);
        const uint8_t* data = p + 18;
        size_t len = n - 18;
        const bool full = stranger_ && (rbuf_.size() - rpos_) + ooo_bytes_ + len > STRANGER_BUFFER;
        const uint32_t ahead = stranger_ ? (uint32_t)(STRANGER_BUFFER / MSS) : 16384;
        if (full) {
        } else if (seq == rcv_nxt_) {
            rbuf_.insert(rbuf_.end(), data, data + len);
            rcv_nxt_++;
            for (auto it = ooo_.find(rcv_nxt_); it != ooo_.end(); it = ooo_.find(rcv_nxt_)) {
                rbuf_.insert(rbuf_.end(), it->second.begin(), it->second.end());
                ooo_bytes_ -= it->second.size();
                ooo_.erase(it);
                rcv_nxt_++;
            }
            cv_.notify_all();
        } else if (seq > rcv_nxt_ && seq - rcv_nxt_ < ahead && !ooo_.count(seq)) {
            ooo_bytes_ += len;
            ooo_[seq] = Bytes(data, data + len);
        }
        send_ack_locked(now);
        flush_locked(now);
    } else if (type == T_ACK && n >= 14) {
        uint16_t wnd = (uint16_t)(p[4] << 8 | p[5]);
        uint64_t sack = (uint64_t)be32(p + 6) << 32 | be32(p + 10);
        process_ack_locked(be32(p), wnd, sack, now);
        flush_locked(now);
    } else if (type == T_FIN) {
        peer_fin_ = true;
        cv_.notify_all();
    }
}

void RudpConn::on_timer(double now) {
    std::lock_guard<std::mutex> lk(mu_);
    if (dead_ || peer_.port == 0) return;
    if (closed_) return;
    flush_locked(now);
    if (now - last_tx_ > 1.0) send_ack_locked(now);
    if (now - last_rx_ > patience_) {
        dead_ = true;
        cv_.notify_all();
    }
}

void RudpConn::send_all(const void* data, size_t n) {
    const uint8_t* p = (const uint8_t*)data;
    std::unique_lock<std::mutex> lk(mu_);
    size_t off = 0;
    while (off < n) {
        cv_.wait(lk, [&] { return dead_ || closed_ || peer_fin_ || queued_ < SEND_BUFFER; });
        if (dead_ || closed_ || peer_fin_) throw NetError("connection lost (sending)");
        size_t take = std::min(MSS, n - off);
        Seg s;
        s.seq = snd_nxt_++;
        s.born = now_s();
        s.data.assign(p + off, p + off + take);
        queued_ += take;
        unsent_.push_back(std::move(s));
        off += take;
        if (unsent_.size() >= 64) flush_locked(now_s());
    }
    flush_locked(now_s());
}

void RudpConn::recv_all(void* data, size_t n) {
    uint8_t* p = (uint8_t*)data;
    std::unique_lock<std::mutex> lk(mu_);
    size_t got = 0;
    uint16_t wnd_before = rcv_window_locked();
    while (got < n) {
        size_t avail = rbuf_.size() - rpos_;
        if (avail) {
            size_t take = std::min(avail, n - got);
            memcpy(p + got, rbuf_.data() + rpos_, take);
            rpos_ += take;
            got += take;
            if (rpos_ > (1u << 20) && rpos_ * 2 > rbuf_.size()) {
                rbuf_.erase(rbuf_.begin(), rbuf_.begin() + (long)rpos_);
                rpos_ = 0;
            }
            continue;
        }
        if (dead_ || peer_fin_ || closed_) throw NetError("connection closed");
        auto ready = [&] { return rbuf_.size() > rpos_ || dead_ || peer_fin_ || closed_; };
        if (recv_timeout_ms_ > 0) {
            if (!cv_.wait_for(lk, std::chrono::milliseconds(recv_timeout_ms_), ready)) throw NetError("timed out");
        } else {
            cv_.wait(lk, ready);
        }
    }
    if (wnd_before < 64 && rcv_window_locked() >= 64) send_ack_locked(now_s());
}

bool RudpConn::wait_readable(int ms) {
    std::unique_lock<std::mutex> lk(mu_);
    return cv_.wait_for(lk, std::chrono::milliseconds(ms), [&] { return rbuf_.size() > rpos_ || dead_ || peer_fin_; });
}

void RudpConn::set_recv_timeout(int ms) {
    std::lock_guard<std::mutex> lk(mu_);
    recv_timeout_ms_ = ms;
}

void RudpConn::set_patience(double s) {
    std::lock_guard<std::mutex> lk(mu_);
    patience_ = s;
}

void RudpConn::trust() {
    std::lock_guard<std::mutex> lk(mu_);
    if (!stranger_) return;
    stranger_ = false;
    send_ack_locked(now_s());
}

void RudpConn::close() {
    std::unique_lock<std::mutex> lk(mu_);
    if (closed_) return;
    cv_.wait_for(lk, std::chrono::milliseconds(300), [&] { return dead_ || (unsent_.empty() && inflight_.empty()); });
    closed_ = true;
    closed_at_ = now_s();
    Bytes fin = header(T_FIN, id_);
    for (int i = 0; i < 3; i++) raw_send(fin);
    cv_.notify_all();
}

std::shared_ptr<UdpHub> UdpHub::create(uint16_t preferred_port) {
    net_init();
    std::shared_ptr<UdpHub> h(new UdpHub());
    h->sock_->s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (h->sock_->s == HD_BAD_SOCK) throw NetError("socket UDP");
    sockaddr_in a = to_sa(Endpoint{0, preferred_port});
    if (bind(h->sock_->s, (sockaddr*)&a, sizeof a) != 0) {
        a = to_sa(Endpoint{0, 0});
        if (bind(h->sock_->s, (sockaddr*)&a, sizeof a) != 0) throw NetError("bind UDP");
    }
    sockaddr_in me{};
    socklen_t l = sizeof me;
    getsockname(h->sock_->s, (sockaddr*)&me, &l);
    h->port_ = ntohs(me.sin_port);
    int buf = 4 << 20, yes = 1;
    setsockopt(h->sock_->s, SOL_SOCKET, SO_RCVBUF, (const char*)&buf, sizeof buf);
    setsockopt(h->sock_->s, SOL_SOCKET, SO_BROADCAST, (const char*)&yes, sizeof yes);
    setsockopt(h->sock_->s, SOL_SOCKET, SO_SNDBUF, (const char*)&buf, sizeof buf);
#ifdef _WIN32
    u_long nb = 1;
    ioctlsocket(h->sock_->s, FIONBIO, &nb);
    BOOL no = FALSE;
    DWORD ret = 0;
    WSAIoctl(h->sock_->s, SIO_UDP_CONNRESET, &no, sizeof no, nullptr, 0, &ret, nullptr, nullptr);
#else
    fcntl(h->sock_->s, F_SETFL, fcntl(h->sock_->s, F_GETFL) | O_NONBLOCK);
#endif
    std::weak_ptr<UdpHub> weak = h;
    std::thread([weak] {
        std::vector<Endpoint> list;
        const char* names[][2] = {{"stun.l.google.com", "19302"}, {"stun.cloudflare.com", "3478"}, {"stun1.l.google.com", "19302"}};
        for (auto& nm : names) {
            addrinfo hints{}, *res = nullptr;
            hints.ai_family = AF_INET;
            hints.ai_socktype = SOCK_DGRAM;
            if (getaddrinfo(nm[0], nm[1], &hints, &res) == 0 && res) {
                auto* sa = (sockaddr_in*)res->ai_addr;
                list.push_back(Endpoint{ntohl(sa->sin_addr.s_addr), ntohs(sa->sin_port)});
                freeaddrinfo(res);
            }
        }
        if (auto hub = weak.lock()) {
            std::lock_guard<std::mutex> lk(hub->mu_);
            hub->stun_servers_ = list;
            hub->next_stun_ = 0;
        }
    }).detach();
    h->th_ = std::thread([raw = h.get()] { raw->loop(); });
    return h;
}

UdpHub::~UdpHub() {
    stop_ = true;
    if (th_.joinable()) {
        if (th_.get_id() == std::this_thread::get_id()) th_.detach();
        else th_.join();
    }
    for (auto& kv : conns_) kv.second->kill();
}

Endpoint UdpHub::public_endpoint() const {
    std::lock_guard<std::mutex> lk(mu_);
    return public_;
}

bool UdpHub::stun_answered() const {
    std::lock_guard<std::mutex> lk(mu_);
    return !stun_seen_.empty();
}

bool UdpHub::cone_nat() const {
    std::lock_guard<std::mutex> lk(mu_);
    if (stun_seen_.size() < 2) return !stun_seen_.empty();
    for (auto& kv : stun_seen_) if (kv.second != stun_seen_.begin()->second) return false;
    return true;
}

void UdpHub::set_on_change(std::function<void()> f) {
    std::lock_guard<std::mutex> lk(mu_);
    on_change_ = std::move(f);
}

void UdpHub::set_listener(std::function<void(std::shared_ptr<RudpConn>)> on_accept) {
    std::lock_guard<std::mutex> lk(mu_);
    on_accept_ = std::move(on_accept);
}

void UdpHub::set_knocker(std::function<void(const Endpoint&)> f) {
    std::lock_guard<std::mutex> lk(mu_);
    knocker_ = std::move(f);
}

void UdpHub::refresh() {
    std::lock_guard<std::mutex> lk(mu_);
    next_stun_ = 0;
}

void UdpHub::set_alias(const Endpoint& e) {
    std::lock_guard<std::mutex> lk(mu_);
    alias_ = e;
}

bool UdpHub::is_me(const Endpoint& t) const {
    return t.valid() && (t == public_ || t == alias_ || t == lan_ || ((t.ip >> 24) == 127 && t.port == port_));
}

void UdpHub::send_to(const Endpoint& to, const uint8_t* p, size_t n) { sock_->send_to(to, p, n); }

void UdpHub::punch(const Endpoint& target, int seconds) {
    Bytes pkt = header(T_PUNCH, 0);
    for (int i = 0; i < 3; i++) send_to(target, pkt.data(), pkt.size());
    std::lock_guard<std::mutex> lk(mu_);
    double until = now_s() + seconds;
    for (auto& p : punches_) if (p.first == target) { p.second = std::max(p.second, until); return; }
    if (punches_.size() < 16) punches_.push_back({target, until});
}

void UdpHub::stun_send(double now) {
    if (stun_servers_.empty()) { next_stun_ = now + 1; return; }
    if (stun_tid_.size() > 64) stun_tid_.clear();
    for (size_t i = 0; i < stun_servers_.size(); i++) {
        uint8_t req[20] = {0x00, 0x01, 0x00, 0x00, 0x21, 0x12, 0xA4, 0x42};
        random_bytes(req + 8, 12);
        stun_tid_[std::string((const char*)req + 8, 12)] = (int)i;
        send_to(stun_servers_[i], req, sizeof req);
    }
    next_stun_ = now + (public_.valid() ? 20 : 2);
}

void UdpHub::handle(const Endpoint& from, const uint8_t* p, size_t n, double now) {
    if (n >= 20 && p[0] == 0x01 && p[1] == 0x01 && be32(p + 4) == 0x2112A442) {
        std::function<void()> notify;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = stun_tid_.find(std::string((const char*)p + 8, 12));
            if (it == stun_tid_.end()) return;
            int server = it->second;
            stun_tid_.erase(it);
            size_t off = 20;
            Endpoint seen;
            while (off + 4 <= n) {
                uint16_t type = (uint16_t)(p[off] << 8 | p[off + 1]), len = (uint16_t)(p[off + 2] << 8 | p[off + 3]);
                if (off + 4 + len > n) break;
                if ((type == 0x0020 || type == 0x0001) && len >= 8 && p[off + 5] == 1) {
                    uint16_t port = (uint16_t)(p[off + 6] << 8 | p[off + 7]);
                    uint32_t ip = be32(p + off + 8);
                    if (type == 0x0020) { port ^= 0x2112; ip ^= 0x2112A442; }
                    seen = Endpoint{ip, port};
                    if (type == 0x0020) break;
                }
                off += 4 + ((len + 3) & ~3u);
            }
            if (!seen.valid()) return;
            stun_seen_[server] = seen;
            if (seen != public_) { public_ = seen; notify = on_change_; }
        }
        if (notify) notify();
        return;
    }
    if (n < 9 || memcmp(p, MAGIC, 4) != 0) return;
    if (loss_ > 0 && rand01() < loss_) return;
    uint8_t type = p[4];
    uint32_t id = be32(p + 5);
    if (filter_) {
        std::lock_guard<std::mutex> lk(mu_);
        bool ok = false;
        for (auto& pu : punches_) ok |= pu.first == from;
        for (auto& kv : conns_) ok |= kv.second->peer_ == from;
        for (auto& kv : pending_) ok |= kv.second.target == from;
        if (!ok) return;
    }
    if (type == T_PUNCH) return;
    if (type == T_SYN && n >= 19) {
        Endpoint target{be32(p + 9), (uint16_t)(p[13] << 8 | p[14])};
        double their_age = be32(p + 15) / 1000.0;
        std::shared_ptr<RudpConn> created;
        std::function<void(std::shared_ptr<RudpConn>)> accept;
        bool yield_to_them = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = conns_.find(id);
            if (it != conns_.end()) {
                if (it->second->peer_ != from) return;
            } else {
                if (!on_accept_ || !is_me(target)) return;
                for (auto& kv : pending_) {
                    if (kv.second.target != from) continue;
                    if (now - kv.second.start >= their_age) yield_to_them = true;
                    else { kv.second.yielded = true; cv_.notify_all(); }
                    break;
                }
                if (!yield_to_them) {
                    size_t all = 0, same = 0;
                    for (auto& kv : conns_) {
                        if (!kv.second->stranger_) continue;
                        all++;
                        same += kv.second->peer_.ip == from.ip;
                    }
                    if (all >= STRANGERS || same >= STRANGERS_EACH) return;
                    created = std::shared_ptr<RudpConn>(new RudpConn(sock_, id, from));
                    created->stranger_ = true;
                    conns_[id] = created;
                    accept = on_accept_;
                }
            }
        }
        Bytes ack = header(yield_to_them ? T_YIELD : T_SYNACK, id);
        send_to(from, ack.data(), ack.size());
        if (created) std::thread([accept, created] { accept(created); }).detach();
        return;
    }
    if (type == T_YIELD) {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = pending_.find(id);
        if (it != pending_.end()) { it->second.yielded = true; cv_.notify_all(); }
        return;
    }
    if (type == T_SYNACK) {
        std::lock_guard<std::mutex> lk(mu_);
        if (!pending_.count(id)) return;
        if (!synack_.count(id)) synack_[id] = from;
        cv_.notify_all();
        return;
    }
    std::shared_ptr<RudpConn> c;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = conns_.find(id);
        if (it == conns_.end() || it->second->peer_ != from) return;
        c = it->second;
    }
    c->on_packet(type, p + 9, n - 9, now);
}

void UdpHub::loop() {
    std::vector<uint8_t> buf(65536);
    while (!stop_) {
        bool busy;
        {
            std::lock_guard<std::mutex> lk(mu_);
            busy = !conns_.empty() || !punches_.empty();
        }
#ifdef _WIN32
        WSAPOLLFD pf{sock_->s, POLLRDNORM, 0};
        int r = WSAPoll(&pf, 1, busy ? 5 : 50);
#else
        pollfd pf{sock_->s, POLLIN, 0};
        int r = poll(&pf, 1, busy ? 5 : 50);
#endif
        double now = now_s();
        if (r > 0) {
            for (int k = 0; k < 4096; k++) {
                sockaddr_in from{};
                socklen_t fl = sizeof from;
                int n = (int)recvfrom(sock_->s, (char*)buf.data(), (int)buf.size(), 0, (sockaddr*)&from, &fl);
                if (n <= 0) break;
                handle(Endpoint{ntohl(from.sin_addr.s_addr), ntohs(from.sin_port)}, buf.data(), (size_t)n, now);
            }
        }
        now = now_s();
        std::vector<std::shared_ptr<RudpConn>> cs;
        {
            std::lock_guard<std::mutex> lk(mu_);
            for (auto it = conns_.begin(); it != conns_.end();) {
                RudpConn& c = *it->second;
                bool gone;
                {
                    std::lock_guard<std::mutex> lc(c.mu_);
                    gone = c.dead_ || (c.closed_ && now - c.closed_at_ > 2) || (c.peer_fin_ && now - c.last_rx_ > 5);
                }
                if (gone) it = conns_.erase(it);
                else { cs.push_back(it->second); ++it; }
            }
            if (now - last_punch_ >= 0.15 && !punches_.empty()) {
                last_punch_ = now;
                Bytes pkt = header(T_PUNCH, 0);
                for (auto it = punches_.begin(); it != punches_.end();) {
                    if (now > it->second) { it = punches_.erase(it); continue; }
                    send_to(it->first, pkt.data(), pkt.size());
                    ++it;
                }
            }
            if (now >= next_stun_) stun_send(now);
        }
        if (now >= next_lan_) {
            Endpoint l{local_ipv4(), port_};
            std::lock_guard<std::mutex> lk(mu_);
            lan_ = l;
            next_lan_ = now + 10;
        }
        for (auto& c : cs) c->on_timer(now);
    }
}

std::shared_ptr<RudpConn> UdpHub::connect(const Endpoint& target, int timeout_ms, const std::function<void()>& on_slow,
                                          const std::atomic<bool>* cancel) {
    uint32_t id = 0;
    std::shared_ptr<RudpConn> c;
    double start = now_s();
    {
        std::lock_guard<std::mutex> lk(mu_);
        do { random_bytes(&id, 4); } while (!id || conns_.count(id));
        c = std::shared_ptr<RudpConn>(new RudpConn(sock_, id, Endpoint{}));
        conns_[id] = c;
        pending_[id] = Pending{target, start};
    }
    auto finish = [&] {
        pending_.erase(id);
        synack_.erase(id);
    };
    bool slow = false;
    double last_bcast = 0, next_knock = start + 0.4;
    for (;;) {
        double el = now_s() - start;
        Writer w;
        w.raw(MAGIC, 4).u8(T_SYN).u32(id).u32(target.ip).u16(target.port).u32((uint32_t)(el * 1000));
        send_to(target, w.b.data(), w.b.size());
        if (el < 15 && now_s() - last_bcast > 0.5) {
            last_bcast = now_s();
            send_to(Endpoint{0xFFFFFFFF, (uint16_t)DIRECT_PORT}, w.b.data(), w.b.size());
        }
        std::unique_lock<std::mutex> lk(mu_);
        cv_.wait_for(lk, std::chrono::milliseconds(100), [&] { return synack_.count(id) || pending_[id].yielded; });
        auto it = synack_.find(id);
        if (it != synack_.end()) {
            {
                std::lock_guard<std::mutex> lc(c->mu_);
                c->peer_ = it->second;
                c->last_rx_ = c->last_tx_ = now_s();
            }
            finish();
            return c;
        }
        if (pending_[id].yielded) {
            finish();
            conns_.erase(id);
            lk.unlock();
            punch(target, 90);
            throw YieldError("the other person is connecting to you");
        }
        bool cancelled = cancel && cancel->load();
        if (cancelled || el * 1000 > timeout_ms) {
            finish();
            conns_.erase(id);
            throw NetError(cancelled ? "connection cancelled" : "no answer from the other PC");
        }
        std::function<void(const Endpoint&)> knock = now_s() >= next_knock ? knocker_ : nullptr;
        lk.unlock();
        if (knock) { knock(target); next_knock = now_s() + 2; }
        if (!slow && el > 2.5) {
            slow = true;
            if (on_slow) on_slow();
        }
    }
}

std::shared_ptr<UdpHub> default_hub() {
    static std::mutex mu;
    static std::shared_ptr<UdpHub> hub;
    std::lock_guard<std::mutex> lk(mu);
    if (!hub) hub = UdpHub::create((uint16_t)DIRECT_PORT);
    return hub;
}

}
