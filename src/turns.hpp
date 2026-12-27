#pragma once
#include <cstdlib>
#include <mutex>

namespace hexdesk {

class Turns {
public:
    enum Who { LOCAL = 0, REMOTE = 1 };
    enum Result { REFUSED = 0, KEPT = 1, TOOK = 2 };
    static constexpr double HOLD = 0.7;
    static constexpr double HELD_MAX = 10.0;
    static constexpr int SHAKE = 4;
    static constexpr double SHAKE_T = 0.5;

    Result move(Who w, int dx, int dy, double now) {
        std::lock_guard<std::mutex> lk(mu_);
        Shake& s = shake_[w];
        if (now - s.since > SHAKE_T) s = Shake{now, 0, 0};
        s.x += dx;
        s.y += dy;
        if (std::abs(s.x) + std::abs(s.y) >= SHAKE) {
            s = Shake{now, 0, 0};
            return use_locked(w, now);
        }
        return owner_ == w ? KEPT : REFUSED;
    }
    Result use(Who w, double now) {
        std::lock_guard<std::mutex> lk(mu_);
        return use_locked(w, now);
    }
    Result press(Who w, int button, bool down, double now) {
        std::lock_guard<std::mutex> lk(mu_);
        const unsigned bit = 1u << (button & 31);
        if (!down) {
            if (!(held_[w] & bit)) return REFUSED;
            held_[w] &= ~bit;
            last_[w] = now;
            return KEPT;
        }
        Result r = use_locked(w, now);
        if (r != REFUSED) held_[w] |= bit;
        return r;
    }
    bool held(Who w, int button) const {
        std::lock_guard<std::mutex> lk(mu_);
        return (held_[w] & (1u << (button & 31))) != 0;
    }
    void release_all(Who w) { std::lock_guard<std::mutex> lk(mu_); held_[w] = 0; }
    unsigned take_dropped() {
        std::lock_guard<std::mutex> lk(mu_);
        unsigned d = dropped_;
        dropped_ = 0;
        return d;
    }
    void reset() {
        std::lock_guard<std::mutex> lk(mu_);
        owner_ = LOCAL;
        held_[0] = held_[1] = dropped_ = 0;
        last_[0] = last_[1] = NEVER;
        shake_[0] = shake_[1] = Shake{};
    }
    Who owner() const { std::lock_guard<std::mutex> lk(mu_); return owner_; }
    bool busy(Who w, double now) const { std::lock_guard<std::mutex> lk(mu_); return busy_locked(w, now); }

private:
    static constexpr double NEVER = -1e9;
    struct Shake { double since = NEVER; int x = 0, y = 0; };
    bool busy_locked(Who w, double now) const {
        double idle = now - last_[w];
        return owner_ == w && (idle < HOLD || (held_[w] && idle < HELD_MAX));
    }
    Result use_locked(Who w, double now) {
        Who other = w == LOCAL ? REMOTE : LOCAL;
        if (busy_locked(other, now)) return REFUSED;
        Result r = owner_ == w ? KEPT : TOOK;
        if (r == TOOK) {
            dropped_ |= held_[other];
            held_[other] = 0;
        }
        owner_ = w;
        last_[w] = now;
        return r;
    }
    mutable std::mutex mu_;
    Who owner_ = LOCAL;
    unsigned held_[2] = {0, 0}, dropped_ = 0;
    double last_[2] = {NEVER, NEVER};
    Shake shake_[2];
};

}
