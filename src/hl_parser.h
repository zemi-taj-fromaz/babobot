#pragma once

// Hyperliquid venue parser: turns raw ws_in messages into common events
// (events.h), reading the bytes in place with our strict scanner (json_scan.h).
//
// Channels:
//   l2      {"s": <snapshot>}  first message after subscribing: full book
//           {"c": "<base64>"}  every later message: a compressed diff
//   trades  trade prints
// Others (subscriptionResponse, pong) carry no market state and are ignored.
//
// The l2 diff format is not documented in detail; it was worked out from
// live data and checked against l2Book snapshots (45/45 identical):
//   "c" = base64( raw-deflate( JSON ) ), and the JSON is
//   {"c": coin, "t": exch_ms,
//    "r": [[bid positions], [ask positions]],   remove these positions
//                                               (indices into the previous
//                                               ladder, best level = 0)
//    "l": [[{"p","s"}...], [{"p","s"}...]]}     then set these levels
//                                               (absolute size, new or changed)
//   Each side holds at most 20 levels.
// The parser keeps the previous ladder's prices to turn positions into
// prices, and emits a price-based BookDelta.

#include "events.h"
#include "record.h"
#include "venue_parser.h"

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace babo {

class HlParser : public VenueParser<HlParser> {
public:
    HlParser();
    ~HlParser();
    HlParser(const HlParser&) = delete;
    HlParser& operator=(const HlParser&) = delete;

    // The format-specific part (VenueParser calls it).
    const ParsedEvents& parse_message(const Record& rec);

    // Forget per-connection state (book ladders) once a connection is closed.
    void drop_connection(uint16_t conn);

private:
    struct Impl;  // zlib state and buffers stay out of this header
    std::unique_ptr<Impl> impl_;
};

}  // namespace babo
