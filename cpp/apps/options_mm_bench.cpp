// 用途：测量 C++20 期权做市热路径端到端延迟（16 合约链：BBO 解析 → 全链 Greeks → 报价/风控/OMS → 组合对冲）。

#include "mm/hist.hpp"
#include "options/engine.hpp"
#include "options/venues.hpp"

#include <cstdio>

using namespace options;

int main() {
    PaperExecution exec;
    EngineConfig cfg{};
    cfg.settlement = Settlement::Linear;
    cfg.quoter.base_half_spread = 10.0;
    cfg.quoter.max_size = 1.0;
    cfg.spot_vol.spot_vol_beta = -2e-6;
    cfg.hedge_band = 0.05;
    cfg.cancel_on_move_bps = 15.0;

    mm::RiskLimits lim{};
    lim.max_position = to_qty(1000.0);
    lim.max_order_qty = to_qty(10.0);
    lim.max_notional = 10'000'000.0;
    lim.max_orders_per_sec = 100'000;
    lim.max_price_deviation_bps = 1000;
    lim.max_open_orders = 64;
    lim.max_loss = 1'000'000.0;

    OptionsMmEngine<32> eng(cfg, lim, exec);
    // 注册 16 个合约（8 个行权价 × Call/Put）
    for (int i = 0; i < 8; ++i) {
        const double strike = 86'000.0 + i * 4'000.0;
        for (OptionKind kind : {OptionKind::Call, OptionKind::Put}) {
            InstrumentSpec sp{};
            char buf[40];
            std::snprintf(buf, sizeof(buf), "BTC-260130-%.0f-%c", strike, kind == OptionKind::Call ? 'C' : 'P');
            sp.set_symbol(buf);
            sp.strike = strike;
            sp.kind = kind;
            sp.tau = 30.0 / 365.0;
            sp.iv_fallback = 0.60;
            sp.lot = 0.1;
            sp.tick = 5.0;
            sp.step = 0.01;
            const int idx = eng.book().add_contract(sp);
            eng.book().slot(idx).position = (i % 2 == 0) ? 0.5 : -0.3;
        }
    }

    mm::LatencyHist hist;
    const int kWarmup = 1000;
    const int kIters = 20'000;
    double f = 100'000.0;

    for (int i = 0; i < kWarmup + kIters; ++i) {
        f += ((i & 1) ? 1.5 : -1.4);
        const uint64_t t0 = mm::mono_ns();
        eng.on_underlying_bbo(f - 0.5, f + 0.5, static_cast<int64_t>(t0));
        const uint64_t dt = mm::mono_ns() - t0;
        if (i >= kWarmup) hist.add(mm::Stage::Quote, dt);
    }

    std::printf(
        "C++20 16-contract chain hot-path (%d iters): p50=%llu ns  p95=%llu ns  p99=%llu ns  max=%llu ns  (places=%llu hedges=%llu)\n",
        kIters,
        static_cast<unsigned long long>(hist.percentile(mm::Stage::Quote, 50)),
        static_cast<unsigned long long>(hist.percentile(mm::Stage::Quote, 95)),
        static_cast<unsigned long long>(hist.percentile(mm::Stage::Quote, 99)),
        static_cast<unsigned long long>(hist.max_ns(mm::Stage::Quote)),
        static_cast<unsigned long long>(exec.places),
        static_cast<unsigned long long>(exec.hedges));
    return 0;
}
