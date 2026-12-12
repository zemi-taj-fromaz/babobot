// Hyperliquid parser strictness: malformed or unexpected messages must give a
// decode error (never a guess); harmless differences (key order, extra
// fields, whitespace) must still parse.

#include "hl_parser.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace babo;

namespace {

int g_failures = 0;

struct CountSink {
    int trades = 0, books = 0, deltas = 0, errors = 0, breaking = 0, warnings = 0;
    std::string last_error, last_notice;
    Px last_px = 0;
    void on_conn(const ConnEvent&) {}
    void on_book(const BookSnapshot&) { ++books; }
    void on_book_delta(const BookDelta&) { ++deltas; }
    int bbos = 0;
    BookTop last_bbo{};
    std::string last_bbo_coin;  // the event's coin is a view into the message: copy it
    void on_bbo(const BookTop& b) {
        ++bbos;
        last_bbo = b;
        last_bbo_coin = std::string(b.coin);
    }
    void on_book_invalid(const BookInvalid&) {}
    void on_trade(const Trade& t) {
        ++trades;
        last_px = t.px;
    }
    void on_decode_error(const DecodeError& e) {
        ++errors;
        last_error = std::string(e.what);
    }
    void on_schema_notice(const SchemaNotice& n) {
        ++(n.breaking ? breaking : warnings);
        last_notice = std::string(n.where) + ": " + std::string(n.detail);
    }
};

void check(const char* what, bool ok, const std::string& note = "") {
    std::printf("  %-52s %s%s%s\n", what, ok ? "ok" : "FAILED", note.empty() ? "" : "  -> ", note.c_str());
    if (!ok) ++g_failures;
}

void run_on(HlParser& p, CountSink& s, const std::string& json) {
    std::string buf = json + std::string(kPayloadPadding, '\0');  // the queue guarantees padding
    Record rec{1, 0, EventType::WsIn, 1, 1, std::string_view(buf.data(), json.size())};
    p.parse(rec, s);
}

CountSink run(const std::string& json) {
    HlParser p;
    CountSink s;
    run_on(p, s, json);
    return s;
}

void expect_trade(const char* what, const std::string& json, Px px) {
    CountSink s = run(json);
    const bool ok = s.errors == 0 && s.trades == 1 && s.last_px == px;
    std::printf("  %-52s %s\n", what, ok ? "ok" : "FAILED");
    if (!ok) {
        std::printf("      trades=%d errors=%d (%s)\n", s.trades, s.errors, s.last_error.c_str());
        ++g_failures;
    }
}

void expect_error(const char* what, const std::string& json) {
    CountSink s = run(json);
    const bool ok = s.errors == 1 && s.trades == 0 && s.books == 0;
    std::printf("  %-52s %s%s%s\n", what, ok ? "ok" : "FAILED", ok ? "  -> " : "", ok ? s.last_error.c_str() : "");
    if (!ok) ++g_failures;
}

const std::string kTrade =
    R"({"channel":"trades","data":[{"coin":"BTC","side":"B","px":"47605.0","sz":"0.02","time":1796717286024,"hash":"0xab","tid":1234,"users":["0x1","0x2"]}]})";

}  // namespace

int main() {
    const Px px = 47605 * kScale;
    std::printf("accepted:\n");
    expect_trade("a normal trades message", kTrade, px);
    expect_trade("keys in a different order",
                 R"({"data":[{"tid":1234,"px":"47605.0","coin":"BTC","time":1796717286024,"side":"B","sz":"0.02"}],"channel":"trades"})",
                 px);
    expect_trade("unknown extra fields are skipped (but reported, below)",
                 R"({"channel":"trades","new":{"x":[1,2,{"y":null}]},"data":[{"coin":"BTC","side":"B","px":"47605.0","sz":"0.02","time":1,"tid":1,"extra":"a\"b"}]})",
                 px);
    expect_trade("whitespace",
                 " {\n \"channel\" : \"trades\" ,\t\"data\" : [ { \"coin\":\"BTC\", \"side\":\"B\", \"px\":\"47605.0\", "
                 "\"sz\":\"0.02\", \"time\":1, \"tid\":1 } ] } ",
                 px);

    std::printf("rejected:\n");
    expect_error("a required field missing (px)",
                 R"({"channel":"trades","data":[{"coin":"BTC","side":"B","sz":"0.02","time":1,"tid":1}]})");
    expect_error("a renamed field (price instead of px)",
                 R"({"channel":"trades","data":[{"coin":"BTC","side":"B","price":"47605.0","sz":"0.02","time":1,"tid":1}]})");
    expect_error("price as a number instead of a string",
                 R"({"channel":"trades","data":[{"coin":"BTC","side":"B","px":47605.0,"sz":"0.02","time":1,"tid":1}]})");
    expect_error("unknown side",
                 R"({"channel":"trades","data":[{"coin":"BTC","side":"X","px":"47605.0","sz":"0.02","time":1,"tid":1}]})");
    // The backslash is built from its code (92) so no tool or compiler can turn the escape into a letter.
    expect_error("escaped string in a field we read",
                 std::string(R"({"channel":"trades","data":[{"coin":"B)") + char(92) +
                     R"(u0054C","side":"B","px":"47605.0","sz":"0.02","time":1,"tid":1}]})");
    expect_error("fraction where an integer is expected (tid)",
                 R"({"channel":"trades","data":[{"coin":"BTC","side":"B","px":"47605.0","sz":"0.02","time":1,"tid":1.5}]})");
    expect_error("too many decimals in a price",
                 R"({"channel":"trades","data":[{"coin":"BTC","side":"B","px":"47605.123456789","sz":"0.02","time":1,"tid":1}]})");
    expect_error("trailing data after the message", kTrade + "x");
    expect_error("truncated message", kTrade.substr(0, kTrade.size() - 5));
    expect_error("no channel", R"({"data":[]})");
    expect_error("l2 diff with bad base64", R"({"channel":"l2","data":{"c":"!!!"}})");
    {
        // A book message with trailing junk: no book event, only the error.
        CountSink s = run(
            R"({"channel":"l2","data":{"s":{"coin":"BTC","time":1,"levels":[[{"px":"1.0","sz":"1.0","n":1}],[{"px":"2.0","sz":"1.0","n":1}]]}}}x)");
        const bool ok = s.books == 0 && s.errors == 1;
        std::printf("  %-52s %s\n", "malformed book message delivers no book", ok ? "ok" : "FAILED");
        if (!ok) ++g_failures;
    }

    {
        // Uncompressed diff under "u" (same layout as the decompressed "c"), after a snapshot.
        HlParser p;
        CountSink s;
        run_on(p, s,
               R"({"channel":"l2","data":{"s":{"coin":"BTC","time":1,"levels":[[{"px":"1.0","sz":"1.0","n":1}],[{"px":"2.0","sz":"1.0","n":1}]]}}})");
        run_on(p, s, R"({"channel":"l2","data":{"u":{"c":"BTC","t":2,"l":[[],[{"p":"3.0","s":"2.5"}]],"r":[[],[]]}}})");
        check("uncompressed l2 diff (u) is applied", s.deltas == 1 && s.errors == 0 && s.breaking == 0, s.last_notice);
    }
    {
        CountSink s = run(R"({"channel":"l2","data":{"u":{"c":"BTC","t":2,"l":[[],[]],"r":[[],[]]}}x)");
        check("u diff with trailing junk: error", s.errors == 1 && s.deltas == 0);
    }

    std::printf("bbo:\n");
    {
        CountSink s = run(
            R"({"channel":"bbo","data":{"coin":"BTC","time":5,"bbo":[{"px":"47753.0","sz":"5.42687","n":22},{"px":"47754.0","sz":"0.5","n":3}]}})");
        const BookTop& b = s.last_bbo;
        check("the expected layout (fast path, no notice)",
              s.bbos == 1 && s.errors == 0 && s.breaking + s.warnings == 0 && b.has_bid && b.has_ask &&
                  b.bid_px == 47753 * kScale && b.ask_px == 47754 * kScale && b.bid_sz == 542687000 &&
                  b.bid_orders == 22 && b.exch_time_ms == 5 && s.last_bbo_coin == "BTC");
    }
    {
        CountSink s = run(R"({"channel":"bbo","data":{"coin":"BTC","time":5,"bbo":[null,{"px":"2.0","sz":"1.0","n":1}]}})");
        check("an empty side (null): accepted, no notice",
              s.bbos == 1 && !s.last_bbo.has_bid && s.last_bbo.has_ask && s.breaking + s.warnings == 0 && s.errors == 0);
    }
    {
        CountSink s = run(
            R"({"channel":"bbo","data":{"bbo":[{"sz":"1.0","px":"1.0","n":1},{"px":"2.0","sz":"1.0","n":1}],"time":5,"coin":"BTC"}})");
        check("different field order: read, warning", s.bbos == 1 && s.warnings == 1 && s.breaking == 0 &&
                                                          s.last_bbo.bid_px == kScale,
              s.last_notice);
    }
    {
        CountSink s = run(
            R"({"channel":"bbo","data":{"coin":"BTC","time":5,"bbo":[{"px":"1.0","sz":"1.0","n":1,"q":1},{"px":"2.0","sz":"1.0","n":1}]}})");
        check("unknown field in a bbo level: breaking", s.breaking == 1 && s.bbos == 1, s.last_notice);
    }
    expect_error("bbo crossed (bid >= ask)",
                 R"({"channel":"bbo","data":{"coin":"BTC","time":5,"bbo":[{"px":"3.0","sz":"1.0","n":1},{"px":"2.0","sz":"1.0","n":1}]}})");
    expect_error("bbo with one side",
                 R"({"channel":"bbo","data":{"coin":"BTC","time":5,"bbo":[{"px":"1.0","sz":"1.0","n":1}]}})");
    expect_error("bbo price as a number",
                 R"({"channel":"bbo","data":{"coin":"BTC","time":5,"bbo":[{"px":1.0,"sz":"1.0","n":1},{"px":"2.0","sz":"1.0","n":1}]}})");

    std::printf("schema monitoring:\n");
    {
        CountSink s = run(kTrade);
        check("the expected layout: no notice", s.breaking == 0 && s.warnings == 0, s.last_notice);
    }
    {
        CountSink s = run(
            R"({"channel":"trades","data":[{"coin":"BTC","side":"B","px":"47605.0","sz":"0.02","time":1,"hash":"0x","tid":1,"users":[],"fee":"0.1"}]})");
        check("unknown field in a trade: breaking", s.breaking == 1 && s.trades == 1, s.last_notice);
    }
    {
        CountSink s = run(R"({"channel":"trades","extra":1,"data":[]})");
        check("unknown field in the message: breaking", s.breaking == 1, s.last_notice);
    }
    {
        CountSink s = run(
            R"({"channel":"l2","data":{"s":{"coin":"BTC","time":1,"spread":"1","levels":[[{"px":"1.0","sz":"1.0","n":1}],[{"px":"2.0","sz":"1.0","n":1}]]}}})");
        check("unknown field in an l2 snapshot: breaking", s.breaking == 1 && s.books == 1, s.last_notice);
    }
    {
        CountSink s = run(
            R"({"channel":"l2","data":{"s":{"coin":"BTC","time":1,"levels":[[{"px":"1.0","sz":"1.0","n":1,"q":0}],[{"px":"2.0","sz":"1.0","n":1}]]}}})");
        check("unknown field in a snapshot level: breaking", s.breaking == 1, s.last_notice);
    }
    {
        CountSink s = run(R"({"channel":"error","data":"Invalid subscription"})");
        check("unknown channel (error): breaking", s.breaking == 1 && s.errors == 0, s.last_notice);
    }
    {
        CountSink s = run(R"({"channel":"subscriptionResponse","data":{"method":"subscribe"}})");
        CountSink s2 = run(R"({"channel":"pong"})");
        check("known channels without market data: no notice",
              s.breaking + s.warnings + s2.breaking + s2.warnings == 0 && s.errors + s2.errors == 0);
    }
    {
        CountSink s = run(
            R"({"channel":"trades","data":[{"tid":1,"coin":"BTC","side":"B","px":"47605.0","sz":"0.02","time":1,"hash":"0x","users":[]}]})");
        check("different field order: warning, not breaking", s.warnings == 1 && s.breaking == 0 && s.trades == 1,
              s.last_notice);
    }
    {
        CountSink s = run(R"({"channel":"trades","data":[{"coin":"BTC","side":"B","sz":"0.02","time":1,"tid":1,"fee":1}]})");
        check("malformed message keeps its notice", s.errors == 1 && s.breaking == 1 && s.trades == 0, s.last_notice);
    }
    {
        HlParser p;
        CountSink s;
        const std::string m = R"({"channel":"trades","extra":1,"data":[]})";
        run_on(p, s, m);
        run_on(p, s, m);
        run_on(p, s, R"({"channel":"trades","other":1,"data":[]})");
        check("each distinct change reported once", s.breaking == 2);
    }

    std::printf(g_failures ? "\nFAILED (%d)\n" : "\nall checks passed\n", g_failures);
    return g_failures ? 1 : 0;
}
