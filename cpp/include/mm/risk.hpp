// 用途：定义并执行报单前硬风控与停机条件。
// 检查仓位、数量、名义金额、价格偏离、报单频率、挂单数、盘口时效和亏损限制。

#pragma once

#include "mm/types.hpp"
#include "mm/compiler.hpp"

#include <cmath>
#include <cstdint>
#include <limits>
#include <string>

namespace mm {

struct RiskLimits {
    Qty max_position{1'000'000'000};
    Qty max_order_qty{100'000'000};
    double max_notional = 1000;
    uint32_t max_orders_per_sec = 5;
    int64_t max_price_deviation_bps = 50;
    int64_t stale_book_ms = 2000;
    double max_loss = 50;
    std::size_t max_open_orders = 4;
    // Layer 1: 15-minute rolling cumulative loss circuit breaker (0 disables).
    int64_t rolling_loss_window_secs = 900;
    double rolling_max_loss = 0.0;
    // Layer 2: Fill-count 30s realized markout auto-cooldown / 2nd-trip halt (0 disables).
    uint32_t markout_window_fills = 20;
    uint32_t markout_min_fills = 10;
    int64_t markout_horizon_secs = 30;
    double markout_cooldown_bps = -0.8;
    int64_t markout_cooldown_secs = 900;
    uint32_t markout_max_trips = 2;
};

enum class RiskReject : uint8_t { None, Killed, OrderQty, OpenOrders, Position, Notional, PriceDeviation, Rate };

/// Hard pre-trade limits. The quoter cannot bypass these.
class RiskGate {
public:
    explicit RiskGate(RiskLimits limits) : limits(std::move(limits)) {}

    RiskLimits limits;
    bool killed = false;
    std::string kill_reason;

    MM_COLD_NOINLINE void kill(std::string reason) {
        if (!killed) {
            killed = true;
            kill_reason = std::move(reason);
        }
    }

    bool book_stale(int64_t book_recv_ns, int64_t now_ns) const {
        if (book_recv_ns <= 0) return true;
        const int64_t age_ms = (now_ns - book_recv_ns) / 1'000'000;
        return age_ms > limits.stale_book_ms;
    }

    bool on_equity(double equity, int64_t now_ns = 0) {
        if (!std::isfinite(equity) || equity <= -std::fabs(limits.max_loss)) {
            if (!killed) kill(!std::isfinite(equity) ? "non-finite equity" : "session loss breached");
            return true;
        }
        if (limits.rolling_max_loss > 0.0 && limits.rolling_loss_window_secs > 0 && now_ns > 0) {
            const int64_t bucket_sec = now_ns / 60'000'000'000LL;
            const std::size_t idx = static_cast<std::size_t>(bucket_sec % kRollCap);
            if (roll_buckets_[idx].bucket_sec != bucket_sec) {
                roll_buckets_[idx].bucket_sec = bucket_sec;
                roll_buckets_[idx].peak_equity = equity;
            } else if (equity > roll_buckets_[idx].peak_equity) {
                roll_buckets_[idx].peak_equity = equity;
            }
            const int64_t min_bucket = bucket_sec - (limits.rolling_loss_window_secs + 59) / 60;
            double window_peak = equity;
            for (const auto& b : roll_buckets_) {
                if (b.bucket_sec >= 0 && b.bucket_sec >= min_bucket && b.bucket_sec <= bucket_sec &&
                    b.peak_equity > window_peak) {
                    window_peak = b.peak_equity;
                }
            }
            if (window_peak - equity >= std::fabs(limits.rolling_max_loss)) {
                if (!killed) kill("15m rolling loss breached");
                return true;
            }
        }
        return false;
    }

    void on_fill_markout(Side side, double fill_px, int64_t now_ns) {
        on_fill_markout_contract(-1, side, fill_px, 0.0, 0.0, now_ns);
    }

    /// 按期权合约记录成交用于 Delta 对冲后真实期权 markout 评估（杜绝把期权权利金与 BTC 现货价相减的量纲灾难）。
    void on_fill_markout_contract(int contract_idx, Side side, double opt_fill_px_usd,
                                  double spot_mid, double unit_delta, int64_t now_ns) {
        if (limits.markout_max_trips == 0 || limits.markout_min_fills == 0 ||
            !(opt_fill_px_usd > 0.0) || !std::isfinite(opt_fill_px_usd)) return;
        if (pending_mo_n_ == kMoCap) {
            pending_mo_head_ = (pending_mo_head_ + 1) % kMoCap;
            --pending_mo_n_;
        }
        const std::size_t tail = (pending_mo_head_ + pending_mo_n_) % kMoCap;
        pending_mo_[tail] = PendingMo{
            now_ns + limits.markout_horizon_secs * 1'000'000'000LL,
            contract_idx,
            side,
            opt_fill_px_usd,
            spot_mid,
            unit_delta,
        };
        ++pending_mo_n_;
    }

    /// 兼容旧单标的入口：仅结算 contract_idx == -1 的挂起样本。
    bool on_mid_markout(double mid, int64_t now_ns) {
        return mature_markouts(now_ns, [&](const PendingMo& p) -> double {
            if (p.contract_idx >= 0 || !(mid > 0.0) || !std::isfinite(mid)) return NAN;
            return static_cast<double>(sign(p.side)) * ((mid - p.fill_px) / p.fill_px) * 10'000.0;
        });
    }

    /// 多合约期权真实 markout 结算：lookup_opt_mark(contract_idx) 返回该合约最新 USD 理论/盘口价，
    /// 扣除已对冲 Delta 腿变动后再相对期权成交价计算 bps，彻底避免不同标的/不同量纲误算。
    template <typename LookupOptMark>
    bool on_options_markout(double cur_spot_mid, int64_t now_ns, LookupOptMark&& lookup_opt_mark) {
        return mature_markouts(now_ns, [&](const PendingMo& p) -> double {
            if (p.contract_idx < 0) return NAN;
            const double cur_opt = lookup_opt_mark(p.contract_idx);
            if (!(cur_opt > 0.0) || !std::isfinite(cur_opt)) return NAN;
            const double d_opt = cur_opt - p.fill_px;
            const double d_hedge = (p.spot_mid > 0.0 && cur_spot_mid > 0.0)
                ? p.unit_delta * (cur_spot_mid - p.spot_mid) : 0.0;
            const double denom = std::max(p.fill_px, 1.0);
            return static_cast<double>(sign(p.side)) * ((d_opt - d_hedge) / denom) * 10'000.0;
        });
    }

    bool in_cooldown(int64_t now_ns) const { return cooldown_until_ns_ > now_ns; }
    double size_scale(int64_t now_ns = 0) const {
        if (now_ns > 0 && cooldown_until_ns_ > 0 && now_ns >= cooldown_until_ns_) return 1.0;
        return size_scale_;
    }
    uint32_t markout_trips() const { return markout_trips_; }
    double last_markout_mean_bps() const { return last_mo_mean_bps_; }
    bool consume_cooldown_alert() {
        const bool v = cooldown_alert_pending_;
        cooldown_alert_pending_ = false;
        return v;
    }

    /// Empty string means the order is allowed. A rejection does not consume the rate budget
    /// only when it fails before the rate check; the rate check records the attempt.
    RiskReject check_place(Side side, Px price, Qty qty, int64_t position, double mid,
                           std::size_t open_orders, int64_t now_ns) {
        if (killed) return RiskReject::Killed;
        if (qty.v <= 0 || qty.v > limits.max_order_qty.v) return RiskReject::OrderQty;
        if (open_orders >= limits.max_open_orders) return RiskReject::OpenOrders;
        // 100% ISO C++20 无溢出整数位置检查（兼容 GCC -Wpedantic 且防 INT64_MIN 取反 UB）
        const int64_t delta_v = (side == Side::Buy) ? qty.v : -qty.v;
        if ((delta_v > 0 && position > std::numeric_limits<int64_t>::max() - delta_v) ||
            (delta_v < 0 && position < std::numeric_limits<int64_t>::min() - delta_v)) {
            return RiskReject::Position;
        }
        const int64_t next_pos = position + delta_v;
        const uint64_t abs_pos = next_pos < 0
            ? (static_cast<uint64_t>(-(next_pos + 1)) + 1ull)
            : static_cast<uint64_t>(next_pos);
        if (limits.max_position.v < 0 || abs_pos > static_cast<uint64_t>(limits.max_position.v)) {
            return RiskReject::Position;
        }
        if (!(mid > 0.0) || !std::isfinite(mid)) return RiskReject::PriceDeviation;
        const double notional = static_cast<double>(abs_pos) / static_cast<double>(kScale) * mid;
        if (!std::isfinite(notional) || notional > limits.max_notional) return RiskReject::Notional;
        const double dev_bps = std::fabs(price.to_f64() - mid) / mid * 10'000.0;
        if (!std::isfinite(dev_bps) || dev_bps > static_cast<double>(limits.max_price_deviation_bps)) return RiskReject::PriceDeviation;
        prune(now_ns);
        if (recent_n_ >= kRateCap || static_cast<uint32_t>(recent_n_) >= limits.max_orders_per_sec) {
            return RiskReject::Rate;
        }
        recent_[(recent_head_ + recent_n_++) % kRateCap] = now_ns;
        return RiskReject::None;
    }

    // Diagnostic compatibility API; the engine only needs the allocation-free code.
    std::string allow_place(Side side, Px price, Qty qty, int64_t position, double mid,
                            std::size_t open_orders, int64_t now_ns) {
        return rejection_text(check_place(side, price, qty, position, mid, open_orders, now_ns));
    }

private:
    MM_COLD_NOINLINE std::string rejection_text(RiskReject reason) const {
        switch (reason) {
            case RiskReject::None: return {};
            case RiskReject::Killed: return kill_reason.empty() ? "killed" : kill_reason;
            case RiskReject::OrderQty: return "order qty outside limit";
            case RiskReject::OpenOrders: return "open order cap";
            case RiskReject::Position: return "position cap";
            case RiskReject::Notional: return "notional cap";
            case RiskReject::PriceDeviation: return "price deviation cap";
            case RiskReject::Rate: return "order rate cap";
        }
        return {};
    }

    static constexpr int kRateCap = 64;

    void prune(int64_t now_ns) {
        const int64_t cutoff = now_ns - 1'000'000'000;
        while (recent_n_ > 0 && recent_[recent_head_] < cutoff) {
            recent_head_ = (recent_head_ + 1) % kRateCap;
            --recent_n_;
        }
    }

    int64_t recent_[kRateCap]{};
    int recent_head_ = 0;
    int recent_n_ = 0;

    static constexpr std::size_t kRollCap = 64;
    struct RollBucket {
        int64_t bucket_sec = -1;
        double peak_equity = 0.0;
    };
    RollBucket roll_buckets_[kRollCap]{};

    static constexpr std::size_t kMoCap = 64;
    struct PendingMo {
        int64_t mature_ns = 0;
        int contract_idx = -1;
        Side side = Side::Buy;
        double fill_px = 0.0;
        double spot_mid = 0.0;
        double unit_delta = 0.0;
    };

    template <typename CalcBps>
    bool mature_markouts(int64_t now_ns, CalcBps&& calc_bps) {
        if (limits.markout_max_trips == 0 || limits.markout_min_fills == 0) return false;
        if (cooldown_until_ns_ > 0 && now_ns >= cooldown_until_ns_) {
            size_scale_ = 1.0;
        }
        bool matured = false;
        while (pending_mo_n_ > 0 && pending_mo_[pending_mo_head_].mature_ns <= now_ns) {
            const auto p = pending_mo_[pending_mo_head_];
            pending_mo_head_ = (pending_mo_head_ + 1) % kMoCap;
            --pending_mo_n_;
            const double mo_bps = calc_bps(p);
            if (std::isfinite(mo_bps)) {
                realized_mo_[mo_write_ % kMoCap] = mo_bps;
                ++mo_write_;
                if (mo_count_ < kMoCap) ++mo_count_;
                matured = true;
            }
        }
        if (!matured || in_cooldown(now_ns)) return false;
        const uint32_t win = std::min<uint32_t>(limits.markout_window_fills, kMoCap);
        const uint32_t n = std::min<uint32_t>(mo_count_, win);
        if (n < limits.markout_min_fills) return false;
        double sum = 0.0;
        for (uint32_t i = 0; i < n; ++i) {
            const std::size_t idx = (mo_write_ + kMoCap - 1 - i) % kMoCap;
            sum += realized_mo_[idx];
        }
        last_mo_mean_bps_ = sum / static_cast<double>(n);
        if (last_mo_mean_bps_ < limits.markout_cooldown_bps) {
            ++markout_trips_;
            mo_count_ = 0;
            if (markout_trips_ >= limits.markout_max_trips) {
                kill("markout quality breaker tripped max times");
                return true;
            }
            cooldown_until_ns_ = now_ns + limits.markout_cooldown_secs * 1'000'000'000LL;
            size_scale_ = 0.5;
            cooldown_alert_pending_ = true;
            return true;
        }
        return false;
    }
    PendingMo pending_mo_[kMoCap]{};
    std::size_t pending_mo_head_ = 0;
    std::size_t pending_mo_n_ = 0;
    double realized_mo_[kMoCap]{};
    std::size_t mo_write_ = 0;
    uint32_t mo_count_ = 0;
    uint32_t markout_trips_ = 0;
    int64_t cooldown_until_ns_ = 0;
    double size_scale_ = 1.0;
    double last_mo_mean_bps_ = 0.0;
    bool cooldown_alert_pending_ = false;
};

}  // namespace mm
