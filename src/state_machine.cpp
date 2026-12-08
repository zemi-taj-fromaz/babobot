#include "state_machine.h"

#include <cinttypes>

namespace babo {

StateMachine::StateMachine(std::FILE* out) : out_(out) {}

namespace {

// FNV-1a, 64-bit. Hand-written rather than std::hash, whose results are not
// guaranteed to match across compilers, platforms or library versions.
class Fnv1a {
public:
    void bytes(std::string_view s) {
        for (unsigned char c : s) {
            h_ ^= c;
            h_ *= 0x100000001b3ull;
        }
        u64(s.size());  // length too, so "ab"+"c" != "a"+"bc"
    }
    void u64(uint64_t v) {
        for (int i = 0; i < 8; ++i) {  // fixed byte order, independent of the CPU
            h_ ^= (v >> (8 * i)) & 0xff;
            h_ *= 0x100000001b3ull;
        }
    }
    uint64_t value() const { return h_; }

private:
    uint64_t h_ = 0xcbf29ce484222325ull;
};

}  // namespace

void StateMachine::update(const Record& rec) {
    now_ = rec.t;  // time comes from the event, not the clock
    decoder_.decode(rec, *this);

    if (rec.type == EventType::SessionEnd) {
        size_t levels = 0;
        for (const auto& [key, b] : books_) levels += b.bids.size() + b.asks.size();
        std::fprintf(out_, "%" PRId64 " session_end digest=%016" PRIx64 " books=%zu levels=%zu conns=%zu\n", now_,
                     digest(), books_.size(), levels, conns_.size());
    }
}

uint64_t StateMachine::digest() const {
    Fnv1a h;
    h.u64(uint64_t(now_));
    h.u64(conns_.size());
    for (const auto& [id, c] : conns_) {
        h.u64(id);
        h.u64(uint64_t(c.venue));
        h.u64(uint64_t(c.status));
    }
    h.u64(books_.size());
    for (const auto& [key, b] : books_) {
        h.u64(uint64_t(key.first));
        h.bytes(key.second);
        h.u64(b.valid);
        h.u64(uint64_t(b.exch_time_ms));
        h.u64(uint64_t(b.last_trade_px));
        h.u64(b.bids.size());
        for (const auto& [px, l] : b.bids) {
            h.u64(uint64_t(px));
            h.u64(uint64_t(l.sz));
            h.u64(l.orders);
        }
        h.u64(b.asks.size());
        for (const auto& [px, l] : b.asks) {
            h.u64(uint64_t(px));
            h.u64(uint64_t(l.sz));
            h.u64(l.orders);
        }
    }
    return h.value();
}

void StateMachine::on_conn(const ConnEvent& e) {
    ConnInfo& c = conns_[e.conn];
    c.venue = e.venue;
    c.status = e.status;
    std::fprintf(out_, "%" PRId64 " conn=%u %s %s%s%.*s\n", now_, unsigned(e.conn), venue_name(e.venue),
                 conn_status_name(e.status), e.detail.empty() ? "" : " ", int(e.detail.size()), e.detail.data());

    if (e.status == ConnStatus::Closed) {
        // Without a live feed the book is stale: don't trust it until a fresh
        // snapshot (which the reconnect's subscription delivers).
        // TODO(step 13): with redundant connections to one venue, books must be
        // tracked per connection, and only that connection's books invalidated.
        for (auto& [key, book] : books_) {
            if (key.first == e.venue) book.valid = false;
        }
        conns_.erase(e.conn);  // ids are never reused
    }
}

void StateMachine::on_book(const BookSnapshot& e) {
    Book& b = books_[BookKey{e.venue, std::string(e.coin)}];
    b.bids.clear();
    b.asks.clear();
    for (const auto& l : e.bids) b.bids[l.px] = {l.sz, l.orders};
    for (const auto& l : e.asks) b.asks[l.px] = {l.sz, l.orders};
    b.exch_time_ms = e.exch_time_ms;
    b.valid = true;
    print_top(e.coin, b);
}

void StateMachine::on_book_delta(const BookDelta& e) {
    auto it = books_.find(BookKey{e.venue, std::string(e.coin)});
    if (it == books_.end() || !it->second.valid) return;  // waiting for a snapshot
    Book& b = it->second;

    auto apply = [&](auto& side, const BookChange& c) {
        if (c.sz == 0) {
            if (side.erase(c.px) == 0) {
                std::fprintf(out_, "%" PRId64 " %.*s book_inconsistent removed missing level %s\n", now_,
                             int(e.coin.size()), e.coin.data(), format_fixed(c.px).c_str());
                b.valid = false;
            }
        } else {
            side[c.px] = {c.sz, 0};
        }
    };
    for (const auto& c : e.changes) {
        if (c.side == Side::Buy) {
            apply(b.bids, c);
        } else {
            apply(b.asks, c);
        }
    }
    b.exch_time_ms = e.exch_time_ms;
    if (b.valid) print_top(e.coin, b);
}

void StateMachine::on_book_invalid(const BookInvalid& e) {
    books_[BookKey{e.venue, std::string(e.coin)}].valid = false;
    std::fprintf(out_, "%" PRId64 " %.*s book_invalid %.*s\n", now_, int(e.coin.size()), e.coin.data(),
                 int(e.reason.size()), e.reason.data());
}

void StateMachine::print_top(std::string_view coin, const Book& b) {
    if (b.bids.empty() || b.asks.empty()) {
        std::fprintf(out_, "%" PRId64 " %.*s one-sided book\n", now_, int(coin.size()), coin.data());
        return;
    }
    const Px bid = b.bids.begin()->first;
    const Px ask = b.asks.begin()->first;
    // (bid + ask) / 2 exactly: in units of 10^-9 that is (bid + ask) * 5.
    const int64_t mid_e9 = (bid + ask) * 5;
    std::fprintf(out_, "%" PRId64 " %.*s bid=%s ask=%s mid=%s%s\n", now_, int(coin.size()), coin.data(),
                 format_fixed(bid).c_str(), format_fixed(ask).c_str(), format_fixed(mid_e9, 9).c_str(),
                 bid >= ask ? " CROSSED" : "");
}

void StateMachine::on_trade(const Trade& e) {
    books_[BookKey{e.venue, std::string(e.coin)}].last_trade_px = e.px;
}

void StateMachine::on_decode_error(const DecodeError& e) {
    std::fprintf(out_, "%" PRId64 " conn=%u decode_error %.*s\n", now_, unsigned(e.conn), int(e.what.size()),
                 e.what.data());
}

}  // namespace babo
