#pragma once
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "net.hpp"

namespace hexdesk {

class UdpHub;

struct YieldError : NetError { using NetError::NetError; };

struct UdpSock {
    sock_t s = HD_BAD_SOCK;
    ~UdpSock();
    void send_to(const Endpoint& to, const uint8_t* p, size_t n) const;
};

class RudpConn {
public:
    ~RudpConn();
    void send_all(const void* p, size_t n);
    void recv_all(void* p, size_t n);
    bool wait_readable(int ms);
    void set_recv_timeout(int ms);
    void set_patience(double seconds);
    void trust();
    void close();
    Endpoint peer() const;
    bool alive() const;
    size_t backlog() const;
    double rtt() const;
    double queue_delay() const;

private:
    friend class UdpHub;
    struct Seg {
        uint32_t seq = 0;
        Bytes data;
        double born = 0, sent = 0;
        int tx = 0, dup = 0;
        bool lost = false;
    };
    RudpConn(std::shared_ptr<UdpSock> sock, uint32_t id, Endpoint peer);
    void on_packet(uint8_t type, const uint8_t* p, size_t n, double now);
    void on_timer(double now);
    void flush_locked(double now);
    void transmit_locked(Seg& s, double now);
    void send_ack_locked(double now);
    void process_ack_locked(uint32_t ack, uint16_t wnd, uint64_t sack, double now);
    uint16_t rcv_window_locked() const;
    void raw_send(const Bytes& pkt);
    void kill();

    std::shared_ptr<UdpSock> sock_;
    uint32_t id_;
    Endpoint peer_;
    mutable std::mutex mu_;
    std::condition_variable cv_;
    bool closed_ = false, peer_fin_ = false, dead_ = false;
    std::atomic<bool> stranger_{false};
    double last_rx_ = 0, last_tx_ = 0, last_loss_ = 0, closed_at_ = 0;
    std::deque<Seg> unsent_;
    std::map<uint32_t, Seg> inflight_;
    uint32_t snd_nxt_ = 1;
    size_t queued_ = 0, lost_ = 0;
    double last_progress_ = 0;
    double sojourn_ = 0;
    double cwnd_ = 24, ssthresh_ = 1e9, srtt_ = 0, min_rtt_ = 1e9, rttvar_ = 0, rto_ = 0.3;
    uint32_t peer_wnd_ = 512;
    uint32_t rcv_nxt_ = 1;
    std::map<uint32_t, Bytes> ooo_;
    size_t ooo_bytes_ = 0;
    Bytes rbuf_;
    size_t rpos_ = 0;
    int recv_timeout_ms_ = 0;
    double patience_ = 15;
};

class UdpHub : public std::enable_shared_from_this<UdpHub> {
public:
    static std::shared_ptr<UdpHub> create(uint16_t preferred_port);
    ~UdpHub();
    uint16_t port() const { return port_; }
    Endpoint public_endpoint() const;
    bool stun_answered() const;
    bool cone_nat() const;
    void set_on_change(std::function<void()> f);

    void set_listener(std::function<void(std::shared_ptr<RudpConn>)> on_accept);
    void set_alias(const Endpoint& e);
    void punch(const Endpoint& target, int seconds);
    std::shared_ptr<RudpConn> connect(const Endpoint& target, int timeout_ms, const std::function<void()>& on_slow,
                                      const std::atomic<bool>* cancel = nullptr);
    void set_knocker(std::function<void(const Endpoint& target)> f);
    void refresh();
    void set_loss(double p) { loss_ = p; }
    void set_filter(bool on) { filter_ = on; }

private:
    friend class RudpConn;
    UdpHub() = default;
    void loop();
    void handle(const Endpoint& from, const uint8_t* p, size_t n, double now);
    void send_to(const Endpoint& to, const uint8_t* p, size_t n);
    void stun_send(double now);
    bool is_me(const Endpoint& target) const;
    struct Pending { Endpoint target; double start; bool yielded = false; };
    std::shared_ptr<UdpSock> sock_ = std::make_shared<UdpSock>();
    uint16_t port_ = 0;
    std::thread th_;
    std::atomic<bool> stop_{false};
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::map<uint32_t, std::shared_ptr<RudpConn>> conns_;
    std::map<uint32_t, Endpoint> synack_;
    std::map<uint32_t, Pending> pending_;
    std::function<void(std::shared_ptr<RudpConn>)> on_accept_;
    Endpoint alias_, lan_;
    double next_lan_ = 0;
    std::function<void()> on_change_;
    std::function<void(const Endpoint&)> knocker_;
    std::vector<std::pair<Endpoint, double>> punches_;
    double last_punch_ = 0;
    std::vector<Endpoint> stun_servers_;
    std::map<std::string, int> stun_tid_;
    std::map<int, Endpoint> stun_seen_;
    Endpoint public_;
    double next_stun_ = 0;
    std::atomic<double> loss_{0};
    std::atomic<bool> filter_{false};
};

std::shared_ptr<UdpHub> default_hub();

}
