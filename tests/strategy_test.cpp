// Step 10 strategy: checks compute_quotes() against the worked example in the
// "How to HFT" notes (mid 50c, s = 2c, max inventory 100), plus the mirror
// case and the post-only clamp.

#include "strategy.h"

#include <cstdio>
#include <string>

using namespace babo;

namespace {

int g_failures = 0;

// Exact prices, no tick rounding, so the numbers match the notes' table.
Px identity(Px p) { return p; }
Px plus_one(Px p) { return p + 1; }
Px minus_one(Px p) { return p - 1; }
const PriceRules kExact{identity, identity, plus_one, minus_one};

Px cents(double c) { return Px(c * double(kScale) / 100.0 + 0.5); }
Qty units(int n) { return Qty(n) * kScale; }

std::string show(const Quote& q) { return q.active ? format_fixed(q.px * 100) + "c" : "none"; }

void expect(int inventory, const char* want_bid, const char* want_ask) {
    MmParams p;
    p.spread_bps = 400;  // 4% of 50c = 2c
    p.max_inventory = units(100);
    p.size = units(10);
    // best bid 49c / best ask 51c -> mid 50c
    Quotes q = compute_quotes(cents(49), cents(51), units(inventory), p, kExact);
    const std::string bid = show(q.bid), ask = show(q.ask);
    const bool ok = bid == want_bid && ask == want_ask;
    std::printf("  inventory %+4d   bid %-6s ask %-6s %s\n", inventory, bid.c_str(), ask.c_str(),
                ok ? "ok" : "MISMATCH");
    if (!ok) {
        std::printf("      expected bid %s ask %s\n", want_bid, want_ask);
        ++g_failures;
    }
}

}  // namespace

int main() {
    std::printf("worked example from the notes (mid 50c, s = 2c, max 100):\n");
    expect(0, "48c", "52c");
    expect(50, "46c", "51c");
    expect(80, "40c", "50.4c");
    expect(90, "30c", "50.2c");
    expect(100, "none", "50c");
    std::printf("short side mirrors it:\n");
    expect(-50, "49c", "54c");
    expect(-100, "50c", "none");

    // Post-only clamp: a reducing quote must never cross the other side.
    MmParams p;
    p.spread_bps = 400;
    p.max_inventory = units(100);
    p.size = units(10);
    Quotes q = compute_quotes(cents(50), cents(51), units(100), p, kExact);  // mid 50.5c, ask wants the mid
    const bool clamp_ok = q.ask.active && q.ask.px > cents(50);
    std::printf("post-only clamp: ask %s with best bid 50c: %s\n", show(q.ask).c_str(), clamp_ok ? "ok" : "CROSSES");
    if (!clamp_ok) ++g_failures;

    std::printf(g_failures ? "\nFAILED (%d)\n" : "\nall checks passed\n", g_failures);
    return g_failures ? 1 : 0;
}
