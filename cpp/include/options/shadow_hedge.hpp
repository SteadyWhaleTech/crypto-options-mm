// 用途：影子 Delta、均值-方差永续对冲目标与库存感知双边期权报价引擎。
// 纯栈计算、零堆分配，与 Python crypto_options_mm/{shadow,hedge,marketmaker}.py 口径一致。

#pragma once

#include "options/pricing.hpp"

#include <cmath>

namespace options {

struct SpotVolModel {
    double spot_drift = 0.0;
    double vol_drift = 0.0;
    double spot_vol_beta = -2e-6;
    double forward = 1.0;
    double dt = 1.0 / (365.0 * 24.0 * 60.0);
    double jump_intensity = 0.0;
    double jump_mean_frac = 0.0;

    constexpr double expected_df() const noexcept {
        return (spot_drift + jump_intensity * jump_mean_frac) * forward * dt;
    }
    constexpr double expected_residual_vol() const noexcept {
        return vol_drift * dt - spot_vol_beta * expected_df();
    }
};

constexpr double shadow_delta(const Greeks& g, const SpotVolModel& m) noexcept {
    return g.delta + g.vega * m.spot_vol_beta;
}

constexpr double shadow_gamma(const Greeks& g, const SpotVolModel& m) noexcept {
    const double b = m.spot_vol_beta;
    return g.gamma + 2.0 * g.vanna * b + g.vomma * b * b;
}

constexpr double shadow_vanna(const Greeks& g, const SpotVolModel& m) noexcept {
    return g.vanna + g.vomma * m.spot_vol_beta;
}

constexpr double hedge_delta(const Greeks& g, const SpotVolModel& m) noexcept {
    return shadow_delta(g, m)
         + shadow_gamma(g, m) * m.expected_df()
         + shadow_vanna(g, m) * m.expected_residual_vol();
}

struct RiskModel {
    double risk_aversion = 1.0;
    double futures_sigma = 0.6;
    double jump_intensity = 0.0;
    double jump_mean = 0.0;
    double jump_sigma = 0.0;
    double basis_sigma = 0.0;
    double futures_drift = 0.0;

    constexpr double effective_variance(double dt) const noexcept {
        const double jv = jump_intensity * (jump_mean * jump_mean + jump_sigma * jump_sigma);
        return (futures_sigma * futures_sigma + jv + basis_sigma * basis_sigma) * dt;
    }
};

struct HedgePlan {
    double target_futures = 0.0;
    double shadow_component = 0.0;
    double tilt_component = 0.0;
    double current_futures = 0.0;
    double trade = 0.0;
};

inline HedgePlan hedge_target(const Greeks& port_greeks,
                              const SpotVolModel& sm,
                              const RiskModel& rm) noexcept {
    const double shadow = -hedge_delta(port_greeks, sm);
    const double var = rm.effective_variance(1.0);
    const double tilt_frac = (rm.risk_aversion > 0.0 && var > 0.0)
        ? rm.futures_drift / (rm.risk_aversion * var) : 0.0;
    // 正漂移 -> 向上倾斜期货目标仓位（保留正净 Delta），与 shadow 正负号解耦
    const double tilt = std::fabs(shadow) * tilt_frac;
    const double target = shadow + tilt;
    return HedgePlan{target, shadow, tilt, 0.0, target};
}

inline HedgePlan apply_hedge_band(const HedgePlan& plan, double current_futures,
                                  double band, double min_trade = 0.0) noexcept {
    const double raw = plan.target_futures - current_futures;
    const double trade = (std::fabs(raw) <= band || std::fabs(raw) < min_trade) ? 0.0 : raw;
    return HedgePlan{
        current_futures + trade,
        plan.shadow_component,
        plan.tilt_component,
        current_futures,
        trade,
    };
}

struct Quote {
    double bid = 0.0;
    double ask = 0.0;
    double mid = 0.0;
    double bid_size = 0.0;
    double ask_size = 0.0;
    double skew = 0.0;
    double half_spread = 0.0;
};

struct QuoteEngine {
    double base_half_spread = 10.0;
    double gamma_risk = 0.0;
    double vega_risk = 0.0;
    double inventory_skew = 0.0;
    double max_inventory = 100.0;
    double max_size = 1.0;

    Quote quote(const Greeks& g, double inventory, const SpotVolModel& m) const noexcept {
        const double g_eff = shadow_gamma(g, m);
        const double half = base_half_spread
                          + gamma_risk * std::fabs(g_eff)
                          + vega_risk * std::fabs(g.vega);
        const double skew = -inventory_skew * inventory;
        const double mid = g.price + skew;
        double bid_sz = max_size;
        double ask_sz = max_size;
        // inventory > 0 表示多头：触及上限应停止继续买入（bid_sz=0），保留卖出减仓侧；空头反之
        if (inventory >= max_inventory) bid_sz = 0.0;
        else if (inventory <= -max_inventory) ask_sz = 0.0;
        return Quote{mid - half, mid + half, mid, bid_sz, ask_sz, skew, half};
    }
};

}  // namespace options
