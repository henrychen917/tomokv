// Boot engine selection, before process setup, listeners or worker threads. One executable holds
// two engines: the default engine (namespaces tomo, tomo_db0) and the strict engine (tomo_strict,
// tomo_strict_db0: the same sources compiled with TOMO_STRICT_BUILD=1). The default main's existing
// validate_config call is wrapped at the object relocation boundary (strict_boot_link.py); its C++
// compilation stays intact. The generated link script (tools/strict_engine_ldscript.py) places this
// object's code and constants after every default section, with the strict engine.
// Default mode: one validate_config call and one load, then the default main continues; nothing of
// the strict engine runs (its static initializers are kept out of .init_array by the layout).
// No configuration headers, global constructors, data, or default-path allocations.
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>
#if TOMO_JEMALLOC && TOMO_SINGLE_DATABASE && !TOMO_STRICT_BUILD
#include <jemalloc/jemalloc.h>
#endif

#if TOMO_SINGLE_DATABASE && !TOMO_STRICT_BUILD
namespace tomo {
struct Config;
int validate_config(const Config&);
}
extern "C" const uint32_t tomokv_strict_boot_fields[];

// The strict engine: the former strict executable's main (renamed in its object) and the bounds
// of its static initializers (the generated link script). Strong references: a weak one would
// need a GOT slot the default image does not have. An image linked without the engine
// (TOMO_STRICT_ENGINE_LINK=0) defines tomokv_strict_main as tomokv_strict_engine_absent.
using StrictInit = void (*)(int, char**, char**);
using StrictFini = void (*)();
extern "C" int tomokv_strict_main(int argc, char** argv);
extern "C" const StrictInit __tomokv_strict_init_array_start[];
extern "C" const StrictInit __tomokv_strict_init_array_end[];
// Sanitizer images only: the engine's module destructors (empty in release images).
extern "C" const StrictFini __tomokv_strict_fini_array_start[];
extern "C" const StrictFini __tomokv_strict_fini_array_end[];
extern "C" int __cxa_atexit(void (*)(void*), void*, void*);
extern "C" void* __dso_handle;

extern "C" [[gnu::cold, gnu::noinline, gnu::used]] int tomokv_strict_engine_absent(int, char**) {
#if TOMO_SPLIT_BUILD
    // tomokv-split links the default engine only: strict order is fused-only and lives in tomokv.
    std::fprintf(stderr, "--strict-order 1 is unavailable in tomokv-split: the strict engine is "
                         "fused-only and lives in tomokv\n");
#else
    std::fprintf(stderr, "--strict-order 1: this image was linked without the strict engine "
                         "(TOMO_STRICT_ENGINE_LINK=0)\n");
#endif
    return 1;
}

namespace {
// As the C runtime runs .fini_array at exit: in reverse order, after the atexit handlers that
// were registered later (the engine's static destructors).
void run_strict_fini(void*) {
    const uintptr_t first = reinterpret_cast<uintptr_t>(__tomokv_strict_fini_array_start);
    const uintptr_t last = reinterpret_cast<uintptr_t>(__tomokv_strict_fini_array_end);
    for (size_t i = (last - first) / sizeof(StrictFini); i-- > 0;) __tomokv_strict_fini_array_start[i]();
}

// Strict mode only. Never returns: the process exits with the engine's status.
[[gnu::cold, gnu::noinline]] int run_strict_engine(int refused) {
    // Linux retains the original NUL-separated argv until process-title setup, which happens
    // later in main. Preserve argv[0], empty strings, whitespace, and arbitrary non-NUL argument
    // bytes. Reading it here avoids adding argv plumbing to the default translation unit and
    // disturbing GCC's inline decisions in unrelated server functions. The buffers live for the
    // rest of the process: the strict engine keeps pointers into its argv (the configuration path).
    const int fd = ::open("/proc/self/cmdline", O_RDONLY | O_CLOEXEC);
    char* arguments = nullptr;
    size_t used = 0, capacity = 0;
    int error = fd < 0 ? errno : 0;
    while (!error) {
        if (used == capacity) {
            if (capacity > SIZE_MAX / 2) { error = EOVERFLOW; break; }
            const size_t next = capacity ? capacity * 2 : 4096;
            void* allocation = std::realloc(arguments, next);
            if (!allocation) { error = ENOMEM; break; }
            arguments = static_cast<char*>(allocation);
            capacity = next;
        }
        const ssize_t got = ::read(fd, arguments + used, capacity - used);
        if (got > 0) { used += size_t(got); continue; }
        if (got < 0 && errno == EINTR) continue;
        if (got < 0) error = errno;
        break;
    }
    if (fd >= 0) ::close(fd);
    if (!error && (!used || arguments[used - 1] != '\0')) error = EINVAL;
    size_t count = 0;
    char** argv = nullptr;
    if (!error) {
        for (size_t i = 0; i < used; ++i) count += arguments[i] == '\0';
        if (count >= size_t(INT32_MAX) || count >= SIZE_MAX / sizeof(char*) - 1) error = EOVERFLOW;
        else argv = static_cast<char**>(std::malloc((count + 1) * sizeof(char*)));
        if (!error && !argv) error = ENOMEM;
    }
    if (error) {
        std::fprintf(stderr, "cannot start the strict engine: /proc/self/cmdline: %s\n",
                     std::strerror(error));
        std::free(arguments);
        return refused;
    }
    size_t index = 0;
    argv[index++] = arguments;
    for (size_t i = 0; i + 1 < used; ++i)
        if (arguments[i] == '\0') argv[index++] = arguments + i + 1;
    argv[index] = nullptr;
    const int argc = int(count);
    // Sanitizer images: the engine's module destructors run at exit, after the handlers its static
    // initializers register below. Then the static initializers, in the C runtime's order
    // (priority-sorted entries, then link order; envp is not passed), before any of its code runs.
    // Their destructors register with __cxa_atexit. None of this runs in default mode.
    if (__tomokv_strict_fini_array_end != __tomokv_strict_fini_array_start &&
        __cxa_atexit(run_strict_fini, nullptr, &__dso_handle) != 0) {
        std::fprintf(stderr, "cannot start the strict engine: atexit registration failed\n");
        return refused;
    }
    const uintptr_t first = reinterpret_cast<uintptr_t>(__tomokv_strict_init_array_start);
    const uintptr_t last = reinterpret_cast<uintptr_t>(__tomokv_strict_init_array_end);
    for (size_t i = 0; first + i * sizeof(StrictInit) < last; ++i)
        __tomokv_strict_init_array_start[i](argc, argv, nullptr);
    std::exit(tomokv_strict_main(argc, argv));
}
}  // namespace

extern "C" [[gnu::cold, gnu::noipa]] int tomokv_engine_select(const void* configuration) {
    const int parsed = tomo::validate_config(*static_cast<const tomo::Config*>(configuration));
    const auto* fields = static_cast<const char*>(configuration);
    if (parsed != int(tomokv_strict_boot_fields[2])) return parsed;
    if (!*reinterpret_cast<const uint32_t*>(fields + tomokv_strict_boot_fields[0])) [[likely]]
        return parsed;
    if (!*reinterpret_cast<const uint32_t*>(fields + tomokv_strict_boot_fields[1])) {
        std::fprintf(stderr, "--strict-order 1 requires --atomic 1\n");
        return int(tomokv_strict_boot_fields[3]);
    }
    return run_strict_engine(int(tomokv_strict_boot_fields[3]));
}

#if TOMO_JEMALLOC
// The strict engine's sized array deletes (unique_ptr<T[]> of non-trivial T) bind to this hidden
// definition rather than importing _ZdaPvm, which the default engine never uses: the executable's
// dynamic symbols, PLT and GOT stay exactly the default engine's. Hidden, so no shared library binds
// to it. The same operation as jemalloc's own sized operator delete[] (a no-op on null).
extern "C" [[gnu::visibility("hidden")]] void tomokv_strict_sized_delete_array(
    void* pointer, std::size_t size) noexcept __asm__("_ZdaPvm");
void tomokv_strict_sized_delete_array(void* pointer, std::size_t size) noexcept {
    if (pointer) sdallocx(pointer, size, 0);
}
#endif
#endif
