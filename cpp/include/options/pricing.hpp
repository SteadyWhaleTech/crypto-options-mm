// 用途：Black-76 期权定价、一/二阶希腊字母、Newton-Raphson IV 反推与 linear/inverse 币种统一。
// 纯栈计算、零堆分配，与 Python crypto_options_mm/pricing.py 及 live/book.py 数值同构。

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace options {

enum class OptionKind : uint8_t { Call, Put };
enum class Settlement : uint8_t { Linear, Inverse };

struct Greeks {
    double price = 0.0;
    double delta = 0.0;
    double gamma = 0.0;
    double vega = 0.0;
    double theta = 0.0;
    double rho = 0.0;
    double vanna = 0.0;
    double vomma = 0.0;

    constexpr Greeks& operator+=(const Greeks& o) noexcept {
        price += o.price;
        delta += o.delta;
        gamma += o.gamma;
        vega += o.vega;
        theta += o.theta;
        rho += o.rho;
        vanna += o.vanna;
        vomma += o.vomma;
        return *this;
    }
};

constexpr Greeks scale_greeks(const Greeks& g, double f) noexcept {
    return Greeks{
        g.price * f, g.delta * f, g.gamma * f, g.vega * f,
        g.theta * f, g.rho * f, g.vanna * f, g.vomma * f,
    };
}

constexpr double kInvSqrt2Pi = 0.39894228040143267793994605993438;

inline double norm_pdf(double x) noexcept {
    return std::exp(-0.5 * x * x) * kInvSqrt2Pi;
}

/// Abramowitz-Stegun 7.1.26 标准正态 CDF（|误差| < 7.5e-8，与 Python 版逐位对齐）。
inline double norm_cdf(double x) noexcept {
    const double t = 1.0 / (1.0 + 0.2316419 * std::fabs(x));
    const double poly = t * (0.319381530 + t * (-0.356563782 +
        t * (1.781477937 + t * (-1.821255978 + t * 1.330274429))));
    const double cdf = 1.0 - norm_pdf(x) * poly;
    return x >= 0.0 ? cdf : 1.0 - cdf;
}

inline double venue_price_to_usd(double price_venue, double spot, Settlement s) noexcept {
    return s == Settlement::Linear ? price_venue : price_venue * spot;
}

inline double usd_to_venue_price(double price_usd, double spot, Settlement s) noexcept {
    if (s == Settlement::Linear) return price_usd;
    return spot > 0.0 ? price_usd / spot : 0.0;
}

inline Greeks black76_greeks(double forward, double strike, double tau,
                             double sigma, double r, OptionKind kind) noexcept {
    if (forward <= 0.0 || strike <= 0.0 || tau < 0.0 || sigma < 0.0) {
        return Greeks{};
    }
    const double disc = (r == 0.0) ? 1.0 : std::exp(-r * tau);
    if (tau == 0.0 || sigma == 0.0) {
        const double ic = std::max(forward - strike, 0.0);
        const double ip = std::max(strike - forward, 0.0);
        const double intr = (kind == OptionKind::Call) ? ic : ip;
        const double d = (kind == OptionKind::Call)
            ? (forward > strike ? disc : 0.0)
            : (forward < strike ? -disc : 0.0);
        return Greeks{disc * intr, d, 0.0, 0.0, r * disc * intr, -tau * disc * intr, 0.0, 0.0};
    }

    const double sqrt_tau = std::sqrt(tau);
    const double vol_time = sigma * sqrt_tau;
    const double d1 = (std::log(forward / strike) + 0.5 * sigma * sigma * tau) / vol_time;
    const double d2 = d1 - vol_time;
    const double pdf1 = norm_pdf(d1);
    const double n1 = norm_cdf(d1);
    const double n2 = norm_cdf(d2);

    const double call_intr = forward * n1 - strike * n2;
    const double intr = (kind == OptionKind::Call) ? call_intr : (strike - forward + call_intr);
    const double price = disc * intr;
    const double delta = (kind == OptionKind::Call) ? disc * n1 : disc * (n1 - 1.0);
    const double gamma = disc * pdf1 / (forward * vol_time);
    const double vega = disc * forward * pdf1 * sqrt_tau;
    const double theta = disc * (-forward * pdf1 * sigma / (2.0 * sqrt_tau) + r * intr);
    const double inv_sigma = 1.0 / sigma;
    const double rho = -tau * price;
    const double vanna = -disc * pdf1 * d2 * inv_sigma;
    const double vomma = vega * d1 * d2 * inv_sigma;
    return Greeks{price, delta, gamma, vega, theta, rho, vanna, vomma};
}

/// 带区间保护的 Newton-Raphson + 二分保底 IV 反推（通常 3~5 步收敛到 1e-8）。
inline double implied_vol(double price_usd, double forward, double strike,
                          double tau, double r, OptionKind kind,
                          double lo = 0.01, double hi = 5.0,
                          double tol = 1e-8, int max_newton = 12,
                          int bisect_iters = 40) noexcept {
    if (price_usd <= 0.0 || tau <= 0.0 || forward <= 0.0 || strike <= 0.0) return lo;
    if (black76_greeks(forward, strike, tau, lo, r, kind).price >= price_usd) return lo;
    if (black76_greeks(forward, strike, tau, hi, r, kind).price <= price_usd) return hi;

    double a = lo, b = hi;
    double sigma = 0.5 * (a + b);
    for (int i = 0; i < max_newton; ++i) {
        const Greeks g = black76_greeks(forward, strike, tau, sigma, r, kind);
        const double diff = g.price - price_usd;
        if (std::fabs(diff) <= tol * std::max(1.0, price_usd)) return sigma;
        if (diff < 0.0) a = sigma;
        else b = sigma;
        if (g.vega > 1e-12) {
            const double cand = sigma - diff / g.vega;
            if (cand > a && cand < b) {
                sigma = cand;
                continue;
            }
        }
        sigma = 0.5 * (a + b);
    }
    for (int i = 0; i < bisect_iters; ++i) {
        const double mid = 0.5 * (a + b);
        if (b - a <= tol) return mid;
        if (black76_greeks(forward, strike, tau, mid, r, kind).price < price_usd) a = mid;
        else b = mid;
    }
    return 0.5 * (a + b);
}

}  // namespace options
