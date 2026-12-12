#pragma once

// Exact decimal numbers as integers: value × 10^8.
//
// Prices and sizes never go through double: floating point can't represent
// most decimals exactly, and results can depend on the order of operations,
// which breaks deterministic replay (step 3). Two equal price levels must
// compare equal, always.

#include <cstdint>
#include <string>
#include <string_view>

namespace babo {

using Px = int64_t;   // price × kScale
using Qty = int64_t;  // size × kScale

inline constexpr int kDecimals = 8;
inline constexpr int64_t kScale = 100'000'000;

// Parses "48076.0", "0.08313", "-1.5". Returns false on anything else,
// including more than kDecimals significant fractional digits or more than
// 10 integer digits (overflow guard).
bool parse_fixed(std::string_view s, int64_t& out);

// Formats value / 10^decimals, trimming trailing zeros: 4807650000000 with
// 8 decimals -> "48076.5".
std::string format_fixed(int64_t value, int decimals = kDecimals);

// The same without heap allocation, for hot print paths:
//   std::printf("%s", fx(px).c_str());   (the temporary lives until the ';')
struct FixedText {
    char buf[32];
    const char* c_str() const { return buf; }
};
FixedText fx(int64_t value, int decimals = kDecimals);

}  // namespace babo
