// Extends the pinned au13order_tag check to every live kind. Synthetic
// addresses are only encoded or compared. The clock uses the object header.
#include "src/net/uring.h"
#include "src/store/flatstore.h"
#include <cstdio>
#include <sys/wait.h>

namespace {
using namespace tomo;
unsigned failures;
void check(bool ok, const char* test) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", test);
    failures += !ok;
}
constexpr uintptr_t low = 0x12345000;
constexpr uintptr_t high = low | (uintptr_t{1} << 48);
constexpr size_t late = (size_t{1} << 16) + 1;
bool mismatch, inject;
unsigned returned;
constexpr UrKind kinds[] = {
    UrKind::Accept, UrKind::Recv, UrKind::Send, UrKind::Close, UrKind::Wake,
    UrKind::UnixAccept, UrKind::SnapshotStart, UrKind::Shutdown, UrKind::TlsAccept,
    UrKind::TlsRecv, UrKind::TlsSend, UrKind::AofIo, UrKind::SnapshotIo,
    UrKind::TlsReadPoll, UrKind::TlsWritePoll, UrKind::MigrateCancel,
    UrKind::DatabaseWake, UrKind::WakeSent, UrKind::RecvMulti,
};
bool roundtrip(uintptr_t address) {
    bool ok = true;
    for (auto kind : kinds) {
        const auto tag = ur_tag(kind, reinterpret_cast<void*>(address));
        if (ur_kind(tag) != kind || reinterpret_cast<uintptr_t>(ur_ptr<void>(tag)) != address)
            ok = false;
    }
    return ok;
}
bool rejected(UrKind kind, uintptr_t address) {
    const auto pid = fork();
    if (pid < 0) std::abort();
    if (!pid) {
        auto tag = ur_tag(kind, reinterpret_cast<void*>(address));
        _exit(tag == 0 ? 0 : 1);
    }
    int status;
    if (waitpid(pid, &status, 0) != pid) std::abort();
    return status == 0 || (WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
}
bool group_transition(bool installing) {
    AtomicPendingState state{};
    state.read_local_extended = true;
    state.group_records = UINT8_MAX;
    state.group_installing = installing;
    state.finish_group_install();
    // Inspect the representation without evaluating a potentially invalid bool.
    unsigned char b;
    std::memcpy(&b, &state.group_installing, 1);
    return b == 0 && state.read_local_extended && state.group_records == 0;
}
}  // namespace

extern "C" size_t __real_nallocx(size_t, int);
extern "C" size_t __wrap_nallocx(size_t n, int flags) {
    return __real_nallocx(n, flags) + (mismatch && n == late);
}
extern "C" void* __real_mallocx(size_t, int);
extern "C" void* __wrap_mallocx(size_t n, int flags) {
    if (inject) return reinterpret_cast<void*>(high);
    return __real_mallocx(n, flags);
}
extern "C" void __real_sdallocx(void*, size_t, int);
extern "C" void __wrap_sdallocx(void* p, size_t n, int flags) {
    if (p == reinterpret_cast<void*>(high)) {
        ++returned;
        return;
    }
    __real_sdallocx(p, n, flags);
}

int main() {
    check(roundtrip(0) && roundtrip(low), "O.O07 low pointers");
    for (unsigned bit = 48; bit < 57; ++bit) {
        char label[64];
        std::snprintf(label, sizeof(label), "O.O07 address bit %u", bit);
        check(roundtrip(low | (uintptr_t{1} << bit)), label);
    }
    check(roundtrip((uintptr_t{1} << 57) - 1), "O.O07 maximum address");
    check(rejected(UrKind::Recv, uintptr_t{1} << 57), "O.O07 refuse out-of-range address");
    check(rejected(static_cast<UrKind>(128), low), "O.O07 refuse out-of-range kind");
    check(good_size_matches_allocator(), "K.H6 ordinary allocator");
    mismatch = true;
    check(!good_size_matches_allocator(), "K.H6 late class mismatch");
    mismatch = false;
    check(FlatStore::pointer_encoding_supported(), "K.H6 low probe");
    inject = true;
    auto* memory = alloc_raw(sizeof(HashReadView));
    inject = false;
    check(!memory && returned == 1, "K.H6 reject and return later high storage");
    if (memory) free_sized(memory, sizeof(HashReadView));
    static_assert(FlatStore::kPtrMask == HashViewCache::kPtrMask);
    KvObj a{}, b{};
    a.set_eviction_meta(3);
    b.set_eviction_meta(7);
    check(a.eviction_meta() == 3 && b.eviction_meta() == 7, "O.S11 scores belong to each header");
    a.set_eviction_meta(32);
    check(a.eviction_meta() == 0 && b.eviction_meta() == 7, "O.S11 wrap is isolated");
    check(group_transition(true), "O.M10 valid transition and rollover");
    check(group_transition(false), "O.M10 invalid initial flag never corrupts bool");
    return failures != 0;
}
