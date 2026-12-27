#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace hexdesk {

uint32_t local_ipv4();
uint32_t gateway_ipv4();
std::string nat_diagnostic();

struct NatState {
    enum Phase { SEARCHING, OPEN, LOCAL_ONLY } phase = SEARCHING;
    std::string method;
    uint32_t external_ip = 0;
    uint16_t external_port = 0;
    uint32_t lan_ip = 0;
    std::string detail;
};

class PortOpener {
public:
    PortOpener(uint16_t internal_port, std::function<void()> on_change);
    ~PortOpener();
    void start();
    void retry();
    void stop();
    NatState state() const;

private:
    void loop();
    bool try_upnp(uint32_t lan, NatState& st);
    bool try_natpmp(uint32_t lan, NatState& st);
    void remove_mapping();
    uint16_t internal_port;
    std::function<void()> on_change;
    mutable std::mutex mu;
    std::condition_variable cv;
    NatState st;
    bool stopping = false, retry_now = false;
    std::thread th;
    std::string upnp_control, upnp_service;
    uint32_t natpmp_gw = 0;
    uint16_t mapped_port = 0;
};

}
