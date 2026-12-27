#include "people.hpp"

#include <algorithm>
#include <ctime>
#include <fstream>

#include "code.hpp"

#ifdef _WIN32
#include <windows.h>
#include <dpapi.h>
#pragma comment(lib, "crypt32.lib")
#else
#include <sys/stat.h>
#endif

namespace hexdesk {

namespace {

std::string to_hex(const Bytes& b) {
    static const char* d = "0123456789abcdef";
    std::string s;
    for (uint8_t x : b) { s += d[x >> 4]; s += d[x & 15]; }
    return s;
}
Bytes from_hex(const std::string& s) {
    Bytes b;
    auto v = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : 0; };
    for (size_t i = 0; i + 1 < s.size(); i += 2) b.push_back((uint8_t)(v(s[i]) << 4 | v(s[i + 1])));
    return b;
}

Bytes guard(const uint8_t* p, size_t n, bool protect) {
#ifdef _WIN32
    DATA_BLOB in{(DWORD)n, (BYTE*)p}, out{};
    BOOL ok = protect ? CryptProtectData(&in, L"hexdesk", nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)
                      : CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out);
    if (!ok) return {};
    Bytes r(out.pbData, out.pbData + out.cbData);
    secure_zero(out.pbData, out.cbData);
    LocalFree(out.pbData);
    return r;
#else
    (void)protect;
    return Bytes(p, p + n);
#endif
}

}

People::People(const std::string& path) : path_(path) {
    if (path_.empty()) path_ = config_dir() +
#ifdef _WIN32
                               "\\personnes.txt";
#else
                               "/personnes.txt";
#endif
    {
#ifdef _WIN32
        std::ifstream f(widen(path_));
#else
        std::ifstream f(path_);
#endif
        std::string line;
        while (std::getline(f, line)) {
            line = trim(line);
            if (line.rfind("cle=", 0) == 0) {
                Bytes sealed = from_hex(line.substr(4)), k = guard(sealed.data(), sealed.size(), false);
                if (k.size() == 32) me_.set_private(k.data());
                if (!k.empty()) secure_zero(k.data(), k.size());
            } else if (line.rfind("personne=", 0) == 0) {
                auto p = split(line.substr(9), '|');
                if (p.size() < 4) continue;
                Person x;
                x.id = PeerId::from_hex(p[0]);
                x.when = atoll(p[1].c_str());
                x.code = p[2];
                x.name = clean_name(line.substr(9 + p[0].size() + p[1].size() + p[2].size() + 3));
                if (x.id.valid() && !x.name.empty() && list_.size() < MAX) list_.push_back(x);
            }
        }
    }
    if (!me_.valid()) {
        me_.generate();
        list_.clear();
        save();
    }
}

void People::save() const {
#ifdef _WIN32
    std::ofstream f(widen(path_), std::ios::trunc);
#else
    { std::ofstream touch(path_, std::ios::app); }
    chmod(path_.c_str(), 0600);
    std::ofstream f(path_, std::ios::trunc);
#endif
    f << "cle=" << to_hex(guard(me_.priv, 32, true)) << "\n";
    for (auto& p : list_) f << "personne=" << p.id.hex() << "|" << p.when << "|" << p.code << "|" << p.name << "\n";
}

std::vector<Person> People::list() const {
    std::lock_guard<std::mutex> lk(mu_);
    return list_;
}

void People::met(const PeerId& id, const std::string& name, const std::string& code) {
    if (!id.valid() || id == me_.id) return;
    std::function<void()> cb;
    {
        std::lock_guard<std::mutex> lk(mu_);
        Person p;
        for (auto& x : list_) if (x.id == id) p = x;
        p.id = id;
        p.name = clean_name(name);
        if (p.name.empty()) p.name = "No name";
        Endpoint e;
        if (decode_code(code, e)) p.code = encode_code(e);
        p.when = (int64_t)time(nullptr);
        list_.erase(std::remove_if(list_.begin(), list_.end(), [&](const Person& x) { return x.id == id; }), list_.end());
        list_.insert(list_.begin(), p);
        if (list_.size() > MAX) list_.resize(MAX);
        save();
        cb = changed_;
    }
    if (cb) cb();
}

void People::forget(const PeerId& id) {
    std::function<void()> cb;
    {
        std::lock_guard<std::mutex> lk(mu_);
        list_.erase(std::remove_if(list_.begin(), list_.end(), [&](const Person& x) { return x.id == id; }), list_.end());
        save();
        cb = changed_;
    }
    if (cb) cb();
}

bool People::get(const PeerId& id, Person& out) const {
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& x : list_) if (id.valid() && x.id == id) { out = x; return true; }
    return false;
}

bool People::by_name(const std::string& name, Person& out) const {
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& x : list_) if (x.name == clean_name(name)) { out = x; return true; }
    return false;
}

bool People::contact(const PeerId& id, Contact& out) const {
    out.me = me_.id;
    out.them = id;
    return me_.pair_with(id, out.pair);
}

std::vector<Contact> People::contacts() const {
    std::vector<Contact> v;
    for (auto& p : list()) {
        Contact c;
        if (contact(p.id, c)) v.push_back(c);
    }
    return v;
}

void People::on_change(std::function<void()> f) {
    std::lock_guard<std::mutex> lk(mu_);
    changed_ = std::move(f);
}

}
