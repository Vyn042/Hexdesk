#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <string>

#include "net.hpp"

namespace hexdesk {

std::string encode_code(const Endpoint& e);
bool decode_code(const std::string& text, Endpoint& e);
std::string ipv4_str(uint32_t ip);
bool is_private_ipv4(uint32_t ip);

Link connect_code(const Endpoint& target, const std::function<void()>& on_waiting,
                  const std::atomic<bool>* cancel = nullptr);

}
