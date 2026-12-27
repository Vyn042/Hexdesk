#include "sound.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace hexdesk {

static const int STEP[89] = {7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80,
    88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876,
    963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484,
    7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};
static const int INDEX[8] = {-1, -1, -1, -1, 2, 4, 6, 8};

struct Adpcm {
    int pred = 0, idx = 0;
    int step(int code) {
        int s = STEP[idx], d = s >> 3;
        if (code & 4) d += s;
        if (code & 2) d += s >> 1;
        if (code & 1) d += s >> 2;
        pred = std::max(-32768, std::min(32767, pred + (code & 8 ? -d : d)));
        idx = std::max(0, std::min(88, idx + INDEX[code & 7]));
        return pred;
    }
};

static int best_code(const Adpcm& st, int x, int next, bool has_next) {
    int s = STEP[st.idx], diff = x - st.pred, sign = diff < 0 ? 8 : 0;
    int mag = std::min(7, std::abs(diff) * 4 / s);
    int best = sign | mag;
    double cost = 1e30;
    for (int m = std::max(0, mag - 1); m <= std::min(7, mag + 1); m++) {
        Adpcm a = st;
        double e = a.step(sign | m) - x, c = e * e;
        if (has_next) {
            int s2 = STEP[a.idx], d2 = next - a.pred;
            Adpcm b = a;
            double e2 = b.step((d2 < 0 ? 8 : 0) | std::min(7, std::abs(d2) * 4 / s2)) - next;
            c += e2 * e2;
        }
        if (c < cost) { cost = c; best = sign | m; }
    }
    return best;
}

Bytes sound_pack(const int16_t* pcm, int frames, bool exact) {
    Writer w;
    w.u8(exact ? 0 : 1).u16((uint16_t)frames);
    if (exact) {
        for (int i = 0; i < frames * 2; i++) w.i16(pcm[i]);
        return w.b;
    }
    Adpcm c[2];
    for (int k = 0; k < 2; k++) {
        int jump = 0;
        for (int i = 1; i < std::min(frames, 16); i++) jump = std::max(jump, std::abs(pcm[2 * i + k] - pcm[2 * i - 2 + k]));
        while (c[k].idx < 88 && STEP[c[k].idx] < jump / 2) c[k].idx++;
        c[k].pred = frames ? pcm[k] : 0;
        w.i16((int16_t)c[k].pred).u8((uint8_t)c[k].idx);
    }
    for (int i = 0; i < frames; i++) {
        int b = 0;
        for (int k = 0; k < 2; k++) {
            int code = best_code(c[k], pcm[2 * i + k], i + 1 < frames ? pcm[2 * i + 2 + k] : 0, i + 1 < frames);
            c[k].step(code);
            b |= code << (4 * k);
        }
        w.u8((uint8_t)b);
    }
    return w.b;
}

bool sound_unpack(const uint8_t* d, size_t n, std::vector<int16_t>& pcm) {
    try {
        Reader r(d, n);
        int fmt = r.u8(), frames = r.u16();
        if (frames > SOUND_RATE / 10) return false;
        pcm.resize((size_t)frames * 2);
        if (fmt == 0) {
            for (auto& s : pcm) s = r.i16();
            return true;
        }
        if (fmt != 1) return false;
        Adpcm c[2];
        for (auto& k : c) { k.pred = r.i16(); k.idx = std::min<int>(88, r.u8()); }
        const uint8_t* p = r.raw(frames);
        for (int i = 0; i < frames; i++) for (int k = 0; k < 2; k++) pcm[2 * i + k] = (int16_t)c[k].step(p[i] >> (4 * k) & 15);
        return true;
    } catch (std::exception&) {
        return false;
    }
}

void SoundQueue::push(const int16_t* pcm, int frames) {
    if (pos_ > 65536) { q_.erase(q_.begin(), q_.begin() + (long)pos_); pos_ = 0; }
    q_.insert(q_.end(), pcm, pcm + frames * 2);
    if (ready() > MAX) pos_ = q_.size() - START * 2;
}

void SoundQueue::pull(int16_t* out, int frames) {
    if (!playing_ && ready() >= START) playing_ = true;
    int n = playing_ ? std::min(frames, ready()) : 0;
    std::copy(q_.begin() + (long)pos_, q_.begin() + (long)(pos_ + (size_t)n * 2), out);
    pos_ += (size_t)n * 2;
    if (n) { last_[0] = out[2 * n - 2]; last_[1] = out[2 * n - 1]; }
    for (int i = n; i < frames; i++) for (int k = 0; k < 2; k++) {
        last_[k] = (int16_t)(last_[k] * 0.97);
        out[2 * i + k] = last_[k];
    }
    if (n < frames) playing_ = false;
}

#ifndef _WIN32
std::unique_ptr<SoundCapture> SoundCapture::start(std::function<void(const int16_t*)>) { return nullptr; }
std::unique_ptr<SoundPlayer> SoundPlayer::start() { return nullptr; }
bool sound_supported() { return false; }
#endif

}
