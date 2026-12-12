// Prints every event the decoder produces from a recording, in full: every
// level of every snapshot and diff, every trade, every connection change and
// error. Used to check that a parser change produces exactly the same events
// (dump before, dump after, compare byte for byte).
//
// Usage: decode_dump RECORDING

#include "decoder.h"
#include "event_queue.h"

#include <cinttypes>
#include <cstdio>

using namespace babo;

namespace {

struct DumpSink {
    void on_conn(const ConnEvent& e) {
        std::printf("%" PRId64 " conn %u %s\n", e.t, unsigned(e.conn), conn_status_name(e.status));
    }
    void on_book(const BookSnapshot& e) {
        std::printf("%" PRId64 " book %.*s exch=%" PRId64 " bids=%zu asks=%zu\n", e.t, int(e.coin.size()),
                    e.coin.data(), e.exch_time_ms, e.bids.size(), e.asks.size());
        for (const auto& l : e.bids) std::printf("  b %" PRId64 " %" PRId64 " %u\n", l.px, l.sz, l.orders);
        for (const auto& l : e.asks) std::printf("  a %" PRId64 " %" PRId64 " %u\n", l.px, l.sz, l.orders);
    }
    void on_book_delta(const BookDelta& e) {
        std::printf("%" PRId64 " delta %.*s exch=%" PRId64 " changes=%zu\n", e.t, int(e.coin.size()), e.coin.data(),
                    e.exch_time_ms, e.changes.size());
        for (const auto& c : e.changes) {
            std::printf("  %c %" PRId64 " %" PRId64 "\n", c.side == Side::Buy ? 'b' : 'a', c.px, c.sz);
        }
    }
    void on_book_invalid(const BookInvalid& e) {
        std::printf("%" PRId64 " invalid %.*s %.*s\n", e.t, int(e.coin.size()), e.coin.data(), int(e.reason.size()),
                    e.reason.data());
    }
    void on_trade(const Trade& e) {
        std::printf("%" PRId64 " trade %.*s %c %" PRId64 " %" PRId64 " exch=%" PRId64 " tid=%" PRId64 "\n", e.t,
                    int(e.coin.size()), e.coin.data(), e.aggressor == Side::Buy ? 'B' : 'A', e.px, e.sz,
                    e.exch_time_ms, e.trade_id);
    }
    void on_decode_error(const DecodeError& e) {
        std::printf("%" PRId64 " error %.*s\n", e.t, int(e.what.size()), e.what.data());
    }
    void on_bbo(const BookTop& b) {
        std::printf("%" PRId64 " bbo %.*s exch=%" PRId64 " %d:%" PRId64 "x%" PRId64 " %d:%" PRId64 "x%" PRId64 "\n", b.t,
                    int(b.coin.size()), b.coin.data(), b.exch_time_ms, int(b.has_bid), b.bid_px, b.bid_sz,
                    int(b.has_ask), b.ask_px, b.ask_sz);
    }
    void on_schema_notice(const SchemaNotice& n) {
        std::printf("%" PRId64 " schema %s %.*s: %.*s\n", n.t, n.breaking ? "change" : "warning", int(n.where.size()),
                    n.where.data(), int(n.detail.size()), n.detail.data());
    }
};

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s RECORDING\n", argv[0]);
        return 2;
    }
    EventTailer events(argv[1], EventTailer::Mode::Finished);
    Decoder decoder;
    DumpSink sink;
    Record rec;
    while (events.next(rec)) decoder.decode(rec, sink);
    return 0;
}
