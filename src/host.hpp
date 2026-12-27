#pragma once
#include <atomic>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "net.hpp"
#include "people.hpp"

namespace hexdesk {

class Session;
class UdpHub;

class HostServer {
public:
    using Notify = std::function<void(const std::string&, const std::string&)>;
    HostServer(Config& cfg, Notify notify, bool auto_accept = false, int port = DIRECT_PORT, bool loopback_only = false);
    ~HostServer();
    void start();
    void attach_udp(std::shared_ptr<UdpHub> hub);
    void disconnect();
    bool busy() const;
    bool full_access = false;
    int default_perms() const;
    void ask_session_admin();
    std::shared_ptr<People> people;

private:
    struct Tasks {
        std::mutex mu;
        std::condition_variable cv;
        int active = 0;
        bool closed = false;
        bool enter() { std::lock_guard<std::mutex> lk(mu); if (closed) return false; active++; return true; }
        void leave() { std::lock_guard<std::mutex> lk(mu); active--; cv.notify_all(); }
    };
    std::shared_ptr<Tasks> tasks = std::make_shared<Tasks>();
    struct Door {
        std::mutex mu;
        std::multiset<uint32_t> in;
        static std::shared_ptr<void> enter(const std::shared_ptr<Door>& door, uint32_t ip);
    };
    std::shared_ptr<Door> door = std::make_shared<Door>();
    void listen_loop();
    void handle(Link s, std::string peer);
    Config& cfg;
    Notify notify;
    bool auto_accept;
    int port;
    bool loopback;
    mutable std::mutex mu;
    std::shared_ptr<Session> session;
    bool asking = false;
    std::map<uint32_t, std::vector<double>> refusals;
    std::atomic<bool> running{true};
};

}
