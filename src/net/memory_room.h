// What the system can give now, for everything that may grow with what clients do or leave undone:
// replies that nobody reads (output_limit.h) and input that arrives before its turn (recv_blocks.h).
// Read on every beat of the client cron, so that no figure from boot outlives the state it described.
#pragma once
#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdint>
#include <fcntl.h>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

namespace tomo::memory_room {

// What the machine can still give to this process: the memory that the kernel counts as
// available for new allocations, and what every enclosing group has left under its limit. Both
// include what the kernel can take back from its file caches. The free pages at boot, which
// decided for the life of the process before, were neither: a host that has read files for a
// day has 1 or 2% of its memory "free", and limits, neighbours and the server's own data change.
class Room {
public:
    // `root` stands before every path: a fixture tree in tests, nothing in the server.
    template <class Facts>
    void open(const Facts& f, const std::string& root) {
        close();
        page_ = f.page_bytes;
        meminfo_ = ::open((root + "/proc/meminfo").c_str(), O_RDONLY | O_CLOEXEC);
        for (const auto& group : f.groups) {
            const auto file = [&](const char* v2, const char* v1) {
                const int fd = ::open((root + group.path + v2).c_str(), O_RDONLY | O_CLOEXEC);
                return fd >= 0 ? fd : ::open((root + group.path + v1).c_str(), O_RDONLY | O_CLOEXEC);
            };
            Group g{file("/memory.max", "/memory.limit_in_bytes"),
                    file("/memory.current", "/memory.usage_in_bytes"),
                    file("/memory.stat", "/memory.stat")};
            if (g.limit >= 0 && g.current >= 0) groups_.push_back(g);
            else g.close();
        }
        opened_ = true;
    }
    bool opened() const { return opened_; }
    // Any thread, at any time: reads at offset zero, which these files answer with their
    // present content (4 to 6 microseconds each).
    uint64_t now() const {
        uint64_t room = available();
        for (const auto& g : groups_) {
            uint64_t limit, current;
            // "max", or a group that has gone: no bound from here.
            if (!number(g.limit, {}, limit) || !number(g.current, {}, current)) continue;
            const uint64_t cache = file_cache(g.stat);
            current -= std::min(current, cache);
            room = std::min(room, limit > current ? limit - current : uint64_t{0});
        }
        return room;
    }
    void close() {
        if (meminfo_ >= 0) ::close(meminfo_);
        meminfo_ = -1;
        for (auto& g : groups_) g.close();
        groups_.clear();
        opened_ = false;
    }
    ~Room() { close(); }

private:
    struct Group {
        int limit, current, stat;
        void close() {
            for (int fd : {limit, current, stat})
                if (fd >= 0) ::close(fd);
        }
    };
    struct Text {
        char bytes[8192];  // more than any of these files has in front of the lines read here
        std::string_view body;
        explicit Text(int fd) {
            const ssize_t n = fd < 0 ? -1 : ::pread(fd, bytes, sizeof(bytes), 0);
            if (n > 0) body = {bytes, size_t(n)};
        }
        // The number after `key`, at the beginning of a line. Without a key, the first one.
        bool number(std::string_view key, uint64_t& value) const {
            std::string_view rest = body;
            if (!key.empty()) {
                size_t at = 0;
                while ((at = rest.find(key, at)) != rest.npos && at && rest[at - 1] != '\n') ++at;
                if (at == rest.npos) return false;
                rest.remove_prefix(at + key.size());
            }
            while (!rest.empty() && rest.front() == ' ') rest.remove_prefix(1);
            return std::from_chars(rest.data(), rest.data() + rest.size(), value).ec == std::errc{};
        }
    };
    static bool number(int fd, std::string_view key, uint64_t& value) {
        return Text(fd).number(key, value);
    }
    // The pages of files that a group is charged for go first when it reaches its limit. The
    // older interface has the sums over the groups below under names of their own.
    static uint64_t file_cache(int fd) {
        const Text text(fd);
        uint64_t inactive = 0, active = 0;
        if (!text.number("total_inactive_file ", inactive)) (void)text.number("inactive_file ", inactive);
        if (!text.number("total_active_file ", active)) (void)text.number("active_file ", active);
        return inactive <= UINT64_MAX - active ? inactive + active : UINT64_MAX;
    }
    uint64_t available() const {
        uint64_t kilobytes;
        if (number(meminfo_, "MemAvailable:", kilobytes))
            return kilobytes <= UINT64_MAX / 1024 ? kilobytes * 1024 : UINT64_MAX;
        // A system without that line: its free pages. One that says nothing at all sets no limit.
        const long pages = ::sysconf(_SC_AVPHYS_PAGES);
        return pages > 0 && page_ && uint64_t(pages) <= UINT64_MAX / page_ ? uint64_t(pages) * page_ : UINT64_MAX;
    }
    int meminfo_ = -1;
    bool opened_ = false;
    uint64_t page_ = 0;
    std::vector<Group> groups_;
};
inline Room system;

// What one connection may be read ahead of its parser: an equal share of what the system can give.
// All of them together then stay within it, whatever they send and however many they are.
inline std::atomic<uint64_t> per_connection{UINT64_MAX};
inline void share(uint64_t can_give, uint64_t connections) {
    per_connection.store(can_give / std::max<uint64_t>(connections, 1), std::memory_order_relaxed);
}

}  // namespace tomo::memory_room
