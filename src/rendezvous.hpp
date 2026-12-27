#pragma once
#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "net.hpp"
#include "people.hpp"

namespace hexdesk {

class Rendezvous {
public:
    using Brokers = std::vector<std::pair<std::string, int>>;
    static Brokers public_brokers();
    explicit Rendezvous(const Brokers& brokers = public_brokers());
    ~Rendezvous();
    void listen(const Endpoint& me);
    void on_knock(std::function<void(const Endpoint& from)> f);
    void knock(const Endpoint& target, const Endpoint& me);
    void set_contacts(const std::vector<Contact>& c);
    bool find(const Contact& who, const std::function<Endpoint()>& me, double seconds, const std::atomic<bool>* cancel, Endpoint& out);
    void wake();
    bool online() const;
    void allow_local(bool on) { allow_local_ = on; }

private:
    struct Keys { std::string topic; uint8_t key[32]; };
    struct Broker {
        std::string host;
        int port = 0;
        std::atomic<bool> up{false};
        std::vector<Bytes> outbox;
        std::atomic<bool> check{false};
        std::thread th;
    };
    struct Inbox { Keys k; size_t contact; };
    static Keys derive(const Endpoint& code);
    void loop(Broker& b);
    void session(Broker& b);
    void publish(const Keys& k, const Bytes& plain);
    static Keys contact_keys(const Contact& c, const PeerId& sender, int64_t day);
    void refresh_topics_locked();
    void received_contact(const Inbox& in, const uint8_t* p, size_t n);
    void received(const std::string& topic, const uint8_t* p, size_t n);
    std::vector<std::unique_ptr<Broker>> brokers_;
    mutable std::mutex mu_;
    std::function<void(const Endpoint&)> on_knock_;
    Endpoint me_;
    Keys mine_{};
    Endpoint last_target_;
    Keys target_{};
    std::vector<double> recent_;
    std::vector<Contact> contacts_;
    std::vector<Inbox> inbox_;
    int64_t day_ = 0;
    std::map<std::string, Endpoint> answers_;
    std::condition_variable cv_;
    std::atomic<bool> stop_{false}, allow_local_{false};
};

class UdpHub;
void attach_rendezvous(const std::shared_ptr<UdpHub>& hub, const std::shared_ptr<Rendezvous>& rv);

}
