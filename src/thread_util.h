#pragma once

// Pinning a thread to one CPU core.
//
// For busy-spinning threads in production (Linux): pin each spinning thread
// to its own core, and keep everything else off those cores with the kernel
// boot parameters isolcpus=<cores> nohz_full=<cores> (and avoid sharing a
// physical core with another hyperthread).
//
// macOS has no core isolation and, on Apple Silicon, no pinning at all
// (thread affinity is only a hint and is ignored), so there this reports
// "not supported".

#include <string>

#ifdef __linux__
#include <pthread.h>
#include <sched.h>
#endif

namespace babo {

// Returns an empty string on success, otherwise why it failed.
inline std::string pin_current_thread(int cpu) {
#ifdef __linux__
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    int rc = pthread_setaffinity_np(pthread_self(), sizeof set, &set);
    return rc == 0 ? std::string() : "pthread_setaffinity_np failed (error " + std::to_string(rc) + ")";
#else
    (void)cpu;
    return "thread pinning is not supported on this OS";
#endif
}

}  // namespace babo
