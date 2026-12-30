// Probe class boundaries without allocating large blocks. Only the isolated object
// constructor cases could dereference a synthetic address on an unguarded build.
#include "src/net/uring.h"
#include "src/store/flatstore.h"
#include <sys/wait.h>

namespace {
using namespace tomo;
constexpr uintptr_t limit = uintptr_t{1} << 48;
size_t mismatch;
unsigned inject_at, calls, refunds;
void* first;
size_t sizes[2];
bool exact = true;
uintptr_t synthetic = limit;
unsigned failures;

void check(bool ok, const char* name) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", name);
    failures += !ok;
}

template <class Test>
bool child(Test test, bool expect_abort = false) {
    auto pid = fork();
    if (pid < 0) std::abort();
    if (!pid) _exit(test() ? 0 : 1);
    int status;
    if (waitpid(pid, &status, 0) != pid) std::abort();
    return expect_abort ? WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT
                        : WIFEXITED(status) && !WEXITSTATUS(status);
}

bool refuse_object(unsigned nth) {
    inject_at = nth;
    auto* object = kvobj_new_string(Slice("key"), Slice("value"), -1, false, true);
    return !object && calls == nth && refunds == nth && exact;
}
}  // namespace

extern "C" size_t __real_nallocx(size_t, int);
extern "C" size_t __wrap_nallocx(size_t n, int flags) {
    return __real_nallocx(n, flags) + (n == mismatch);
}
extern "C" void* __real_mallocx(size_t, int);
extern "C" void* __wrap_mallocx(size_t n, int flags) {
    if (!inject_at) return __real_mallocx(n, flags);
    if (calls >= 2) _exit(2);
    sizes[calls++] = n;
    if (calls == inject_at) return reinterpret_cast<void*>(synthetic);
    return first = __real_mallocx(n, flags);
}
extern "C" void __real_sdallocx(void*, size_t, int);
extern "C" void __wrap_sdallocx(void* p, size_t n, int flags) {
    if (inject_at) {
        ++refunds;
        if (p == reinterpret_cast<void*>(synthetic)) {
            exact &= n == sizes[inject_at - 1] && flags == 0 && refunds == 1;
            return;
        }
        exact &= p == first && n == sizes[0] && flags == 0 && refunds == 2;
    }
    __real_sdallocx(p, n, flags);
}

int main() {
    for (auto kind : {0, 18, 19, 127}) {
        check(child([=] {
            (void)ur_tag(static_cast<UrKind>(kind), nullptr);
            return false;
        }, true), "O.O07 unused kind");
    }
    // The combined key and value range crosses 32 bits. Check both sides.
    mismatch = size_t{UINT32_MAX} + 1;
    check(!good_size_matches_allocator(), "K.H6 class end at 2^32");
    ++mismatch;
    check(!good_size_matches_allocator(), "K.H6 class start above 2^32");
    mismatch = 0;
    check(child([] { return refuse_object(1); }), "K.H6 refund high KvObj");
    check(child([] { return refuse_object(2); }), "K.H6 refund high payload and header");
    check(child([] {
        synthetic = limit - alignof(uint64_t);
        inject_at = 1;
        return !alloc_raw(sizeof(HashReadView)) && calls == 1 && refunds == 1 && exact;
    }), "K.H6 refuse crossing storage");
    void* raw = alloc_raw(sizeof(HashReadView));
    if (!raw) std::abort();
    auto* view = new (raw) HashReadView{};
    view->key_hash = UINT64_MAX;
    check(HashViewCache::pointer(HashViewCache::word(view)) == view &&
              sallocx(view, 0) == good_size(sizeof(*view)), "K.H6 supported view and charge");
    free_sized(view, sizeof(*view));

    // The former address radix has no cells to alias. Exercise the actual
    // five-bit storage and preserve every combination of the three layout bits.
    bool shifted = true, preserved = true;
    KvObj object{};
    for (uint8_t layout = 0; layout < 8; ++layout)
        for (unsigned score = 0; score < 256; ++score) {
            object.flags = layout;
            object.set_eviction_meta(score);
            shifted &= object.eviction_meta() == (score & 31);
            preserved &= (object.read_local_flags() & 7) == layout;
        }
    check(shifted, "O.S11 five-bit score");
    check(preserved, "O.S11 layout survives every score");
    static_assert(UseSteps::kNames == 1u << 5);  // a name fits the five bits
    return failures != 0;
}
