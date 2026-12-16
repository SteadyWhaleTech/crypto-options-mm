// 用途：跨所微价（Binance fapi + OKX SWAP）领先信号、盘口失衡 OFI 与毒流毒性指标。
// 零堆分配，单次更新 < 40 ns，直接驱动提前撤单（predictive cancel-on-move）、理论远期偏移与毒流加宽。

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace options {

struct MicroState {
    double local_mid = 0.0;
    double microprice = 0.0;       // 挂单量加权微价
    double ofi_ema = 0.0;          // 盘口失衡 OFI 指数平滑（[-1, +1]）
    double cross_lead_bps = 0.0;   // 跨所领涨/领跌残差（bps，正=外部交易所领先上涨）
    double toxicity_bps = 0.0;     // 短期微结构毒性/冲击强度（bps）
    double fair_forward = 0.0;     // 修正后的有效远期价格（供全链期权定价）
    bool toxic_alert = false;      // 触发提前撤单信号
};

struct MicroConfig {
    double micro_weight = 0.35;       // 微价相对中间价的权重
    double lead_weight = 0.50;        // 跨所领涨信号对 fair_forward 的修正权重
    double basis_alpha = 0.005;       // 跨所基差 EMA 衰减系数（慢跟踪结构基差）
    double ofi_alpha = 0.15;          // OFI 衰减系数
    double tox_alpha = 0.20;          // 短期收益冲击衰减系数
    double lead_cancel_bps = 6.0;     // 跨所瞬间偏离 >= 6bps 触发预测性撤单
    double toxic_widen_mult = 0.60;   // 毒性每增加 1bp 对应的半价差保护放大系数
};

class CrossVenueMicroEngine {
public:
    explicit CrossVenueMicroEngine(MicroConfig cfg = {}) : cfg_(cfg) {}

    /// 本地永续（如 Binance fapi）BBO + 盘口量到达。
    MicroState on_local_bbo(double bid, double bid_qty, double ask, double ask_qty, int64_t now_ns) noexcept {
        if (bid <= 0.0 || ask < bid) return state_;
        const double mid = 0.5 * (bid + ask);
        const double denom = bid_qty + ask_qty;
        const double mp = (denom > 1e-12) ? ((bid * ask_qty + ask * bid_qty) / denom) : mid;

        // 归一化 OFI（[-1, 1]）：买量增/买价抬高为正，卖量增/卖价压低为负
        double ofi_raw = 0.0;
        if (prev_bid_ > 0.0 && denom > 1e-12) {
            const double d_bid = (bid > prev_bid_) ? bid_qty
                               : (bid < prev_bid_) ? -prev_bid_qty_
                               : (bid_qty - prev_bid_qty_);
            const double d_ask = (ask < prev_ask_) ? ask_qty
                               : (ask > prev_ask_) ? -prev_ask_qty_
                               : (ask_qty - prev_ask_qty_);
            ofi_raw = std::clamp((d_bid - d_ask) / (denom + 1e-9), -1.0, 1.0);
        }
        state_.ofi_ema = cfg_.ofi_alpha * ofi_raw + (1.0 - cfg_.ofi_alpha) * state_.ofi_ema;

        // 短期绝对跳动毒性（EWMA bps）
        if (state_.local_mid > 0.0) {
            const double abs_ret_bps = std::fabs(mid - state_.local_mid) / state_.local_mid * 10'000.0;
            state_.toxicity_bps = cfg_.tox_alpha * abs_ret_bps + (1.0 - cfg_.tox_alpha) * state_.toxicity_bps;
        }

        prev_bid_ = bid;
        prev_ask_ = ask;
        prev_bid_qty_ = bid_qty;
        prev_ask_qty_ = ask_qty;
        local_ts_ns_ = now_ns;
        state_.local_mid = mid;
        state_.microprice = mp;
        recompute_fair(now_ns, /*from_ref=*/false);
        return state_;
    }

    /// 外部领先所（如 OKX BTC-USDT-SWAP）BBO 到达。
    MicroState on_ref_bbo(double bid, double ask, int64_t now_ns) noexcept {
        if (bid <= 0.0 || ask < bid) return state_;
        ref_mid_ = 0.5 * (bid + ask);
        ref_ts_ns_ = now_ns;
        recompute_fair(now_ns, /*from_ref=*/true);
        return state_;
    }

    const MicroState& state() const noexcept { return state_; }

private:
    void recompute_fair(int64_t now_ns, bool from_ref) noexcept {
        if (state_.local_mid <= 0.0) return;
        double lead_bps = 0.0;
        const int64_t ref_age = now_ns - ref_ts_ns_;
        const int64_t loc_age = now_ns - local_ts_ns_;
        // 仅当参考与本地行情均新鲜且时钟单调（0 <= age < 3s）时计算跨所领先信号
        const bool ref_fresh = (ref_mid_ > 0.0 && ref_age >= 0 && ref_age < 3'000'000'000LL &&
                                loc_age >= 0 && loc_age < 3'000'000'000LL);
        if (ref_fresh) {
            const double raw_basis_bps = (ref_mid_ - state_.local_mid) / state_.local_mid * 10'000.0;
            if (!basis_init_) {
                basis_ema_bps_ = raw_basis_bps;
                basis_init_ = true;
            } else {
                lead_bps = raw_basis_bps - basis_ema_bps_;
                // 仅在参考所刚更新或两者同步紧密（<250ms）时更新慢基差，避免滞后污染基差均值
                if (from_ref || std::llabs(ref_ts_ns_ - local_ts_ns_) < 250'000'000LL) {
                    basis_ema_bps_ += cfg_.basis_alpha * lead_bps;
                }
            }
        }
        state_.cross_lead_bps = lead_bps;
        const double mp_base = (1.0 - cfg_.micro_weight) * state_.local_mid + cfg_.micro_weight * state_.microprice;
        // 仅当参考所领先（ref_ts >= local_ts）时用 lead_bps 偏移 fair_forward，防止滞后参考盘口把公允价往回拉
        const double active_lead = (from_ref || ref_ts_ns_ >= local_ts_ns_) ? lead_bps : 0.0;
        const double lead_adj = std::clamp(active_lead * cfg_.lead_weight, -25.0, 25.0) / 10'000.0;
        state_.fair_forward = mp_base * (1.0 + lead_adj);
        state_.toxic_alert = (from_ref && cfg_.lead_cancel_bps > 0.0 && std::fabs(lead_bps) >= cfg_.lead_cancel_bps);
    }

    MicroConfig cfg_;
    MicroState state_{};
    double prev_bid_ = 0.0;
    double prev_ask_ = 0.0;
    double prev_bid_qty_ = 0.0;
    double prev_ask_qty_ = 0.0;
    double ref_mid_ = 0.0;
    double basis_ema_bps_ = 0.0;
    bool basis_init_ = false;
    int64_t local_ts_ns_ = 0;
    int64_t ref_ts_ns_ = 0;
};

}  // namespace options
