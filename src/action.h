#pragma once

// Actions: what the state machine wants the networking thread to do.
//
// Flow (yenwod step 4):
//   state machine decides -> Action -> SPSC queue -> networking thread logs an
//   "action_out" record (BEFORE sending) -> state machine reads that record
//   back from the log and learns the action was sent.
//
// An Action is a fixed-size, trivially copyable struct so it can travel
// through the lock-free queue without allocations. In the log it is stored
// as readable "key=value" text (format_action / parse_action).

#include "events.h"
#include "fixed_point.h"
#include "text_buf.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>

namespace babo {

// Client order id, sent to the exchange with the order (Hyperliquid "cloid":
// 0x + 32 hex digits). hi = session id (timestamp of the session_start
// record), lo = counter within the session. Deterministic (replay makes the
// same ids) and unique across sessions.
struct Cloid {
    uint64_t hi = 0;
    uint64_t lo = 0;
    bool operator==(const Cloid&) const = default;
};

std::string format_cloid(const Cloid& c);
void format_cloid(const Cloid& c, TextBuf<40>& out);  // no heap allocation
bool parse_cloid(std::string_view s, Cloid& out);

enum class ActionType : uint8_t { Place = 1, Cancel = 2 };

struct Action {
    ActionType type = ActionType::Place;
    Venue venue = Venue::Unknown;
    Side side = Side::Buy;
    char coin[16] = {};
    Px px = 0;   // Place: limit price. Cancel: price of the order being cancelled (info only)
    Qty sz = 0;  // Place: size. Cancel: 0
    Cloid cloid;
    int64_t decided_t = 0;  // t of the record on which the decision was made

    bool operator==(const Action&) const = default;

    std::string_view coin_view() const;
    void set_coin(std::string_view c);  // truncated to 15 characters
};
static_assert(std::is_trivially_copyable_v<Action>, "Action must be memcpy-able for the SPSC queue");

// "place venue=hyperliquid cloid=0x.. coin=BTC side=buy px=45210 sz=0.0003 decided_t=..."
std::string format_action(const Action& a);
using ActionText = TextBuf<192>;
void format_action(const Action& a, ActionText& out);  // no heap allocation (hot paths)
bool parse_action(std::string_view payload, Action& out);

}  // namespace babo
