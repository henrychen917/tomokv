// Optional refinement of a worker's conservative snapshot floor. Each row
// has the same single publisher as the original floor. Storage stays valid
// through join, including across shard moves and pool changes.
#pragma once
#include <atomic>
#include <cstdint>
#include <new>

namespace tomo {
class ShardReadFloors {
public:
    struct Row {
        bool tracking = false;   // IO publisher only
        std::atomic<bool> active{false};
        std::atomic<uint64_t> floor[UINT8_MAX + 1]{};
    };

    ~ShardReadFloors() {
        auto* rows = rows_.load();
        if (rows) {
            for (auto& row : rows->io) delete row.load();
            delete rows;
        }
    }

    Row* row(unsigned io) const {
        auto* rows = rows_.load();
        return rows ? rows->io[io].load() : nullptr;
    }

    // Called before a standalone KEYS registration. On allocation failure
    // keep the ordinary floor for this cut's entire lifetime.
    bool track(unsigned io) {
        auto* rows = rows_.load();
        if (!rows) {
            auto* fresh = new (std::nothrow) Rows;
            if (!fresh) return false;
            if (rows_.compare_exchange_strong(rows, fresh))
                rows = fresh;
            else
                delete fresh;
        }
        auto* r = rows->io[io].load();
        if (!r) {
            r = new (std::nothrow) Row;
            if (!r) return false;
            rows->io[io].store(r);
        }
        r->tracking = true;
        return true;
    }
    bool allocated() const { return rows_.load() != nullptr; }

private:
    struct Rows { std::atomic<Row*> io[kMaxThreads]{}; };
    std::atomic<Rows*> rows_{nullptr};
};
}
