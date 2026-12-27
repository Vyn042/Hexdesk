#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "code.hpp"
#include "host.hpp"
#include "nat.hpp"
#include "net.hpp"
#include "people.hpp"
#include "platform.hpp"
#include "rendezvous.hpp"
#include "udp.hpp"
#include "viewer.hpp"

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
namespace hexdesk { int run_gui(); }
#endif

using namespace hexdesk;

static void usage() {
    printf(
        "hexdesk %s - direct, encrypted remote desktop, without a server\n\n"
        "  hexdesk                     window (Windows) / share from the terminal (Linux)\n"
        "  hexdesk host [--yes] [--no-upnp]\n"
        "                 [--view-only | --no-input --no-clipboard --no-files --no-sound] [--no-autopaste]\n"
        "                 [--name \"Your name\"]\n"
        "      -> shows YOUR CODE; every connection has to be accepted (except with --yes)\n"
        "  hexdesk connect <CODE> [--name \"Your name\"] [--sound]\n"
        "      -> connect to the other person's PC (without --name: name of the session)\n"
        "  hexdesk connect \"Their name\" someone you already met: no code, they still have to accept\n"
        "  hexdesk connect <IP[:port]> advanced (local network / VPN, TCP port %d)\n"
        "  hexdesk diag                checks the router without changing anything\n\n"
        "In the remote window: Ctrl+V pastes your files and text on the other PC,\n"
        "Ctrl+Alt+Shift+F full screen, Ctrl+Alt+Shift+1/2/3 quality,\n"
        "Ctrl+Alt+Shift+E next screen, Ctrl+Alt+Shift+Q quit.\n"
        "On the controlled PC (Windows), Ctrl+Alt+Shift+Q ends the session.\n",
        VERSION, DIRECT_PORT);
}

static std::string opt(const std::vector<std::string>& a, const std::string& name, const std::string& def = "") {
    for (size_t i = 0; i + 1 < a.size(); i++) if (a[i] == name) return a[i + 1];
    return def;
}
static bool flag(const std::vector<std::string>& a, const std::string& name) {
    for (auto& x : a) if (x == name) return true;
    return false;
}

static std::atomic<bool> g_quit{false};
#ifdef _WIN32
static BOOL WINAPI on_ctrl(DWORD) { g_quit = true; return TRUE; }
#else
static void on_signal(int) { g_quit = true; }
#endif

static std::string current_code(const std::shared_ptr<UdpHub>& hub, const NatState& n) {
    Endpoint e;
    if (n.phase == NatState::OPEN) e = Endpoint{n.external_ip, n.external_port};
    else if (hub->public_endpoint().valid()) e = hub->public_endpoint();
    else e = Endpoint{local_ipv4(), hub->port()};
    return encode_code(e);
}

static int run_host_cli(const std::vector<std::string>& a) {
    Config cfg = Config::load();
    if (flag(a, "--no-files")) cfg.kv["perm_files"] = "0";
    if (flag(a, "--no-input")) cfg.kv["perm_input"] = "0";
    if (flag(a, "--no-clipboard")) cfg.kv["perm_clip"] = "0";
    if (flag(a, "--view-only")) cfg.kv["perm_input"] = cfg.kv["perm_clip"] = cfg.kv["perm_files"] = cfg.kv["perm_sound"] = "0";
    if (flag(a, "--no-sound")) cfg.kv["perm_sound"] = "0";
    if (flag(a, "--no-autopaste")) cfg.kv["autopaste"] = "0";
    if (flag(a, "--name")) cfg.kv["name"] = opt(a, "--name");
    auto people = std::make_shared<People>();
    std::shared_ptr<UdpHub> hub;
    std::shared_ptr<Rendezvous> rv;
    HostServer srv(cfg, [&](const std::string& k, const std::string& t) {
        if (k == "lost" && hub && rv) { hub->refresh(); rv->wake(); }
        if (k != "stats" && k != "hold" && k != "admin") { printf("[%s] %s\n", k.c_str(), t.c_str()); fflush(stdout); }
    }, flag(a, "--yes"));
    srv.full_access = !flag(a, "--yes") && srv.default_perms() == P_ALL;
    srv.people = people;
    hub = default_hub();
    rv = std::make_shared<Rendezvous>();
    attach_rendezvous(hub, rv);
    rv->set_contacts(people->contacts());
    people->on_change([rv, p = std::weak_ptr<People>(people)] { if (auto x = p.lock()) rv->set_contacts(x->contacts()); });
    srv.start();
    srv.attach_udp(hub);
    std::unique_ptr<PortOpener> opener;
    if (!flag(a, "--no-upnp")) {
        opener = std::make_unique<PortOpener>(hub->port(), nullptr);
        opener->start();
    }
#ifdef _WIN32
    SetConsoleCtrlHandler(on_ctrl, TRUE);
#else
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
#endif
    printf("hexdesk - this PC is shared (people you accept get: %s). Ctrl+C to stop.\n\n",
           perms_text(srv.default_perms()).c_str());
    fflush(stdout);
    std::string last;
    double start = now_s();
    while (!g_quit) {
        NatState n;
        if (opener) n = opener->state();
        if (opener && n.phase == NatState::OPEN) hub->set_alias(Endpoint{n.external_ip, n.external_port});
        if (n.phase == NatState::OPEN) rv->listen(Endpoint{n.external_ip, n.external_port});
        else rv->listen(hub->public_endpoint());
        std::string line;
        if (now_s() - start < 3 && !hub->public_endpoint().valid()) line = "Looking for the public address...";
        else line = "  YOUR CODE: " + current_code(hub, n) +
                    (hub->public_endpoint().valid() || n.phase == NatState::OPEN ? "" : "   (local network only)");
        if (line != last) { printf("%s\n\n", line.c_str()); fflush(stdout); last = line; }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    printf("Stopping...\n");
    srv.disconnect();
    if (opener) opener->stop();
    return 0;
}

static int run_connect_cli(const std::vector<std::string>& a) {
    if (a.size() < 2) { usage(); return 1; }
    Config cfg = Config::load();
    auto hub = default_hub();
    auto rv = std::make_shared<Rendezvous>();
    attach_rendezvous(hub, rv);
    ViewerParams p;
    p.target = a[1];
    p.people = std::make_shared<People>();
    p.rendezvous = rv;
    p.sound = flag(a, "--sound") || flag(a, "--son");
    Person known;
    Endpoint e;
    if (!decode_code(a[1], e) && p.people->by_name(a[1], known)) p.person = known.id;
    if (flag(a, "--name")) cfg.kv["name"] = opt(a, "--name");
    p.name = display_name(cfg);
    for (int i = 0; i < 20 && !hub->public_endpoint().valid(); i++) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    std::string mine = current_code(hub, NatState());
    return run_viewer(p, [&](const std::string& k, const std::string& t) {
        if (k == "waiting")
            printf(rv->online() ? "Request sent. If nothing shows up on the other PC, check that hexdesk is open there.\n"
                                : "The other PC can't be notified. Ask them to connect with YOUR code: %s\n", mine.c_str());
        else if (k == "yield")
            printf("The other person is connecting to you: accept their request.\n");
        else if (k == "sas")
            printf("Verification code: %s (the other person sees the same)\n", t.c_str());
        else
            printf("[%s] %s\n", k.c_str(), t.c_str());
        fflush(stdout);
    });
}

static int real_main(std::vector<std::string> a) {
    net_init();
    platform_init();
    if (a.empty()) {
#ifdef _WIN32
        return run_gui();
#else
        usage();
        printf("\n");
        return run_host_cli(a);
#endif
    }
    const std::string& cmd = a[0];
    if (cmd == "host") return run_host_cli(a);
    if (cmd == "connect") return run_connect_cli(a);
    if (cmd == "diag") {
        printf("%s", nat_diagnostic().c_str());
        auto hub = default_hub();
        for (int i = 0; i < 30 && !hub->stun_answered(); i++) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        printf("STUN: %s\n", hub->public_endpoint().valid()
                                 ? (hub->cone_nat() ? "public address found, cone NAT (direct connection possible)"
                                                    : "public address found, symmetric NAT (direct connection difficult)")
                                 : "no answer (is UDP blocked?)");
        return 0;
    }
    usage();
    return cmd == "--help" || cmd == "-h" ? 0 : 1;
}

#ifdef _WIN32
int main() {
    int argc = 0;
    LPWSTR* wv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<std::string> a;
    for (int i = 1; i < argc; i++) a.push_back(narrow(wv[i]));
    LocalFree(wv);
    if (a.size() == 3 && a[0] == "--admin-helper") {
        platform_init();
        return run_admin_helper(a[1], (uint32_t)strtoul(a[2].c_str(), nullptr, 10));
    }
    if (a.size() == 3 && a[0] == "--secure-screen") {
        platform_init();
        return run_secure_worker(a[1], (uint32_t)strtoul(a[2].c_str(), nullptr, 10));
    }
    if (a.size() == 1 && a[0] == "--service") return run_secure_service();
    if (!a.empty()) {
        DWORD t = GetFileType(GetStdHandle(STD_OUTPUT_HANDLE));
        bool redirected = t == FILE_TYPE_DISK || t == FILE_TYPE_PIPE;
        if (!redirected) {
            if (!AttachConsole(ATTACH_PARENT_PROCESS)) AllocConsole();
            FILE* f;
            freopen_s(&f, "CONOUT$", "w", stdout);
            freopen_s(&f, "CONOUT$", "w", stderr);
            freopen_s(&f, "CONIN$", "r", stdin);
        }
        SetConsoleOutputCP(CP_UTF8);
    }
    return real_main(a);
}
#else
int main(int argc, char** argv) {
    std::vector<std::string> a(argv + 1, argv + argc);
    try {
        return real_main(a);
    } catch (std::exception& e) {
        fprintf(stderr, "Error: %s\n", e.what());
        return 1;
    }
}
#endif
