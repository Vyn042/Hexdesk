#pragma once
#include <chrono>
#include <cstdint>
#include <cstring>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

#include "crypto.hpp"

namespace hexdesk {

inline double now_s() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

struct Writer {
    Bytes b;
    Writer& u8(uint8_t v) { b.push_back(v); return *this; }
    Writer& u16(uint16_t v) { b.push_back((uint8_t)(v >> 8)); b.push_back((uint8_t)v); return *this; }
    Writer& i16(int16_t v) { return u16((uint16_t)v); }
    Writer& u32(uint32_t v) { for (int i = 3; i >= 0; i--) b.push_back((uint8_t)(v >> (8 * i))); return *this; }
    Writer& u64(uint64_t v) { for (int i = 7; i >= 0; i--) b.push_back((uint8_t)(v >> (8 * i))); return *this; }
    Writer& f64(double d) { uint64_t v; memcpy(&v, &d, 8); return u64(v); }
    Writer& raw(const void* p, size_t n) { b.insert(b.end(), (const uint8_t*)p, (const uint8_t*)p + n); return *this; }
    Writer& str16(const std::string& s) { u16((uint16_t)s.size()); return raw(s.data(), s.size()); }
};

struct Reader {
    const uint8_t* p;
    size_t n, pos = 0;
    Reader(const uint8_t* d, size_t len) : p(d), n(len) {}
    explicit Reader(const Bytes& b) : p(b.data()), n(b.size()) {}
    void need(size_t k) const { if (pos + k > n) throw std::runtime_error("truncated message"); }
    uint8_t u8() { need(1); return p[pos++]; }
    uint16_t u16() { need(2); uint16_t v = (uint16_t)(p[pos] << 8 | p[pos + 1]); pos += 2; return v; }
    int16_t i16() { return (int16_t)u16(); }
    uint32_t u32() { need(4); uint32_t v = 0; for (int i = 0; i < 4; i++) v = v << 8 | p[pos++]; return v; }
    uint64_t u64() { need(8); uint64_t v = 0; for (int i = 0; i < 8; i++) v = v << 8 | p[pos++]; return v; }
    double f64() { uint64_t v = u64(); double d; memcpy(&d, &v, 8); return d; }
    const uint8_t* raw(size_t k) { need(k); const uint8_t* r = p + pos; pos += k; return r; }
    std::string str16() { uint16_t k = u16(); const uint8_t* r = raw(k); return std::string((const char*)r, k); }
    size_t left() const { return n - pos; }
};

struct Config {
    std::map<std::string, std::string> kv;
    std::string path;
    static Config load();
    void save() const;
    std::string get(const std::string& k, const std::string& def = "") const {
        auto it = kv.find(k);
        return it == kv.end() ? def : it->second;
    }
};

std::string config_dir();
void adopt_settings(const std::string& from, const std::string& to);
std::string downloads_dir();
std::string received_dir();
std::string hostname();
std::string session_name();
std::string clean_name(const std::string& s);
std::string display_name(const Config& cfg);
std::string trim(const std::string& s);
std::vector<std::string> split(const std::string& s, char sep);
std::string fmt_size(uint64_t n);

#ifdef _WIN32
std::wstring widen(const std::string& s);
std::string narrow(const std::wstring& s);
#endif

}
