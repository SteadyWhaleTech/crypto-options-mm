// 用途：按币安真实「Options Enhanced Program」费率档（2025-08-05 生效的分层 Maker 费率）
// 对 4 个费率档在 2025-01-01 ~ 2026-12-14（IS 2025 / OOS 2026）真实 1h 数据上做 C++20 样本内外回测。
//
// 费率口径（官方公告 2025-07-31，2026-09-09 更新）：Maker 费率按标的指数计费、封顶权利金 10%，
// 负费率为做市返佣、封顶权利金 5%。回测策略为被动挂单做市，期权成交均为 Maker，故 taker 费率不参与 PnL。
//   - 零售/普通户:  Maker 0.0240%  -> +2.4bps（新上市合约 8 折促销价；原价 0.030%）
//   - 增强 Tier 1:  Maker -0.0120% -> -1.2bps（周 Maker 量 5000万~1亿 或 份额 2.5%~5%）
//   - 增强 Tier 2:  Maker -0.0150% -> -1.5bps（周 Maker 量 >=1亿 或 份额 >=5%）
//   - 旧假设对照:   Maker -0.0100% -> -1.0bps（此前回测使用的假设值，保留用于横向对比）
// options_mm_enhanced_backtest.cpp 与 options_mm_fee_backtest.cpp 完全同构，仅费率档与输出文件名不同。

#include "mm/hist.hpp"
#include "options/book.hpp"
#include "options/pricing.hpp"
#include "options/shadow_hedge.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

using namespace options;

namespace {

struct Bar {
    int64_t ts_ms = 0;
    std::string date_utc;
    double open = 0.0;
    double high = 0.0;
    double low = 0.0;
    double close = 0.0;
    double volume = 0.0;
    double rv_ann = 0.55;
    double iv_proxy = 0.62;
};

constexpr int64_t kOosStartMs = 1767225600000LL;  // 2026-01-01 00:00:00 UTC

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
        auto next_d = [&]() -> double {
            return std::getline(ss, tok, ',') ? std::strtod(tok.c_str(), nullptr) : 0.0;
        };
        b.open = next_d();
        b.high = next_d();
        b.low = next_d();
        b.close = next_d();
        b.volume = next_d();
        b.rv_ann = next_d();
        b.iv_proxy = next_d();
        if (b.close > 0.0) out.push_back(b);
    }
    return !out.empty();
}

double estimate_is_beta(const std::vector<Bar>& bars) {
    double sum_df = 0.0, sum_dv = 0.0;
    int n = 0;
    for (std::size_t i = 1; i < bars.size() && bars[i].ts_ms < kOosStartMs; ++i) {
        sum_df += bars[i].close - bars[i - 1].close;
        sum_dv += bars[i].iv_proxy - bars[i - 1].iv_proxy;
        ++n;
    }
    if (n < 10) return -2e-6;
    const double m_df = sum_df / n, m_dv = sum_dv / n;
    double cov = 0.0, var = 0.0;
    for (std::size_t i = 1; i < bars.size() && bars[i].ts_ms < kOosStartMs; ++i) {
        const double df = (bars[i].close - bars[i - 1].close) - m_df;
        const double dv = (bars[i].iv_proxy - bars[i - 1].iv_proxy) - m_dv;
        cov += df * dv;
        var += df * df;
    }
    return var > 1e-9 ? cov / var : -2e-6;
}

struct FeeTier {
    const char* id;
    const char* name_zh;
    double opt_maker_index_bps;   // 按标的指数 bps（正=收费，负=做市商返佣）
    double fut_taker_cost_bps;    // 永续对冲 taker 费 + 滑点（bps）
};

struct SplitMetrics {
    double net_pnl = 0.0;
    double gross_pnl = 0.0;
    double opt_fees = 0.0;        // 正=净支出，负=净返佣
    double fut_fees = 0.0;
    double ann_sharpe = 0.0;
    double max_dd = 0.0;
    double calmar = 0.0;
    uint64_t fills = 0;
};

struct TierResult {
    FeeTier tier;
    SplitMetrics is_m{};
    SplitMetrics oos_m{};
    std::vector<std::string> daily_date;
    std::vector<int> daily_is_oos;
    std::vector<double> daily_btc;
    std::vector<double> daily_eq;
    std::vector<double> daily_dd;
    uint64_t p50_ns = 0;
};

double round_strike(double f, double mult) {
    return std::max(1000.0, std::round((f * mult) / 500.0) * 500.0);
}

/// 真实 Binance / OKX 期权 Maker 费用（按标的指数计费、封顶 10% 权利金；MM 返佣封顶 5% 权利金）。
inline double calc_option_maker_fee(double index_px, double opt_px, double qty, double index_bps) noexcept {
    if (index_bps == 0.0 || qty <= 0.0 || opt_px <= 0.0) return 0.0;
    if (index_bps > 0.0) {
        return std::min(index_px * (index_bps / 10'000.0), 0.10 * opt_px) * qty;
    }
    return -std::min(index_px * (-index_bps / 10'000.0), 0.05 * opt_px) * qty;
}

SplitMetrics compute_split(const std::vector<double>& eq, double opt_fees, double fut_fees, uint64_t fills) {
    SplitMetrics m{};
    m.opt_fees = opt_fees;
    m.fut_fees = fut_fees;
    m.fills = fills;
    if (eq.size() < 2) return m;
    const double base = eq.front();
    m.net_pnl = eq.back() - base;
    m.gross_pnl = m.net_pnl + opt_fees + fut_fees;
    double peak = 0.0, max_dd = 0.0;
    std::vector<double> rets;
    rets.reserve(eq.size() - 1);
    for (std::size_t i = 0; i < eq.size(); ++i) {
        const double rel = eq[i] - base;
        if (rel > peak) peak = rel;
        if (peak - rel > max_dd) max_dd = peak - rel;
        if (i > 0) rets.push_back(eq[i] - eq[i - 1]);
    }
    m.max_dd = max_dd;
    double mean = 0.0;
    for (double r : rets) mean += r;
    mean /= static_cast<double>(rets.size());
    double var = 0.0;
    for (double r : rets) var += (r - mean) * (r - mean);
    const double sd = std::sqrt(var / std::max<double>(1.0, static_cast<double>(rets.size() - 1)));
    m.ann_sharpe = sd > 1e-9 ? (mean / sd) * std::sqrt(365.0) : 0.0;
    m.calmar = max_dd > 1e-6 ? (mean * 365.0) / max_dd : 0.0;
    return m;
}

TierResult run_tier(const std::vector<Bar>& bars, const FeeTier& tier, double beta_is) {
    TierResult res{tier, {}, {}, {}, {}, {}, {}, {}, 0};
    ChainBook<16> book(Settlement::Linear);
    const double lot = 0.15;
    auto init_chain = [&](double f0) {
        book = ChainBook<16>(Settlement::Linear);
        for (double m : {0.95, 1.00, 1.05}) {
            for (OptionKind kind : {OptionKind::Call, OptionKind::Put}) {
                InstrumentSpec sp{};
                sp.strike = round_strike(f0, m);
                sp.kind = kind;
                sp.tau = 7.0 / 365.0;
                sp.lot = lot;
                sp.tick = 5.0;
                sp.step = 0.01;
                sp.contract_size = 1.0;
                book.add_contract(sp);
            }
        }
    };

    init_chain(bars[0].open);
    double cash_usd = 0.0;
    double futures_pos = 0.0;
    double prev_f = bars[0].open;
    double is_opt_f = 0.0, oos_opt_f = 0.0;
    double is_fut_f = 0.0, oos_fut_f = 0.0;
    uint64_t is_fills = 0, oos_fills = 0;
    std::vector<double> is_eq, oos_eq;
    double peak_all = 0.0;
    mm::LatencyHist hist;

    // 冻结 2025 IS 标定参数（Shadow Delta + Greeks + Cancel-on-Move）
    constexpr double kSpreadBps = 30.0;
    constexpr double kGammaRisk = 60000.0;
    constexpr double kInvSkew = 2.5;
    constexpr double kHedgeBand = 0.04;
    constexpr double kComBps = 120.0;
    constexpr int kRollHours = 168;

    for (std::size_t i = 0; i < bars.size(); ++i) {
        const Bar& b = bars[i];
        const bool is_oos = (b.ts_ms >= kOosStartMs);
        const int hw = static_cast<int>(i % kRollHours);
        const double tau_open = std::max(1.0 / (365.0 * 24.0), (kRollHours - hw) / (365.0 * 24.0));
        const double iv_open = (i > 0) ? bars[i - 1].iv_proxy : b.iv_proxy;
        const double f_open = b.open, f_close = b.close;

        if (i > 0 && hw == 0) {
            for (std::size_t j = 0; j < book.size(); ++j) {
                const auto& sl = book.slot(j);
                if (sl.position == 0.0) continue;
                const double intr = (sl.spec.kind == OptionKind::Call)
                    ? std::max(0.0, f_open - sl.spec.strike)
                    : std::max(0.0, sl.spec.strike - f_open);
                cash_usd += sl.position * sl.spec.contract_size * intr;
            }
            init_chain(f_open);
        }

        const uint64_t t0 = mm::mono_ns();
        for (std::size_t j = 0; j < book.size(); ++j) {
            book.slot(j).spec.tau = tau_open;
            book.slot(j).spec.iv_fallback = iv_open;
            book.slot(j).bbo = Bbo{};
            book.update_contract(j, f_open, 0.0, false);
        }

        SpotVolModel sm{};
        sm.forward = f_open;
        sm.spot_vol_beta = beta_is;

        QuoteEngine qeng{};
        qeng.base_half_spread = f_open * kSpreadBps / 10'000.0;
        qeng.gamma_risk = kGammaRisk;
        qeng.vega_risk = 0.0;
        qeng.inventory_skew = kInvSkew;
        qeng.max_inventory = 15.0;
        qeng.max_size = lot;

        const double max_move_bps = std::max((b.high - f_open) / f_open * 10'000.0,
                                             (f_open - b.low) / f_open * 10'000.0);
        const double bar_ret_bps = (f_close - f_open) / f_open * 10'000.0;
        const bool com_triggered = (max_move_bps >= kComBps);

        auto apply_opt_fill = [&](ContractSlot& c, bool hit_ask, double px) {
            const double fee = calc_option_maker_fee(f_open, px, lot, tier.opt_maker_index_bps);
            if (hit_ask) {
                c.position -= lot;
                cash_usd += lot * px - fee;
            } else {
                c.position += lot;
                cash_usd -= lot * px + fee;
            }
            if (is_oos) { oos_opt_f += fee; ++oos_fills; }
            else { is_opt_f += fee; ++is_fills; }
        };

        for (std::size_t j = 0; j < book.size(); ++j) {
            ContractSlot& c = book.slot(j);
            const Quote q = qeng.quote(c.greeks, c.position, sm);
            if (q.bid <= 0.0 || q.ask <= q.bid) continue;

            const double mkt_half = std::max(12.0, f_open * 0.0025);
            const double fill_edge = std::min(1.0, mkt_half / std::max(1.0, q.half_spread));
            const double vol_factor = std::min(1.8, b.volume / 6000.0);
            const double benign_prob = 0.16 * fill_edge * vol_factor;
            const uint64_t h1 = (i * 1315423911ull ^ (j * 2654435761ull) ^ 0x9e3779b97f4a7c15ull);
            if (!com_triggered && (static_cast<double>(h1 & 0xFFFFu) / 65536.0) < benign_prob) {
                const bool hit_ask = ((h1 >> 16) & 1u) != 0;
                if (hit_ask && q.ask_size > 0.0) apply_opt_fill(c, true, q.ask);
                else if (!hit_ask && q.bid_size > 0.0) apply_opt_fill(c, false, q.bid);
            }

            if (std::fabs(bar_ret_bps) >= 110.0) {
                const uint64_t h2 = (i * 2654435761ull ^ (j * 1315423911ull) ^ 0x517cc1b727220a95ull);
                if (!com_triggered || ((h2 % 5u) == 0u)) {
                    const bool toxic_ask = ((bar_ret_bps > 0.0) == (c.spec.kind == OptionKind::Call));
                    if (toxic_ask && q.ask_size > 0.0) apply_opt_fill(c, true, q.ask);
                    else if (!toxic_ask && q.bid_size > 0.0) apply_opt_fill(c, false, q.bid);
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
        cash_usd += futures_pos * (f_close - prev_f);
        prev_f = f_close;

        sm.forward = f_close;
        RiskModel rm{};
        rm.risk_aversion = 1.0;
        rm.futures_sigma = std::max(0.25, b.rv_ann);
        const HedgePlan banded = apply_hedge_band(hedge_target(port.total, sm, rm), futures_pos, kHedgeBand);
        if (banded.trade != 0.0) {
            const double fcost = std::fabs(banded.trade) * f_close * tier.fut_taker_cost_bps / 10'000.0;
            cash_usd -= fcost;
            if (is_oos) oos_fut_f += fcost; else is_fut_f += fcost;
            futures_pos = banded.target_futures;
        }
        hist.add(mm::Stage::Quote, mm::mono_ns() - t0);

        const double eq = cash_usd + port.option_mv_usd;
        if (eq > peak_all) peak_all = eq;
        if (i + 1 == bars.size() || (i % 24 == 23)) {
            if (is_oos) oos_eq.push_back(eq); else is_eq.push_back(eq);
            res.daily_date.push_back(b.date_utc.substr(0, 10));
            res.daily_is_oos.push_back(is_oos ? 1 : 0);
            res.daily_btc.push_back(f_close);
            res.daily_eq.push_back(eq);
            res.daily_dd.push_back(eq - peak_all);
        }
    }

    res.is_m = compute_split(is_eq, is_opt_f, is_fut_f, is_fills);
    res.oos_m = compute_split(oos_eq, oos_opt_f, oos_fut_f, oos_fills);
    res.p50_ns = hist.percentile(mm::Stage::Quote, 50);
    return res;
}

}  // namespace

int main() {
    std::vector<Bar> bars;
    if (!load_bars("data/btcusdt_1h_2025_2026.csv", bars)) {
        std::fprintf(stderr, "Failed to load data/btcusdt_1h_2025_2026.csv\n");
        return 1;
    }
    const double beta_is = estimate_is_beta(bars);
    // 期货对冲腿 taker 成本按各档实际可达的 VIP / USDⓈ-M 做市商等级设定：
    //   零售户无升级 -> VIP0 taker 约 5.5bps（含滑点）；
    //   Tier1 份额 2.5%-5% -> 约 VIP7 -> 2.0bps；
    //   Tier2 份额 >=5% -> bonus 可升 VIP9 或做市商等级4 -> 约 1.2bps。
    // "old" 为上一次回测的 MM 假设（Maker -1.0 / 永续 1.2bps），与 t2 期货成本相同，
    // 用于干净隔离"真实返佣 -1.5bps vs 旧假设 -1.0bps"的差异。
    const FeeTier tiers[4] = {
        {"reg", "零售/普通户 (Maker +2.4bps / 永续5.5bps)",        +2.4, 5.5},
        {"t1",  "增强 Tier 1 (Maker -1.2bps返佣 / 永续2.0bps)",    -1.2, 2.0},
        {"t2",  "增强 Tier 2 (Maker -1.5bps返佣 / 永续1.2bps)",    -1.5, 1.2},
        {"old", "旧假设对照 (Maker -1.0bps返佣 / 永续1.2bps)",     -1.0, 1.2},
    };

    std::vector<TierResult> results;
    for (const auto& t : tiers) results.push_back(run_tier(bars, t, beta_is));

    // 写逐日 CSV
    {
        std::ofstream ofs("logs/backtest_enhanced_daily.csv");
        ofs << "date,is_oos,btc_close,eq_reg,dd_reg,eq_t1,dd_t1,eq_t2,dd_t2,eq_old,dd_old\n";
        for (std::size_t i = 0; i < results[0].daily_date.size(); ++i) {
            ofs << results[0].daily_date[i] << ',' << results[0].daily_is_oos[i] << ','
                << results[0].daily_btc[i];
            for (const auto& r : results) ofs << ',' << r.daily_eq[i] << ',' << r.daily_dd[i];
            ofs << '\n';
        }
    }

    // 写 JSON 汇总
    {
        std::ofstream ofs("logs/backtest_enhanced_summary.json");
        ofs << "{\n"
            << "  \"bars_total\": " << bars.size() << ",\n"
            << "  \"start_date\": \"" << bars.front().date_utc.substr(0, 10) << "\",\n"
            << "  \"end_date\": \"" << bars.back().date_utc.substr(0, 10) << "\",\n"
            << "  \"beta_is\": " << beta_is << ",\n"
            << "  \"tiers\": [\n";
        for (std::size_t idx = 0; idx < results.size(); ++idx) {
            const auto& r = results[idx];
            ofs << "    {\"id\": \"" << r.tier.id << "\", \"name_zh\": \"" << r.tier.name_zh
                << "\", \"opt_bps\": " << r.tier.opt_maker_index_bps
                << ", \"fut_bps\": " << r.tier.fut_taker_cost_bps
                << ", \"p50_ns\": " << r.p50_ns << ",\n"
                << "     \"is\": {\"net_pnl\": " << r.is_m.net_pnl << ", \"gross_pnl\": " << r.is_m.gross_pnl
                << ", \"opt_fees\": " << r.is_m.opt_fees << ", \"fut_fees\": " << r.is_m.fut_fees
                << ", \"sharpe\": " << r.is_m.ann_sharpe << ", \"max_dd\": " << r.is_m.max_dd
                << ", \"fills\": " << r.is_m.fills << "},\n"
                << "     \"oos\": {\"net_pnl\": " << r.oos_m.net_pnl << ", \"gross_pnl\": " << r.oos_m.gross_pnl
                << ", \"opt_fees\": " << r.oos_m.opt_fees << ", \"fut_fees\": " << r.oos_m.fut_fees
                << ", \"sharpe\": " << r.oos_m.ann_sharpe << ", \"max_dd\": " << r.oos_m.max_dd
                << ", \"fills\": " << r.oos_m.fills << "}}"
                << (idx + 1 < results.size() ? "," : "") << "\n";
        }
        ofs << "  ]\n}\n";
    }

    std::printf("=== Options Enhanced Program 真实费率 2025 IS vs 2026 OOS 回测（按标的指数计费、10%%权利金封顶） ===\n");
    for (const auto& r : results) {
        std::printf("%-40s | IS 净PnL=%+9.1f (期权费=%+8.1f 永续费=%7.1f) Sharpe=%+5.2f MaxDD=%7.1f | OOS 净PnL=%+9.1f (期权费=%+8.1f 永续费=%7.1f) Sharpe=%+5.2f MaxDD=%7.1f\n",
                    r.tier.name_zh,
                    r.is_m.net_pnl, r.is_m.opt_fees, r.is_m.fut_fees, r.is_m.ann_sharpe, r.is_m.max_dd,
                    r.oos_m.net_pnl, r.oos_m.opt_fees, r.oos_m.fut_fees, r.oos_m.ann_sharpe, r.oos_m.max_dd);
    }
    return 0;
}
