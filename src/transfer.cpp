#include "transfer.hpp"

#include <algorithm>
#include <thread>

namespace hexdesk {

namespace {

struct Pacer {
    size_t cap = 48 * 1024;
    double next = 0;
    void wait(const SecureChannel& ch, const std::function<bool()>& stop) {
        while (!stop()) {
            if (!ch.up()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                continue;
            }
            auto link = ch.link();
            size_t queued = link->backlog();
            double now = now_s(), delay = link->queue_delay();
            if (now >= next) {
                if (delay > 0.05) cap = std::max<size_t>(8 * 1024, cap * 3 / 4);
                else if (delay < 0.025 && queued >= cap / 2) cap = std::min<size_t>(4 << 20, cap + cap / 4);
                next = now + std::max(0.03, 2 * link->rtt());
            }
            if (queued < cap) return;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
};

}

std::string send_entries(SecureChannel& ch, uint32_t id, const std::vector<SendEntry>& list, uint64_t total,
                         const std::function<bool()>& stop, std::atomic<uint64_t>* done) {
    Pacer pacer;
    std::string error;
    Writer b;
    b.u32(id).u32((uint32_t)list.size()).u64(total);
    ch.send(M_FILE_BEGIN, b.b);
    std::vector<uint8_t> buf(8 * 1024);
    for (auto& e : list) {
        if (stop()) { error = "cancelled"; break; }
        Writer w;
        w.u32(id).u8(e.is_dir ? 1 : 0).u64(e.size).str16(e.rel);
        ch.send(M_FILE_ENTRY, w.b);
        if (e.is_dir) continue;
        InFilePtr f = open_in(e.local);
        uint64_t left = e.size;
        while (f && left) {
            pacer.wait(ch, stop);
            if (stop()) break;
            size_t n = read_in(f.get(), buf.data(), (size_t)std::min<uint64_t>(buf.size(), left));
            if (!n) break;
            Writer d;
            d.u32(id).raw(buf.data(), n);
            ch.send(M_FILE_DATA, d.b);
            left -= n;
            if (done) *done += n;
        }
        if (left) {
            error = stop() ? "cancelled" : "cannot read " + e.rel;
            break;
        }
    }
    Writer c;
    c.u32(id);
    ch.send(error.empty() ? M_FILE_END : M_FILE_CANCEL, c.b);
    return error;
}

Rx receive_file_message(FileReceiver& rx, uint8_t type, const Bytes& body, std::vector<std::string>& items, std::string& err) {
    if (!rx.active()) return Rx::more;
    Reader r(body);
    uint32_t id = r.u32();
    if (type == M_FILE_ENTRY) {
        bool dir = r.u8() != 0;
        uint64_t size = r.u64();
        std::string path = r.str16();
        return rx.entry(id, dir, size, path, err) ? Rx::more : Rx::failed;
    }
    if (type == M_FILE_DATA) {
        size_t n = r.left();
        return rx.data(id, r.raw(n), n, err) ? Rx::more : Rx::failed;
    }
    return rx.end(id, items, err) ? Rx::finished : Rx::failed;
}

}
