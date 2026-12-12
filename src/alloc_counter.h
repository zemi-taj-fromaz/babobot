#pragma once

// Heap allocation counting, for checking that the hot paths don't allocate.
// Only in binaries that link alloc_counter.cpp (babobot_allocs, replay_bench):
// it replaces the global operator new with one that counts per thread.

#include <cstdint>

namespace babo {

// Allocations made so far by the calling thread.
uint64_t thread_allocations();

// Diagnostics: print a stack trace (to stderr) for the next `count`
// allocations made by the calling thread.
void trace_next_allocations(int count);

// Also count OpenSSL's allocations (it uses malloc, not operator new). Must
// be called before OpenSSL allocates anything, i.e. first thing in main().
void count_openssl_allocations();

}  // namespace babo
