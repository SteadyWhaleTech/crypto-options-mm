// 用途：按到期日分桶的组合希腊字母风控与被动期权腿对冲偏移（Bucketed Greeks Risk）。
// 分 3 个期限桶：
//   Bucket 0: <= 2 DTE（超短期限高 Gamma 危险桶）
//   Bucket 1: 2 ~ 14 DTE（周度主做市桶）
//   Bucket 2: > 14 DTE（月度/远月高 Vega 桶）
// 当某桶 |Gamma| 或 |Vega| 逼近上限时，自动加偏移吸引减风险成交，超限时阻断扩风险方向报价。

#pragma once

#include "mm/types.hpp"
#include "options/book.hpp"

#include <array>
#include <cmath>
#include <cstddef>

namespace options {

struct BucketLimits {
    static constexpr std::size_t kBuckets = 3;
    // 默认各桶绝对上限（0 表示关闭该项检查）
    std::array<double, kBuckets> max_abs_gamma = {0.0020, 0.0050, 0.0080};
    std::array<double, kBuckets> max_abs_vega = {2000.0, 6000.0, 12000.0};
    // 被动期权腿对冲偏移系数：单位桶敞口对应的报价偏移（USD / 单位敞口）
    double gamma_skew_gain = 1500.0;
    double vega_skew_gain = 0.0015;
};

struct BucketSummary {
    std::array<Greeks, BucketLimits::kBuckets> greeks{};
};

inline constexpr std::size_t expiry_bucket(double tau_years) noexcept {
    const double dte = tau_years * 365.0;
    if (dte <= 2.0) return 0;
    if (dte <= 14.0) return 1;
    return 2;
}

class BucketRiskEngine {
public:
    explicit BucketRiskEngine(BucketLimits lim = {}) : lim_(lim) {}

    void set_limits(BucketLimits lim) noexcept { lim_ = lim; }
    const BucketLimits& limits() const noexcept { return lim_; }
    const BucketSummary& summary() const noexcept { return sum_; }

    template <std::size_t kMaxContracts>
    void recompute(const ChainBook<kMaxContracts>& book) noexcept {
        sum_ = BucketSummary{};
        for (std::size_t i = 0; i < book.size(); ++i) {
            const auto& sl = book.slot(i);
            if (!sl.active || sl.position == 0.0) continue;
            const std::size_t b = expiry_bucket(sl.spec.tau);
            sum_.greeks[b] += scale_greeks(sl.greeks, sl.position * sl.spec.contract_size);
        }
    }

    /// 返回该笔报价成交后是否会令所属期限桶的 |Gamma| 或 |Vega| 突破上限（减风险成交永远放行）。
    bool blocks_side(double tau, const Greeks& unit_g, double units, mm::Side side) const noexcept {
        const std::size_t b = expiry_bucket(tau);
        const double sgn = (side == mm::Side::Buy) ? 1.0 : -1.0;
        const double cur_g = sum_.greeks[b].gamma;
        const double nxt_g = cur_g + sgn * units * unit_g.gamma;
        if (lim_.max_abs_gamma[b] > 0.0 && std::fabs(nxt_g) > lim_.max_abs_gamma[b] &&
            std::fabs(nxt_g) > std::fabs(cur_g)) {
            return true;
        }
        const double cur_v = sum_.greeks[b].vega;
        const double nxt_v = cur_v + sgn * units * unit_g.vega;
        if (lim_.max_abs_vega[b] > 0.0 && std::fabs(nxt_v) > lim_.max_abs_vega[b] &&
            std::fabs(nxt_v) > std::fabs(cur_v)) {
            return true;
        }
        return false;
    }

    /// 被动期权腿 Gamma/Vega 对冲偏移（USD）：桶内净做多 Gamma/Vega 时压低报价吸引买方吃我方卖单。
    double passive_skew_usd(double tau, const Greeks& unit_g) const noexcept {
        const std::size_t b = expiry_bucket(tau);
        const double g_term = -lim_.gamma_skew_gain * sum_.greeks[b].gamma * unit_g.gamma * 1e4;
        const double v_term = -lim_.vega_skew_gain * sum_.greeks[b].vega * (unit_g.vega * 0.01);
        return std::clamp(g_term + v_term, -25.0, 25.0);
    }

private:
    BucketLimits lim_;
    BucketSummary sum_{};
};

}  // namespace options
