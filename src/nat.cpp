#include "nat.hpp"

#include <cstdio>
#include <cstring>
#include <vector>

#include "code.hpp"
#include "net.hpp"

#ifdef _WIN32
#include <iphlpapi.h>
#pragma comment(lib, "iphlpapi.lib")
#define CLOSESOCK closesocket
#else
#include <arpa/inet.h>
#include <fstream>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#define CLOSESOCK ::close
#endif

namespace hexdesk {

namespace {

struct Udp {
    sock_t s;
    Udp() { net_init(); s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP); }
    ~Udp() { if (s != HD_BAD_SOCK) CLOSESOCK(s); }
    bool readable(int ms) {
#ifdef _WIN32
        WSAPOLLFD p{s, POLLRDNORM, 0};
        return WSAPoll(&p, 1, ms) > 0;
#else
        pollfd p{s, POLLIN, 0};
        return poll(&p, 1, ms) > 0;
#endif
    }
};

sockaddr_in addr4(uint32_t ip, uint16_t port) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(ip);
    return a;
}

std::string lower(std::string s) {
    for (auto& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

std::string xml_tag(const std::string& x, const std::string& name, size_t from = 0, size_t* end_pos = nullptr) {
    size_t p = from;
    for (;;) {
        p = x.find(name + ">", p);
        if (p == std::string::npos || p == 0) return "";
        char before = x[p - 1];
        if (before == '<' || before == ':') {
            size_t start = p + name.size() + 1;
            size_t close = x.find("</", start);
            if (close == std::string::npos) return "";
            if (end_pos) *end_pos = close;
            std::string v = x.substr(start, close - start);
            return trim(v);
        }
        p += name.size();
    }
}

struct Url { std::string host; int port = 80; std::string path = "/"; };

bool parse_url(const std::string& u, Url& o) {
    if (lower(u.substr(0, 7)) != "http://") return false;
    std::string rest = u.substr(7);
    size_t sl = rest.find('/');
    std::string hp = sl == std::string::npos ? rest : rest.substr(0, sl);
    o.path = sl == std::string::npos ? "/" : rest.substr(sl);
    size_t c = hp.find(':');
    o.host = hp.substr(0, c);
    o.port = c == std::string::npos ? 80 : atoi(hp.c_str() + c + 1);
    return !o.host.empty() && o.port > 0;
}

std::string http(const Url& u, const std::string& request, int& status) {
    status = 0;
    Socket s = Socket::connect_to(u.host, u.port, 2500);
    s.set_recv_timeout(3500);
    s.send_all(request.data(), request.size());
    std::string resp;
    char buf[8192];
    long long want = -1;
    size_t body_at = std::string::npos;
    for (;;) {
        int r = (int)::recv(s.s, buf, sizeof buf, 0);
        if (r <= 0) break;
        resp.append(buf, (size_t)r);
        if (resp.size() > (2u << 20)) break;
        if (body_at == std::string::npos && (body_at = resp.find("\r\n\r\n")) != std::string::npos) {
            body_at += 4;
            std::string head = lower(resp.substr(0, body_at));
            size_t cl = head.find("content-length:");
            if (cl != std::string::npos) want = atoll(head.c_str() + cl + 15);
        }
        if (want >= 0 && body_at != std::string::npos && resp.size() >= body_at + (size_t)want) break;
    }
    size_t sp = resp.find(' ');
    if (sp != std::string::npos) status = atoi(resp.c_str() + sp + 1);
    if (body_at == std::string::npos) return "";
    std::string head = lower(resp.substr(0, body_at)), body = resp.substr(body_at);
    if (head.find("transfer-encoding: chunked") != std::string::npos) {
        std::string out;
        size_t p = 0;
        while (p < body.size()) {
            size_t eol = body.find("\r\n", p);
            if (eol == std::string::npos) break;
            size_t n = strtoul(body.substr(p, eol - p).c_str(), nullptr, 16);
            if (n == 0) break;
            out += body.substr(eol + 2, n);
            p = eol + 2 + n + 2;
        }
        return out;
    }
    return body;
}

std::string soap(const std::string& control, const std::string& service, const std::string& action,
                 const std::string& args, int& status, std::string* error_code = nullptr) {
    Url u;
    if (!parse_url(control, u)) { status = 0; return ""; }
    std::string body =
        "<?xml version=\"1.0\"?>\r\n<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
        "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body><u:" + action + " xmlns:u=\"" + service +
        "\">" + args + "</u:" + action + "></s:Body></s:Envelope>\r\n";
    std::string req = "POST " + u.path + " HTTP/1.1\r\nHost: " + u.host + ":" + std::to_string(u.port) +
                      "\r\nContent-Type: text/xml; charset=\"utf-8\"\r\nSOAPAction: \"" + service + "#" + action +
                      "\"\r\nContent-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
    std::string resp;
    try { resp = http(u, req, status); } catch (...) { status = 0; }
    if (error_code) *error_code = xml_tag(resp, "errorCode");
    return resp;
}

std::vector<std::string> ssdp_discover(uint32_t lan, int wait_ms) {
    std::vector<std::string> locs;
    Udp u;
    if (u.s == HD_BAD_SOCK) return locs;
    sockaddr_in any = addr4(0, 0);
    bind(u.s, (sockaddr*)&any, sizeof any);
    if (lan) {
        in_addr ifa;
        ifa.s_addr = htonl(lan);
        setsockopt(u.s, IPPROTO_IP, IP_MULTICAST_IF, (const char*)&ifa, sizeof ifa);
    }
    int ttl = 2;
    setsockopt(u.s, IPPROTO_IP, IP_MULTICAST_TTL, (const char*)&ttl, sizeof ttl);
    sockaddr_in dst = addr4(0xEFFFFFFA, 1900);
    const char* sts[] = {"urn:schemas-upnp-org:device:InternetGatewayDevice:1",
                         "urn:schemas-upnp-org:device:InternetGatewayDevice:2",
                         "urn:schemas-upnp-org:service:WANIPConnection:1",
                         "urn:schemas-upnp-org:service:WANPPPConnection:1"};
    for (int round = 0; round < 2; round++)
        for (const char* st : sts) {
            std::string m = std::string("M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nST: ") + st +
                            "\r\nMAN: \"ssdp:discover\"\r\nMX: 2\r\n\r\n";
            sendto(u.s, m.data(), (int)m.size(), 0, (sockaddr*)&dst, sizeof dst);
        }
    double end = now_s() + wait_ms / 1000.0;
    char buf[2048];
    while (now_s() < end) {
        if (!u.readable((int)((end - now_s()) * 1000) + 1)) break;
        int n = (int)recv(u.s, buf, sizeof buf - 1, 0);
        if (n <= 0) continue;
        std::string r(buf, (size_t)n), l = lower(r);
        size_t p = l.find("\nlocation:");
        if (p == std::string::npos) continue;
        size_t e = r.find("\r\n", p + 1);
        std::string loc = trim(r.substr(p + 10, e - p - 10));
        bool seen = false;
        for (auto& x : locs) seen |= x == loc;
        if (!seen && !loc.empty()) locs.push_back(loc);
    }
    return locs;
}

bool natpmp(uint32_t gw, const uint8_t* req, size_t n, uint8_t* resp, size_t want) {
    Udp u;
    sockaddr_in dst = addr4(gw, 5351);
    if (u.s == HD_BAD_SOCK || connect(u.s, (sockaddr*)&dst, sizeof dst) != 0) return false;
    for (int attempt = 0; attempt < 3; attempt++) {
        send(u.s, (const char*)req, (int)n, 0);
        if (!u.readable(250 << attempt)) continue;
        int r = (int)recv(u.s, (char*)resp, (int)want, 0);
        if (r >= (int)want && resp[1] == req[1] + 128) return true;
    }
    return false;
}

bool find_wan_service(const std::string& loc, std::string& control, std::string& service) {
    Url u;
    if (!parse_url(loc, u)) return false;
    int status = 0;
    std::string desc;
    try {
        desc = http(u, "GET " + u.path + " HTTP/1.1\r\nHost: " + u.host + ":" + std::to_string(u.port) +
                           "\r\nConnection: close\r\n\r\n", status);
    } catch (...) {
        return false;
    }
    if (status != 200) return false;
    int best = 99;
    size_t p = 0;
    while ((p = desc.find("<service>", p)) != std::string::npos) {
        size_t e = desc.find("</service>", p);
        if (e == std::string::npos) break;
        std::string blk = desc.substr(p, e - p);
        std::string type = xml_tag(blk, "serviceType"), ctl = xml_tag(blk, "controlURL");
        int rank = type.find("WANIPConnection:2") != std::string::npos   ? 0
                   : type.find("WANIPConnection:1") != std::string::npos ? 1
                   : type.find("WANPPPConnection:1") != std::string::npos ? 2 : 99;
        if (rank < best && !ctl.empty()) { best = rank; service = type; control = ctl; }
        p = e;
    }
    if (service.empty()) return false;
    if (lower(control.substr(0, 7)) != "http://") {
        std::string base = xml_tag(desc, "URLBase");
        if (base.empty()) base = "http://" + u.host + ":" + std::to_string(u.port);
        while (!base.empty() && base.back() == '/') base.pop_back();
        control = base + (control[0] == '/' ? "" : "/") + control;
    }
    return true;
}

const char* CGNAT_TEXT =
    "The router has no public address: the provider shares one address between several customers "
    "(common on 4G). This PC can't be reached from the Internet without a server.";

}

uint32_t local_ipv4() {
    Udp u;
    sockaddr_in dst = addr4(0x08080808, 53);
    if (u.s == HD_BAD_SOCK || connect(u.s, (sockaddr*)&dst, sizeof dst) != 0) return 0;
    sockaddr_in me{};
    socklen_t l = sizeof me;
    if (getsockname(u.s, (sockaddr*)&me, &l) != 0) return 0;
    return ntohl(me.sin_addr.s_addr);
}

uint32_t gateway_ipv4() {
#ifdef _WIN32
    MIB_IPFORWARDROW row{};
    if (GetBestRoute(htonl(0x08080808), 0, &row) == NO_ERROR) return ntohl(row.dwForwardNextHop);
    return 0;
#else
    std::ifstream f("/proc/net/route");
    std::string line;
    std::getline(f, line);
    while (std::getline(f, line)) {
        char ifn[64];
        unsigned dest, gw;
        if (sscanf(line.c_str(), "%63s %x %x", ifn, &dest, &gw) == 3 && dest == 0 && gw) return ntohl(gw);
    }
    return 0;
#endif
}

std::string nat_diagnostic() {
    std::string out;
    uint32_t lan = local_ipv4(), gw = gateway_ipv4();
    out += "Local address of this PC : " + (lan ? ipv4_str(lan) : std::string("unknown")) + "\n";
    out += "Router (gateway)         : " + (gw ? ipv4_str(gw) : std::string("unknown")) + "\n";
    auto locs = ssdp_discover(lan, 2500);
    out += "UPnP devices found       : " + std::to_string(locs.size()) + "\n";
    bool igd = false;
    for (auto& loc : locs) {
        std::string control, service;
        if (!find_wan_service(loc, control, service)) continue;
        igd = true;
        int status = 0;
        std::string ext = xml_tag(soap(control, service, "GetExternalIPAddress", "", status), "NewExternalIPAddress");
        out += "  UPnP router: " + loc + "\n    service " + service + "\n    public address: " +
               (ext.empty() ? "not given" : ext) + "\n";
        in_addr a{};
        if (inet_pton(AF_INET, ext.c_str(), &a) == 1 && is_private_ipv4(ntohl(a.s_addr)))
            out += "    WARNING: this address is not public (IP shared by the provider)\n";
    }
    if (!igd) out += "  No UPnP router (is UPnP turned off on it?)\n";
    if (gw) {
        uint8_t req[2] = {0, 0}, resp[16];
        if (natpmp(gw, req, 2, resp, 12) && !resp[2] && !resp[3]) {
            uint32_t ext = (uint32_t)resp[8] << 24 | (uint32_t)resp[9] << 16 | (uint32_t)resp[10] << 8 | resp[11];
            out += "NAT-PMP: yes, public address " + ipv4_str(ext) + "\n";
        } else {
            out += "NAT-PMP: no\n";
        }
    }
    return out;
}

PortOpener::PortOpener(uint16_t p, std::function<void()> cb) : internal_port(p), on_change(std::move(cb)) {}
PortOpener::~PortOpener() { stop(); }

void PortOpener::start() {
    std::lock_guard<std::mutex> lk(mu);
    if (th.joinable()) return;
    stopping = false;
    th = std::thread([this] { loop(); });
}

void PortOpener::retry() {
    std::lock_guard<std::mutex> lk(mu);
    retry_now = true;
    cv.notify_all();
}

void PortOpener::stop() {
    {
        std::lock_guard<std::mutex> lk(mu);
        stopping = true;
        cv.notify_all();
    }
    if (th.joinable()) th.join();
    remove_mapping();
}

NatState PortOpener::state() const {
    std::lock_guard<std::mutex> lk(mu);
    return st;
}

void PortOpener::loop() {
    while (true) {
        uint32_t lan = local_ipv4();
        {
            std::lock_guard<std::mutex> lk(mu);
            if (stopping) return;
            if (st.phase != NatState::OPEN) { st = NatState(); st.lan_ip = lan; }
        }
        if (on_change) on_change();
        NatState s;
        s.lan_ip = lan;
        bool ok = lan && (try_upnp(lan, s) || try_natpmp(lan, s));
        if (!ok && s.detail.empty())
            s.detail = lan ? "No compatible router found (is UPnP / NAT-PMP turned off on it?)."
                           : "No network.";
        s.phase = ok ? NatState::OPEN : NatState::LOCAL_ONLY;
        {
            std::lock_guard<std::mutex> lk(mu);
            st = s;
        }
        if (on_change) on_change();
        std::unique_lock<std::mutex> lk(mu);
        cv.wait_for(lk, std::chrono::minutes(ok ? 20 : 2), [&] { return stopping || retry_now; });
        retry_now = false;
        if (stopping) return;
    }
}

bool PortOpener::try_upnp(uint32_t lan, NatState& s) {
    for (const std::string& loc : ssdp_discover(lan, 2200)) {
        std::string control, service;
        if (!find_wan_service(loc, control, service)) continue;
        int status = 0;
        std::string r = soap(control, service, "GetExternalIPAddress", "", status);
        std::string ext = xml_tag(r, "NewExternalIPAddress");
        in_addr a{};
        if (status != 200 || inet_pton(AF_INET, ext.c_str(), &a) != 1) continue;
        uint32_t ext_ip = ntohl(a.s_addr);
        if (is_private_ipv4(ext_ip)) { s.detail = CGNAT_TEXT; return false; }
        std::vector<uint16_t> ports;
        if (mapped_port) ports.push_back(mapped_port);
        for (int i = 0; i < 10; i++) ports.push_back((uint16_t)(internal_port + i));
        for (uint16_t port : ports) {
            for (int lease : {3600, 0}) {
                std::string err;
                std::string args = "<NewRemoteHost></NewRemoteHost><NewExternalPort>" + std::to_string(port) +
                                   "</NewExternalPort><NewProtocol>UDP</NewProtocol><NewInternalPort>" +
                                   std::to_string(internal_port) + "</NewInternalPort><NewInternalClient>" + ipv4_str(lan) +
                                   "</NewInternalClient><NewEnabled>1</NewEnabled><NewPortMappingDescription>hexdesk"
                                   "</NewPortMappingDescription><NewLeaseDuration>" + std::to_string(lease) +
                                   "</NewLeaseDuration>";
                soap(control, service, "AddPortMapping", args, status, &err);
                if (status == 200) {
                    std::lock_guard<std::mutex> lk(mu);
                    upnp_control = control;
                    upnp_service = service;
                    mapped_port = port;
                    natpmp_gw = 0;
                    s.method = "UPnP";
                    s.external_ip = ext_ip;
                    s.external_port = port;
                    return true;
                }
                if (err == "725") continue;
                break;
            }
        }
        s.detail = "The router refused to open a port (UPnP).";
    }
    return false;
}

bool PortOpener::try_natpmp(uint32_t, NatState& s) {
    uint32_t gw = gateway_ipv4();
    if (!gw) return false;
    uint8_t req[2] = {0, 0}, resp[16];
    if (!natpmp(gw, req, 2, resp, 12) || resp[2] || resp[3]) return false;
    uint32_t ext_ip = (uint32_t)resp[8] << 24 | (uint32_t)resp[9] << 16 | (uint32_t)resp[10] << 8 | resp[11];
    if (is_private_ipv4(ext_ip)) { s.detail = CGNAT_TEXT; return false; }
    uint16_t want = mapped_port ? mapped_port : internal_port;
    uint8_t m[12] = {0, 1, 0, 0, (uint8_t)(internal_port >> 8), (uint8_t)internal_port, (uint8_t)(want >> 8), (uint8_t)want,
                     0, 0, 0x0E, 0x10};
    if (!natpmp(gw, m, 12, resp, 16) || resp[2] || resp[3]) return false;
    uint16_t ext_port = (uint16_t)(resp[10] << 8 | resp[11]);
    std::lock_guard<std::mutex> lk(mu);
    natpmp_gw = gw;
    mapped_port = ext_port;
    upnp_control.clear();
    s.method = "NAT-PMP";
    s.external_ip = ext_ip;
    s.external_port = ext_port;
    return true;
}

void PortOpener::remove_mapping() {
    std::string control, service;
    uint32_t gw;
    uint16_t port;
    {
        std::lock_guard<std::mutex> lk(mu);
        control = upnp_control; service = upnp_service; gw = natpmp_gw; port = mapped_port;
        upnp_control.clear(); natpmp_gw = 0; mapped_port = 0;
    }
    if (!port) return;
    try {
        if (!control.empty()) {
            int status;
            soap(control, service, "DeletePortMapping",
                 "<NewRemoteHost></NewRemoteHost><NewExternalPort>" + std::to_string(port) +
                     "</NewExternalPort><NewProtocol>UDP</NewProtocol>", status);
        } else if (gw) {
            uint8_t m[12] = {0, 1, 0, 0, (uint8_t)(internal_port >> 8), (uint8_t)internal_port, 0, 0, 0, 0, 0, 0};
            uint8_t resp[16];
            natpmp(gw, m, 12, resp, 16);
        }
    } catch (...) {
    }
}

}
