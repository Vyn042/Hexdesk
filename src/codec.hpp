#pragma once
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include "util.hpp"

namespace hexdesk {

constexpr int TILE = 64;

struct Frame {
    int w = 0, h = 0;
    std::vector<uint32_t> px;
    void resize(int W, int H) { w = W; h = H; px.assign((size_t)W * H, 0); }
};

class ThreadPool {
public:
    explicit ThreadPool(int n = 0);
    ~ThreadPool();
    void parallel_for(int count, const std::function<void(int index, int worker)>& fn);
    int size() const { return (int)workers.size() + 1; }
private:
    void loop(int id);
    std::vector<std::thread> workers;
    std::mutex mu;
    std::condition_variable cv, done_cv;
    const std::function<void(int, int)>* job = nullptr;
    int next = 0, count = 0, remaining = 0;
    uint64_t gen = 0;
    bool stop = false;
};

void encode_tile(const uint32_t* src, int stride, int w, int h, int q, Bytes& out);
bool decode_tile(const uint8_t* data, size_t n, uint32_t* dst, int stride, int w, int h, int q);

class ScreenEncoder {
public:
    ScreenEncoder();
    bool encode(const Frame& cur, int q, bool full, bool refine, Bytes& out);
    bool has_lossy() const { return lossy_count > 0; }
    int last_tiles = 0;
private:
    Frame prev;
    std::vector<uint8_t> lossy;
    int lossy_count = 0;
    ThreadPool pool;
    std::vector<Bytes> bufs;
};

class ScreenDecoder {
public:
    bool apply(const uint8_t* data, size_t n);
    Frame frame;
private:
    ThreadPool pool;
};

}
