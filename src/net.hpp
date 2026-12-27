#pragma once
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>

#include "util.hpp"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET sock_t;
#define HD_BAD_SOCK INVALID_SOCKET
#else
typedef int sock_t;
#define HD_BAD_SOCK (-1)
#endif

namespace hexdesk {

constexpr const char* VERSION = "3.3";
constexpr int DIRECT_PORT = 7070;
constexpr size_t STRANGERS = 16, STRANGERS_EACH = 4;
constexpr size_t STRANGER_MESSAGE = 4096;
constexpr double STRANGER_TIME = 10;

enum Msg : uint8_t {
    M_AUTH_OK = 0x01, M_REJECT = 0x02, M_VIDEO = 0x03, M_INFO = 0x04, M_CURSOR = 0x05,
    M_PONG = 0x06, M_FILE_STATUS = 0x07, M_PERMS = 0x08,
    M_PEER_CURSOR = 0x09,
    M_SCREENS = 0x0A,
    M_SOUND = 0x0C,
    M_HOLD = 0x0D,
    M_RESUME_OK = 0x0E,
    M_VERIFY = 0x0F,
    M_AUTH = 0x10, M_ACK = 0x11, M_MOUSE_MOVE = 0x12, M_MOUSE_BTN = 0x13, M_WHEEL = 0x14,
    M_KEY = 0x15, M_PING = 0x16, M_REFRESH = 0x17, M_QUALITY = 0x18, M_CLIP_REQUEST = 0x19,
    M_SCREEN = 0x1A,
    M_SOUND_ON = 0x1B,
    M_RESUME = 0x1C,
    M_FILE_BEGIN = 0x30, M_FILE_ENTRY = 0x31, M_FILE_DATA = 0x32, M_FILE_END = 0x33,
    M_FILE_CANCEL = 0x34,
    M_FILE_OFFER = 0x35, M_FILE_PULL = 0x36,
    M_CLIP_TEXT = 0x20, M_BYE = 0x21,
    M_SEEN = 0xF0, M_SKIP = 0xF1,
};

enum Cap : uint32_t { CAP_RESUME = 2, CAP_SOUND = 4 };
enum : uint8_t { HOLD_NONE = 0, HOLD_SECURE = 1, HOLD_ADMIN = 2 };

enum Quality : uint8_t { Q_SPEED = 0, Q_AUTO = 1, Q_BEST = 2 };

enum : int { PC_VISIBLE = 1, PC_BUSY = 2 };
enum Perm : int { P_INPUT = 1, P_CLIPBOARD = 2, P_FILES = 4, P_SOUND = 8, P_ALL = 15,
                  P_ADMIN = 16 };
std::string perms_text(int perms);

struct NetError : std::runtime_error { using std::runtime_error::runtime_error; };
struct AuthError : std::runtime_error { using std::runtime_error::runtime_error; };
struct VersionError : NetError { using NetError::NetError; };

void net_init();

class Socket {
public:
    sock_t s = HD_BAD_SOCK;
    Socket() = default;
    explicit Socket(sock_t x) : s(x) {}
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    Socket(Socket&& o) noexcept : s(o.s) { o.s = HD_BAD_SOCK; }
    Socket& operator=(Socket&& o) noexcept { close(); s = o.s; o.s = HD_BAD_SOCK; return *this; }
    ~Socket() { close(); }

    static Socket connect_to(const std::string& host, int port, int timeout_ms = 10000);
    static Socket listen_on(int port, bool loopback_only = false);
    Socket accept(std::string* peer = nullptr) const;
    bool valid() const { return s != HD_BAD_SOCK; }
    void send_all(const void* p, size_t n);
    void recv_all(void* p, size_t n);
    std::string recv_line(size_t limit = 1024);
    void send_line(const std::string& l) { std::string x = l + "\n"; send_all(x.data(), x.size()); }
    bool wait_readable(int timeout_ms) const;
    void set_recv_timeout(int ms);
    void tune();
    void shutdown_both();
    void close();
};

struct Endpoint {
    uint32_t ip = 0;
    uint16_t port = 0;
    bool valid() const { return ip && port; }
    bool operator==(const Endpoint& o) const { return ip == o.ip && port == o.port; }
    bool operator!=(const Endpoint& o) const { return !(*this == o); }
    bool operator<(const Endpoint& o) const { return ip < o.ip || (ip == o.ip && port < o.port); }
    std::string str() const;
};

class RudpConn;
class Link {
public:
    Link() = default;
    Link(Socket&& s) : tcp(std::move(s)) {}
    explicit Link(std::shared_ptr<RudpConn> c) : udp(std::move(c)) {}
    Link(Link&&) = default;
    Link& operator=(Link&&) = default;
    ~Link();
    void send_all(const void* p, size_t n);
    void recv_all(void* p, size_t n);
    void set_recv_timeout(int ms);
    void set_deadline(double at) { deadline_ = at; }
    void trust();
    bool wait_readable(int ms);
    void shutdown_both();
    bool is_udp() const { return (bool)udp; }
    size_t backlog() const;
    double rtt() const;
    double queue_delay() const;
    void set_patience(double s);
    std::string peer() const;
    Socket tcp;
    std::shared_ptr<RudpConn> udp;
    std::shared_ptr<void> seat;

private:
    double deadline_ = 0;
};

struct PeerId {
    uint8_t k[32] = {};
    bool valid() const { for (uint8_t b : k) if (b) return true; return false; }
    bool operator==(const PeerId& o) const { return memcmp(k, o.k, 32) == 0; }
    std::string hex() const;
    static PeerId from_hex(const std::string& s);
};
struct Identity {
    uint8_t priv[32] = {};
    PeerId id;
    bool valid() const { return id.valid(); }
    void generate();
    void set_private(const uint8_t p[32]);
    bool pair_with(const PeerId& them, uint8_t out[32]) const;
};

class SecureChannel {
public:
    SecureChannel(Link&& link, const uint8_t send_key[32], const uint8_t recv_key[32]);
    ~SecureChannel();
    void send(uint8_t type, const uint8_t* body = nullptr, size_t n = 0);
    void send(uint8_t type, const Bytes& b) { send(type, b.data(), b.size()); }
    uint8_t recv(Bytes& body);
    void close();
    std::shared_ptr<Link> link() const;
    void set_recv_timeout(int ms) { link()->set_recv_timeout(ms); }
    void trust();
    std::atomic<uint64_t> bytes_sent{0}, bytes_recv{0};
    std::atomic<bool> closed{false};

    using State = std::function<void(bool up)>;
    using Dial = std::function<Link(const std::atomic<bool>& stop)>;
    void survive(double seconds, State on_state, Dial dial = nullptr);
    bool up() const { return up_; }
    bool is_mine(const SecureChannel& fresh, const Bytes& ask) const;
    bool resume(std::unique_ptr<SecureChannel> fresh, const Bytes& ask);

    struct Session {
        uint8_t id[16] = {}, secret[32] = {}, eph_h[32] = {}, eph_v[32] = {};
        uint8_t digits[32] = {}, number[32] = {};
        bool told = false;
    } keys;

private:
    struct Kept { uint8_t type; bool stale; Bytes body; };
    void put(uint8_t type, const uint8_t* body, size_t n);
    uint8_t take(Bytes& body);
    void trim(uint64_t seen);
    void adopt(SecureChannel& fresh, uint64_t seen);
    bool wait_back();
    bool redial(double until);
    void proof(const SecureChannel& fresh, const char* role, uint64_t seen, uint8_t out[32]) const;
    mutable std::mutex link_mu_;
    std::shared_ptr<Link> link_;
    uint8_t tx_key[32], rx_key[32];
    uint64_t tx_n = 0, rx_n = 0;
    std::mutex tx_mu;
    Bytes rx_buf, tx_buf;
    size_t rx_max_ = STRANGER_MESSAGE;
    std::atomic<bool> survive_{false}, up_{true};
    double window_ = 0;
    State on_state_;
    Dial dial_;
    std::mutex kept_mu_;
    std::condition_variable kept_cv_;
    std::deque<Kept> kept_;
    uint64_t kept_base_ = 0;
    size_t kept_bytes_ = 0;
    uint64_t rx_seq_ = 0, rx_told_ = 0;
    size_t rx_since_ = 0;
    std::mutex resume_mu_, park_mu_;
    std::condition_variable park_cv_;
    bool parked_ = false, resumed_ = false;
};

struct Hello {
    std::string name;
    int quality = Q_AUTO;
    uint32_t caps = 0;
    PeerId id;
};
struct HostInfo { uint32_t caps = 0; PeerId id; };

SecureChannel* host_handshake(Link&& s, Hello& hello, std::string& sas, Bytes* resume = nullptr);
void reveal_code(SecureChannel& ch);
void send_auth_ok(SecureChannel& ch, const std::string& name, uint32_t caps, const Identity* me);
SecureChannel* viewer_handshake(Link&& s, const Hello& hello, std::string& host_name,
                                const std::function<void(const std::string&)>& on_sas = nullptr,
                                const Identity* me = nullptr, HostInfo* info = nullptr, const PeerId* expected = nullptr);

void parse_addr(const std::string& text, int default_port, std::string& host, int& port);

}
