// 用途：提供价格与数量使用的八位小数定点数类型及运算工具。
// 负责十进制解析、格式化，以及按最小价格单位和数量单位取整。

#pragma once

#include <cctype>
#include <climits>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace mm {

/// Prices and quantities use 8 decimal places. The hot path compares integers.
inline constexpr int64_t kScale = 100'000'000;

inline std::optional<int64_t> parse_fixed(std::string_view text) {
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) text.remove_prefix(1);
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) text.remove_suffix(1);
    if (text.empty()) return std::nullopt;
    bool neg = false;
    if (text.front() == '+' || text.front() == '-') {
        neg = text.front() == '-';
        text.remove_prefix(1);
    }
    if (text.empty()) return std::nullopt;
    const auto dot = text.find('.');
    if (dot != std::string_view::npos && text.find('.', dot + 1) != std::string_view::npos) return std::nullopt;
    const std::string_view ip = dot == std::string_view::npos ? text : text.substr(0, dot);
    const std::string_view fp = dot == std::string_view::npos ? std::string_view{} : text.substr(dot + 1);
    if (ip.empty() && fp.empty()) return std::nullopt;
    for (char c : ip) {
        if (!std::isdigit(static_cast<unsigned char>(c))) return std::nullopt;
    }
    for (char c : fp) {
        if (!std::isdigit(static_cast<unsigned char>(c))) return std::nullopt;
    }
    int64_t integer = 0;
    for (char c : ip) {
        if (integer > (INT64_MAX - (c - '0')) / 10) return std::nullopt;
        integer = integer * 10 + (c - '0');
    }
    std::string digits(fp);
    bool round_up = false;
    if (digits.size() > 8) {
        round_up = digits[8] >= '5';
        digits.resize(8);
    }
    while (digits.size() < 8) digits.push_back('0');
    int64_t frac = 0;
    for (char c : digits) frac = frac * 10 + (c - '0');
    if (integer > INT64_MAX / kScale) return std::nullopt;
    int64_t value = integer * kScale;
    if (value > INT64_MAX - frac) return std::nullopt;
    value += frac;
    if (round_up) {
        if (value == INT64_MAX) return std::nullopt;
        ++value;
    }
    if (neg) {
        if (value == INT64_MIN) return std::nullopt;
        value = -value;
    }
    return value;
}

inline std::string format_fixed(int64_t value, uint32_t decimals) {
    const bool neg = value < 0;
    decimals = decimals > 8 ? 8 : decimals;
    const uint64_t iv = neg ? (0ULL - static_cast<uint64_t>(value)) : static_cast<uint64_t>(value);
    uint64_t unit = 1;
    for (uint32_t i = 0; i < 8 - decimals; ++i) unit *= 10;
    const uint64_t q = iv / unit;
    std::string out = neg ? "-" : "";
    if (decimals == 0) {
        out += std::to_string(q);
        return out;
    }
    uint64_t pow = 1;
    for (uint32_t i = 0; i < decimals; ++i) pow *= 10;
    out += std::to_string(q / pow);
    out.push_back('.');
    std::string frac = std::to_string(q % pow);
    out.append(decimals - frac.size(), '0');
    out += frac;
    return out;
}

inline int64_t f64_to_fixed(double x) {
    if (!std::isfinite(x)) return 0;
    const double scaled = x * static_cast<double>(kScale);
    if (scaled >= static_cast<double>(INT64_MAX)) return INT64_MAX;
    if (scaled <= static_cast<double>(INT64_MIN)) return INT64_MIN;
    return static_cast<int64_t>(scaled + (scaled >= 0.0 ? 0.5 : -0.5));
}

inline int64_t floor_to_tick(int64_t px, int64_t tick) {
    if (tick <= 0) return px;
    int64_t q = px / tick;
    const int64_t r = px % tick;
    if (r < 0) --q;
    return q * tick;
}

inline int64_t ceil_to_tick(int64_t px, int64_t tick) {
    if (tick <= 0) return px;
    const int64_t rem = px % tick;
    if (rem == 0) return px;
    int64_t q = px / tick;
    if (rem < 0) return q * tick;
    return (q + 1) * tick;
}

inline int64_t floor_to_lot(int64_t qty, int64_t lot) {
    if (qty < 0) qty = 0;
    if (lot <= 0) return qty;
    return (qty / lot) * lot;
}

inline uint32_t decimals_from_step(std::string_view step) {
    const auto parsed = parse_fixed(step);
    if (!parsed || *parsed <= 0) return 8;
    uint32_t d = 8;
    int64_t x = *parsed;
    while (d > 0 && x % 10 == 0) {
        x /= 10;
        --d;
    }
    return d;
}

struct Px {
    int64_t v = 0;
    constexpr Px() = default;
    constexpr explicit Px(int64_t raw) : v(raw) {}
    static std::optional<Px> from_decimal(std::string_view s) {
        if (auto v = parse_fixed(s)) return Px{*v};
        return std::nullopt;
    }
    constexpr double to_f64() const { return static_cast<double>(v) / static_cast<double>(kScale); }
    std::string format(uint32_t decimals) const { return format_fixed(v, decimals); }
    friend constexpr auto operator<=>(Px, Px) = default;
};

struct Qty {
    int64_t v = 0;
    constexpr Qty() = default;
    constexpr explicit Qty(int64_t raw) : v(raw) {}
    static std::optional<Qty> from_decimal(std::string_view s) {
        auto v = parse_fixed(s);
        if (!v || *v < 0) return std::nullopt;
        return Qty{*v};
    }
    constexpr double to_f64() const { return static_cast<double>(v) / static_cast<double>(kScale); }
    std::string format(uint32_t decimals) const { return format_fixed(v, decimals); }
    static constexpr Qty zero() { return Qty{0}; }
    friend constexpr auto operator<=>(Qty, Qty) = default;
};

}  // namespace mm
