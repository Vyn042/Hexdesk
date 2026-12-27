#pragma once
#include <cstdint>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "util.hpp"

namespace hexdesk {

constexpr uint64_t MAX_TRANSFER_BYTES = 50ull * 1024 * 1024 * 1024;
constexpr uint32_t MAX_TRANSFER_FILES = 200000;
constexpr size_t MAX_PATH_BYTES = 1024;
constexpr size_t MAX_COMPONENT_BYTES = 240;
constexpr size_t MAX_DEPTH = 64;

bool sanitize_relative_path(const std::string& path, std::vector<std::string>& parts, std::string& why);

struct OutFile;

class FileReceiver {
public:
    explicit FileReceiver(std::string base_dir);
    ~FileReceiver();
    bool begin(uint32_t id, uint32_t count, uint64_t total, std::string& err);
    bool entry(uint32_t id, bool is_dir, uint64_t size, const std::string& path, std::string& err);
    bool data(uint32_t id, const uint8_t* p, size_t n, std::string& err);
    bool end(uint32_t id, std::vector<std::string>& top_items, std::string& err);
    void abort();
    bool active() const { return id_ != 0; }
    std::string root() const { return root_; }
    uint64_t received() const { return received_; }
    uint64_t total() const { return total_; }
private:
    bool fail(std::string& err, const std::string& why);
    bool close_current(std::string& err);
    bool make_dirs(const std::vector<std::string>& parts, size_t upto, std::string& err);
    std::string base_, root_;
    uint32_t id_ = 0, count_ = 0, seen_ = 0;
    uint64_t total_ = 0, received_ = 0, cur_left_ = 0;
    std::unique_ptr<OutFile> cur_;
    std::string cur_path_;
    std::set<std::string> dirs_, files_, top_;
};

struct SendEntry {
    std::string local;
    std::string rel;
    bool is_dir = false;
    uint64_t size = 0;
};
bool collect_files(const std::vector<std::string>& paths, std::vector<SendEntry>& out,
                   uint64_t& total, std::string& err);

struct InFile;
struct InFileCloser { void operator()(InFile* f) const; };
using InFilePtr = std::unique_ptr<InFile, InFileCloser>;
InFilePtr open_in(const std::string& path);
size_t read_in(InFile* f, uint8_t* buf, size_t n);
inline void close_in(InFilePtr& f) { f.reset(); }

}
