#pragma once
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "net.hpp"

namespace hexdesk {

struct Person {
    PeerId id;
    std::string name, code;
    int64_t when = 0;
};

struct Contact {
    PeerId me, them;
    uint8_t pair[32] = {};
};

class People {
public:
    static constexpr size_t MAX = 4;
    explicit People(const std::string& path = "");
    const Identity& me() const { return me_; }
    std::vector<Person> list() const;
    void met(const PeerId& id, const std::string& name, const std::string& code);
    void forget(const PeerId& id);
    bool get(const PeerId& id, Person& out) const;
    bool by_name(const std::string& name, Person& out) const;
    bool contact(const PeerId& id, Contact& out) const;
    std::vector<Contact> contacts() const;
    void on_change(std::function<void()> f);

private:
    void save() const;
    std::string path_;
    Identity me_;
    mutable std::mutex mu_;
    std::vector<Person> list_;
    std::function<void()> changed_;
};

}
