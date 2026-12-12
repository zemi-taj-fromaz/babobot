#pragma once

// A small, strict JSON scanner that reads values in place from the bytes we
// received: no tree, no copies, no allocations. Venue parsers use it to pull
// out exactly the fields they expect.
//
// Strict means it never guesses:
//   - every value must have the type the caller asks for (string, integer...)
//   - integers must be plain integers (no fraction, no exponent), in range
//   - strings the caller reads must not contain escapes (venue fields like
//     coin names and decimal numbers never do); escaped strings can only be
//     skipped
//   - anything malformed throws ScanError
// It does tolerate what isn't guessing: whitespace, keys in any order, and
// fields the caller doesn't know (they are skipped, after checking they are
// well-formed JSON). A renamed or missing field is still an error, because
// the caller checks that every field it needs was present.

#include <cstdint>
#include <cstring>
#include <limits>
#include <string_view>

namespace babo {

struct ScanError {
    const char* what;
};

class JsonCursor {
public:
    explicit JsonCursor(std::string_view s) : p_(s.data()), end_(s.data() + s.size()) {}

    // Reads an object: for each key, calls on_key(key); on_key must consume
    // the value (read it or skip_value()).
    template <typename F>
    void object(F&& on_key) {
        expect('{');
        if (consume('}')) return;
        for (;;) {
            const std::string_view key = string();
            expect(':');
            on_key(key);
            if (consume(',')) continue;
            expect('}');
            return;
        }
    }

    // Reads an array: calls on_element(index) for each element; it must
    // consume the element.
    template <typename F>
    void array(F&& on_element) {
        expect('[');
        if (consume(']')) return;
        for (size_t i = 0;; ++i) {
            on_element(i);
            if (consume(',')) continue;
            expect(']');
            return;
        }
    }

    // A string without escapes, as a view into the input.
    std::string_view string() {
        expect('"');
        const char* start = p_;
        p_ = scan_string_body(p_, /*stop_on_control=*/true);
        if (p_ == end_) throw ScanError{"unterminated string"};
        if (*p_ == '\\') throw ScanError{"escaped string where a plain one was expected"};
        if (*p_ != '"') throw ScanError{"control character in string"};
        return std::string_view(start, size_t(p_++ - start));
    }

    int64_t int64() {
        ws();
        bool negative = false;
        if (p_ < end_ && *p_ == '-') {
            negative = true;
            ++p_;
        }
        const uint64_t magnitude = digits();
        const uint64_t limit = negative ? uint64_t(std::numeric_limits<int64_t>::max()) + 1
                                        : uint64_t(std::numeric_limits<int64_t>::max());
        if (magnitude > limit) throw ScanError{"integer out of range"};
        return negative ? int64_t(0 - magnitude) : int64_t(magnitude);
    }

    uint64_t uint64() {
        ws();
        return digits();
    }

    // Skips any well-formed JSON value.
    void skip_value() {
        ws();
        if (p_ == end_) throw ScanError{"unexpected end of input"};
        switch (*p_) {
        case '"': skip_string(); return;
        case '{':
            object([this](std::string_view) { skip_value(); });
            return;
        case '[':
            array([this](size_t) { skip_value(); });
            return;
        case 't': literal("true"); return;
        case 'f': literal("false"); return;
        case 'n': literal("null"); return;
        default: skip_number(); return;
        }
    }

    // ---- fast path for an exactly known layout --------------------------------
    // Position save/restore, and exact-byte matching with no whitespace
    // skipping: a venue parser tries the layout it expects, and if anything
    // differs it seeks back and uses the general, order-independent path.
    const char* pos() const { return p_; }
    void seek(const char* p) { p_ = p; }
    bool literal_if(std::string_view lit) {
        if (size_t(end_ - p_) < lit.size() || std::memcmp(p_, lit.data(), lit.size()) != 0) return false;
        p_ += lit.size();
        return true;
    }
    // The rest of a string whose opening quote was already matched (plain, no escapes).
    std::string_view string_rest() {
        const char* start = p_;
        p_ = scan_string_body(p_, /*stop_on_control=*/true);
        if (p_ == end_ || *p_ != '"') throw ScanError{"escaped or unterminated string where a plain one was expected"};
        return std::string_view(start, size_t(p_++ - start));
    }

    // A JSON null at the cursor (after whitespace)? Consumes it if so.
    bool null_if() {
        ws();
        return literal_if("null");
    }

    // After the top-level value: only whitespace may follow.
    void finish() {
        ws();
        if (p_ != end_) throw ScanError{"trailing data after JSON value"};
    }

private:
    void ws() {
        while (p_ < end_ && (*p_ == ' ' || *p_ == '\n' || *p_ == '\r' || *p_ == '\t')) ++p_;
    }
    void expect(char c) {
        ws();
        if (p_ == end_ || *p_ != c) throw ScanError{"unexpected character"};
        ++p_;
    }
    bool consume(char c) {
        ws();
        if (p_ < end_ && *p_ == c) {
            ++p_;
            return true;
        }
        return false;
    }

    // One or more decimal digits, no leading zeros (except "0"), followed by
    // something that can't continue a number.
    uint64_t digits() {
        if (p_ == end_ || *p_ < '0' || *p_ > '9') throw ScanError{"expected an integer"};
        if (*p_ == '0' && p_ + 1 < end_ && p_[1] >= '0' && p_[1] <= '9') throw ScanError{"leading zero"};
        uint64_t v = 0;
        while (p_ < end_ && *p_ >= '0' && *p_ <= '9') {
            const uint64_t d = uint64_t(*p_ - '0');
            if (v > (std::numeric_limits<uint64_t>::max() - d) / 10) throw ScanError{"integer out of range"};
            v = v * 10 + d;
            ++p_;
        }
        if (p_ < end_ && (*p_ == '.' || *p_ == 'e' || *p_ == 'E')) throw ScanError{"expected an integer, got a fraction"};
        return v;
    }

    // SWAR ("SIMD within a register"): test 8 bytes at a time, in an
    // ordinary 64-bit register, for a quote, a backslash or (optionally) a
    // control character. No function call, so short strings pay nothing,
    // and long ones (Hyperliquid's trade hashes and user addresses) move 8
    // bytes per step. Returns the first such byte, or end_.
    static constexpr uint64_t kOnes = 0x0101010101010101ull;
    static constexpr uint64_t kHighs = 0x8080808080808080ull;
    static uint64_t bytes_equal(uint64_t v, unsigned char b) {
        const uint64_t x = v ^ (kOnes * b);
        return (x - kOnes) & ~x & kHighs;  // a high bit set where a byte of v equals b
    }
    static uint64_t bytes_below_0x20(uint64_t v) {
        return (v - kOnes * 0x20) & ~v & kHighs;  // a high bit set where a byte is < 0x20
    }
    const char* scan_string_body(const char* p, bool stop_on_control) const {
        while (end_ - p >= 8) {
            uint64_t v;
            std::memcpy(&v, p, 8);
            uint64_t hit = bytes_equal(v, '"') | bytes_equal(v, '\\');
            if (stop_on_control) hit |= bytes_below_0x20(v);
            if (hit) break;  // the exact byte is found below
            p += 8;
        }
        while (p < end_ && *p != '"' && *p != '\\' &&
               !(stop_on_control && static_cast<unsigned char>(*p) < 0x20)) {
            ++p;
        }
        return p;
    }

    void skip_string() {
        expect('"');
        for (;;) {
            p_ = scan_string_body(p_, /*stop_on_control=*/false);
            if (p_ == end_) throw ScanError{"unterminated string"};
            if (*p_ == '"') {
                ++p_;
                return;
            }
            p_ += 2;  // a backslash: skip it and the escaped character
            if (p_ > end_) throw ScanError{"unterminated string"};
        }
    }

    void skip_number() {
        const char* start = p_;
        if (p_ < end_ && *p_ == '-') ++p_;
        bool any = false;
        while (p_ < end_ && ((*p_ >= '0' && *p_ <= '9') || *p_ == '.' || *p_ == 'e' || *p_ == 'E' || *p_ == '+' ||
                             *p_ == '-')) {
            any = any || (*p_ >= '0' && *p_ <= '9');
            ++p_;
        }
        if (!any || p_ == start) throw ScanError{"unexpected character"};
    }

    void literal(std::string_view word) {
        if (size_t(end_ - p_) < word.size() || std::string_view(p_, word.size()) != word) {
            throw ScanError{"unexpected character"};
        }
        p_ += word.size();
    }

    const char* p_;
    const char* end_;
};

}  // namespace babo
