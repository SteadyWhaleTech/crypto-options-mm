// 用途：Black-76 期权定价、一/二阶希腊字母、暖启动 Newton-Raphson IV 反推与 linear/inverse 币种统一。
// 极致热路径优化：利用 Black-76 恒等式 phi(d2) = phi(d1) * (F / K)，单合约定价仅需 1 次 exp()、0 次 log()/sqrt()，
// 且与 Python crypto_options_mm/pricing.py 及 live/book.py 保持 < 1e-12 数值同构。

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

/// 已知 phi(x) 时零 exp() 计算 Abramowitz-Stegun 7.1.26 标准正态 CDF（|误差| < 7.5e-8）。
inline double norm_cdf_with_pdf(double x, double pdf_x) noexcept {
    const double t = 1.0 / (1.0 + 0.2316419 * std::fabs(x));
    const double poly = t * (0.319381530 + t * (-0.356563782 +
        t * (1.781477937 + t * (-1.821255978 + t * 1.330274429))));
    const double cdf = 1.0 - pdf_x * poly;
    return x >= 0.0 ? cdf : 1.0 - cdf;
}

/// Abramowitz-Stegun 7.1.26 标准正态 CDF（|误差| < 7.5e-8，与 Python 版逐位对齐）。
inline double norm_cdf(double x) noexcept {
    return norm_cdf_with_pdf(x, norm_pdf(x));
}

inline double venue_price_to_usd(double price_venue, double spot, Settlement s) noexcept {
    return s == Settlement::Linear ? price_venue : price_venue * spot;
}

inline double usd_to_venue_price(double price_usd, double spot, Settlement s) noexcept {
    if (s == Settlement::Linear) return price_usd;
    return spot > 0.0 ? price_usd / spot : 0.0;
}

/// 预计算快路径 Black-76 定价：调用方传入 log(F/K)、F/K、sqrt(tau)、disc，仅执行 1 次 exp()，0 次 log()/sqrt()。
inline Greeks black76_greeks_precomp(double forward, double strike,
                                     double log_f_over_k, double f_over_k,
                                     double tau, double sqrt_tau,
                                     double sigma, double disc, double r,
                                     OptionKind kind) noexcept {
    if (forward <= 0.0 || strike <= 0.0 || tau < 0.0 || sigma < 0.0) {
        return Greeks{};
    }
    if (tau == 0.0 || sigma == 0.0) {
        const double ic = std::max(forward - strike, 0.0);
        const double ip = std::max(strike - forward, 0.0);
        const double intr = (kind == OptionKind::Call) ? ic : ip;
        const double d = (kind == OptionKind::Call)
            ? (forward > strike ? disc : 0.0)
            : (forward < strike ? -disc : 0.0);
        return Greeks{disc * intr, d, 0.0, 0.0, r * disc * intr, -tau * disc * intr, 0.0, 0.0};
    }

    const double vol_time = sigma * sqrt_tau;
    const double inv_vol_time = 1.0 / vol_time;
    const double d1 = (log_f_over_k + 0.5 * vol_time * vol_time) * inv_vol_time;
    const double d2 = d1 - vol_time;
    // 恒等式：phi(d2) = phi(d1) * (F / K)，整套 8 阶 Greeks 仅需 1 次 exp()！
    const double pdf1 = norm_pdf(d1);
    const double pdf2 = pdf1 * f_over_k;
    const double n1 = norm_cdf_with_pdf(d1, pdf1);
    const double n2 = norm_cdf_with_pdf(d2, pdf2);

    const double call_intr = forward * n1 - strike * n2;
    const double intr = (kind == OptionKind::Call) ? call_intr : (strike - forward + call_intr);
    const double price = disc * intr;
    const double delta = (kind == OptionKind::Call) ? disc * n1 : disc * (n1 - 1.0);
    const double disc_pdf1 = disc * pdf1;
    const double gamma = disc_pdf1 / (forward * vol_time);
    const double vega = disc_pdf1 * forward * sqrt_tau;
    const double theta = disc * (-forward * pdf1 * sigma / (2.0 * sqrt_tau) + r * intr);
    const double inv_sigma = 1.0 / sigma;
    const double rho = -tau * price;
    const double vanna = -disc_pdf1 * d2 * inv_sigma;
    const double vomma = vega * d1 * d2 * inv_sigma;
    return Greeks{price, delta, gamma, vega, theta, rho, vanna, vomma};
}

inline Greeks black76_greeks(double forward, double strike, double tau,
                             double sigma, double r, OptionKind kind) noexcept {
    if (forward <= 0.0 || strike <= 0.0 || tau < 0.0 || sigma < 0.0) {
        return Greeks{};
    }
    const double disc = (r == 0.0) ? 1.0 : std::exp(-r * tau);
    if (tau == 0.0 || sigma == 0.0) {
        return black76_greeks_precomp(forward, strike, 0.0, forward / strike, tau, 0.0, sigma, disc, r, kind);
    }
    const double f_over_k = forward / strike;
    return black76_greeks_precomp(
        forward, strike, std::log(f_over_k), f_over_k, tau, std::sqrt(tau), sigma, disc, r, kind);
}

/// 带暖启动与区间保护的 Newton-Raphson + 二分保底 IV 反推（暖启动 1~2 步收敛到 1e-8，0 次冗余 log/sqrt）。
inline double implied_vol(double price_usd, double forward, double strike,
                          double tau, double r, OptionKind kind,
                          double lo = 0.01, double hi = 5.0,
                          double tol = 1e-8, int max_newton = 12,
                          int bisect_iters = 40,
                          double init_guess = -1.0) noexcept {
    if (price_usd <= 0.0 || tau <= 0.0 || forward <= 0.0 || strike <= 0.0) return lo;
    const double disc = (r == 0.0) ? 1.0 : std::exp(-r * tau);
    const double f_over_k = forward / strike;
    const double log_fk = std::log(f_over_k);
    const double sqrt_tau = std::sqrt(tau);
    const double abs_tol = tol * std::max(1.0, price_usd);

    double a = lo, b = hi;
    double sigma = (init_guess > lo && init_guess < hi) ? init_guess : (0.5 * (a + b));
    bool bounds_checked = false;

    auto eval = [&](double s) noexcept -> Greeks {
        return black76_greeks_precomp(forward, strike, log_fk, f_over_k, tau, sqrt_tau, s, disc, r, kind);
    };

    for (int i = 0; i < max_newton; ++i) {
        const Greeks g = eval(sigma);
        const double diff = g.price - price_usd;
        if (std::fabs(diff) <= abs_tol) return sigma;
        if (diff < 0.0) a = sigma;
        else b = sigma;
        if (g.vega > 1e-12) {
            const double cand = sigma - diff / g.vega;
            if (cand > a && cand < b) {
                sigma = cand;
                continue;
            }
        }
        if (!bounds_checked) {
            bounds_checked = true;
            if (eval(lo).price >= price_usd) return lo;
            if (eval(hi).price <= price_usd) return hi;
        }
        sigma = 0.5 * (a + b);
    }
    if (!bounds_checked) {
        if (eval(lo).price >= price_usd) return lo;
        if (eval(hi).price <= price_usd) return hi;
    }
    for (int i = 0; i < bisect_iters; ++i) {
        const double mid = 0.5 * (a + b);
        if (b - a <= tol) return mid;
        if (eval(mid).price < price_usd) a = mid;
        else b = mid;
    }
    return 0.5 * (a + b);
}

}  // namespace options
