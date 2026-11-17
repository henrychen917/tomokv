// Serverless 16-consumer mesh: residency, first publication, capacity and remask.
#include "src/core/thread.h"
#include <cstdio>
#include <cstdlib>
using namespace tomo;
static void require(bool ok, const char* message) {
    if (!ok) { std::fprintf(stderr, "meshlazy FAIL: %s\n", message); std::exit(1); }
}
template <class T> static void channel_slots(T value) {
    static_assert(sizeof(ExQueue<T, kInboxSlots>) == 128 + kInboxSlots * sizeof(T));
    auto channels = make_lazy_array<Channel<T, kInboxSlots>>(16);
    const size_t bytes = 16 * sizeof(Channel<T, kInboxSlots>);
    const size_t before = mapping_resident_bytes(channels.get(), bytes);
    // The first/last pages can contain required frontiers or blocked flags. Inspect a
    // whole interior payload page exactly, rather than using a residency ratio for headers.
    const size_t page = mapping_page_size();
    const uintptr_t lane = reinterpret_cast<uintptr_t>(channels.get() + 7);
    const uintptr_t interior = (lane + 128 + page - 1) / page * page;
    require(mapping_resident_bytes(reinterpret_cast<void*>(interior), page) == 0,
            "unused channel payload became resident");
    LoopSignals sig;
    T got{};
    auto& channel = channels[7];
    for (uint32_t i = 0; i < kInboxSlots; ++i)
        require(channel.push(value, sig), "channel capacity");
    require(!channel.push(value, sig), "channel full");
    for (uint32_t i = 0; i < kInboxSlots; ++i) {
        require(channel.recv(got), "channel pop");
        if constexpr (std::is_pointer_v<T>) require(got == value, "client payload");
        else if constexpr (std::is_same_v<T, BorrowRelease>)
            require(got.shard == value.shard && got.ptr == value.ptr, "release payload");
        else require(got.client == value.client && got.catalog == value.catalog &&
                     got.routing == value.routing && got.source == value.source, "transfer payload");
        channel.retire();
    }
    require(!channel.recv(got) && channel.quiesced(), "channel empty and retired");
    require(mapping_resident_bytes(channels.get(), bytes) > before, "channel payload never touched");
}
int main() {
    channel_slots<Client*>(nullptr);
    channel_slots(BorrowRelease{5, reinterpret_cast<const char*>(uintptr_t{1234})});
    channel_slots(ClientTransfer{nullptr, nullptr, nullptr, 9});
    constexpr uint32_t threads = 16;
    std::vector<std::unique_ptr<ThreadCtx>> mesh;
    for (uint32_t i = 0; i < threads; ++i) {
        auto ctx = std::make_unique<ThreadCtx>();
        ctx->init(i, Role::Ifid, threads, 0, 0);
        require(ctx->init_task_inbox_local_fused(), "fused init");
        mesh.push_back(std::move(ctx));
    }
    size_t reserved = 0, touched = 0;
    for (auto& ctx : mesh) {
        reserved += ctx->mesh_reserved_bytes();
        touched += ctx->mesh_touched_bytes();
    }
    // Channel control lines must be initialized, but full interior payload pages stay absent.
    require(touched < reserved / 4, "unused mesh payload became resident");
    MaskedSpscArray<Task, threads> inbox;
    require(inbox.init_local_fused<kInboxSlots>(threads), "standalone fused init");
    const size_t page = mapping_page_size();
    require(inbox.touched_bytes() == 0, "unused task slots became resident");
    Task value(nullptr, 17, 3, nullptr), got;
    require(inbox.push(7, value), "first push");
    require(inbox.touched_bytes() == page, "first task should fault exactly one base page");
    require(mapping_resident_bytes(static_cast<const char*>(inbox.storage_address()) +
                                      8 * kInboxSlots * sizeof(Task),
                                  kInboxSlots * sizeof(Task)) == 0,
            "neighbor lane became resident (THP or eager fill)");
    require(inbox.pop(7, got) && got.op_id == 17 && got.shard == 3, "first pop");
    inbox.retire(7);
    require(inbox.quiesced(7), "retirement");
    for (uint32_t i = 0; i < kInboxSlots; ++i) {
        value.op_id = i;
        require(inbox.push(7, value), "capacity");
    }
    require(!inbox.push(7, value), "full condition");
    for (uint32_t i = 0; i < kInboxSlots; ++i) {
        require(inbox.pop(7, got) && got.op_id == i, "wrapped slot order");
        inbox.retire(7);
    }
    require(!inbox.pop(7, got), "empty condition");
    require(inbox.touched_bytes() == kInboxSlots * sizeof(Task), "used lane residency");
    std::vector<uint32_t> io, ex;
    for (uint32_t i = 0; i < threads; ++i) (i < 8 ? io : ex).push_back(i);
    MaskedSpscArray<Task, threads> split;
    require(split.init_local(threads, kInboxSlots, io, ex), "split init");
    require(split.touched_bytes() == 0, "unused split slots became resident");
    require(split.push(0, value) && split.pop(0, got), "split first task");
    split.retire(0);
    require(split.grow_quiesced(threads * kInboxSlots * 2, io, ex), "quiesced growth");
    require(split.touched_bytes() == 0, "growth touched unused payload");
    std::printf("meshlazy PASS: reserved=%zu resident=%zu; channel sizes=%zu/%zu/%zu task=%zu ThreadCtx=%zu\n",
                reserved, touched, sizeof(ClientChan), sizeof(ReleaseChan), sizeof(TransferChan),
                sizeof(Task), sizeof(ThreadCtx));
}
