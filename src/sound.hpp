#pragma once
#include <atomic>
#include <functional>
#include <memory>
#include <thread>
#include <vector>

#include "util.hpp"

namespace hexdesk {

constexpr int SOUND_RATE = 48000, SOUND_FRAME = 480;

Bytes sound_pack(const int16_t* pcm, int frames, bool exact);
bool sound_unpack(const uint8_t* d, size_t n, std::vector<int16_t>& pcm);

class SoundCapture {
public:
    static std::unique_ptr<SoundCapture> start(std::function<void(const int16_t* pcm)> on_frame);
    virtual ~SoundCapture() = default;
    virtual bool working() const = 0;
};

class SoundPlayer {
public:
    static std::unique_ptr<SoundPlayer> start();
    virtual ~SoundPlayer() = default;
    virtual void play(const int16_t* pcm, int frames) = 0;
};
bool sound_supported();

class SoundQueue {
public:
    void push(const int16_t* pcm, int frames);
    void pull(int16_t* out, int frames);
    int ready() const { return (int)(q_.size() - pos_) / 2; }
    static constexpr int START = SOUND_RATE * 40 / 1000, MAX = SOUND_RATE * 160 / 1000;
private:
    std::vector<int16_t> q_;
    size_t pos_ = 0;
    bool playing_ = false;
    int16_t last_[2] = {0, 0};
};

}
