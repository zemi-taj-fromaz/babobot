#pragma once

// A fixed-size text buffer on the stack, for building log and print lines
// without heap allocation (std::string allocates once a string is longer
// than its small-string buffer: 22 characters with libc++, 15 with
// libstdc++). Text that doesn't fit is cut off, never overflowing.

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace babo {

template <size_t N>
class TextBuf {
public:
    TextBuf() { data_[0] = '\0'; }

    TextBuf& add(std::string_view s) {
        const size_t n = s.size() < room() ? s.size() : room();
        std::memcpy(data_ + len_, s.data(), n);
        len_ += n;
        data_[len_] = '\0';
        return *this;
    }
    TextBuf& add(char c) {
        if (room() > 0) {
            data_[len_++] = c;
            data_[len_] = '\0';
        }
        return *this;
    }
    TextBuf& add_uint(uint64_t v) {
        char digits[20];
        int d = 0;
        do {
            digits[d++] = char('0' + v % 10);
            v /= 10;
        } while (v);
        while (d) add(digits[--d]);
        return *this;
    }
    TextBuf& add_int(int64_t v) {
        if (v < 0) add('-');
        return add_uint(v < 0 ? uint64_t(0) - uint64_t(v) : uint64_t(v));
    }
    TextBuf& add_hex64(uint64_t v) {  // exactly 16 lowercase hex digits
        static constexpr char kHex[] = "0123456789abcdef";
        for (int shift = 60; shift >= 0; shift -= 4) add(kHex[(v >> shift) & 0xf]);
        return *this;
    }
    // value / 10^decimals, trailing zeros trimmed: 4807650000000 (8 decimals) -> "48076.5"
    TextBuf& add_fixed(int64_t value, int decimals) {
        uint64_t scale = 1;
        for (int i = 0; i < decimals; ++i) scale *= 10;
        const uint64_t v = value < 0 ? uint64_t(0) - uint64_t(value) : uint64_t(value);
        if (value < 0) add('-');
        add_uint(v / scale);
        uint64_t frac = v % scale;
        if (frac != 0) {
            char digits[20];
            int n = decimals;
            for (int i = n - 1; i >= 0; --i) {
                digits[i] = char('0' + frac % 10);
                frac /= 10;
            }
            while (n > 0 && digits[n - 1] == '0') --n;
            add('.');
            add(std::string_view(digits, size_t(n)));
        }
        return *this;
    }

    std::string_view view() const { return std::string_view(data_, len_); }
    const char* c_str() const { return data_; }
    size_t size() const { return len_; }

private:
    size_t room() const { return N - 1 - len_; }
    char data_[N];
    size_t len_ = 0;
};

}  // namespace babo
