// 用途：C++20 Binance eapi 多合约期权做市压力回测（含跳跃风险 + 现货波动率联动 + 毒流冲击）。
// 对比三组策略在相同随机种子下的表现：
//   A) Plain Delta（无影子 Delta，无 cancel-on-move）
//   B) Shadow Delta（开启 spot_vol_beta 影子 Delta 对冲）
//   C) Shadow Delta + Cancel-on-Move（标的跳动瞬间撤全链挂单防毒流）

#include "mm/hist.hpp"
#include "options/engine.hpp"
#include "options/venues.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <random>
#include <vector>

using namespace options;

namespace {

struct RunStats {
    double final_pnl = 0.0;
    double max_dd = 0.0;
    uint64_t fills = 0;
    uint64_t com_triggers = 0;
    uint64_t p50_ns = 0;
    uint64_t p99_ns = 0;
};

RunStats run_one_seed(uint64_t seed, int steps, double spot_vol_beta, double cancel_on_move_bps) {
    PaperExecution exec;
    EngineConfig cfg{};
    cfg.settlement = Settlement::Linear;
    cfg.quoter.base_half_spread = 12.0;
    cfg.quoter.inventory_skew = 3.0;
    cfg.quoter.max_inventory = 20.0;
    cfg.quoter.max_size = 1.0;
    cfg.spot_vol.spot_vol_beta = spot_vol_beta;
    cfg.risk_model.risk_aversion = 1.0;
    cfg.risk_model.futures_sigma = 0.60;
    cfg.hedge_band = 0.02;
    cfg.fee_bps = 1.5;
    cfg.cancel_on_move_bps = cancel_on_move_bps;
    cfg.paper_matching = true;

    mm::RiskLimits lim{};
    lim.max_position = to_qty(100.0);
    lim.max_order_qty = to_qty(10.0);
    lim.max_notional = 5'000'000.0;
    lim.max_orders_per_sec = 100'000;
    lim.max_price_deviation_bps = 500;
    lim.max_open_orders = 32;
    lim.max_loss = 1'000'000.0;

    OptionsMmEngine<16> eng(cfg, lim, exec);
    const double strikes[3] = {45'000.0, 47'000.0, 50'000.0};
    for (double k : strikes) {
        for (OptionKind kind : {OptionKind::Call, OptionKind::Put}) {
            InstrumentSpec sp{};
            char buf[40];
            std::snprintf(buf, sizeof(buf), "BTC-261225-%.0f-%c", k, kind == OptionKind::Call ? 'C' : 'P');
            sp.set_symbol(buf);
            sp.strike = k;
            sp.kind = kind;
            sp.tau = 14.0 / 365.0;
            sp.iv_fallback = 0.60;
            sp.lot = 0.2;
            sp.tick = 5.0;
            sp.step = 0.01;
            sp.contract_size = 1.0;
            eng.book().add_contract(sp);
        }
    }

    std::mt19937_64 rng(seed);
    std::normal_distribution<double> z(0.0, 1.0);
    std::uniform_real_distribution<double> u(0.0, 1.0);

    const double dt = 1.0 / (365.0 * 24.0 * 60.0);  // 1 分钟步长
    const double sqrt_dt = std::sqrt(dt);
    const double true_beta = -3e-5;
    double f = 47'000.0;
    double iv = 0.60;
    double peak_eq = 0.0;
    double max_dd = 0.0;
    mm::LatencyHist hist;

    for (int t = 0; t < steps; ++t) {
        const double df_diff = f * 0.60 * sqrt_dt * z(rng);
        double df_jump = 0.0;
        const bool is_jump = (u(rng) < 15.0 * dt);  // 约每年 15 次跳跃冲击
        if (is_jump) {
            df_jump = f * (-0.018 + 0.012 * z(rng));
        }
        const double df = df_diff + df_jump;
        f = std::max(5'000.0, f + df);
        iv = std::clamp(iv + true_beta * df + 0.35 * sqrt_dt * z(rng), 0.15, 2.0);

        const uint64_t t0 = mm::mono_ns();
        eng.on_underlying_bbo(f - 1.0, f + 1.0, static_cast<int64_t>(t0));

        // 模拟市场 BBO 与周期性主动单穿越报价（含跳跃时的毒流）
        for (std::size_t j = 0; j < eng.book().size(); ++j) {
            const auto& sp = eng.book().slot(j).spec;
            const Greeks g = black76_greeks(f, sp.strike, sp.tau, iv, 0.0, sp.kind);
            const double mkt_half = is_jump ? 2.0 : 10.0;
            const double noise = 4.0 * z(rng);
            const double b = std::max(5.0, g.price + noise - mkt_half);
            const double a = std::max(b + 5.0, g.price + noise + mkt_half);
            eng.on_option_bbo(j, b, a, static_cast<int64_t>(mm::mono_ns()));
        }
        hist.add(mm::Stage::Quote, mm::mono_ns() - t0);

        const double eq = eng.mark_to_market();
        if (eq > peak_eq) peak_eq = eq;
        const double dd = peak_eq - eq;
        if (dd > max_dd) max_dd = dd;
    }

    return RunStats{
        eng.mark_to_market(),
        max_dd,
        eng.fills_count(),
        eng.cancel_on_move_count(),
        hist.percentile(mm::Stage::Quote, 50),
        hist.percentile(mm::Stage::Quote, 99),
    };
}

void summarize(const char* name, const std::vector<RunStats>& runs) {
    const double n = static_cast<double>(runs.size());
    double sum_pnl = 0.0, sum_dd = 0.0, worst_dd = 0.0;
    uint64_t sum_fills = 0, sum_com = 0, sum_p50 = 0, sum_p99 = 0;
    for (const auto& r : runs) {
        sum_pnl += r.final_pnl;
        sum_dd += r.max_dd;
        worst_dd = std::max(worst_dd, r.max_dd);
        sum_fills += r.fills;
        sum_com += r.com_triggers;
        sum_p50 += r.p50_ns;
        sum_p99 += r.p99_ns;
    }
    const double mean_pnl = sum_pnl / n;
    double var = 0.0;
    for (const auto& r : runs) var += (r.final_pnl - mean_pnl) * (r.final_pnl - mean_pnl);
    const double std_pnl = std::sqrt(var / std::max(1.0, n - 1.0));
    const double ir = std_pnl > 1e-9 ? mean_pnl / std_pnl : 0.0;
    std::printf(
        "%-30s | mean_pnl=%+9.2f | std=%8.2f | mean/std=%+5.2f | avg_dd=%7.2f | worst_dd=%8.2f | fills=%4.0f | com=%3.0f | p50=%4llu ns | p99=%5llu ns\n",
        name, mean_pnl, std_pnl, ir, sum_dd / n, worst_dd,
        static_cast<double>(sum_fills) / n, static_cast<double>(sum_com) / n,
        static_cast<unsigned long long>(sum_p50 / runs.size()),
        static_cast<unsigned long long>(sum_p99 / runs.size()));
}

}  // namespace

int main() {
    constexpr int kSeeds = 20;
    constexpr int kSteps = 2000;
    std::printf("=== Binance eapi 6-Contract Options MM Backtest (%d seeds x %d steps, jump + spot-vol skew) ===\n",
                kSeeds, kSteps);

    std::vector<RunStats> a, b, c;
    for (int s = 0; s < kSeeds; ++s) {
        a.push_back(run_one_seed(1000 + s, kSteps, 0.0, 0.0));
        b.push_back(run_one_seed(1000 + s, kSteps, -3e-5, 0.0));
        c.push_back(run_one_seed(1000 + s, kSteps, -3e-5, 12.0));
    }
    summarize("A) Plain Delta (baseline)", a);
    summarize("B) Shadow Delta (beta=-3e-5)", b);
    summarize("C) Shadow + Cancel-on-Move", c);
    return 0;
}
