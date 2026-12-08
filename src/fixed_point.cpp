#include "fixed_point.h"

namespace babo {

bool parse_fixed(std::string_view s, int64_t& out) {
    size_t i = 0;
    bool negative = false;
    if (i < s.size() && s[i] == '-') {
        negative = true;
        ++i;
    }

    int64_t int_part = 0;
    int int_digits = 0;
    for (; i < s.size() && s[i] != '.'; ++i) {
        char c = s[i];
        if (c < '0' || c > '9' || ++int_digits > 10) return false;
        int_part = int_part * 10 + (c - '0');
    }

    int64_t frac = 0;
    int frac_digits = 0;
    if (i < s.size()) {  // at '.'
        ++i;
        if (i == s.size()) return false;  // "12."
        for (; i < s.size(); ++i) {
            char c = s[i];
            if (c < '0' || c > '9') return false;
            if (frac_digits == kDecimals) {
                if (c != '0') return false;  // precision we can't hold exactly
                continue;
            }
            frac = frac * 10 + (c - '0');
            ++frac_digits;
        }
    }
    if (int_digits == 0 && frac_digits == 0) return false;

    for (; frac_digits < kDecimals; ++frac_digits) frac *= 10;
    out = int_part * kScale + frac;
    if (negative) out = -out;
    return true;
}

std::string format_fixed(int64_t value, int decimals) {
    int64_t scale = 1;
    for (int i = 0; i < decimals; ++i) scale *= 10;

    std::string s;
    uint64_t v = value < 0 ? uint64_t(0) - uint64_t(value) : uint64_t(value);
    if (value < 0) s += '-';
    s += std::to_string(v / uint64_t(scale));

    uint64_t frac = v % uint64_t(scale);
    if (frac != 0) {
        std::string digits = std::to_string(frac);
        digits.insert(0, size_t(decimals) - digits.size(), '0');
        while (digits.back() == '0') digits.pop_back();
        s += '.';
        s += digits;
    }
    return s;
}

}  // namespace babo
