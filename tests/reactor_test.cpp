// Reactor timer test, built with AddressSanitizer: a use-after-free in the
// timer code (the reason for deferred cancellation) would abort the run.
//
//   1. a repeating timer cancels itself from inside its own callback
//   2. a one-shot timer fires exactly once
//   3. a timer cancels another timer before it fires
//   4. a callback adds a new timer, which then fires
//   5. a callback cancels itself and adds a replacement in the same call

#include "reactor.h"

#include <chrono>
#include <cstdio>
#include <thread>

using namespace babo;

namespace {

int g_failures = 0;
void check(bool ok, const char* what) {
    std::printf("  %-62s %s\n", what, ok ? "ok" : "FAILED");
    if (!ok) ++g_failures;
}

constexpr int64_t kMs = 1'000'000;

void run_for(Reactor& r, int ms) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < end) r.run_once(5);
}

}  // namespace

int main() {
    std::printf("reactor timers:\n");
    Reactor r;

    // 1
    int self_cancel = 0;
    Reactor::TimerId id1 = 0;
    id1 = r.add_timer(5 * kMs, true, [&] {
        if (++self_cancel == 3) r.cancel_timer(id1);
    });

    // 2
    int once = 0;
    r.add_timer(5 * kMs, false, [&] { ++once; });

    // 3
    int cancelled_fired = 0;
    Reactor::TimerId victim = r.add_timer(60 * kMs, false, [&] { ++cancelled_fired; });
    r.add_timer(5 * kMs, false, [&] { r.cancel_timer(victim); });

    // 4
    int added_fired = 0;
    r.add_timer(5 * kMs, false, [&] { r.add_timer(5 * kMs, false, [&] { ++added_fired; }); });

    // 5
    int replaced = 0, replacement = 0;
    Reactor::TimerId id5 = 0;
    id5 = r.add_timer(5 * kMs, true, [&] {
        ++replaced;
        r.cancel_timer(id5);
        r.add_timer(5 * kMs, false, [&] { ++replacement; });
    });

    run_for(r, 150);

    check(self_cancel == 3, "repeating timer cancelled itself after 3 ticks");
    check(once == 1, "one-shot timer fired exactly once");
    check(cancelled_fired == 0, "timer cancelled by another never fired");
    check(added_fired == 1, "timer added from a callback fired");
    check(replaced == 1 && replacement == 1, "self-cancel + add replacement in one callback");

    std::printf(g_failures ? "\nFAILED (%d)\n" : "\nall checks passed\n", g_failures);
    return g_failures ? 1 : 0;
}
