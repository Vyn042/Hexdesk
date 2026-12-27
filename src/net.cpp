#include "net.hpp"

#include <algorithm>
#include <cstring>
#include <thread>

#ifdef _WIN32
#pragma comment(lib, "ws2_32.lib")
#define SOCKERR WSAGetLastError()
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>
#define closesocket ::close
#endif

namespace hexdesk {

static const uint8_t MAGIC[6] = {'F', 'D', 'S', 'K', 'C', '4'};
static const char AUTH_TOKEN[] = "hexdesk-hello-v4";

std::string perms_text(int p) {
    if ((p & P_ALL) == P_ALL) return "everything";
    if ((p & P_ALL) == 0) return "view only";
    std::string s;
    if (p & P_INPUT) s += "mouse and keyboard";
    if (p & P_CLIPBOARD) s += std::string(s.empty() ? "" : ", ") + "clipboard";
    if (p & P_FILES) s += std::string(s.empty() ? "" : ", ") + "files";
    if (p & P_SOUND) s += std::string(s.empty() ? "" : ", ") + "sound";
    return s;
}

void net_init() {
#ifdef _WIN32
    static bool done = false;
    if (!done) { WSADATA w; WSAStartup(MAKEWORD(2, 2), &w); done = true; }
#else
    signal(SIGPIPE, SIG_IGN);
#endif
}

Socket Socket::connect_to(const std::string& host, int port, int timeout_ms) {
    net_init();
    addrinfo hints{}, *res = nullptr;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) != 0 || !res)
        throw NetError("address not found: " + host);
    std::string err = "cannot connect to " + host + ":" + std::to_string(port);
    for (addrinfo* a = res; a; a = a->ai_next) {
        sock_t s = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (s == HD_BAD_SOCK) continue;
#ifdef _WIN32
        u_long nb = 1; ioctlsocket(s, FIONBIO, &nb);
#else
        fcntl(s, F_SETFL, fcntl(s, F_GETFL) | O_NONBLOCK);
#endif
        ::connect(s, a->ai_addr, (int)a->ai_addrlen);
        fd_set w, e;
        FD_ZERO(&w); FD_ZERO(&e); FD_SET(s, &w); FD_SET(s, &e);
        timeval tv{timeout_ms / 1000, (timeout_ms % 1000) * 1000};
        int r = select((int)s + 1, nullptr, &w, &e, &tv);
        int soerr = 0;
        socklen_t sl = sizeof(soerr);
        getsockopt(s, SOL_SOCKET, SO_ERROR, (char*)&soerr, &sl);
        if (r > 0 && FD_ISSET(s, &w) && soerr == 0) {
#ifdef _WIN32
            nb = 0; ioctlsocket(s, FIONBIO, &nb);
#else
            fcntl(s, F_SETFL, fcntl(s, F_GETFL) & ~O_NONBLOCK);
#endif
            freeaddrinfo(res);
            Socket out(s);
            out.tune();
            return out;
        }
        closesocket(s);
    }
    freeaddrinfo(res);
    throw NetError(err);
}

Socket Socket::listen_on(int port, bool loopback_only) {
    net_init();
    sock_t s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == HD_BAD_SOCK) throw NetError("socket()");
    int one = 1;
#ifdef _WIN32
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char*)&one, sizeof one);
#else
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#endif
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = htonl(loopback_only ? INADDR_LOOPBACK : INADDR_ANY);
    if (bind(s, (sockaddr*)&a, sizeof a) != 0 || listen(s, 16) != 0) {
        closesocket(s);
        throw NetError("port " + std::to_string(port) + " is not available");
    }
    return Socket(s);
}

Socket Socket::accept(std::string* peer) const {
    sockaddr_storage a{};
    socklen_t l = sizeof a;
    sock_t c = ::accept(s, (sockaddr*)&a, &l);
    if (c == HD_BAD_SOCK) throw NetError("accept");
    if (peer) {
        char buf[64] = {0};
        if (a.ss_family == AF_INET) inet_ntop(AF_INET, &((sockaddr_in*)&a)->sin_addr, buf, sizeof buf);
        else inet_ntop(AF_INET6, &((sockaddr_in6*)&a)->sin6_addr, buf, sizeof buf);
        *peer = buf;
    }
    Socket out(c);
    out.tune();
    return out;
}

void Socket::tune() {
    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char*)&one, sizeof one);
    setsockopt(s, SOL_SOCKET, SO_KEEPALIVE, (const char*)&one, sizeof one);
    int buf = 1 << 20;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, (const char*)&buf, sizeof buf);
}

void Socket::send_all(const void* p, size_t n) {
    const char* c = (const char*)p;
    while (n) {
#ifdef _WIN32
        int r = ::send(s, c, (int)(n > (1 << 30) ? (1 << 30) : n), 0);
#else
        ssize_t r = ::send(s, c, n, MSG_NOSIGNAL);
        if (r < 0 && errno == EINTR) continue;
#endif
        if (r <= 0) throw NetError("connection lost (sending)");
        c += r; n -= (size_t)r;
    }
}

void Socket::recv_all(void* p, size_t n) {
    char* c = (char*)p;
    while (n) {
#ifdef _WIN32
        int r = ::recv(s, c, (int)(n > (1 << 30) ? (1 << 30) : n), 0);
#else
        ssize_t r = ::recv(s, c, n, 0);
        if (r < 0 && errno == EINTR) continue;
#endif
        if (r <= 0) throw NetError("connection closed");
        c += r; n -= (size_t)r;
    }
}

std::string Socket::recv_line(size_t limit) {
    std::string l;
    char c;
    while (l.size() < limit) {
        recv_all(&c, 1);
        if (c == '\n') return l;
        l += c;
    }
    throw NetError("line too long");
}

bool Socket::wait_readable(int timeout_ms) const {
#ifdef _WIN32
    WSAPOLLFD p{s, POLLRDNORM, 0};
    return WSAPoll(&p, 1, timeout_ms) > 0;
#else
    pollfd p{s, POLLIN, 0};
    return poll(&p, 1, timeout_ms) > 0;
#endif
}

void Socket::set_recv_timeout(int ms) {
#ifdef _WIN32
    DWORD t = (DWORD)ms;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&t, sizeof t);
#else
    timeval tv{ms / 1000, (ms % 1000) * 1000};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
#endif
}

void Socket::shutdown_both() {
    if (valid()) ::shutdown(s,
#ifdef _WIN32
                            SD_BOTH);
#else
                            SHUT_RDWR);
#endif
}

void Socket::close() {
    if (valid()) { closesocket(s); s = HD_BAD_SOCK; }
}

std::string Endpoint::str() const {
    return std::to_string(ip >> 24) + "." + std::to_string((ip >> 16) & 255) + "." + std::to_string((ip >> 8) & 255) + "." +
           std::to_string(ip & 255) + ":" + std::to_string(port);
}

std::string PeerId::hex() const {
    static const char* d = "0123456789abcdef";
    std::string s;
    for (uint8_t b : k) { s += d[b >> 4]; s += d[b & 15]; }
    return s;
}
PeerId PeerId::from_hex(const std::string& s) {
    PeerId p;
    if (s.size() != 64) return p;
    auto v = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; };
    for (int i = 0; i < 32; i++) {
        int a = v(s[2 * i]), b = v(s[2 * i + 1]);
        if (a < 0 || b < 0) return PeerId{};
        p.k[i] = (uint8_t)(a << 4 | b);
    }
    return p;
}

static bool dh_ok(const uint8_t priv[32], const uint8_t peer[32], uint8_t shared[32]) {
    x25519(shared, priv, peer);
    static const uint8_t zero[32] = {0};
    return !ct_equal(shared, zero, 32);
}

void Identity::set_private(const uint8_t p[32]) {
    memcpy(priv, p, 32);
    x25519_base(id.k, priv);
}
void Identity::generate() {
    uint8_t p[32];
    random_bytes(p, 32);
    set_private(p);
    secure_zero(p, 32);
}
bool Identity::pair_with(const PeerId& them, uint8_t out[32]) const {
    return valid() && them.valid() && dh_ok(priv, them.k, out);
}

SecureChannel::SecureChannel(Link&& s, const uint8_t sk[32], const uint8_t rk[32]) : link_(std::make_shared<Link>(std::move(s))) {
    memcpy(tx_key, sk, 32);
    memcpy(rx_key, rk, 32);
}
SecureChannel::~SecureChannel() {
    close();
    secure_zero(tx_key, 32);
    secure_zero(rx_key, 32);
    secure_zero(&keys, sizeof keys);
}

std::shared_ptr<Link> SecureChannel::link() const {
    std::lock_guard<std::mutex> lk(link_mu_);
    return link_;
}

static void make_nonce(uint8_t nonce[12], uint64_t n) {
    memset(nonce, 0, 4);
    for (int i = 0; i < 8; i++) nonce[4 + i] = (uint8_t)(n >> (56 - 8 * i));
}

void SecureChannel::put(uint8_t type, const uint8_t* body, size_t n) {
    size_t pt_len = n + 1, ct_len = pt_len + 16;
    tx_buf.resize(4 + ct_len + pt_len);
    uint8_t* pt = tx_buf.data() + 4 + ct_len;
    pt[0] = type;
    if (n) memcpy(pt + 1, body, n);
    uint8_t nonce[12];
    make_nonce(nonce, tx_n++);
    uint8_t* out = tx_buf.data();
    out[0] = (uint8_t)(ct_len >> 24); out[1] = (uint8_t)(ct_len >> 16);
    out[2] = (uint8_t)(ct_len >> 8); out[3] = (uint8_t)ct_len;
    aead_seal(tx_key, nonce, out, 4, pt, pt_len, out + 4);
    link()->send_all(out, 4 + ct_len);
    bytes_sent += 4 + ct_len;
    if (tx_buf.capacity() > (8u << 20)) Bytes().swap(tx_buf);
}

static bool stale_type(uint8_t t) {
    switch (t) {
        case M_VIDEO: case M_SOUND: case M_CURSOR: case M_PEER_CURSOR: case M_HOLD: case M_PING: case M_PONG:
        case M_ACK: case M_MOUSE_MOVE: case M_MOUSE_BTN: case M_WHEEL: case M_KEY: case M_REFRESH: return true;
    }
    return false;
}
static const size_t KEEP_MAX = 8u << 20;

void SecureChannel::send(uint8_t type, const uint8_t* body, size_t n) {
    if (survive_ && type == M_FILE_DATA) {
        std::unique_lock<std::mutex> lk(kept_mu_);
        kept_cv_.wait(lk, [&] { return closed || kept_bytes_ < KEEP_MAX; });
    }
    std::lock_guard<std::mutex> lk(tx_mu);
    if (closed) throw NetError("connection closed");
    if (!survive_) { put(type, body, n); return; }
    {
        std::lock_guard<std::mutex> lk2(kept_mu_);
        bool stale = stale_type(type);
        kept_.push_back({type, stale, stale ? Bytes() : Bytes(body, body + n)});
        kept_bytes_ += kept_.back().body.size();
    }
    if (!up_) return;
    try {
        put(type, body, n);
    } catch (std::exception&) {
        up_ = false;
        link()->shutdown_both();
    }
}

uint8_t SecureChannel::take(Bytes& body) {
    auto l = link();
    uint8_t hdr[4];
    l->recv_all(hdr, 4);
    uint32_t len = (uint32_t)hdr[0] << 24 | hdr[1] << 16 | hdr[2] << 8 | hdr[3];
    if (len < 17 || len > rx_max_) throw NetError("invalid message");
    rx_buf.resize(len);
    l->recv_all(rx_buf.data(), len);
    uint8_t nonce[12];
    make_nonce(nonce, rx_n++);
    Bytes pt(len - 16);
    if (!aead_open(rx_key, nonce, hdr, 4, rx_buf.data(), len, pt.data()))
        throw AuthError("altered message");
    bytes_recv += 4 + len;
    uint8_t t = pt[0];
    body.assign(pt.begin() + 1, pt.end());
    return t;
}

uint8_t SecureChannel::recv(Bytes& body) {
    for (;;) {
        uint8_t t;
        try {
            t = take(body);
        } catch (std::exception&) {
            if (!survive_ || closed) throw;
            if (!wait_back()) throw NetError("connection lost");
            continue;
        }
        if (!survive_) return t;
        Reader r(body);
        if (t == M_SEEN) { trim(r.u64()); continue; }
        if (t == M_SKIP) { rx_seq_ += r.u32(); continue; }
        rx_seq_++;
        rx_since_ += body.size();
        if (rx_seq_ - rx_told_ >= 64 || rx_since_ > (512u << 10)) {
            Writer w;
            w.u64(rx_seq_);
            std::lock_guard<std::mutex> lk(tx_mu);
            if (up_ && !closed) {
                try { put(M_SEEN, w.b.data(), w.b.size()); } catch (std::exception&) { up_ = false; link()->shutdown_both(); }
            }
            rx_told_ = rx_seq_;
            rx_since_ = 0;
        }
        return t;
    }
}

void SecureChannel::trust() {
    rx_max_ = 128u << 20;
    link()->trust();
}

void SecureChannel::close() {
    bool was = closed.exchange(true);
    if (was) return;
    { std::lock_guard<std::mutex> lk(kept_mu_); }
    kept_cv_.notify_all();
    { std::lock_guard<std::mutex> lk(park_mu_); }
    park_cv_.notify_all();
    link()->shutdown_both();
}

void SecureChannel::survive(double seconds, State on_state, Dial dial) {
    window_ = seconds;
    on_state_ = std::move(on_state);
    dial_ = std::move(dial);
    auto l = link();
    l->set_recv_timeout(8000);
    l->set_patience(3.5);
    survive_ = true;
}

void SecureChannel::trim(uint64_t seen) {
    std::lock_guard<std::mutex> lk(kept_mu_);
    while (!kept_.empty() && kept_base_ < seen) {
        kept_bytes_ -= kept_.front().body.size();
        kept_.pop_front();
        kept_base_++;
    }
    kept_cv_.notify_all();
}

void SecureChannel::proof(const SecureChannel& fresh, const char* role, uint64_t seen, uint8_t out[32]) const {
    Writer w;
    w.str16(std::string("hexdesk resume v1 ") + role).raw(fresh.keys.eph_h, 32).raw(fresh.keys.eph_v, 32).u64(seen);
    hmac_sha256(keys.secret, 32, w.b.data(), w.b.size(), out);
}

void SecureChannel::adopt(SecureChannel& fresh, uint64_t seen) {
    std::lock_guard<std::mutex> lk(tx_mu);
    auto l = fresh.link();
    l->set_recv_timeout(8000);
    l->set_patience(3.5);
    l->trust();
    {
        std::lock_guard<std::mutex> l1(link_mu_);
        link_ = l;
    }
    { std::lock_guard<std::mutex> l2(fresh.link_mu_); fresh.link_ = std::make_shared<Link>(); }
    fresh.closed = true;
    memcpy(tx_key, fresh.tx_key, 32);
    memcpy(rx_key, fresh.rx_key, 32);
    tx_n = fresh.tx_n;
    rx_n = fresh.rx_n;
    trim(seen);
    std::deque<Kept> again;
    { std::lock_guard<std::mutex> l3(kept_mu_); again = kept_; }
    if (closed) { l->shutdown_both(); return; }
    up_ = true;
    {
        std::lock_guard<std::mutex> l4(park_mu_);
        resumed_ = true;
        parked_ = false;
    }
    park_cv_.notify_all();
    try {
        uint32_t skipped = 0;
        auto flush = [&] {
            if (!skipped) return;
            Writer w;
            w.u32(skipped);
            put(M_SKIP, w.b.data(), w.b.size());
            skipped = 0;
        };
        for (auto& k : again) {
            if (k.stale) { skipped++; continue; }
            flush();
            put(k.type, k.body.data(), k.body.size());
        }
        flush();
    } catch (std::exception&) {
        up_ = false;
        l->shutdown_both();
    }
}

bool SecureChannel::wait_back() {
    double until = now_s() + window_;
    link()->shutdown_both();
    { std::lock_guard<std::mutex> lk(tx_mu); up_ = false; }
    if (on_state_) on_state_(false);
    bool ok;
    if (dial_) {
        ok = redial(until);
    } else {
        std::unique_lock<std::mutex> lk(park_mu_);
        parked_ = true;
        resumed_ = false;
        park_cv_.notify_all();
        park_cv_.wait_for(lk, std::chrono::duration<double>(std::max(0.0, until - now_s())), [&] { return closed || resumed_; });
        ok = resumed_ && !closed;
        parked_ = false;
    }
    if (ok && on_state_) on_state_(true);
    return ok;
}

static void make_promise(const uint8_t hpub[32], const uint8_t number[32], uint8_t out[32]) {
    static const char label[] = "hexdesk v4 promise";
    Sha256 h;
    h.update(label, sizeof(label) - 1);
    h.update(hpub, 32);
    h.update(number, 32);
    h.final(out);
}

static std::string four_digits(const SecureChannel::Session& k) {
    uint8_t h[32];
    hmac_sha256(k.digits, 32, k.number, 32, h);
    const uint32_t v = (uint32_t)h[0] << 24 | (uint32_t)h[1] << 16 | (uint32_t)h[2] << 8 | h[3];
    char buf[8];
    snprintf(buf, sizeof buf, "%04u", v % 10000);
    return buf;
}

static void derive(const uint8_t shared[32], const uint8_t hpub[32], const uint8_t vpub[32], uint8_t h2v[32],
                   uint8_t v2h[32], SecureChannel::Session& keys) {
    uint8_t salt[64], km[64], extra[48];
    memcpy(salt, hpub, 32);
    memcpy(salt + 32, vpub, 32);
    auto expand = [&](const char* label, uint8_t* out, size_t n) {
        hkdf_sha256(shared, 32, salt, 64, (const uint8_t*)label, strlen(label), out, n);
    };
    expand("hexdesk v4 session keys", km, sizeof km);
    memcpy(h2v, km, 32);
    memcpy(v2h, km + 32, 32);
    expand("hexdesk v4 code", keys.digits, 32);
    expand("hexdesk v4 resume", extra, sizeof extra);
    memcpy(keys.id, extra, 16);
    memcpy(keys.secret, extra + 16, 32);
    memcpy(keys.eph_h, hpub, 32);
    memcpy(keys.eph_v, vpub, 32);
    secure_zero(km, sizeof km);
    secure_zero(extra, sizeof extra);
}

static void dh(const uint8_t priv[32], const uint8_t peer[32], uint8_t shared[32]) {
    if (!dh_ok(priv, peer, shared)) throw NetError("invalid key");
}

struct Eph {
    uint8_t priv[32], pub[32];
    Eph() { random_bytes(priv, 32); x25519_base(pub, priv); }
    ~Eph() { secure_zero(priv, 32); }
};

static SecureChannel* host_keys(Link&& s, const Eph& e) {
    uint8_t hdr[6 + 32], vpub[32], shared[32], k1[32], k2[32];
    SecureChannel::Session keys;
    random_bytes(keys.number, 32);
    memcpy(hdr, MAGIC, 6);
    make_promise(e.pub, keys.number, hdr + 6);
    s.send_all(hdr, sizeof hdr);
    s.recv_all(vpub, 32);
    s.send_all(e.pub, 32);
    dh(e.priv, vpub, shared);
    derive(shared, e.pub, vpub, k1, k2, keys);
    secure_zero(shared, 32);
    auto* ch = new SecureChannel(std::move(s), k1, k2);
    ch->keys = keys;
    secure_zero(k1, 32); secure_zero(k2, 32);
    return ch;
}

static SecureChannel* viewer_keys(Link&& s, const Eph& e, uint8_t promise[32]) {
    uint8_t hdr[6 + 32], hpub[32], shared[32], k1[32], k2[32];
    s.recv_all(hdr, sizeof hdr);
    if (memcmp(hdr, MAGIC, 6) != 0) throw VersionError("The other PC has a different version of hexdesk. Put the same one on both PCs.");
    memcpy(promise, hdr + 6, 32);
    s.send_all(e.pub, 32);
    s.recv_all(hpub, 32);
    dh(e.priv, hpub, shared);
    SecureChannel::Session keys;
    derive(shared, hpub, e.pub, k1, k2, keys);
    secure_zero(shared, 32);
    auto* ch = new SecureChannel(std::move(s), k2, k1);
    ch->keys = keys;
    secure_zero(k1, 32); secure_zero(k2, 32);
    return ch;
}

static void identity_proof(const uint8_t shared[32], const char* role, const SecureChannel::Session& k, uint8_t out[32]) {
    Writer w;
    w.str16(std::string("hexdesk identity v1 ") + role).raw(k.eph_h, 32).raw(k.eph_v, 32);
    hmac_sha256(shared, 32, w.b.data(), w.b.size(), out);
}
static void write_identity(Writer& w, const Identity* me, const uint8_t peer_eph[32], const char* role, const SecureChannel::Session& k) {
    uint8_t shared[32], p[32] = {};
    PeerId id;
    if (me && me->valid() && dh_ok(me->priv, peer_eph, shared)) { id = me->id; identity_proof(shared, role, k, p); }
    w.raw(id.k, 32).raw(p, 32);
    secure_zero(shared, 32);
}
static PeerId read_identity(Reader& r, const Eph& e, const char* role, const SecureChannel::Session& k) {
    PeerId id;
    memcpy(id.k, r.raw(32), 32);
    const uint8_t* claimed = r.raw(32);
    if (!id.valid()) return id;
    uint8_t shared[32], p[32];
    if (!dh_ok(e.priv, id.k, shared)) throw NetError("invalid identity");
    identity_proof(shared, role, k, p);
    secure_zero(shared, 32);
    if (!ct_equal(p, claimed, 32)) throw NetError("invalid identity");
    return id;
}

SecureChannel* host_handshake(Link&& s, Hello& hello, std::string& sas, Bytes* resume) {
    Eph e;
    std::unique_ptr<SecureChannel> ch(host_keys(std::move(s), e));
    sas = four_digits(ch->keys);
    Bytes b;
    uint8_t t = ch->recv(b);
    if (t == M_RESUME && resume && !b.empty()) { *resume = b; return ch.release(); }
    size_t tl = sizeof(AUTH_TOKEN) - 1;
    if (t != M_AUTH || b.size() < tl || memcmp(b.data(), AUTH_TOKEN, tl) != 0) throw NetError("invalid introduction");
    Reader r(b.data() + tl, b.size() - tl);
    hello.name = clean_name(r.str16());
    if (hello.name.empty()) hello.name = "Someone";
    hello.quality = r.u8() % 3;
    if (r.left() >= 4 + 64) {
        hello.caps = r.u32();
        hello.id = read_identity(r, e, "viewer", ch->keys);
    }
    return ch.release();
}

void reveal_code(SecureChannel& ch) {
    if (ch.keys.told) return;
    ch.keys.told = true;
    ch.send(M_VERIFY, ch.keys.number, 32);
}

void send_auth_ok(SecureChannel& ch, const std::string& name, uint32_t caps, const Identity* me) {
    ch.trust();
    reveal_code(ch);
    Writer w;
    w.str16(name).str16(VERSION).u32(caps);
    write_identity(w, me, ch.keys.eph_v, "host", ch.keys);
    ch.send(M_AUTH_OK, w.b);
}

SecureChannel* viewer_handshake(Link&& s, const Hello& hello, std::string& host_name,
                                const std::function<void(const std::string&)>& on_sas, const Identity* me, HostInfo* info,
                                const PeerId* expected) {
    Eph e;
    uint8_t promise[32], p[32];
    std::unique_ptr<SecureChannel> ch(viewer_keys(std::move(s), e, promise));
    Writer w;
    w.raw(AUTH_TOKEN, sizeof(AUTH_TOKEN) - 1).str16(hello.name).u8((uint8_t)hello.quality).u32(hello.caps);
    write_identity(w, me, ch->keys.eph_h, "viewer", ch->keys);
    ch->send(M_AUTH, w.b);
    Bytes b;
    uint8_t t = ch->recv(b);
    if (t == M_REJECT) throw AuthError(std::string(b.begin(), b.end()));
    if (t != M_VERIFY || b.size() != 32) throw NetError("unexpected answer");
    memcpy(ch->keys.number, b.data(), 32);
    make_promise(ch->keys.eph_h, ch->keys.number, p);
    if (!ct_equal(p, promise, 32)) throw NetError("the verification failed, someone may be in between");
    if (on_sas) on_sas(four_digits(ch->keys));
    t = ch->recv(b);
    if (t == M_REJECT) throw AuthError(std::string(b.begin(), b.end()));
    if (t != M_AUTH_OK) throw NetError("unexpected answer");
    Reader r(b);
    host_name = clean_name(r.str16());
    HostInfo hi;
    if (r.left()) r.str16();
    if (r.left() >= 4 + 64) {
        hi.caps = r.u32();
        hi.id = read_identity(r, e, "host", ch->keys);
    }
    if (expected && expected->valid() && !(hi.id == *expected)) throw NetError("this PC no longer belongs to that person");
    if (info) *info = hi;
    ch->trust();
    return ch.release();
}

bool SecureChannel::redial(double until) {
    while (!closed && now_s() < until) {
        double t0 = now_s();
        try {
            Link l = dial_(closed);
            l.set_recv_timeout(9000);
            Eph e;
            uint8_t promise[32];
            std::unique_ptr<SecureChannel> fresh(viewer_keys(std::move(l), e, promise));
            Writer w;
            uint8_t p[32];
            proof(*fresh, "viewer", rx_seq_, p);
            w.raw(keys.id, 16).raw(p, 32).u64(rx_seq_);
            fresh->send(M_RESUME, w.b);
            Bytes b;
            uint8_t t = fresh->recv(b);
            if (t == M_REJECT) return false;
            if (t != M_RESUME_OK) throw NetError("unexpected answer");
            Reader r(b);
            const uint8_t* theirs = r.raw(32);
            uint64_t seen = r.u64();
            proof(*fresh, "host", seen, p);
            if (!ct_equal(p, theirs, 32)) throw NetError("not the same PC");
            adopt(*fresh, seen);
            return !closed;
        } catch (std::exception&) {
        }
        while (!closed && now_s() - t0 < 0.7) std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }
    return false;
}

bool SecureChannel::is_mine(const SecureChannel& fresh, const Bytes& ask) const {
    if (!survive_ || closed || ask.size() != 16 + 32 + 8) return false;
    Reader r(ask);
    const uint8_t *id = r.raw(16), *theirs = r.raw(32);
    uint8_t p[32];
    proof(fresh, "viewer", r.u64(), p);
    return ct_equal(id, keys.id, 16) && ct_equal(p, theirs, 32);
}

bool SecureChannel::resume(std::unique_ptr<SecureChannel> fresh, const Bytes& ask) {
    if (!is_mine(*fresh, ask)) return false;
    Reader r(ask);
    r.raw(48);
    uint64_t seen = r.u64();
    std::lock_guard<std::mutex> one(resume_mu_);
    link()->shutdown_both();
    {
        std::unique_lock<std::mutex> lk(park_mu_);
        if (!park_cv_.wait_for(lk, std::chrono::seconds(8), [&] { return closed || parked_; }) || closed) return false;
    }
    try {
        Writer w;
        uint8_t p[32];
        proof(*fresh, "host", rx_seq_, p);
        w.raw(p, 32).u64(rx_seq_);
        fresh->send(M_RESUME_OK, w.b);
    } catch (std::exception&) {
        return false;
    }
    adopt(*fresh, seen);
    return true;
}

void parse_addr(const std::string& text0, int default_port, std::string& host, int& port) {
    std::string text = trim(text0);
    port = default_port;
    if (!text.empty() && text[0] == '[') {
        auto e = text.find(']');
        host = text.substr(1, e - 1);
        if (e + 1 < text.size() && text[e + 1] == ':') port = atoi(text.c_str() + e + 2);
        return;
    }
    auto c = text.find(':');
    if (c != std::string::npos && text.find(':', c + 1) == std::string::npos) {
        host = text.substr(0, c);
        port = atoi(text.c_str() + c + 1);
    } else {
        host = text;
    }
}

}
