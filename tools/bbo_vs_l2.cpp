// bbo_vs_l2: does Hyperliquid's bbo stream show top-of-book moves earlier
// than our l2 diffs, and by how much?
//
// Replays a recording (with both subscriptions) through the real
// StateTracker. After every received message it reads, per coin, the top of
// the l2 ladder (best bid/ask price) and the bbo stream's top, and records
// every change of each. Both streams come over the same connection, so their
// local arrival times are directly comparable.
//
//   bbo_vs_l2 RECORDING [COIN...]      (default coins: BTC ETH)
//
// For each top-of-book state the l2 ladder reaches, "lead" = when l2 showed
// it - when bbo first showed that same state (positive: bbo was earlier).

#include "event_queue.h"
#include "record.h"
#include "state_tracker.h"

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <string>
#include <vector>

using namespace babo;

namespace {

struct State {
    Px bid = 0, ask = 0;
    bool operator==(const State&) const = default;
};
struct Change {
    int64_t t;     // local arrival time, ns
    int64_t exch;  // exchange time, ms
    State s;
};

double pct(std::vector<double> v, double p) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[std::min(v.size() - 1, size_t(p / 100.0 * double(v.size())))];
}
void print_dist(const char* name, const std::vector<double>& v, const char* unit) {
    if (v.empty()) {
        std::printf("    %-34s (none)\n", name);
        return;
    }
    std::printf("    %-34s n=%-6zu min %7.1f  p10 %7.1f  p50 %7.1f  p90 %7.1f  max %7.1f %s\n", name, v.size(),
                pct(v, 0), pct(v, 10), pct(v, 50), pct(v, 90), pct(v, 100), unit);
}

struct CoinStats {
    explicit CoinStats(std::string c) : coin(std::move(c)) {}
    std::string coin;
    std::vector<Change> l2, bbo;
    uint64_t l2_msgs = 0, bbo_msgs = 0;
    int64_t last_l2_exch = 0, last_bbo_local = 0;
    std::vector<double> l2_staleness, bbo_staleness;  // ms
    std::vector<double> l2_exch_gap, bbo_exch_gap;    // ms between consecutive exchange times
    int64_t prev_l2_exch_for_gap = 0, prev_bbo_exch_for_gap = 0;
    // time-weighted disagreement
    int64_t active_ns = 0;  // time covered by data, gaps excluded
    int64_t both_ns = 0, disagree_ns = 0, last_t = 0;
    bool last_both = false, last_disagree = false;
    std::vector<double> disagree_runs;  // ms
    int64_t disagree_start = 0;
};

void analyse(CoinStats& c) {
    const double kNsPerMs = 1e6;
    std::printf("\n=== %s ===\n", c.coin.c_str());
    if (c.l2.empty() || c.bbo.empty()) {
        std::printf("    not enough data (l2 changes %zu, bbo changes %zu)\n", c.l2.size(), c.bbo.size());
        return;
    }
    const double secs = double(c.active_ns) / 1e9;  // gaps over 2 s excluded
    std::printf("  messages:   l2 diffs %" PRIu64 " (%.2f/s)   bbo %" PRIu64 " (%.2f/s)   over %.0f s\n", c.l2_msgs,
                double(c.l2_msgs) / secs, c.bbo_msgs, double(c.bbo_msgs) / secs, secs);
    std::printf("  top-of-book price changes:   seen by l2 %zu   seen by bbo %zu\n", c.l2.size(), c.bbo.size());
    std::printf("  exchange-time gap between consecutive messages:\n");
    print_dist("l2", c.l2_exch_gap, "ms");
    print_dist("bbo", c.bbo_exch_gap, "ms");
    std::printf("  staleness (local arrival - exchange time):\n");
    print_dist("l2", c.l2_staleness, "ms");
    print_dist("bbo", c.bbo_staleness, "ms");

    // Lead: for each state the l2 top reached, when did bbo first show it?
    const int64_t kWindow = 5'000'000'000;  // look at most 5 s either way
    std::vector<double> lead_ms, exch_lead_ms;
    size_t earlier = 0, same = 0, later = 0, unmatched = 0;
    for (const Change& l : c.l2) {
        // latest bbo change to this state at or before l.t
        const Change* before = nullptr;
        for (auto it = std::upper_bound(c.bbo.begin(), c.bbo.end(), l.t, [](int64_t t, const Change& b) { return t < b.t; });
             it != c.bbo.begin();) {
            --it;
            if (l.t - it->t > kWindow) break;
            if (it->s == l.s) {
                before = &*it;
                break;
            }
        }
        const Change* after = nullptr;
        if (!before) {
            for (auto it = std::upper_bound(c.bbo.begin(), c.bbo.end(), l.t, [](int64_t t, const Change& b) { return t < b.t; });
                 it != c.bbo.end() && it->t - l.t <= kWindow; ++it) {
                if (it->s == l.s) {
                    after = &*it;
                    break;
                }
            }
        }
        const Change* m = before ? before : after;
        if (!m) {
            ++unmatched;
            continue;
        }
        const double lead = double(l.t - m->t) / kNsPerMs;
        lead_ms.push_back(lead);
        exch_lead_ms.push_back(double(l.exch - m->exch));
        if (l.t == m->t) {
            ++same;
        } else if (lead > 0) {
            ++earlier;
        } else {
            ++later;
        }
    }
    const size_t n = c.l2.size();
    std::printf("  for each top-of-book state l2 reached, when did bbo show it?\n");
    std::printf("    bbo earlier %zu (%.1f%%)   same message batch %zu (%.1f%%)   bbo later %zu (%.1f%%)   never %zu (%.1f%%)\n",
                earlier, 100.0 * double(earlier) / double(n), same, 100.0 * double(same) / double(n), later,
                100.0 * double(later) / double(n), unmatched, 100.0 * double(unmatched) / double(n));
    print_dist("lead, local arrival (+ = bbo first)", lead_ms, "ms");
    print_dist("lead, exchange timestamps", exch_lead_ms, "ms");
    double mean = 0;
    for (double v : lead_ms) mean += v;
    if (!lead_ms.empty()) std::printf("    mean lead (local arrival)          %.1f ms\n", mean / double(lead_ms.size()));

    // States bbo showed that l2 never reached (moves l2 skipped over).
    size_t skipped = 0;
    for (const Change& b : c.bbo) {
        bool seen = false;
        for (auto it = std::lower_bound(c.l2.begin(), c.l2.end(), b.t - kWindow, [](const Change& l, int64_t t) { return l.t < t; });
             it != c.l2.end() && it->t - b.t <= kWindow; ++it) {
            if (it->s == b.s) {
                seen = true;
                break;
            }
        }
        if (!seen) ++skipped;
    }
    std::printf("  bbo states the l2 top never showed (skipped moves): %zu of %zu (%.1f%%)\n", skipped, c.bbo.size(),
                100.0 * double(skipped) / double(c.bbo.size()));
    std::printf("  time the l2 top disagreed with the latest bbo: %.1f%% of %.0f s\n",
                c.both_ns ? 100.0 * double(c.disagree_ns) / double(c.both_ns) : 0.0, double(c.both_ns) / 1e9);
    print_dist("disagreement episodes", c.disagree_runs, "ms");
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s RECORDING [COIN...]\n", argv[0]);
        return 2;
    }
    std::vector<CoinStats> coins;
    for (int a = 2; a < argc; ++a) coins.emplace_back(argv[a]);
    if (coins.empty()) {
        coins.emplace_back("BTC");
        coins.emplace_back("ETH");
    }

    std::FILE* devnull = std::fopen("/dev/null", "w");
    StateTracker tracker(devnull);
    EventTailer events(argv[1], EventTailer::Mode::Finished);
    Record rec;
    while (events.next(rec)) {
        tracker.update(rec);
        if (rec.type != EventType::WsIn) continue;
        for (CoinStats& c : coins) {
            const Book* b = tracker.book(Venue::Hyperliquid, c.coin);
            if (!b) continue;
            const bool l2_ok = b->usable();
            const bool bbo_ok = b->top.valid && b->top.has_bid && b->top.has_ask;

            // new l2 diff / snapshot applied?
            if (l2_ok && b->exch_time_ms != c.last_l2_exch) {
                ++c.l2_msgs;
                c.l2_staleness.push_back(double(rec.t - b->exch_time_ms * 1'000'000) / 1e6);
                if (c.prev_l2_exch_for_gap && b->exch_time_ms - c.prev_l2_exch_for_gap < 2000) c.l2_exch_gap.push_back(double(b->exch_time_ms - c.prev_l2_exch_for_gap));
                c.prev_l2_exch_for_gap = b->exch_time_ms;
                c.last_l2_exch = b->exch_time_ms;
                const State s{b->best_bid(), b->best_ask()};
                if (c.l2.empty() || !(c.l2.back().s == s)) c.l2.push_back({rec.t, b->exch_time_ms, s});
            }
            // new bbo message?
            if (bbo_ok && b->top.local_t != c.last_bbo_local) {
                ++c.bbo_msgs;
                c.bbo_staleness.push_back(double(rec.t - b->top.exch_time_ms * 1'000'000) / 1e6);
                if (c.prev_bbo_exch_for_gap && b->top.exch_time_ms - c.prev_bbo_exch_for_gap < 5000) c.bbo_exch_gap.push_back(double(b->top.exch_time_ms - c.prev_bbo_exch_for_gap));
                c.prev_bbo_exch_for_gap = b->top.exch_time_ms;
                c.last_bbo_local = b->top.local_t;
                const State s{b->top.bid_px, b->top.ask_px};
                if (c.bbo.empty() || !(c.bbo.back().s == s)) c.bbo.push_back({rec.t, b->top.exch_time_ms, s});
            }
            // time-weighted disagreement between the two tops
            const bool both = l2_ok && bbo_ok;
            const bool disagree =
                both && !(State{b->best_bid(), b->best_ask()} == State{b->top.bid_px, b->top.ask_px});
            // Gaps (sleep, reconnect) don't count: only intervals under 2 s.
            const bool gap = c.last_t && rec.t - c.last_t > 2'000'000'000;
            if (c.last_t && !gap) c.active_ns += rec.t - c.last_t;
            if (gap && c.last_disagree) {
                c.last_disagree = false;  // an episode doesn't span a gap
            }
            if (c.last_t && c.last_both && !gap) {
                c.both_ns += rec.t - c.last_t;
                if (c.last_disagree) c.disagree_ns += rec.t - c.last_t;
            }
            if (disagree && !c.last_disagree) c.disagree_start = rec.t;
            if (!disagree && c.last_disagree) c.disagree_runs.push_back(double(rec.t - c.disagree_start) / 1e6);
            c.last_t = rec.t;
            c.last_both = both;
            c.last_disagree = disagree;
        }
    }
    for (CoinStats& c : coins) analyse(c);
    return 0;
}
