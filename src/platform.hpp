#pragma once
#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "codec.hpp"
#include "turns.hpp"

namespace hexdesk {

void platform_init();

struct Rect {
    int x = 0, y = 0, w = 0, h = 0;
    bool operator==(const Rect& o) const { return x == o.x && y == o.y && w == o.w && h == o.h; }
    bool contains(int px, int py) const { return px >= x && py >= y && px < x + w && py < y + h; }
};

std::vector<Rect> list_screens();

class Capturer {
public:
    static std::unique_ptr<Capturer> create(const Rect& screen, bool patient = false);
    virtual ~Capturer() = default;
    virtual int grab(Frame& f, int timeout_ms) = 0;
    virtual Rect rect() const = 0;
    virtual const char* name() const = 0;
};

class Injector {
public:
    static std::unique_ptr<Injector> create(const Rect& monitor);
    virtual ~Injector() = default;
    virtual void move(int nx, int ny) = 0;
    virtual void button(int b, bool down) = 0;
    virtual void wheel(int dx, int dy) = 0;
    virtual void key(int scancode, bool down) = 0;
    virtual void set_screen(const Rect& monitor) = 0;
    void paste();
    void release_all();
    void hand_over(Injector& to);
protected:
    std::vector<int> keys_down, buttons_down;
    void track(std::vector<int>& v, int x, bool down);
};

class SharedPointer {
public:
    static std::unique_ptr<SharedPointer> create(const std::string& local_name, const std::string& remote_name,
                                                 std::function<void()> on_stop);
    virtual ~SharedPointer() = default;
    virtual void allow_remote(bool on) = 0;
    virtual Turns::Result remote_move(int x, int y) = 0;
    virtual Turns::Result remote_button(int b, bool down) = 0;
    virtual Turns::Result remote_wheel() = 0;
    virtual void remote_hide() = 0;
    virtual void local(int& x, int& y, bool& busy) = 0;
    virtual bool remote_has_it() = 0;
};

int input_hold();
constexpr uintptr_t REMOTE_INPUT = 0x46444B52;
bool process_is_admin();

class SecureView {
public:
    virtual ~SecureView() = default;
    virtual int grab(Frame& f) = 0;
    virtual bool lost() const = 0;
};
struct Hands {
    std::unique_ptr<Injector> inj;
    std::unique_ptr<SharedPointer> pointer;
    std::shared_ptr<SecureView> secure;
};
bool admin_hands(const Rect& screen, const std::string& local_name, const std::string& remote_name,
                 const std::atomic<bool>& wanted, std::function<void()> on_stop, Hands& out, std::string& err);
bool admin_hands_lost(const Injector* inj);
int run_admin_helper(const std::string& pipe, uint32_t parent);
extern bool (*secure_desktop)();
extern const wchar_t* admin_verb;

int run_secure_service();
int run_secure_worker(const std::string& pipe, uint32_t helper);
extern bool (*secure_launch)(const std::string& pipe);

int cursor_shape();
constexpr int CURSOR_HIDDEN = 255;

bool clipboard_get_text(std::string& out);
bool clipboard_set_text(const std::string& text);
uint32_t clipboard_sequence();
bool clipboard_get_files(std::vector<std::string>& paths);
bool clipboard_set_files(const std::vector<std::string>& paths);

struct ViewerCallbacks {
    std::function<void(int nx, int ny)> mouse_move;
    std::function<void(int b, bool down)> mouse_button;
    std::function<void(int dx, int dy)> wheel;
    std::function<void(int sc, bool down)> key;
    std::function<void(int action)> shortcut;
    std::function<void(const std::vector<std::string>&)> files_dropped;
    std::function<void(int index)> select_screen;
    std::function<void()> toggle_sound;
    std::function<bool()> overlay_click;
    std::function<void()> focus_lost;
    std::function<void()> closed;
};

class ViewerWindow {
public:
    static std::unique_ptr<ViewerWindow> create(const std::string& title, const ViewerCallbacks& cb);
    virtual ~ViewerWindow() = default;
    virtual void run() = 0;
    virtual void present(const Frame& f) = 0;
    virtual void set_title(const std::string& t) = 0;
    virtual void set_cursor(int shape) = 0;
    virtual void set_overlay(const std::string& text) = 0;
    virtual void set_screens(int count, int current) = 0;
    virtual void set_peer_cursor(const std::string& name, bool visible, int nx, int ny, bool busy) = 0;
    virtual void set_sound(int state) = 0;
    virtual void set_banner(const std::string& text, bool small_one) = 0;
    virtual void close() = 0;
};

bool ask_permissions(const std::string& title, const std::string& message, int perms);

}
