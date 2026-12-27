#include "code.hpp"

#include <cstring>
#include <vector>

#include "udp.hpp"

namespace hexdesk {

static const char* B32 = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";

static int b32_value(char c) {
    if (c >= 'a' && c <= 'z') c = (char)(c - 32);
    if (c == 'O') c = '0';
    if (c == 'I' || c == 'L') c = '1';
    const char* p = strchr(B32, c);
    return (p && c) ? (int)(p - B32) : -1;
}

static const uint32_t MASK25 = (1u << 25) - 1;
static const uint32_t KEYS[4] = {0x1F3A5C7, 0x0B9D2E4, 0x16C8F01, 0x0A4E7B3};

static uint32_t round_fn(uint32_t x, uint32_t k) {
    x ^= k;
    x *= 0x9E3779B1u;
    x ^= x >> 15;
    x *= 0x85EBCA77u;
    x ^= x >> 13;
    return x & MASK25;
}

static uint32_t check2(uint32_t ip, uint16_t port) { return ((ip * 2654435761u) ^ (port * 40503u)) >> 30; }

std::string encode_code(const Endpoint& e) {
    uint64_t v = (uint64_t)e.ip << 18 | (uint64_t)e.port << 2 | check2(e.ip, e.port);
    uint32_t L = (uint32_t)(v >> 25) & MASK25, R = (uint32_t)v & MASK25;
    for (int r = 0; r < 4; r++) {
        uint32_t t = L ^ round_fn(R, KEYS[r]);
        L = R;
        R = t;
    }
    v = (uint64_t)L << 25 | R;
    std::string out;
    for (int i = 9; i >= 0; i--) {
        out += B32[(v >> (5 * i)) & 31];
        if (i == 5) out += '-';
    }
    return out;
}

bool decode_code(const std::string& text, Endpoint& e) {
    std::vector<int> sym;
    for (char ch : text) {
        if (ch == '-' || ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == '.') continue;
        int x = b32_value(ch);
        if (x < 0) return false;
        sym.push_back(x);
    }
    if (sym.size() != 10) return false;
    uint64_t v = 0;
    for (int x : sym) v = v << 5 | (uint64_t)x;
    uint32_t L = (uint32_t)(v >> 25) & MASK25, R = (uint32_t)v & MASK25;
    for (int r = 3; r >= 0; r--) {
        uint32_t t = R ^ round_fn(L, KEYS[r]);
        R = L;
        L = t;
    }
    v = (uint64_t)L << 25 | R;
    uint32_t ip = (uint32_t)(v >> 18);
    uint16_t port = (uint16_t)(v >> 2);
    if (((uint32_t)v & 3) != check2(ip, port)) return false;
    e = Endpoint{ip, port};
    return e.valid();
}

std::string ipv4_str(uint32_t ip) {
    return std::to_string(ip >> 24) + "." + std::to_string((ip >> 16) & 255) + "." + std::to_string((ip >> 8) & 255) +
           "." + std::to_string(ip & 255);
}

bool is_private_ipv4(uint32_t ip) {
    uint8_t a = (uint8_t)(ip >> 24), b = (uint8_t)(ip >> 16);
    return a == 10 || (a == 172 && b >= 16 && b <= 31) || (a == 192 && b == 168) || (a == 100 && b >= 64 && b <= 127) ||
           (a == 169 && b == 254) || a == 127 || a == 0;
}

Link connect_code(const Endpoint& target, const std::function<void()>& on_waiting, const std::atomic<bool>* cancel) {
    return Link(default_hub()->connect(target, 90000, on_waiting, cancel));
}

}
