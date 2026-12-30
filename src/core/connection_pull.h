// Connections as units of the balancer (pull.h): which of a worker's connections leave together.
#pragma once
#include "pull_measure.h"
#include <algorithm>
#include <new>

namespace tomo::pull {

// One connection as its worker counts it: its identity, and the commands it has sent so far. The count is exact and
// free. What a connection takes of its worker's time is its part of the commands times the worker's time per parsed
// command; nothing is sampled for it and no clock is read.
struct Census {
    uint64_t id = 0, commands = 0;
    void* client = nullptr;  // for the host alone, and only while it counts
};

struct Connections {
    struct Item {
        uint64_t id, commands;
        void* client = nullptr;
    };
    std::vector<Item> order;
    uint64_t commands = 0;  // of the bundle
    unsigned count = 0;

    // The busiest first, as many as `part` of the worker's `parsed` commands since the first count allows, and one in
    // any case, but nobody who `stays`. Both counts are in order of identity. A connection that is new, gone or silent
    // meanwhile is no relief. The bundle is the first `count` of `order`.
    template<class Stays>
    void choose(const std::vector<Census>& before, const std::vector<Census>& after, uint64_t parsed, double part,
                Stays stays) {
        order.clear();
        commands = 0;
        count = 0;
        try {
            order.reserve(after.size());
        } catch (const std::bad_alloc&) {
            return;  // no room for the list: nobody leaves
        }
        auto old = before.begin();
        for (const auto& row : after) {
            while (old != before.end() && old->id < row.id) ++old;
            if (old == before.end()) break;
            if (old->id == row.id && row.commands > old->commands)
                order.push_back({row.id, row.commands - old->commands, row.client});
        }
        std::sort(order.begin(), order.end(), [](const Item& x, const Item& y) {
            return x.commands != y.commands ? x.commands > y.commands : x.id < y.id;
        });
        const double most = part * double(parsed);
        for (auto& item : order) {
            if (count && double(commands + item.commands) > most) break;
            if (stays(item)) continue;
            commands += item.commands;
            std::swap(order[count++],item);
        }
    }
};

} // namespace tomo::pull
