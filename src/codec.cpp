#include "codec.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>

namespace hexdesk {

ThreadPool::ThreadPool(int n) {
    if (n <= 0) n = (int)std::max(1u, std::min(16u, std::thread::hardware_concurrency()));
    for (int i = 1; i < n; i++) workers.emplace_back([this, i] { loop(i); });
}

ThreadPool::~ThreadPool() {
    { std::lock_guard<std::mutex> lk(mu); stop = true; }
    cv.notify_all();
    for (auto& t : workers) t.join();
}

void ThreadPool::loop(int id) {
    uint64_t seen = 0;
    for (;;) {
        const std::function<void(int, int)>* j;
        {
            std::unique_lock<std::mutex> lk(mu);
            cv.wait(lk, [&] { return stop || gen != seen; });
            if (stop) return;
            seen = gen;
            j = job;
        }
        for (;;) {
            int i;
            {
                std::lock_guard<std::mutex> lk(mu);
                if (gen != seen || next >= count) break;
                i = next++;
            }
            (*j)(i, id);
            std::lock_guard<std::mutex> lk(mu);
            if (--remaining == 0) done_cv.notify_all();
        }
    }
}

void ThreadPool::parallel_for(int n, const std::function<void(int, int)>& fn) {
    if (n <= 0) return;
    if (workers.empty() || n == 1) {
        for (int i = 0; i < n; i++) fn(i, 0);
        return;
    }
    {
        std::lock_guard<std::mutex> lk(mu);
        job = &fn;
        next = 0;
        count = n;
        remaining = n;
        gen++;
    }
    cv.notify_all();
    for (;;) {
        int i;
        {
            std::lock_guard<std::mutex> lk(mu);
            if (next >= count) break;
            i = next++;
        }
        fn(i, 0);
        std::lock_guard<std::mutex> lk(mu);
        if (--remaining == 0) done_cv.notify_all();
    }
    std::unique_lock<std::mutex> lk(mu);
    done_cv.wait(lk, [&] { return remaining == 0; });
    job = nullptr;
}

static inline int hash3(int r, int g, int b) { return (r * 3 + g * 5 + b * 7) & 63; }

void encode_tile(const uint32_t* src, int stride, int w, int h, int q, Bytes& out) {
    uint32_t index[64] = {0};
    int pr = 0, pg = 0, pb = 0;
    uint32_t prev = 0;
    int run = 0;
    out.reserve(out.size() + (size_t)w * h);
    for (int y = 0; y < h; y++) {
        const uint32_t* row = src + (size_t)y * stride;
        for (int x = 0; x < w; x++) {
            uint32_t p = row[x];
            int b = (int)(p & 0xFF) >> q, g = (int)((p >> 8) & 0xFF) >> q, r = (int)((p >> 16) & 0xFF) >> q;
            uint32_t packed = (uint32_t)(r << 16 | g << 8 | b);
            if (packed == prev) {
                if (++run == 62) { out.push_back((uint8_t)(0xC0 | 61)); run = 0; }
                continue;
            }
            if (run) { out.push_back((uint8_t)(0xC0 | (run - 1))); run = 0; }
            int idx = hash3(r, g, b);
            if (index[idx] == packed) {
                out.push_back((uint8_t)idx);
            } else {
                index[idx] = packed;
                int dr = r - pr, dg = g - pg, db = b - pb;
                if (dr >= -2 && dr <= 1 && dg >= -2 && dg <= 1 && db >= -2 && db <= 1) {
                    out.push_back((uint8_t)(0x40 | (dr + 2) << 4 | (dg + 2) << 2 | (db + 2)));
                } else {
                    int drg = dr - dg, dbg = db - dg;
                    if (dg >= -32 && dg <= 31 && drg >= -8 && drg <= 7 && dbg >= -8 && dbg <= 7) {
                        out.push_back((uint8_t)(0x80 | (dg + 32)));
                        out.push_back((uint8_t)((drg + 8) << 4 | (dbg + 8)));
                    } else {
                        out.push_back(0xFE);
                        out.push_back((uint8_t)r);
                        out.push_back((uint8_t)g);
                        out.push_back((uint8_t)b);
                    }
                }
            }
            prev = packed;
            pr = r; pg = g; pb = b;
        }
    }
    if (run) out.push_back((uint8_t)(0xC0 | (run - 1)));
}

bool decode_tile(const uint8_t* d, size_t n, uint32_t* dst, int stride, int w, int h, int q) {
    if (q < 0 || q > 7) return false;
    uint32_t index[64] = {0};
    uint8_t r = 0, g = 0, b = 0;
    int run = 0;
    size_t pos = 0;
    const int half = q ? 1 << (q - 1) : 0;
    uint8_t lut[256];
    for (int v = 0; v < 256; v++) lut[v] = (uint8_t)std::min(255, (v << q) | half);
    for (int y = 0; y < h; y++) {
        uint32_t* row = dst + (size_t)y * stride;
        for (int x = 0; x < w; x++) {
            if (run > 0) {
                run--;
            } else {
                if (pos >= n) return false;
                uint8_t op = d[pos++];
                if (op == 0xFE) {
                    if (pos + 3 > n) return false;
                    r = d[pos]; g = d[pos + 1]; b = d[pos + 2];
                    pos += 3;
                } else if ((op & 0xC0) == 0x00) {
                    uint32_t v = index[op];
                    r = (uint8_t)(v >> 16); g = (uint8_t)(v >> 8); b = (uint8_t)v;
                } else if ((op & 0xC0) == 0x40) {
                    r = (uint8_t)(r + ((op >> 4) & 3) - 2);
                    g = (uint8_t)(g + ((op >> 2) & 3) - 2);
                    b = (uint8_t)(b + (op & 3) - 2);
                } else if ((op & 0xC0) == 0x80) {
                    if (pos >= n) return false;
                    int dg = (op & 0x3F) - 32;
                    uint8_t o2 = d[pos++];
                    r = (uint8_t)(r + dg + (o2 >> 4) - 8);
                    g = (uint8_t)(g + dg);
                    b = (uint8_t)(b + dg + (o2 & 15) - 8);
                } else {
                    run = op & 0x3F;
                }
                index[hash3(r, g, b)] = (uint32_t)(r << 16 | g << 8 | b);
            }
            row[x] = 0xFF000000u | (uint32_t)lut[r] << 16 | (uint32_t)lut[g] << 8 | lut[b];
        }
    }
    return true;
}

ScreenEncoder::ScreenEncoder() {}

bool ScreenEncoder::encode(const Frame& cur, int q, bool full, bool refine, Bytes& out) {
    if (cur.w != prev.w || cur.h != prev.h) {
        prev.resize(cur.w, cur.h);
        full = true;
    }
    const int tw = (cur.w + TILE - 1) / TILE, th = (cur.h + TILE - 1) / TILE, nt = tw * th;
    if ((int)lossy.size() != nt) { lossy.assign(nt, 0); lossy_count = 0; }
    if ((int)bufs.size() != nt) bufs.resize(nt);
    std::vector<int8_t> sent(nt, -1);

    pool.parallel_for(nt, [&](int t, int) {
        const int tx = t % tw, ty = t / tw;
        const int x0 = tx * TILE, y0 = ty * TILE;
        const int w = std::min(TILE, cur.w - x0), h = std::min(TILE, cur.h - y0);
        bool changed = full;
        if (!changed) {
            for (int y = 0; y < h; y++) {
                size_t off = (size_t)(y0 + y) * cur.w + x0;
                if (memcmp(&cur.px[off], &prev.px[off], (size_t)w * 4) != 0) { changed = true; break; }
            }
        }
        int tq;
        if (changed) tq = q;
        else if (refine && lossy[t]) tq = 0;
        else return;
        if (changed) {
            for (int y = 0; y < h; y++) {
                size_t off = (size_t)(y0 + y) * cur.w + x0;
                memcpy((void*)&prev.px[off], &cur.px[off], (size_t)w * 4);
            }
        }
        bufs[t].clear();
        encode_tile(&prev.px[(size_t)y0 * cur.w + x0], cur.w, w, h, tq, bufs[t]);
        sent[t] = (int8_t)tq;
    });

    Writer wr;
    wr.u16((uint16_t)cur.w).u16((uint16_t)cur.h);
    size_t count_pos = wr.b.size();
    wr.u32(0);
    uint32_t count = 0;
    size_t total = 0;
    for (int t = 0; t < nt; t++) if (sent[t] >= 0) total += bufs[t].size() + 9;
    wr.b.reserve(wr.b.size() + total);
    for (int t = 0; t < nt; t++) {
        if (sent[t] < 0) continue;
        uint8_t was = lossy[t], now = sent[t] > 0;
        lossy[t] = now;
        lossy_count += (int)now - (int)was;
        wr.u16((uint16_t)(t % tw)).u16((uint16_t)(t / tw)).u8((uint8_t)sent[t]).u32((uint32_t)bufs[t].size());
        wr.raw(bufs[t].data(), bufs[t].size());
        count++;
        if (bufs[t].capacity() > 64 * 1024) Bytes().swap(bufs[t]);
    }
    last_tiles = (int)count;
    if (!count) return false;
    for (int i = 0; i < 4; i++) wr.b[count_pos + i] = (uint8_t)(count >> (24 - 8 * i));
    out.swap(wr.b);
    return true;
}

bool ScreenDecoder::apply(const uint8_t* data, size_t n) {
    struct T { int x, y, w, h, q; const uint8_t* d; size_t n; };
    std::vector<T> tiles;
    try {
        Reader r(data, n);
        int W = r.u16(), H = r.u16();
        uint32_t count = r.u32();
        if (W <= 0 || H <= 0 || W > 16384 || H > 16384) return false;
        if (frame.w != W || frame.h != H) frame.resize(W, H);
        const int tw = (W + TILE - 1) / TILE, th = (H + TILE - 1) / TILE;
        if (count > (uint32_t)(tw * th)) return false;
        tiles.reserve(count);
        for (uint32_t i = 0; i < count; i++) {
            int tx = r.u16(), ty = r.u16(), q = r.u8();
            uint32_t len = r.u32();
            if (tx >= tw || ty >= th) return false;
            const uint8_t* d = r.raw(len);
            int x0 = tx * TILE, y0 = ty * TILE;
            tiles.push_back({x0, y0, std::min(TILE, W - x0), std::min(TILE, H - y0), q, d, len});
        }
    } catch (...) {
        return false;
    }
    std::atomic<bool> ok{true};
    pool.parallel_for((int)tiles.size(), [&](int i, int) {
        const T& t = tiles[i];
        if (!decode_tile(t.d, t.n, &frame.px[(size_t)t.y * frame.w + t.x], frame.w, t.w, t.h, t.q))
            ok = false;
    });
    return ok;
}

}
