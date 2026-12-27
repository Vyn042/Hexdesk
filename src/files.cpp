#include "files.hpp"

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <map>

#ifdef _WIN32
#include <windows.h>
#else
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace hexdesk {

static bool valid_utf8(const std::string& s) {
    const unsigned char* p = (const unsigned char*)s.data();
    size_t n = s.size(), i = 0;
    while (i < n) {
        unsigned c = p[i];
        size_t len;
        uint32_t cp;
        if (c < 0x80) { i++; continue; }
        else if ((c & 0xE0) == 0xC0) { len = 2; cp = c & 0x1F; }
        else if ((c & 0xF0) == 0xE0) { len = 3; cp = c & 0x0F; }
        else if ((c & 0xF8) == 0xF0) { len = 4; cp = c & 0x07; }
        else return false;
        if (i + len > n) return false;
        for (size_t k = 1; k < len; k++) {
            if ((p[i + k] & 0xC0) != 0x80) return false;
            cp = cp << 6 | (p[i + k] & 0x3F);
        }
        if ((len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) || (len == 4 && cp < 0x10000)) return false;
        if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
        i += len;
    }
    return true;
}

static bool reserved_windows_name(const std::string& comp) {
    std::string stem = comp.substr(0, comp.find('.'));
    while (!stem.empty() && stem.back() == ' ') stem.pop_back();
    std::string u;
    for (char c : stem) u += (char)((c >= 'a' && c <= 'z') ? c - 32 : c);
    static const char* fixed[] = {"CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$", "CLOCK$"};
    for (const char* f : fixed) if (u == f) return true;
    if (u.size() >= 4 && (u.compare(0, 3, "COM") == 0 || u.compare(0, 3, "LPT") == 0)) {
        std::string tail = u.substr(3);
        if (tail.size() == 1 && tail[0] >= '0' && tail[0] <= '9') return true;
        if (tail == "\xC2\xB9" || tail == "\xC2\xB2" || tail == "\xC2\xB3") return true;
    }
    return false;
}

static bool bad_char(unsigned char c) {
    return c < 0x20 || c == 0x7F || c == '\\' || c == ':' || c == '<' || c == '>' || c == '"' ||
           c == '|' || c == '?' || c == '*';
}

static bool check_component(const std::string& c, std::string& why) {
    if (c.empty()) { why = "empty path part (\"//\")"; return false; }
    if (c == "." || c == "..") { why = "going up a folder is not allowed (\"" + c + "\")"; return false; }
    if (c.size() > MAX_COMPONENT_BYTES) { why = "name too long"; return false; }
    for (unsigned char ch : c)
        if (bad_char(ch)) { why = "forbidden character in \"" + c + "\""; return false; }
    if (c.back() == '.' || c.back() == ' ') { why = "name ending with a dot or a space"; return false; }
    if (reserved_windows_name(c)) { why = "name reserved by the system (\"" + c + "\")"; return false; }
    return true;
}

bool sanitize_relative_path(const std::string& path, std::vector<std::string>& parts, std::string& why) {
    parts.clear();
    if (path.empty()) { why = "empty path"; return false; }
    if (path.size() > MAX_PATH_BYTES) { why = "path too long"; return false; }
    if (!valid_utf8(path)) { why = "path is not UTF-8"; return false; }
    if (path.find('\0') != std::string::npos) { why = "null character"; return false; }
    if (path[0] == '/' || path[0] == '\\') { why = "absolute path not allowed"; return false; }
    if (path.size() >= 2 && path[1] == ':') { why = "drive not allowed"; return false; }
    for (auto& c : split(path, '/')) {
        if (!check_component(c, why)) return false;
        parts.push_back(c);
    }
    if (parts.size() > MAX_DEPTH) { why = "too many nested folders"; return false; }
    return true;
}

static std::string safe_component(std::string c) {
    for (auto& ch : c) if (bad_char((unsigned char)ch)) ch = '_';
    while (!c.empty() && (c.back() == '.' || c.back() == ' ')) c.back() = '_';
    if (c.empty() || c == "." || c == "..") c = "_";
    if (reserved_windows_name(c)) c = "_" + c;
    if (c.size() > MAX_COMPONENT_BYTES) c.resize(MAX_COMPONENT_BYTES);
    if (!valid_utf8(c)) { for (auto& ch : c) if ((unsigned char)ch >= 0x80) ch = '_'; }
    return c;
}

#ifdef _WIN32
struct OutFile { HANDLE h = INVALID_HANDLE_VALUE; };
struct InFile { HANDLE h = INVALID_HANDLE_VALUE; };

static std::wstring long_path(const std::string& p) {
    std::wstring w = widen(p);
    for (auto& c : w) if (c == L'/') c = L'\\';
    if (w.rfind(L"\\\\?\\", 0) == 0) return w;
    if (w.rfind(L"\\\\", 0) == 0) return L"\\\\?\\UNC\\" + w.substr(2);
    return L"\\\\?\\" + w;
}

static std::wstring final_path(HANDLE h) {
    wchar_t buf[4096];
    DWORD n = GetFinalPathNameByHandleW(h, buf, 4096, FILE_NAME_NORMALIZED);
    if (n == 0 || n >= 4096) return L"";
    std::wstring s(buf, n);
    CharLowerBuffW(&s[0], (DWORD)s.size());
    return s;
}

static std::string fold(const std::string& s) {
    std::wstring w = widen(s);
    if (!w.empty()) CharLowerBuffW(&w[0], (DWORD)w.size());
    return narrow(w);
}
static const char SEP = '\\';
#else
struct OutFile { int fd = -1; };
struct InFile { int fd = -1; };
static std::string fold(const std::string& s) { return s; }
static const char SEP = '/';
#endif

InFilePtr open_in(const std::string& path) {
    InFilePtr f(new InFile());
#ifdef _WIN32
    f->h = CreateFileW(long_path(path).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                       OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f->h == INVALID_HANDLE_VALUE) return nullptr;
#else
    f->fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (f->fd < 0) return nullptr;
#endif
    return f;
}

size_t read_in(InFile* f, uint8_t* buf, size_t n) {
#ifdef _WIN32
    DWORD r = 0;
    if (!ReadFile(f->h, buf, (DWORD)n, &r, nullptr)) return 0;
    return r;
#else
    for (;;) {
        ssize_t r = read(f->fd, buf, n);
        if (r < 0 && errno == EINTR) continue;
        return r > 0 ? (size_t)r : 0;
    }
#endif
}

void InFileCloser::operator()(InFile* f) const {
#ifdef _WIN32
    if (f->h != INVALID_HANDLE_VALUE) CloseHandle(f->h);
#else
    if (f->fd >= 0) close(f->fd);
#endif
    delete f;
}

FileReceiver::FileReceiver(std::string base_dir) : base_(std::move(base_dir)) {}
FileReceiver::~FileReceiver() { abort(); }

bool FileReceiver::fail(std::string& err, const std::string& why) {
    err = why;
    abort();
    return false;
}

static bool mkdir_one(const std::string& p, bool must_be_new) {
#ifdef _WIN32
    if (CreateDirectoryW(long_path(p).c_str(), nullptr)) return true;
    if (must_be_new || GetLastError() != ERROR_ALREADY_EXISTS) return false;
    DWORD a = GetFileAttributesW(long_path(p).c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) && !(a & FILE_ATTRIBUTE_REPARSE_POINT);
#else
    if (mkdir(p.c_str(), must_be_new ? 0700 : 0755) == 0) return true;
    if (must_be_new || errno != EEXIST) return false;
    struct stat st;
    return lstat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

bool FileReceiver::begin(uint32_t id, uint32_t count, uint64_t total, std::string& err) {
    abort();
    if (id == 0) return fail(err, "invalid transfer");
    if (count == 0 || count > MAX_TRANSFER_FILES) return fail(err, "too many files");
    if (total > MAX_TRANSFER_BYTES) return fail(err, "transfer too large (" + fmt_size(total) + ")");
    root_.clear();
    mkdir_one(base_, false);
    time_t t = time(nullptr);
    char stamp[32];
    strftime(stamp, sizeof stamp, "%Y-%m-%d_%Hh%Mm%Ss", localtime(&t));
    for (int i = 0; i < 100 && root_.empty(); i++) {
        std::string cand = base_ + SEP + stamp + (i ? "_" + std::to_string(i) : "");
        if (mkdir_one(cand, true)) root_ = cand;
    }
    if (root_.empty()) return fail(err, "cannot create the folder for received files");
    id_ = id; count_ = count; total_ = total;
    seen_ = 0; received_ = 0;
    return true;
}

bool FileReceiver::make_dirs(const std::vector<std::string>& parts, size_t upto, std::string& err) {
    std::string p = root_, key;
    for (size_t i = 0; i < upto; i++) {
        p += SEP + parts[i];
        key += "/" + fold(parts[i]);
        if (dirs_.count(key)) continue;
        if (files_.count(key)) { err = "both a file and a folder: " + parts[i]; return false; }
        if (!mkdir_one(p, false)) { err = "cannot create the folder " + parts[i]; return false; }
        dirs_.insert(key);
    }
    return true;
}

bool FileReceiver::close_current(std::string& err) {
    if (!cur_) return true;
    bool ok = cur_left_ == 0;
#ifdef _WIN32
    CloseHandle(cur_->h);
    if (!ok) DeleteFileW(long_path(cur_path_).c_str());
#else
    close(cur_->fd);
    if (!ok) unlink(cur_path_.c_str());
#endif
    cur_.reset();
    if (!ok) err = "incomplete file";
    return ok;
}

bool FileReceiver::entry(uint32_t id, bool is_dir, uint64_t size, const std::string& path, std::string& err) {
    if (id != id_ || !id_) { err = "unknown transfer"; return false; }
    if (!close_current(err)) return fail(err, err);
    if (++seen_ > count_) return fail(err, "more items than announced");
    std::vector<std::string> parts;
    std::string why;
    if (!sanitize_relative_path(path, parts, why)) return fail(err, "path refused (" + why + "): " + path);
    top_.insert(parts[0]);
    if (is_dir) {
        if (!make_dirs(parts, parts.size(), err)) return fail(err, err);
        return true;
    }
    if (size > total_ - received_) return fail(err, "file larger than announced");
    if (!make_dirs(parts, parts.size() - 1, err)) return fail(err, err);
    std::string key;
    for (auto& c : parts) key += "/" + fold(c);
    if (files_.count(key) || dirs_.count(key)) return fail(err, "duplicate item: " + path);
    std::string full = root_;
    for (auto& c : parts) full += SEP + c;
    auto f = std::make_unique<OutFile>();
#ifdef _WIN32
    f->h = CreateFileW(long_path(full).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                       FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f->h == INVALID_HANDLE_VALUE) return fail(err, "cannot create the file: " + path);
    HANDLE rh = CreateFileW(long_path(root_).c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    std::wstring rp = rh != INVALID_HANDLE_VALUE ? final_path(rh) : L"";
    if (rh != INVALID_HANDLE_VALUE) CloseHandle(rh);
    std::wstring fp = final_path(f->h);
    if (rp.empty() || fp.size() <= rp.size() + 1 || fp.compare(0, rp.size(), rp) != 0 || fp[rp.size()] != L'\\') {
        CloseHandle(f->h);
        DeleteFileW(long_path(full).c_str());
        return fail(err, "path outside the destination folder: " + path);
    }
#else
    int dfd = open(root_.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    for (size_t i = 0; dfd >= 0 && i + 1 < parts.size(); i++) {
        int nfd = openat(dfd, parts[i].c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        close(dfd);
        dfd = nfd;
    }
    if (dfd < 0) return fail(err, "cannot open the folder: " + path);
    f->fd = openat(dfd, parts.back().c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
    close(dfd);
    if (f->fd < 0) return fail(err, "cannot create the file: " + path);
#endif
    files_.insert(key);
    cur_ = std::move(f);
    cur_path_ = full;
    cur_left_ = size;
    return true;
}

bool FileReceiver::data(uint32_t id, const uint8_t* p, size_t n, std::string& err) {
    if (id != id_ || !id_ || !cur_) return fail(err, "unexpected data");
    if (n > cur_left_) return fail(err, "file larger than announced");
    if (received_ + n > total_) return fail(err, "transfer larger than announced");
#ifdef _WIN32
    DWORD w = 0;
    if (!WriteFile(cur_->h, p, (DWORD)n, &w, nullptr) || w != n) return fail(err, "cannot write (disk full?)");
#else
    size_t off = 0;
    while (off < n) {
        ssize_t w = write(cur_->fd, p + off, n - off);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return fail(err, "cannot write (disk full?)");
        off += (size_t)w;
    }
#endif
    cur_left_ -= n;
    received_ += n;
    return true;
}

bool FileReceiver::end(uint32_t id, std::vector<std::string>& items, std::string& err) {
    if (id != id_ || !id_) { err = "unknown transfer"; return false; }
    if (!close_current(err)) return fail(err, err);
    items.clear();
    for (auto& t : top_) items.push_back(root_ + SEP + t);
    id_ = 0;
    dirs_.clear(); files_.clear(); top_.clear();
    return true;
}

void FileReceiver::abort() {
    std::string ignore;
    if (cur_) { cur_left_ = 1; close_current(ignore); }
    if (id_ && !root_.empty()) {
#ifdef _WIN32
        RemoveDirectoryW(long_path(root_).c_str());
#else
        rmdir(root_.c_str());
#endif
    }
    id_ = 0;
    dirs_.clear(); files_.clear(); top_.clear();
}

static void walk(const std::string& local, const std::string& rel, std::vector<SendEntry>& out,
                 uint64_t& total, int depth) {
    if (out.size() >= MAX_TRANSFER_FILES || depth > (int)MAX_DEPTH) return;
#ifdef _WIN32
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExW(long_path(local).c_str(), GetFileExInfoStandard, &a)) return;
    if (a.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) return;
    if (a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        out.push_back({local, rel, true, 0});
        WIN32_FIND_DATAW fdw;
        HANDLE h = FindFirstFileW(long_path(local + "\\*").c_str(), &fdw);
        if (h == INVALID_HANDLE_VALUE) return;
        std::vector<std::string> names;
        do {
            std::wstring n = fdw.cFileName;
            if (n != L"." && n != L"..") names.push_back(narrow(n));
        } while (FindNextFileW(h, &fdw));
        FindClose(h);
        std::sort(names.begin(), names.end());
        for (auto& n : names) walk(local + "\\" + n, rel + "/" + safe_component(n), out, total, depth + 1);
    } else {
        uint64_t sz = (uint64_t)a.nFileSizeHigh << 32 | a.nFileSizeLow;
        out.push_back({local, rel, false, sz});
        total += sz;
    }
#else
    struct stat st;
    if (lstat(local.c_str(), &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        out.push_back({local, rel, true, 0});
        DIR* d = opendir(local.c_str());
        if (!d) return;
        std::vector<std::string> names;
        while (dirent* e = readdir(d)) {
            std::string n = e->d_name;
            if (n != "." && n != "..") names.push_back(n);
        }
        closedir(d);
        std::sort(names.begin(), names.end());
        for (auto& n : names) walk(local + "/" + n, rel + "/" + safe_component(n), out, total, depth + 1);
    } else if (S_ISREG(st.st_mode)) {
        out.push_back({local, rel, false, (uint64_t)st.st_size});
        total += (uint64_t)st.st_size;
    }
#endif
}

bool collect_files(const std::vector<std::string>& paths, std::vector<SendEntry>& out, uint64_t& total,
                   std::string& err) {
    out.clear();
    total = 0;
    std::map<std::string, int> used;
    for (auto p : paths) {
        while (p.size() > 1 && (p.back() == '/' || p.back() == '\\')) p.pop_back();
        size_t s = p.find_last_of("/\\");
        std::string name = safe_component(s == std::string::npos ? p : p.substr(s + 1));
        std::string key = fold(name);
        if (used[key]++) {
            size_t dot = name.find_last_of('.');
            std::string suffix = " (" + std::to_string(used[key]) + ")";
            name = dot == std::string::npos || dot == 0 ? name + suffix : name.substr(0, dot) + suffix + name.substr(dot);
        }
        walk(p, name, out, total, 0);
    }
    if (out.empty()) { err = "no readable file"; return false; }
    if (out.size() >= MAX_TRANSFER_FILES) { err = "too many files"; return false; }
    if (total > MAX_TRANSFER_BYTES) { err = "too large"; return false; }
    return true;
}

}
