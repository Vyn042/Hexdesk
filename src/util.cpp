#include "util.hpp"

#include <cstdio>
#include <fstream>
#include <sstream>

#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#include <shlobj.h>
#pragma comment(lib, "advapi32.lib")
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace hexdesk {

#ifdef _WIN32
std::wstring widen(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}
std::string narrow(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}
#endif

void adopt_settings(const std::string& from, const std::string& to) {
    for (const char* name : {"config.txt", "personnes.txt"}) {
#ifdef _WIN32
        CopyFileW(widen(from + "\\" + name).c_str(), widen(to + "\\" + name).c_str(), TRUE);
#else
        const std::string path = to + "/" + name;
        std::ifstream in(from + "/" + name, std::ios::binary);
        if (!in || access(path.c_str(), F_OK) == 0) continue;
        { std::ofstream touch(path); }
        chmod(path.c_str(), 0600);
        std::ofstream(path, std::ios::binary) << in.rdbuf();
#endif
    }
}

std::string config_dir() {
#ifdef _WIN32
    wchar_t* p = nullptr;
    std::string base;
    if (SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &p) == S_OK) base = narrow(p);
    CoTaskMemFree(p);
    if (base.empty()) return ".";
    const std::string dir = base + "\\hexdesk";
    if (CreateDirectoryW(widen(dir).c_str(), nullptr)) adopt_settings(base + "\\FluidDesk", dir);
    return dir;
#else
    const char* x = getenv("XDG_CONFIG_HOME");
    const char* h = getenv("HOME");
    std::string base = x && *x ? x : std::string(h ? h : ".") + "/.config";
    mkdir(base.c_str(), 0700);
    std::string dir = base + "/hexdesk";
    if (mkdir(dir.c_str(), 0700) == 0) adopt_settings(base + "/fluiddesk", dir);
    return dir;
#endif
}

std::string received_dir() {
#ifdef _WIN32
    return downloads_dir() + "\\hexdesk files";
#else
    return downloads_dir() + "/hexdesk files";
#endif
}

std::string downloads_dir() {
    if (const char* d = getenv("HEXDESK_DOWNLOADS")) if (*d) return d;
#ifdef _WIN32
    wchar_t* p = nullptr;
    std::string dir;
    if (SHGetKnownFolderPath(FOLDERID_Downloads, 0, nullptr, &p) == S_OK) dir = narrow(p);
    CoTaskMemFree(p);
    return dir.empty() ? config_dir() : dir;
#else
    const char* h = getenv("HOME");
    std::string home = h ? h : ".";
    struct stat st;
    for (const char* name : {"/Downloads", "/T\xc3\xa9l\xc3\xa9" "chargements"}) {
        std::string d = home + name;
        if (stat(d.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) return d;
    }
    return home;
#endif
}

Config Config::load() {
    Config c;
    c.path = config_dir() +
#ifdef _WIN32
             "\\config.txt";
    std::ifstream f(widen(c.path));
#else
             "/config.txt";
    std::ifstream f(c.path);
#endif
    std::string line;
    while (std::getline(f, line)) {
        auto eq = line.find('=');
        if (eq != std::string::npos) c.kv[trim(line.substr(0, eq))] = trim(line.substr(eq + 1));
    }
    bool changed = false;
    for (const char* old : {"id", "secret", "relay", "confirm", "files", "perm_files", "perm_input", "perm_clip", "perm_sound",
                            "autopaste", "lan", "upnp", "quality"})
        if (c.kv.erase(old)) changed = true;
    if (changed) c.save();
    return c;
}

void Config::save() const {
#ifdef _WIN32
    std::ofstream f(widen(path), std::ios::trunc);
#else
    std::ofstream f(path, std::ios::trunc);
    chmod(path.c_str(), 0600);
#endif
    for (auto& [k, v] : kv) f << k << "=" << v << "\n";
}

std::string hostname() {
#ifdef _WIN32
    wchar_t buf[256];
    DWORD n = 256;
    if (GetComputerNameW(buf, &n)) return narrow(std::wstring(buf, n));
    return "PC";
#else
    char buf[256] = {0};
    gethostname(buf, sizeof(buf) - 1);
    return buf;
#endif
}

std::string session_name() {
#ifdef _WIN32
    wchar_t buf[257];
    DWORD n = 257;
    std::string s = GetUserNameW(buf, &n) && n > 1 ? clean_name(narrow(std::wstring(buf, n - 1))) : "";
#else
    const char* u = getenv("USER");
    std::string s = clean_name(u ? u : "");
#endif
    return s.empty() ? clean_name(hostname()) : s;
}

std::string clean_name(const std::string& in) {
    std::string out;
    int chars = 0;
    bool space = false;
    for (size_t i = 0; i < in.size() && chars < 32;) {
        uint8_t c = (uint8_t)in[i];
        int len = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
        if (!len || i + len > in.size()) { i++; continue; }
        uint32_t cp = len == 1 ? c : c & (0xFF >> (len + 1));
        bool ok = true;
        for (int k = 1; k < len; k++) {
            uint8_t d = (uint8_t)in[i + k];
            if ((d & 0xC0) != 0x80) { ok = false; break; }
            cp = cp << 6 | (d & 0x3F);
        }
        if (!ok) { i++; continue; }
        if (cp <= 0x20 || cp == 0xA0) {
            space = true;
        } else if (!((cp >= 0x7F && cp < 0xA0) || (cp >= 0x200B && cp <= 0x200F) || (cp >= 0x2028 && cp <= 0x202E) ||
                     (cp >= 0x2060 && cp <= 0x206F) || cp == 0xFEFF || cp == 0xAD)) {
            if (space && !out.empty()) { out += ' '; chars++; }
            space = false;
            if (chars >= 32) break;
            out.append(in, i, len);
            chars++;
        }
        i += len;
    }
    return out;
}

std::string display_name(const Config& cfg) {
    std::string n = clean_name(cfg.get("name"));
    return n.empty() ? session_name() : n;
}

std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

std::vector<std::string> split(const std::string& s, char sep) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) {
        if (c == sep) { out.push_back(cur); cur.clear(); } else cur += c;
    }
    out.push_back(cur);
    return out;
}

std::string fmt_size(uint64_t n) {
    char b[32];
    if (n < 1024) snprintf(b, sizeof b, "%llu B", (unsigned long long)n);
    else if (n < 1024 * 1024) snprintf(b, sizeof b, "%.1f KB", n / 1024.0);
    else if (n < 1024ull * 1024 * 1024) snprintf(b, sizeof b, "%.1f MB", n / 1048576.0);
    else snprintf(b, sizeof b, "%.2f GB", n / 1073741824.0);
    return b;
}

}
