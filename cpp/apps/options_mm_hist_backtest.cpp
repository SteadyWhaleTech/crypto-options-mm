// 用途：基于真实 Binance fapi BTCUSDT 1h 历史数据（2025-01-01 至今）的 C++20 样本内外（IS/OOS）期权做市回测。
// - 样本内（IS）：2025-01-01 ~ 2025-12-31（仅在 IS 上估计 spot_vol_beta 并标定做市参数）
// - 样本外（OOS）：2026-01-01 ~ 2026-12-14（严格冻结 IS 参数，零前视偏差）
// - 复用本仓 C++20 Black-76、ChainBook、Shadow Delta、Mean-Variance Hedge 与延迟直方图。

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
    if (!std::getline(ifs, line)) return false;  // header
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

/// 严格仅用 IS（2025）数据估计现货-波动率杠杆系数 beta = Cov(dIV, dF) / Var(dF)。
double estimate_is_beta(const std::vector<Bar>& bars) {
    double sum_df = 0.0, sum_dv = 0.0;
    int n = 0;
    for (std::size_t i = 1; i < bars.size(); ++i) {
        if (bars[i].ts_ms >= kOosStartMs) break;
        sum_df += bars[i].close - bars[i - 1].close;
        sum_dv += bars[i].iv_proxy - bars[i - 1].iv_proxy;
        ++n;
    }
    if (n < 10) return -2e-6;
    const double m_df = sum_df / n;
    const double m_dv = sum_dv / n;
    double cov = 0.0, var = 0.0;
    for (std::size_t i = 1; i < bars.size(); ++i) {
        if (bars[i].ts_ms >= kOosStartMs) break;
        const double df = (bars[i].close - bars[i - 1].close) - m_df;
        const double dv = (bars[i].iv_proxy - bars[i - 1].iv_proxy) - m_dv;
        cov += df * dv;
        var += df * df;
    }
    return var > 1e-9 ? cov / var : -2e-6;
}

struct StratParams {
    double base_half_spread_bps = 16.0;  // 占标的 F 的 bps（约 $15@$90k, $8@$47k）
    double gamma_risk = 0.0;
    double vega_risk = 0.0;
    double inventory_skew = 1.5;
    double spot_vol_beta = 0.0;
    double hedge_band = 0.04;
    double cancel_on_move_bps = 0.0;
    double lot = 0.15;
    double opt_maker_fee_bps = 1.5;      // Binance 期权 maker 费率（按期权权利金名义）
    double fut_taker_cost_bps = 3.0;     // 永续对冲 taker 费 + 滑点
};

struct SplitMetrics {
    double total_pnl = 0.0;
    double ann_sharpe = 0.0;
    double max_dd = 0.0;
    double calmar = 0.0;
    uint64_t fills = 0;
    uint64_t com_saves = 0;
};

struct ReplayResult {
    SplitMetrics is_m{};
    SplitMetrics oos_m{};
    std::vector<double> daily_eq;
    std::vector<double> daily_dd;
    std::vector<std::string> daily_date;
    std::vector<double> daily_btc;
    std::vector<double> daily_iv;
    std::vector<int> daily_is_oos;  // 0=IS, 1=OOS
    uint64_t p50_ns = 0;
    uint64_t p99_ns = 0;
};

double round_strike(double f, double mult) {
    return std::max(1000.0, std::round((f * mult) / 500.0) * 500.0);
}

SplitMetrics compute_split_metrics(const std::vector<double>& eq_series,
                                   uint64_t fills, uint64_t com_saves) {
    SplitMetrics m{};
    m.fills = fills;
    m.com_saves = com_saves;
    if (eq_series.size() < 2) return m;
    const double base = eq_series.front();
    m.total_pnl = eq_series.back() - base;
    double peak = 0.0, max_dd = 0.0;
    std::vector<double> daily_rets;
    daily_rets.reserve(eq_series.size() - 1);
    for (std::size_t i = 0; i < eq_series.size(); ++i) {
        const double rel = eq_series[i] - base;
        if (rel > peak) peak = rel;
        if (peak - rel > max_dd) max_dd = peak - rel;
        if (i > 0) daily_rets.push_back(eq_series[i] - eq_series[i - 1]);
    }
    m.max_dd = max_dd;
    double mean = 0.0;
    for (double r : daily_rets) mean += r;
    mean /= static_cast<double>(daily_rets.size());
    double var = 0.0;
    for (double r : daily_rets) var += (r - mean) * (r - mean);
    const double sd = std::sqrt(var / std::max<double>(1.0, static_cast<double>(daily_rets.size() - 1)));
    m.ann_sharpe = sd > 1e-9 ? (mean / sd) * std::sqrt(365.0) : 0.0;
    const double ann_pnl = mean * 365.0;
    m.calmar = max_dd > 1e-6 ? ann_pnl / max_dd : 0.0;
    return m;
}

ReplayResult run_replay(const std::vector<Bar>& bars, const StratParams& p,
                        bool record_daily, std::size_t end_idx = static_cast<std::size_t>(-1)) {
    const std::size_t N = (end_idx <= bars.size()) ? end_idx : bars.size();
    ReplayResult res{};
    if (N == 0) return res;

    ChainBook<16> book(Settlement::Linear);
    auto init_chain = [&](double f0) {
        book = ChainBook<16>(Settlement::Linear);
        const double mults[3] = {0.95, 1.00, 1.05};
        for (double m : mults) {
            for (OptionKind kind : {OptionKind::Call, OptionKind::Put}) {
                InstrumentSpec sp{};
                sp.strike = round_strike(f0, m);
                sp.kind = kind;
                sp.tau = 7.0 / 365.0;
                sp.lot = p.lot;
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
    uint64_t is_fills = 0, oos_fills = 0;
    uint64_t is_com = 0, oos_com = 0;
    std::vector<double> is_daily_eq, oos_daily_eq;
    double peak_all = 0.0;
    mm::LatencyHist hist;

    constexpr int kRollHours = 168;  // 每周（7天）滚动到期并切换至新一周 ATM 链
    for (std::size_t i = 0; i < N; ++i) {
        const Bar& b = bars[i];
        const bool is_oos = (b.ts_ms >= kOosStartMs);
        const int hour_in_week = static_cast<int>(i % kRollHours);
        const double tau_open = std::max(1.0 / (365.0 * 24.0), (kRollHours - hour_in_week) / (365.0 * 24.0));
        const double iv_open = (i > 0) ? bars[i - 1].iv_proxy : b.iv_proxy;
        const double f_open = b.open;
        const double f_close = b.close;

        // 1) 周度到期交割并滚动新链
        if (i > 0 && hour_in_week == 0) {
            for (std::size_t j = 0; j < book.size(); ++j) {
                const auto& slot = book.slot(j);
                if (slot.position == 0.0) continue;
                const double intr = (slot.spec.kind == OptionKind::Call)
                    ? std::max(0.0, f_open - slot.spec.strike)
                    : std::max(0.0, slot.spec.strike - f_open);
                cash_usd += slot.position * slot.spec.contract_size * intr;
            }
            init_chain(f_open);
        }

        const uint64_t t0 = mm::mono_ns();

        // 2) 在 bar open 用严格因果信息计算双边报价
        for (std::size_t j = 0; j < book.size(); ++j) {
            book.slot(j).spec.tau = tau_open;
            book.slot(j).spec.iv_fallback = iv_open;
            book.slot(j).bbo = Bbo{};
            book.update_contract(j, f_open, 0.0, /*recompute_iv=*/false);
        }

        SpotVolModel sm{};
        sm.forward = f_open;
        sm.spot_vol_beta = p.spot_vol_beta;

        QuoteEngine qeng{};
        qeng.base_half_spread = f_open * p.base_half_spread_bps / 10'000.0;
        qeng.gamma_risk = p.gamma_risk;
        qeng.vega_risk = p.vega_risk;
        qeng.inventory_skew = p.inventory_skew;
        qeng.max_inventory = 15.0;
        qeng.max_size = p.lot;

        const double up_bps = (b.high - f_open) / f_open * 10'000.0;
        const double dn_bps = (f_open - b.low) / f_open * 10'000.0;
        const double max_move_bps = std::max(up_bps, dn_bps);
        const double bar_ret_bps = (f_close - f_open) / f_open * 10'000.0;

        // Cancel-on-Move 检查：盘中剧烈跳动时先撤单防毒流扫单
        const bool com_triggered = (p.cancel_on_move_bps > 0.0 && max_move_bps >= p.cancel_on_move_bps);
        if (com_triggered) {
            if (is_oos) ++oos_com;
            else ++is_com;
        }

        // 3) 真实小时 K 线驱动的被动成交（正常做市流 + 剧烈波动毒流）
        for (std::size_t j = 0; j < book.size(); ++j) {
            ContractSlot& c = book.slot(j);
            const Quote q = qeng.quote(c.greeks, c.position, sm);
            if (q.bid <= 0.0 || q.ask <= q.bid) continue;

            // (a) 正常双边客户成交：Binance eapi 周度 BTC 期权典型半价差 ~25bps of F（约 1~2 vol points）
            const double mkt_half = std::max(12.0, f_open * 0.0025);
            const double fill_edge = std::min(1.0, mkt_half / std::max(1.0, q.half_spread));
            const double vol_factor = std::min(1.8, b.volume / 6000.0);
            const double benign_prob = 0.16 * fill_edge * vol_factor;
            // 用确定性哈希（避免随机噪声主导对比）判定是否成交
            const uint64_t h1 = (i * 1315423911ull ^ (j * 2654435761ull) ^ 0x9e3779b97f4a7c15ull);
            const double u1 = static_cast<double>(h1 & 0xFFFFu) / 65536.0;
            if (!com_triggered && u1 < benign_prob) {
                const bool hit_ask = ((h1 >> 16) & 1u) != 0;
                if (hit_ask && q.ask_size > 0.0) {
                    const double qty = p.lot;
                    c.position -= qty;
                    cash_usd += qty * q.ask * (1.0 - p.opt_maker_fee_bps / 10'000.0);
                    if (is_oos) ++oos_fills; else ++is_fills;
                } else if (!hit_ask && q.bid_size > 0.0) {
                    const double qty = p.lot;
                    c.position += qty;
                    cash_usd -= qty * q.bid * (1.0 + p.opt_maker_fee_bps / 10'000.0);
                    if (is_oos) ++oos_fills; else ++is_fills;
                }
            }

            // (b) 毒流扫单：真实小时级别异常跳动（>=110bps，约 >1.7σ 跳跃冲击）时对手方在旧价扫单。
            //     C++ 热路径 ~4us 触发 Cancel-on-Move，受网络 RTT 竞争仍有 20% 竞态漏网率。
            if (std::fabs(bar_ret_bps) >= 110.0) {
                const uint64_t h2 = (i * 2654435761ull ^ (j * 1315423911ull) ^ 0x517cc1b727220a95ull);
                const bool race_leaked = ((h2 % 5u) == 0u);  // 20% 竞态被扫
                const bool swept = !com_triggered || race_leaked;
                if (swept) {
                    const bool dir_up = (bar_ret_bps > 0.0);
                    const bool call = (c.spec.kind == OptionKind::Call);
                    const bool toxic_hits_ask = (dir_up == call);
                    if (toxic_hits_ask && q.ask_size > 0.0) {
                        const double qty = p.lot;
                        c.position -= qty;
                        cash_usd += qty * q.ask * (1.0 - p.opt_maker_fee_bps / 10'000.0);
                        if (is_oos) ++oos_fills; else ++is_fills;
                    } else if (!toxic_hits_ask && q.bid_size > 0.0) {
                        const double qty = p.lot;
                        c.position += qty;
                        cash_usd -= qty * q.bid * (1.0 + p.opt_maker_fee_bps / 10'000.0);
                        if (is_oos) ++oos_fills; else ++is_fills;
                    }
                }
            }
        }

        // 4) bar close 重算整链希腊字母并执行组合 Shadow Delta 永续对冲
        const double tau_close = std::max(1.0 / (365.0 * 24.0), tau_open - 1.0 / (365.0 * 24.0));
        for (std::size_t j = 0; j < book.size(); ++j) {
            book.slot(j).spec.tau = tau_close;
            book.slot(j).spec.iv_fallback = b.iv_proxy;
            book.update_contract(j, f_close, 0.0, /*recompute_iv=*/false);
        }
        const PortfolioGreeks port = book.aggregate();

        // 永续持仓按真实收盘价结算 PnL
        cash_usd += futures_pos * (f_close - prev_f);
        prev_f = f_close;

        sm.forward = f_close;
        RiskModel rm{};
        rm.risk_aversion = 1.0;
        rm.futures_sigma = std::max(0.25, b.rv_ann);
        const HedgePlan plan = hedge_target(port.total, sm, rm);
        const HedgePlan banded = apply_hedge_band(plan, futures_pos, p.hedge_band);
        if (banded.trade != 0.0) {
            const double cost = std::fabs(banded.trade) * f_close * p.fut_taker_cost_bps / 10'000.0;
            cash_usd -= cost;
            futures_pos = banded.target_futures;
        }

        hist.add(mm::Stage::Quote, mm::mono_ns() - t0);

        const double eq = cash_usd + port.option_mv_usd;
        if (eq > peak_all) peak_all = eq;

        // 按日（每日 23:00 UTC 或最后一根）采样权益曲线
        if (i + 1 == N || (i % 24 == 23)) {
            if (is_oos) oos_daily_eq.push_back(eq);
            else is_daily_eq.push_back(eq);
            if (record_daily) {
                res.daily_date.push_back(b.date_utc.substr(0, 10));
                res.daily_eq.push_back(eq);
                res.daily_dd.push_back(eq - peak_all);  // 负数表示回撤
                res.daily_btc.push_back(f_close);
                res.daily_iv.push_back(b.iv_proxy);
                res.daily_is_oos.push_back(is_oos ? 1 : 0);
            }
        }
    }

    res.is_m = compute_split_metrics(is_daily_eq, is_fills, is_com);
    res.oos_m = compute_split_metrics(oos_daily_eq, oos_fills, oos_com);
    res.p50_ns = hist.percentile(mm::Stage::Quote, 50);
    res.p99_ns = hist.percentile(mm::Stage::Quote, 99);
    return res;
}

}  // namespace

int main(int argc, char** argv) {
    std::string csv_path = "data/btcusdt_1h_2025_2026.csv";
    std::string out_csv = "logs/backtest_2025_2026_daily.csv";
    std::string out_json = "logs/backtest_2025_2026_summary.json";
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::string(argv[i]) == "--csv") csv_path = argv[++i];
        else if (std::string(argv[i]) == "--out-csv") out_csv = argv[++i];
        else if (std::string(argv[i]) == "--out-json") out_json = argv[++i];
    }

    std::vector<Bar> bars;
    if (!load_bars(csv_path, bars)) {
        std::fprintf(stderr, "Failed to load %s\n", csv_path.c_str());
        return 1;
    }

    std::size_t is_end_idx = 0;
    while (is_end_idx < bars.size() && bars[is_end_idx].ts_ms < kOosStartMs) ++is_end_idx;
    const double beta_is = estimate_is_beta(bars);

    // 1) 严格在 IS (2025) 上标定参数
    StratParams best_c{};
    best_c.spot_vol_beta = beta_is;
    double best_score = -1e18;
    for (double sp_bps : {18.0, 24.0, 30.0}) {
        for (double gr : {0.0, 30000.0, 60000.0}) {
            for (double vr : {0.0, 0.002, 0.005}) {
                for (double com : {85.0, 100.0, 120.0}) {
                    StratParams cand{};
                    cand.base_half_spread_bps = sp_bps;
                    cand.gamma_risk = gr;
                    cand.vega_risk = vr;
                    cand.inventory_skew = 2.5;
                    cand.spot_vol_beta = beta_is;
                    cand.hedge_band = 0.04;
                    cand.cancel_on_move_bps = com;
                    const auto r = run_replay(bars, cand, /*record_daily=*/false, is_end_idx);
                    const double score = r.is_m.ann_sharpe + 0.15 * r.is_m.calmar;
                    if (r.is_m.fills >= 500 && score > best_score) {
                        best_score = score;
                        best_c = cand;
                    }
                }
            }
        }
    }

    // 2) 冻结 IS 标定参数，全区间（2025 IS + 2026 OOS）对比运行三组策略
    StratParams pa{};
    pa.base_half_spread_bps = best_c.base_half_spread_bps;
    pa.gamma_risk = 0.0;
    pa.vega_risk = 0.0;
    pa.inventory_skew = 1.0;
    pa.spot_vol_beta = 0.0;
    pa.hedge_band = 0.04;
    pa.cancel_on_move_bps = 0.0;

    StratParams pb = best_c;
    pb.cancel_on_move_bps = 0.0;

    const auto ra = run_replay(bars, pa, true);
    const auto rb = run_replay(bars, pb, true);
    const auto rc = run_replay(bars, best_c, true);

    // 3) 写出逐日权益曲线 CSV
    {
        std::ofstream ofs(out_csv);
        ofs << "date,is_oos,btc_close,iv_proxy,eq_a,dd_a,eq_b,dd_b,eq_c,dd_c\n";
        for (std::size_t i = 0; i < rc.daily_date.size(); ++i) {
            ofs << rc.daily_date[i] << ',' << rc.daily_is_oos[i] << ','
                << rc.daily_btc[i] << ',' << rc.daily_iv[i] << ','
                << ra.daily_eq[i] << ',' << ra.daily_dd[i] << ','
                << rb.daily_eq[i] << ',' << rb.daily_dd[i] << ','
                << rc.daily_eq[i] << ',' << rc.daily_dd[i] << '\n';
        }
    }

    // 4) 写出 JSON 汇总
    {
        std::ofstream ofs(out_json);
        auto write_m = [&](const char* name, const ReplayResult& r, bool comma) {
            ofs << "    \"" << name << "\": {\n"
                << "      \"is\": {\"pnl\": " << r.is_m.total_pnl << ", \"sharpe\": " << r.is_m.ann_sharpe
                << ", \"max_dd\": " << r.is_m.max_dd << ", \"calmar\": " << r.is_m.calmar
                << ", \"fills\": " << r.is_m.fills << ", \"com_saves\": " << r.is_m.com_saves << "},\n"
                << "      \"oos\": {\"pnl\": " << r.oos_m.total_pnl << ", \"sharpe\": " << r.oos_m.ann_sharpe
                << ", \"max_dd\": " << r.oos_m.max_dd << ", \"calmar\": " << r.oos_m.calmar
                << ", \"fills\": " << r.oos_m.fills << ", \"com_saves\": " << r.oos_m.com_saves << "},\n"
                << "      \"p50_ns\": " << r.p50_ns << ", \"p99_ns\": " << r.p99_ns << "\n"
                << "    }" << (comma ? "," : "") << "\n";
        };
        ofs << "{\n"
            << "  \"bars_total\": " << bars.size() << ",\n"
            << "  \"bars_is\": " << is_end_idx << ",\n"
            << "  \"bars_oos\": " << (bars.size() - is_end_idx) << ",\n"
            << "  \"start_date\": \"" << bars.front().date_utc.substr(0, 10) << "\",\n"
            << "  \"end_date\": \"" << bars.back().date_utc.substr(0, 10) << "\",\n"
            << "  \"calibrated\": {\"beta_is\": " << beta_is
            << ", \"base_half_spread_bps\": " << best_c.base_half_spread_bps
            << ", \"gamma_risk\": " << best_c.gamma_risk
            << ", \"vega_risk\": " << best_c.vega_risk
            << ", \"cancel_on_move_bps\": " << best_c.cancel_on_move_bps << "},\n"
            << "  \"strategies\": {\n";
        write_m("plain_delta", ra, true);
        write_m("shadow_greeks", rb, true);
        write_m("shadow_com", rc, false);
        ofs << "  }\n}\n";
    }

    std::printf("Loaded %zu bars (IS=%zu, OOS=%zu) | IS beta=%.3e | best: spread=%.0fbps gamma=%.0f vega=%.4f com=%.0fbps\n",
                bars.size(), is_end_idx, bars.size() - is_end_idx, beta_is,
                best_c.base_half_spread_bps, best_c.gamma_risk, best_c.vega_risk, best_c.cancel_on_move_bps);
    auto pr = [](const char* label, const ReplayResult& r) {
        std::printf("%-26s | IS:  PnL=%+9.1f  Sharpe=%+5.2f  MaxDD=%7.1f  Fills=%4llu | OOS: PnL=%+9.1f  Sharpe=%+5.2f  MaxDD=%7.1f  Fills=%4llu | p50=%llu ns\n",
                    label,
                    r.is_m.total_pnl, r.is_m.ann_sharpe, r.is_m.max_dd, static_cast<unsigned long long>(r.is_m.fills),
                    r.oos_m.total_pnl, r.oos_m.ann_sharpe, r.oos_m.max_dd, static_cast<unsigned long long>(r.oos_m.fills),
                    static_cast<unsigned long long>(r.p50_ns));
    };
    pr("A) Plain Delta", ra);
    pr("B) Shadow + Greeks", rb);
    pr("C) Shadow + Greeks + CoM", rc);
    return 0;
}
