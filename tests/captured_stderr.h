// What a piece of a test writes to stderr. Provoked accounting errors must not land in the logs of the
// gate, which fails for every line of them that it finds (job_accounting_errors).
#pragma once
#include <cstdio>
#include <cstdlib>
#include <string>
#include <sys/mman.h>
#include <unistd.h>

template <class F>
std::string captured_stderr(F&& f) {
    std::fflush(stderr);
    const int saved = ::dup(STDERR_FILENO), file = ::memfd_create("stderr", 0);
    if (saved < 0 || file < 0 || ::dup2(file, STDERR_FILENO) < 0) std::abort();
    f();
    std::fflush(stderr);
    ::dup2(saved, STDERR_FILENO);
    ::close(saved);
    std::string text(size_t(::lseek(file, 0, SEEK_END)), '\0');
    if (::pread(file, text.data(), text.size(), 0) != ssize_t(text.size())) std::abort();
    ::close(file);
    return text;
}
