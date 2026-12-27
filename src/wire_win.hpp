#pragma once
#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

#include "platform.hpp"
#include "util.hpp"

namespace hexdesk {

enum Op : uint8_t { OP_HELLO = 1, OP_MOVE, OP_BUTTON, OP_WHEEL, OP_KEY, OP_SCREEN, OP_ALLOW, OP_RMOVE, OP_RBUTTON, OP_RWHEEL, OP_HIDE, OP_LOCAL,
                    OP_EYES, OP_SEE };

struct Wire {
    HANDLE pipe = INVALID_HANDLE_VALUE, ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::mutex mu;
    std::atomic<bool> dead{false}, stopped{false};
    std::function<void()> on_stop;
    struct Answer { int r = 0, x = 0, y = 0; bool busy = false, has = false; };
    ~Wire();
    bool ask(const Bytes& q, Answer& a, DWORD timeout = 1500);
    Answer ask(Op op, int a = 0, int b = 0, int c = 0, int d = 0, DWORD timeout = 1500);
    bool serve(const std::string& name, const std::wstring& guard);
    bool wait_client(HANDLE process, DWORD ms, DWORD& pid);
};

std::string new_pipe_name();
HANDLE join_pipe(const std::string& name, DWORD server_pid, int& why);
std::wstring image_of(DWORD pid);
void answer_all(HANDLE pipe, const std::atomic<bool>& stop, const std::function<void(int, int, int, int, int, Reader&, Wire::Answer&)>& handle);

class FarInjector : public Injector {
public:
    explicit FarInjector(std::shared_ptr<Wire> w) : wire(std::move(w)) {}
    void move(int x, int y) override { wire->ask(OP_MOVE, x, y); }
    void button(int b, bool down) override { wire->ask(OP_BUTTON, b, down); track(buttons_down, b, down); }
    void wheel(int dx, int dy) override { wire->ask(OP_WHEEL, dx, dy); }
    void key(int sc, bool down) override { wire->ask(OP_KEY, sc, down); track(keys_down, sc, down); }
    void set_screen(const Rect& r) override { wire->ask(OP_SCREEN, r.x, r.y, r.w, r.h); }
    std::shared_ptr<Wire> wire;
};

std::shared_ptr<Wire> open_eyes(DWORD owner, uint32_t section, uint32_t size, const Rect& screen, int& why);
void close_eyes();

}
#endif
