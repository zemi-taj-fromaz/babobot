// Replaces the global operator new/delete with versions that count
// allocations per thread (see alloc_counter.h). Linked only into diagnostic
// binaries; the bot itself uses the normal allocator.

#include "alloc_counter.h"

#include <openssl/crypto.h>

#include <execinfo.h>
#include <unistd.h>

#include <cstdlib>
#include <new>

namespace {
thread_local uint64_t g_allocations = 0;
thread_local int g_trace_left = 0;

void maybe_trace(std::size_t n) {
    if (g_trace_left <= 0) return;
    --g_trace_left;
    char head[64];
    int len = 0;
    for (const char* s = "--- allocation of "; *s; ++s) head[len++] = *s;
    char digits[24];
    int d = 0;
    do {
        digits[d++] = char('0' + n % 10);
        n /= 10;
    } while (n && d < 20);
    while (d) head[len++] = digits[--d];
    head[len++] = '\n';
    (void)::write(2, head, size_t(len));
    void* frames[12];
    const int count = backtrace(frames, 12);
    backtrace_symbols_fd(frames, count, 2);  // writes straight to the fd, no malloc
}

void* counted_alloc(std::size_t n) {
    ++g_allocations;
    maybe_trace(n);
    if (void* p = std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}

void* counted_aligned_alloc(std::size_t n, std::size_t align) {
    ++g_allocations;
    void* p = nullptr;
    if (posix_memalign(&p, align < sizeof(void*) ? sizeof(void*) : align, n ? n : 1) == 0) return p;
    throw std::bad_alloc();
}
}  // namespace

namespace {
void* ssl_malloc(std::size_t n, const char*, int) {
    ++g_allocations;
    maybe_trace(n);
    return std::malloc(n ? n : 1);
}
void* ssl_realloc(void* p, std::size_t n, const char*, int) {
    ++g_allocations;
    maybe_trace(n);
    return std::realloc(p, n);
}
void ssl_free(void* p, const char*, int) { std::free(p); }
}  // namespace

namespace babo {
void count_openssl_allocations() { CRYPTO_set_mem_functions(ssl_malloc, ssl_realloc, ssl_free); }
uint64_t thread_allocations() { return g_allocations; }
void trace_next_allocations(int count) { g_trace_left = count; }
}  // namespace babo

void* operator new(std::size_t n) { return counted_alloc(n); }
void* operator new[](std::size_t n) { return counted_alloc(n); }
void* operator new(std::size_t n, std::align_val_t a) { return counted_aligned_alloc(n, std::size_t(a)); }
void* operator new[](std::size_t n, std::align_val_t a) { return counted_aligned_alloc(n, std::size_t(a)); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete(void* p, std::size_t, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t, std::align_val_t) noexcept { std::free(p); }
