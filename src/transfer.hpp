#pragma once
#include <atomic>
#include <functional>
#include <string>
#include <vector>

#include "files.hpp"
#include "net.hpp"

namespace hexdesk {

constexpr uint32_t FROM_HOST = 0x80000000u;

std::string send_entries(SecureChannel& ch, uint32_t id, const std::vector<SendEntry>& list, uint64_t total,
                         const std::function<bool()>& stop, std::atomic<uint64_t>* done = nullptr);

enum class Rx { more, finished, failed };
Rx receive_file_message(FileReceiver& rx, uint8_t type, const Bytes& body, std::vector<std::string>& items, std::string& err);

}
