#include <algorithm>

#include "platform.hpp"

namespace hexdesk {

void Injector::track(std::vector<int>& v, int x, bool down) {
    auto it = std::find(v.begin(), v.end(), x);
    if (down && it == v.end()) v.push_back(x);
    if (!down && it != v.end()) v.erase(it);
}

void Injector::paste() {
    const int LCTRL = 0x1D, RCTRL = 0xE01D, V = 0x2F;
    bool ctrl = std::find(keys_down.begin(), keys_down.end(), LCTRL) != keys_down.end() ||
                std::find(keys_down.begin(), keys_down.end(), RCTRL) != keys_down.end();
    if (!ctrl) key(LCTRL, true);
    key(V, true);
    key(V, false);
    if (!ctrl) key(LCTRL, false);
}

void Injector::release_all() {
    auto k = keys_down;
    for (int sc : k) key(sc, false);
    auto b = buttons_down;
    for (int x : b) button(x, false);
}

void Injector::hand_over(Injector& to) {
    for (int sc : keys_down) to.key(sc, false);
    for (int x : buttons_down) to.button(x, false);
    keys_down.clear();
    buttons_down.clear();
}

}
