#include "action.h"

#include "kv.h"

#include <charconv>
#include <cinttypes>
#include <cstdio>
#include <cstring>

namespace babo {

void format_cloid(const Cloid& c, TextBuf<40>& out) { out.add("0x").add_hex64(c.hi).add_hex64(c.lo); }

std::string format_cloid(const Cloid& c) {
    TextBuf<40> t;
    format_cloid(c, t);
    return std::string(t.view());
}

bool parse_cloid(std::string_view s, Cloid& out) {
    if (s.size() != 34 || s[0] != '0' || s[1] != 'x') return false;
    auto hex64 = [](std::string_view h, uint64_t& v) {
        auto r = std::from_chars(h.data(), h.data() + h.size(), v, 16);
        return r.ec == std::errc() && r.ptr == h.data() + h.size();
    };
    return hex64(s.substr(2, 16), out.hi) && hex64(s.substr(18, 16), out.lo);
}

std::string_view Action::coin_view() const { return std::string_view(coin, ::strnlen(coin, sizeof coin)); }

void Action::set_coin(std::string_view c) {
    std::memset(coin, 0, sizeof coin);
    std::memcpy(coin, c.data(), std::min(c.size(), sizeof coin - 1));
}

void format_action(const Action& a, ActionText& out) {
    out.add(a.type == ActionType::Place ? "place" : "cancel");
    out.add(" venue=").add(venue_name(a.venue));
    out.add(" cloid=");
    TextBuf<40> cloid;
    format_cloid(a.cloid, cloid);
    out.add(cloid.view());
    out.add(" coin=").add(a.coin_view());
    out.add(a.side == Side::Buy ? " side=buy" : " side=sell");
    out.add(" px=").add_fixed(a.px, kDecimals);
    out.add(" sz=").add_fixed(a.sz, kDecimals);
    out.add(" decided_t=").add_int(a.decided_t);
}

std::string format_action(const Action& a) {
    ActionText t;
    format_action(a, t);
    return std::string(t.view());
}

bool parse_action(std::string_view payload, Action& out) {
    out = Action{};
    if (payload.substr(0, 6) == "place ") {
        out.type = ActionType::Place;
    } else if (payload.substr(0, 7) == "cancel ") {
        out.type = ActionType::Cancel;
    } else {
        return false;
    }

    out.venue = venue_from_name(kv_value(payload, "venue"));
    if (out.venue == Venue::Unknown) return false;
    if (!parse_cloid(kv_value(payload, "cloid"), out.cloid)) return false;

    std::string_view coin = kv_value(payload, "coin");
    if (coin.empty() || coin.size() >= sizeof out.coin) return false;
    out.set_coin(coin);

    std::string_view side = kv_value(payload, "side");
    if (side == "buy") {
        out.side = Side::Buy;
    } else if (side == "sell") {
        out.side = Side::Sell;
    } else {
        return false;
    }

    if (!parse_fixed(kv_value(payload, "px"), out.px)) return false;
    if (!parse_fixed(kv_value(payload, "sz"), out.sz)) return false;

    std::string_view t = kv_value(payload, "decided_t");
    auto r = std::from_chars(t.data(), t.data() + t.size(), out.decided_t);
    return r.ec == std::errc() && r.ptr == t.data() + t.size();
}

}  // namespace babo
