// 用途：测量 C++20 期权做市热路径端到端延迟（含绑核 + NUMA 绑定 + mlockall）：
//   1) 16 合约链标的跳动热路径（微价/OFI + 1-exp Black-76 + SVI 偏斜 + 分桶风控 + OMS + 对冲）
//   2) 期权盘口暖启动 Newton IV + SVI 曲面重拟合延迟
//   3) 跨核同 NUMA 节点无锁 SPSC 异步执行入队延迟

#include "mm/cpu_pin.hpp"
#include "mm/hist.hpp"
#include "options/async_exec.hpp"
#include "options/engine.hpp"
#include "options/venues.hpp"

#include <cstdio>

using namespace options;

int main() {
    const auto topo = mm::detect_numa_topology();
    const int hot_cpu = 0;
    const int exec_cpu = topo.pick_sibling_cpu(hot_cpu);
    const int numa_node = topo.node_of_cpu(hot_cpu);
    auto rep = mm::pin_thread_and_numa(hot_cpu, numa_node, "mm-bench", false);
    rep.mlock_ok = mm::lock_process_memory();

    std::printf("[bench-affinity] cpus=%d numa_nodes=%d hot_cpu=%d(actual=%d,ok=%d) exec_cpu=%d numa=%d(mem_ok=%d) mlock=%d\n",
                topo.num_cpus, topo.num_nodes, hot_cpu, mm::current_cpu_id(), rep.affinity_ok ? 1 : 0,
                exec_cpu, numa_node, rep.numa_mem_ok ? 1 : 0, rep.mlock_ok ? 1 : 0);

    PaperExecution exec;
    EngineConfig cfg{};
    cfg.settlement = Settlement::Linear;
    cfg.quoter.base_half_spread = 10.0;
    cfg.quoter.max_size = 1.0;
    cfg.spot_vol.spot_vol_beta = -2e-6;
    cfg.hedge_band = 0.05;
    cfg.cancel_on_move_bps = 15.0;
    cfg.use_svi_surface = true;
    cfg.use_bucket_risk = true;

    mm::RiskLimits lim{};
    lim.max_position = to_qty(1000.0);
    lim.max_order_qty = to_qty(10.0);
    lim.max_notional = 10'000'000.0;
    lim.max_orders_per_sec = 100'000;
    lim.max_price_deviation_bps = 1000;
    lim.max_open_orders = 64;
    lim.max_loss = 1'000'000.0;

    OptionsMmEngine<32> eng(cfg, lim, exec);
    (void)mm::mbind_region(&eng, sizeof(eng), numa_node);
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

    double f = 100'000.0;
    eng.on_underlying_bbo_qty(f - 0.5, 4.0, f + 0.5, 4.0, 1'000'000LL);
    eng.on_ref_underlying_bbo(f - 0.5, f + 0.5, 1'000'500LL);
    for (std::size_t idx = 0; idx < eng.book().size(); ++idx) {
        const auto& sp = eng.book().slot(idx).spec;
        const double k = std::log(sp.strike / f);
        const double iv = 0.58 - 0.18 * k + 0.35 * k * k;
        const auto g = black76_greeks(f, sp.strike, sp.tau, iv, 0.0, sp.kind);
        eng.on_option_bbo(static_cast<int>(idx), std::max(5.0, g.price - 10.0), g.price + 10.0, 2'000'000LL);
    }

    mm::LatencyHist hist;
    const int kWarmup = 1000;
    const int kIters = 20'000;

    for (int i = 0; i < kWarmup + kIters; ++i) {
        f += ((i & 1) ? 1.5 : -1.4);
        const uint64_t t0 = mm::mono_ns();
        eng.on_underlying_bbo_qty(f - 0.5, 3.0 + (i & 3), f + 0.5, 3.5, static_cast<int64_t>(t0));
        const uint64_t dt = mm::mono_ns() - t0;
        if (i >= kWarmup) hist.add(mm::Stage::Quote, dt);
    }

    // 测暖启动期权盘口 IV + SVI 路径
    const double base_px = eng.book().slot(6).greeks.price;
    for (int i = 0; i < 2000; ++i) {
        const double px = base_px + ((i & 1) ? 2.0 : -2.0);
        const uint64_t t0 = mm::mono_ns();
        eng.on_option_bbo(6, std::max(5.0, px - 5.0), px + 5.0, static_cast<int64_t>(t0));
        const uint64_t dt = mm::mono_ns() - t0;
        if (i >= 200) hist.add(mm::Stage::Book, dt);
    }

    // 测跨核同 NUMA 节点 SPSC 入队延迟
    AsyncExecutionWorker async_w(exec, 1024);
    async_w.start(exec_cpu, numa_node, true);
    for (int i = 0; i < 5000; ++i) {
        const uint64_t t0 = mm::mono_ns();
        (void)async_w.cancel_option(0, "BTC-260130-100000-C", mm::ClientId{static_cast<uint64_t>(i + 1)});
        const uint64_t dt = mm::mono_ns() - t0;
        if (i >= 500) hist.add(mm::Stage::Signal, dt);
    }
    async_w.stop();

    std::printf(
        "C++20 16-contract chain hot-path [NUMA+Pin+1Exp+SVI+Bucket] (%d iters): p50=%llu ns  p95=%llu ns  p99=%llu ns  max=%llu ns  svi_rmse=%.5f\n",
        kIters,
        static_cast<unsigned long long>(hist.percentile(mm::Stage::Quote, 50)),
        static_cast<unsigned long long>(hist.percentile(mm::Stage::Quote, 95)),
        static_cast<unsigned long long>(hist.percentile(mm::Stage::Quote, 99)),
        static_cast<unsigned long long>(hist.max_ns(mm::Stage::Quote)),
        eng.svi_surface().rmse_iv);
    std::printf(
        "C++20 option-bbo warm-IV+SVI (1800 iters): p50=%llu ns  p99=%llu ns | SPSC cross-core enqueue (4500 iters): p50=%llu ns  p99=%llu ns (exec=%llu drop=%llu)\n",
        static_cast<unsigned long long>(hist.percentile(mm::Stage::Book, 50)),
        static_cast<unsigned long long>(hist.percentile(mm::Stage::Book, 99)),
        static_cast<unsigned long long>(hist.percentile(mm::Stage::Signal, 50)),
        static_cast<unsigned long long>(hist.percentile(mm::Stage::Signal, 99)),
        static_cast<unsigned long long>(async_w.executed()),
        static_cast<unsigned long long>(async_w.dropped()));
    return 0;
}
