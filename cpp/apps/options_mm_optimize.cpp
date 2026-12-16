// 用途：严格按约束优化框架标定实盘期权做市定价参数 theta：
//   max_{theta} g_hat(theta) = (prod (1 + r_t^net))^(365/T) - 1
//   s.t. SR_hat(theta) >= SR_0
//        DSR(theta; N, gamma3, gamma4) >= DSR_0        (Bailey & Lopez de Prado 多重试验+偏度/峰度修正)
//        g_hat / Q_0.9[MDD_b] >= c_min 且 Q_0.9[MDD_b] <= D_max  (Moving Block Bootstrap 90% 尾回撤)
//        sigma_hat <= sigma_max, w_i >= 0, sum(w_i) <= L_max
//   r_t^net = r_t^gross - Cost_t + max(0, 1 - L_{t-1}) * r_idle/365 - max(0, L_{t-1} - 1) * r_margin/365
// 仅在 2025 样本内（IS）寻优，冻结最优参数在 2026 样本外（OOS）验证。

#include "options/book.hpp"
#include "options/pricing.hpp"
#include "options/shadow_hedge.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <random>
#include <sstream>
#include <string>
#include <vector>

using namespace options;

namespace {

struct Bar {
    int64_t ts_ms = 0;
    std::string date_utc;
    double open = 0.0, high = 0.0, low = 0.0, close = 0.0, volume = 0.0;
    double rv_ann = 0.55, iv_proxy = 0.62;
};

constexpr int64_t kOosStartMs = 1767225600000LL;  // 2026-01-01 00:00:00 UTC
constexpr double kAnnDays = 365.0;                // 加密 7x24 年化天数

bool load_bars(const std::string& path, std::vector<Bar>& out) {
    std::ifstream ifs(path);
    if (!ifs.is_open()) return false;
    std::string line;
    if (!std::getline(ifs, line)) return false;
    while (std::getline(ifs, line)) {
        if (line.empty()) continue;
        std::stringstream ss(line);
        std::string tok;
        Bar b{};
        if (!std::getline(ss, tok, ',')) continue;
        b.ts_ms = std::strtoll(tok.c_str(), nullptr, 10);
        if (!std::getline(ss, b.date_utc, ',')) continue;
        auto nd = [&]() { return std::getline(ss, tok, ',') ? std::strtod(tok.c_str(), nullptr) : 0.0; };
        b.open = nd(); b.high = nd(); b.low = nd(); b.close = nd();
        b.volume = nd(); b.rv_ann = nd(); b.iv_proxy = nd();
        if (b.close > 0.0) out.push_back(b);
    }
    return !out.empty();
}

/// 标准正态分位函数 Phi^{-1}(p)（Peter Acklam 有理逼近，精度 < 1.15e-9）。
double norm_inv(double p) noexcept {
    p = std::clamp(p, 1e-12, 1.0 - 1e-12);
    static constexpr double a[6] = {
        -3.969683028665376e+01,  2.209460984245205e+02, -2.759285104469687e+02,
         1.383577518672690e+02, -3.066479806614716e+01,  2.506628277459239e+00};
    static constexpr double b[5] = {
        -5.447609879822406e+01,  1.615858368580409e+02, -1.556989798598866e+02,
         6.680131188771972e+01, -1.328068155288572e+01};
    static constexpr double c[6] = {
        -7.784894002430293e-03, -3.223964580411365e-01, -2.400758277161838e+00,
        -2.549732539343734e+00,  4.374664141464968e+00,  2.938163982698783e+00};
    static constexpr double d[4] = {
         7.784695709041462e-03,  3.224671290700398e-01,  2.445134137142996e+00,
         3.754408661907416e+00};
    constexpr double p_lo = 0.02425, p_hi = 1.0 - p_lo;
    if (p < p_lo) {
        const double q = std::sqrt(-2.0 * std::log(p));
        return (((((c[0]*q+c[1])*q+c[2])*q+c[3])*q+c[4])*q+c[5]) /
               ((((d[0]*q+d[1])*q+d[2])*q+d[3])*q+1.0);
    }
    if (p <= p_hi) {
        const double q = p - 0.5, r = q * q;
        return (((((a[0]*r+a[1])*r+a[2])*r+a[3])*r+a[4])*r+a[5])*q /
               (((((b[0]*r+b[1])*r+b[2])*r+b[3])*r+b[4])*r+1.0);
    }
    const double q = std::sqrt(-2.0 * std::log(1.0 - p));
    return -(((((c[0]*q+c[1])*q+c[2])*q+c[3])*q+c[4])*q+c[5]) /
            ((((d[0]*q+d[1])*q+d[2])*q+d[3])*q+1.0);
}

double estimate_is_beta(const std::vector<Bar>& bars) {
    double s_df = 0.0, s_dv = 0.0;
    int n = 0;
    for (std::size_t i = 1; i < bars.size() && bars[i].ts_ms < kOosStartMs; ++i) {
        s_df += bars[i].close - bars[i - 1].close;
        s_dv += bars[i].iv_proxy - bars[i - 1].iv_proxy;
        ++n;
    }
    const double m_df = s_df / std::max(1, n), m_dv = s_dv / std::max(1, n);
    double cov = 0.0, var = 0.0;
    for (std::size_t i = 1; i < bars.size() && bars[i].ts_ms < kOosStartMs; ++i) {
        const double df = (bars[i].close - bars[i - 1].close) - m_df;
        const double dv = (bars[i].iv_proxy - bars[i - 1].iv_proxy) - m_dv;
        cov += df * dv;
        var += df * df;
    }
    return var > 1e-9 ? cov / var : -2e-6;
}

struct Theta {
    double base_half_spread_bps = 18.0;
    double gamma_risk = 20000.0;
    double vega_risk = 0.0;
    double inventory_skew = 2.5;
    double cancel_on_move_bps = 80.0;
    double hedge_band = 0.04;
    double lot = 0.10;          // 控制仓位规模与杠杆 L_t
    double spot_vol_beta = -2.36e-6;
};

struct FinanceConfig {
    double initial_equity = 100'000.0;  // 初始本金 $100k（用于计算净收益率与杠杆 L_{t-1}）
    double r_idle_ann = 0.045;          // 闲置 USDT 理财/美债年化收益 4.5%
    double r_margin_ann = 0.10;         // 超额杠杆融资年化利率 10.0%
    double opt_maker_index_bps = 0.0;   // 目标账号档位期权费率（默认 VIP8 机构 0bps）
    double fut_taker_cost_bps = 2.0;    // 永续对冲成本
    double L_max = 1.50;                // 最大总保证金/杠杆约束 sum(w_i) <= L_max
};

struct ConstraintSpec {
    double sr0 = 1.5;                   // SR_hat >= SR_0
    double dsr0 = 0.95;                 // DSR >= DSR_0 (95% 显著性扣多重试验偏差)
    double c_min = 2.0;                 // g_hat / Q_0.9[MDD_b] >= c_min
    double d_max = 0.12;                // Q_0.9[MDD_b] <= 12%
    double sigma_max = 0.25;            // 年化波动率 <= 25%
    double l_max = 1.50;                // max_t sum(w_i) <= L_max
};

struct EvalMetrics {
    double cagr = 0.0;                  // g_hat(theta)
    double sr_ann = 0.0;                // SR_hat(theta)（年化）
    double sr_daily = 0.0;              // 日夏普（DSR 公式输入）
    double dsr = 0.0;                   // DSR(theta; N, gamma3, gamma4)
    double skew = 0.0;                  // gamma3
    double kurt = 3.0;                  // gamma4 (非超额峰度，正态=3)
    double sigma_ann = 0.0;             // sigma_hat(theta)
    double mdd_obs = 0.0;               // 观测最大回撤比例
    double q90_mdd = 0.0;               // Block-Bootstrap 90% 尾回撤
    double boot_calmar = 0.0;           // g_hat / Q_0.9[MDD_b]
    double max_leverage = 0.0;          // max_t L_t
    double avg_leverage = 0.0;
    double idle_income_usd = 0.0;
    double margin_cost_usd = 0.0;
    uint64_t fills = 0;
    bool feasible = false;
};

struct SimPath {
    std::vector<double> daily_net_ret;
    double max_leverage = 0.0;
    double avg_leverage = 0.0;
    double idle_income_usd = 0.0;
    double margin_cost_usd = 0.0;
    uint64_t fills = 0;
};

inline double calc_option_fee(double index_px, double opt_px, double qty, double index_bps) noexcept {
    if (index_bps == 0.0 || qty <= 0.0 || opt_px <= 0.0) return 0.0;
    if (index_bps > 0.0) return std::min(index_px * (index_bps / 10'000.0), 0.10 * opt_px) * qty;
    return -std::min(index_px * (-index_bps / 10'000.0), 0.05 * opt_px) * qty;
}

double round_strike(double f, double mult) {
    return std::max(1000.0, std::round((f * mult) / 500.0) * 500.0);
}

/// 严格按用户公式模拟日净收益率（含闲置资金收益 + 融资利息 + L_max 硬杠杆截断）。
SimPath simulate_window(const std::vector<Bar>& bars, std::size_t start_idx, std::size_t end_idx,
                        const Theta& th, const FinanceConfig& fin) {
    SimPath out{};
    ChainBook<16> book(Settlement::Linear);
    auto init_chain = [&](double f0) {
        book = ChainBook<16>(Settlement::Linear);
        for (double m : {0.95, 1.00, 1.05}) {
            for (OptionKind kind : {OptionKind::Call, OptionKind::Put}) {
                InstrumentSpec sp{};
                sp.strike = round_strike(f0, m);
                sp.kind = kind;
                sp.tau = 7.0 / 365.0;
                sp.lot = th.lot;
                sp.tick = 5.0;
                sp.step = 0.01;
                sp.contract_size = 1.0;
                book.add_contract(sp);
            }
        }
    };

    if (start_idx >= end_idx || end_idx > bars.size()) return SimPath{};
    init_chain(bars[start_idx].open);
    double equity = fin.initial_equity;
    double cash = fin.initial_equity;
    double futures_pos = 0.0;
    double prev_f = bars[start_idx].open;
    double day_start_eq = fin.initial_equity;
    double prev_day_L = 0.0;
    double sum_L = 0.0;
    int day_cnt = 0;

    constexpr int kRollHours = 168;
    for (std::size_t idx = start_idx; idx < end_idx; ++idx) {
        const std::size_t rel = idx - start_idx;
        const Bar& b = bars[idx];
        const int hw = static_cast<int>(rel % kRollHours);
        const double tau_open = std::max(1.0 / (365.0 * 24.0), (kRollHours - hw) / (365.0 * 24.0));
        const double iv_open = (idx > start_idx) ? bars[idx - 1].iv_proxy : b.iv_proxy;
        const double f_open = b.open, f_close = b.close;

        if (rel > 0 && hw == 0) {
            for (std::size_t j = 0; j < book.size(); ++j) {
                const auto& sl = book.slot(j);
                if (sl.position == 0.0) continue;
                const double intr = (sl.spec.kind == OptionKind::Call)
                    ? std::max(0.0, f_open - sl.spec.strike)
                    : std::max(0.0, sl.spec.strike - f_open);
                cash += sl.position * sl.spec.contract_size * intr;
            }
            init_chain(f_open);
        }

        // 计算当前保证金占用权重 sum(w_i)（每合约多头付权利金 + 空头按 Binance 10% 标的初始保证金 + 永续 10% 保证金）
        double margin_used = std::fabs(futures_pos) * f_open * 0.10;
        for (std::size_t j = 0; j < book.size(); ++j) {
            book.slot(j).spec.tau = tau_open;
            book.slot(j).spec.iv_fallback = iv_open;
            book.slot(j).bbo = Bbo{};
            book.update_contract(j, f_open, 0.0, false);
            const auto& sl = book.slot(j);
            if (sl.position > 0.0) margin_used += sl.position * sl.greeks.price;
            else if (sl.position < 0.0) margin_used += (-sl.position) * (0.10 * f_open + sl.greeks.price);
        }
        const double cur_L = equity > 1.0 ? (margin_used / equity) : fin.L_max;
        if (cur_L > out.max_leverage) out.max_leverage = cur_L;

        // 融资成本敏感定价：当 L > 1 时，开新仓报价需把边际融资成本计入半价差，并达到 L_max 时禁止继续扩仓
        const double carry_spread_add = (cur_L > 1.0)
            ? (f_open * 0.10 * (fin.r_margin_ann / kAnnDays)) : 0.0;
        const bool can_expand = (cur_L < fin.L_max * 0.98);

        SpotVolModel sm{};
        sm.forward = f_open;
        sm.spot_vol_beta = th.spot_vol_beta;

        QuoteEngine qeng{};
        qeng.base_half_spread = f_open * th.base_half_spread_bps / 10'000.0 + carry_spread_add;
        qeng.gamma_risk = th.gamma_risk;
        qeng.vega_risk = th.vega_risk;
        qeng.inventory_skew = th.inventory_skew;
        qeng.max_inventory = 10.0;
        qeng.max_size = th.lot;

        const double max_move_bps = std::max((b.high - f_open) / f_open * 10'000.0,
                                             (f_open - b.low) / f_open * 10'000.0);
        const double bar_ret_bps = (f_close - f_open) / f_open * 10'000.0;
        const bool com_triggered = (th.cancel_on_move_bps > 0.0 && max_move_bps >= th.cancel_on_move_bps);

        auto try_fill = [&](ContractSlot& c, bool hit_ask, double px) {
            const bool reduces = hit_ask ? (c.position > 0.0) : (c.position < 0.0);
            if (!reduces && !can_expand) return;  // 硬杠杆约束 sum(w_i) <= L_max
            const double fee = calc_option_fee(f_open, px, th.lot, fin.opt_maker_index_bps);
            if (hit_ask) {
                c.position -= th.lot;
                cash += th.lot * px - fee;
            } else {
                c.position += th.lot;
                cash -= th.lot * px + fee;
            }
            ++out.fills;
        };

        for (std::size_t j = 0; j < book.size(); ++j) {
            ContractSlot& c = book.slot(j);
            const Quote q = qeng.quote(c.greeks, c.position, sm);
            if (q.bid <= 0.0 || q.ask <= q.bid) continue;

            const double mkt_half = std::max(12.0, f_open * 0.0025);
            const double fill_edge = std::min(1.0, mkt_half / std::max(1.0, q.half_spread));
            const double vol_factor = std::min(1.8, b.volume / 6000.0);
            const double benign_prob = 0.16 * fill_edge * vol_factor;
            const uint64_t h1 = (idx * 1315423911ull ^ (j * 2654435761ull) ^ 0x9e3779b97f4a7c15ull);
            if (!com_triggered && (static_cast<double>(h1 & 0xFFFFu) / 65536.0) < benign_prob) {
                const bool hit_ask = ((h1 >> 16) & 1u) != 0;
                if (hit_ask && q.ask_size > 0.0) try_fill(c, true, q.ask);
                else if (!hit_ask && q.bid_size > 0.0) try_fill(c, false, q.bid);
            }
            if (std::fabs(bar_ret_bps) >= 110.0) {
                const uint64_t h2 = (idx * 2654435761ull ^ (j * 1315423911ull) ^ 0x517cc1b727220a95ull);
                if (!com_triggered || ((h2 % 5u) == 0u)) {
                    const bool toxic_ask = ((bar_ret_bps > 0.0) == (c.spec.kind == OptionKind::Call));
                    if (toxic_ask && q.ask_size > 0.0) try_fill(c, true, q.ask);
                    else if (!toxic_ask && q.bid_size > 0.0) try_fill(c, false, q.bid);
                }
            }
        }

        const double tau_close = std::max(1.0 / (365.0 * 24.0), tau_open - 1.0 / (365.0 * 24.0));
        for (std::size_t j = 0; j < book.size(); ++j) {
            book.slot(j).spec.tau = tau_close;
            book.slot(j).spec.iv_fallback = b.iv_proxy;
            book.update_contract(j, f_close, 0.0, false);
        }
        const PortfolioGreeks port = book.aggregate();
        cash += futures_pos * (f_close - prev_f);
        prev_f = f_close;

        sm.forward = f_close;
        RiskModel rm{};
        rm.risk_aversion = 1.0;
        rm.futures_sigma = std::max(0.25, b.rv_ann);
        const HedgePlan banded = apply_hedge_band(hedge_target(port.total, sm, rm), futures_pos, th.hedge_band);
        if (banded.trade != 0.0) {
            cash -= std::fabs(banded.trade) * f_close * fin.fut_taker_cost_bps / 10'000.0;
            futures_pos = banded.target_futures;
        }

        equity = cash + port.option_mv_usd;

        // 每日结算：严格加上闲置资金收益 max(0, 1 - L_{t-1})*r_idle - 融资成本 max(0, L_{t-1} - 1)*r_margin/365
        if (idx + 1 == end_idx || (rel % 24 == 23)) {
            const double idle_inc = std::max(0.0, 1.0 - prev_day_L) * day_start_eq * (fin.r_idle_ann / kAnnDays);
            const double marg_cost = std::max(0.0, prev_day_L - 1.0) * day_start_eq * (fin.r_margin_ann / kAnnDays);
            cash += idle_inc - marg_cost;
            equity += idle_inc - marg_cost;
            out.idle_income_usd += idle_inc;
            out.margin_cost_usd += marg_cost;

            const double r_net = (day_start_eq > 1.0) ? ((equity - day_start_eq) / day_start_eq) : 0.0;
            out.daily_net_ret.push_back(std::max(-0.99, r_net));
            day_start_eq = std::max(1.0, equity);
            prev_day_L = cur_L;
            sum_L += cur_L;
            ++day_cnt;
        }
    }
    out.avg_leverage = day_cnt > 0 ? (sum_L / day_cnt) : 0.0;
    return out;
}

/// Moving Block Bootstrap（block=7 天，B=400 次）计算 Q_0.9[MDD_b]。
double block_bootstrap_q90_mdd(const std::vector<double>& rets, int B = 400, int blk = 7, uint64_t seed = 2025) {
    const int T = static_cast<int>(rets.size());
    if (T < 10) return 1.0;
    std::mt19937_64 rng(seed);
    std::uniform_int_distribution<int> pick(0, std::max(0, T - blk));
    std::vector<double> mdds;
    mdds.reserve(B);
    for (int b = 0; b < B; ++b) {
        double nav = 1.0, peak = 1.0, max_dd = 0.0;
        int filled = 0;
        while (filled < T) {
            const int s = pick(rng);
            for (int k = 0; k < blk && filled < T; ++k, ++filled) {
                nav *= (1.0 + rets[static_cast<std::size_t>(s + k)]);
                if (nav > peak) peak = nav;
                const double dd = (peak - nav) / std::max(1e-12, peak);
                if (dd > max_dd) max_dd = dd;
            }
        }
        mdds.push_back(max_dd);
    }
    std::sort(mdds.begin(), mdds.end());
    const std::size_t idx90 = std::min(mdds.size() - 1, static_cast<std::size_t>(std::ceil(0.90 * mdds.size())) - 1);
    return mdds[idx90];
}

EvalMetrics evaluate_path(const SimPath& path, int N_trials, double sr_trial_var,
                          const ConstraintSpec& cs) {
    EvalMetrics m{};
    m.max_leverage = path.max_leverage;
    m.avg_leverage = path.avg_leverage;
    m.idle_income_usd = path.idle_income_usd;
    m.margin_cost_usd = path.margin_cost_usd;
    m.fills = path.fills;
    const auto& r = path.daily_net_ret;
    const int T = static_cast<int>(r.size());
    if (T < 10) return m;

    double nav = 1.0, peak = 1.0, mdd = 0.0, mean = 0.0;
    for (double x : r) {
        nav *= (1.0 + x);
        if (nav > peak) peak = nav;
        mdd = std::max(mdd, (peak - nav) / std::max(1e-12, peak));
        mean += x;
    }
    mean /= T;
    m.cagr = std::pow(std::max(1e-12, nav), kAnnDays / T) - 1.0;
    m.mdd_obs = mdd;

    double m2 = 0.0, m3 = 0.0, m4 = 0.0;
    for (double x : r) {
        const double d = x - mean;
        const double d2 = d * d;
        m2 += d2;
        m3 += d2 * d;
        m4 += d2 * d2;
    }
    const double var = m2 / std::max(1, T - 1);
    const double sd = std::sqrt(std::max(1e-18, var));
    m.sigma_ann = sd * std::sqrt(kAnnDays);
    m.sr_daily = mean / sd;
    m.sr_ann = m.sr_daily * std::sqrt(kAnnDays);
    const double m2_pop = m2 / T;
    m.skew = m2_pop > 1e-18 ? (m3 / T) / std::pow(m2_pop, 1.5) : 0.0;
    m.kurt = m2_pop > 1e-18 ? (m4 / T) / (m2_pop * m2_pop) : 3.0;

    // Exact Bailey & Lopez de Prado (2014) DSR
    constexpr double kEulerGamma = 0.5772156649015329;
    double sr_star = 0.0;
    if (N_trials > 1 && sr_trial_var > 0.0) {
        const double e_max_z =
            (1.0 - kEulerGamma) * norm_inv(1.0 - 1.0 / N_trials) +
            kEulerGamma * norm_inv(1.0 - 1.0 / (N_trials * std::exp(1.0)));
        sr_star = std::sqrt(sr_trial_var) * e_max_z;
    }
    const double sr_denom_sq = std::max(
        1e-9, 1.0 - m.skew * m.sr_daily + 0.25 * (m.kurt - 1.0) * m.sr_daily * m.sr_daily);
    const double z_dsr = (m.sr_daily - sr_star) * std::sqrt(static_cast<double>(T - 1)) / std::sqrt(sr_denom_sq);
    m.dsr = norm_cdf(z_dsr);

    m.q90_mdd = block_bootstrap_q90_mdd(r, 400, 7, 2025);
    m.boot_calmar = m.q90_mdd > 1e-9 ? (m.cagr / m.q90_mdd) : 0.0;

    m.feasible =
        (m.sr_ann >= cs.sr0) &&
        (m.dsr >= cs.dsr0) &&
        (m.boot_calmar >= cs.c_min) &&
        (m.q90_mdd <= cs.d_max) &&
        (m.sigma_ann <= cs.sigma_max) &&
        (m.max_leverage <= cs.l_max);
    return m;
}

}  // namespace

int main() {
    std::vector<Bar> bars;
    if (!load_bars("data/btcusdt_1h_2025_2026.csv", bars)) {
        std::fprintf(stderr, "Failed to load data/btcusdt_1h_2025_2026.csv\n");
        return 1;
    }
    std::size_t is_end = 0;
    while (is_end < bars.size() && bars[is_end].ts_ms < kOosStartMs) ++is_end;
    const double beta_is = estimate_is_beta(bars);

    FinanceConfig fin{};
    ConstraintSpec cs{};

    // 1) 构建参数候选空间 Theta（N 个试验），先全量收集日夏普方差用于准确计算 DSR(theta; N, gamma3, gamma4)
    struct Trial {
        Theta th;
        SimPath is_path;
        double raw_sr_daily = 0.0;
    };
    std::vector<Trial> trials;
    for (double sp_bps : {12.0, 18.0, 24.0, 30.0}) {
        for (double gr : {10000.0, 30000.0, 60000.0}) {
            for (double skew : {2.0, 4.0}) {
                for (double com : {60.0, 90.0, 120.0}) {
                    for (double lot : {0.05, 0.10, 0.15}) {
                        Theta th{};
                        th.base_half_spread_bps = sp_bps;
                        th.gamma_risk = gr;
                        th.inventory_skew = skew;
                        th.cancel_on_move_bps = com;
                        th.lot = lot;
                        th.spot_vol_beta = beta_is;
                        SimPath p = simulate_window(bars, 0, is_end, th, fin);
                        const auto& r = p.daily_net_ret;
                        double mu = 0.0;
                        for (double x : r) mu += x;
                        mu /= std::max<std::size_t>(1, r.size());
                        double v = 0.0;
                        for (double x : r) v += (x - mu) * (x - mu);
                        const double sd = std::sqrt(std::max(1e-18, v / std::max<std::size_t>(1, r.size() - 1)));
                        trials.push_back(Trial{th, std::move(p), mu / sd});
                    }
                }
            }
        }
    }

    const int N_trials = static_cast<int>(trials.size());
    double mean_sr = 0.0;
    for (const auto& t : trials) mean_sr += t.raw_sr_daily;
    mean_sr /= N_trials;
    double var_sr = 0.0;
    for (const auto& t : trials) var_sr += (t.raw_sr_daily - mean_sr) * (t.raw_sr_daily - mean_sr);
    var_sr /= std::max(1, N_trials - 1);

    // 2) 在全部 N 组试验中严格筛选满足 4 项约束且最大化 CAGR g_hat(theta) 的最优 theta*
    int best_idx = -1;
    int feasible_cnt = 0;
    EvalMetrics best_is{};
    for (int i = 0; i < N_trials; ++i) {
        const EvalMetrics em = evaluate_path(trials[i].is_path, N_trials, var_sr, cs);
        if (em.feasible) {
            ++feasible_cnt;
            if (best_idx < 0 || em.cagr > best_is.cagr) {
                best_idx = i;
                best_is = em;
            }
        }
    }

    if (best_idx < 0) {
        std::fprintf(stderr, "No feasible parameter set found under constraints!\n");
        return 2;
    }

    const Theta best_th = trials[best_idx].th;

    // 3) 冻结 theta* 在 2026 OOS 验证，并与未约束基线（原参数）对比
    Theta baseline_th{};
    baseline_th.base_half_spread_bps = 12.0;
    baseline_th.gamma_risk = 10000.0;
    baseline_th.inventory_skew = 2.0;
    baseline_th.cancel_on_move_bps = 0.0;
    baseline_th.lot = 0.15;
    baseline_th.spot_vol_beta = 0.0;

    if (is_end == 0 || is_end >= bars.size()) {
        std::fprintf(stderr, "invalid IS/OOS split index %zu for %zu bars\n", is_end, bars.size());
        return 1;
    }
    const auto base_is_m = evaluate_path(simulate_window(bars, 0, is_end, baseline_th, fin), 1, 0.0, cs);
    const auto base_oos_m = evaluate_path(simulate_window(bars, is_end, bars.size(), baseline_th, fin), 1, 0.0, cs);
    const auto opt_oos_m = evaluate_path(simulate_window(bars, is_end, bars.size(), best_th, fin), N_trials, var_sr, cs);

    std::printf("=== 严格约束优化结果（N=%d 组多重试验，通过全部约束=%d 组）===\n", N_trials, feasible_cnt);
    std::printf("最优 theta*: spread=%.0fbps  gamma_risk=%.0f  inv_skew=%.1f  CoM=%.0fbps  lot=%.2f  beta=%.3e\n\n",
                best_th.base_half_spread_bps, best_th.gamma_risk, best_th.inventory_skew,
                best_th.cancel_on_move_bps, best_th.lot, best_th.spot_vol_beta);

    auto show = [](const char* tag, const EvalMetrics& m) {
        std::printf("%-22s | CAGR=%+6.2f%% | SR=%+5.2f | DSR=%.4f (skew=%+.2f kurt=%.2f) | "
                    "ObsMDD=%5.2f%% | Q90_MDD=%5.2f%% | g/Q90=%+6.2f | Vol=%5.2f%% | maxL=%.2f | "
                    "闲资=+$%.0f 融资=-$%.0f | 达标=%s\n",
                    tag, m.cagr * 100.0, m.sr_ann, m.dsr, m.skew, m.kurt,
                    m.mdd_obs * 100.0, m.q90_mdd * 100.0, m.boot_calmar, m.sigma_ann * 100.0,
                    m.max_leverage, m.idle_income_usd, m.margin_cost_usd,
                    m.feasible ? "YES" : "NO");
    };
    show("基线 IS  (2025)", base_is_m);
    show("基线 OOS (2026)", base_oos_m);
    show("最优 IS  (2025)", best_is);
    show("最优 OOS (2026)", opt_oos_m);

    // 写出 JSON 审计报告
    std::ofstream ofs("logs/constrained_opt_audit.json");
    ofs << "{\n"
        << "  \"n_trials\": " << N_trials << ", \"feasible_count\": " << feasible_cnt << ",\n"
        << "  \"best_theta\": {\"base_half_spread_bps\": " << best_th.base_half_spread_bps
        << ", \"gamma_risk\": " << best_th.gamma_risk
        << ", \"inventory_skew\": " << best_th.inventory_skew
        << ", \"cancel_on_move_bps\": " << best_th.cancel_on_move_bps
        << ", \"lot\": " << best_th.lot
        << ", \"spot_vol_beta\": " << best_th.spot_vol_beta << "},\n"
        << "  \"opt_is\": {\"cagr\": " << best_is.cagr << ", \"sr\": " << best_is.sr_ann
        << ", \"dsr\": " << best_is.dsr << ", \"skew\": " << best_is.skew << ", \"kurt\": " << best_is.kurt
        << ", \"q90_mdd\": " << best_is.q90_mdd << ", \"boot_calmar\": " << best_is.boot_calmar
        << ", \"sigma\": " << best_is.sigma_ann << ", \"max_L\": " << best_is.max_leverage
        << ", \"idle_usd\": " << best_is.idle_income_usd << ", \"margin_usd\": " << best_is.margin_cost_usd << "},\n"
        << "  \"opt_oos\": {\"cagr\": " << opt_oos_m.cagr << ", \"sr\": " << opt_oos_m.sr_ann
        << ", \"dsr\": " << opt_oos_m.dsr << ", \"skew\": " << opt_oos_m.skew << ", \"kurt\": " << opt_oos_m.kurt
        << ", \"q90_mdd\": " << opt_oos_m.q90_mdd << ", \"boot_calmar\": " << opt_oos_m.boot_calmar
        << ", \"sigma\": " << opt_oos_m.sigma_ann << ", \"max_L\": " << opt_oos_m.max_leverage
        << ", \"idle_usd\": " << opt_oos_m.idle_income_usd << ", \"margin_usd\": " << opt_oos_m.margin_cost_usd << "}\n"
        << "}\n";
    return 0;
}
