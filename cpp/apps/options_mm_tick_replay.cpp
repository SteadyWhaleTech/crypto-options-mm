// 用途：真实逐笔 Tick WAL 三口径对比回放器：
//   A) 逐合约独立 IV + 朴素穿价撮合（旧基线）
//   B) SVI 无套利曲面 + OKX 跨所领先 + 分桶风控 + 朴素穿价撮合
//   C) SVI + OKX 领先 + 分桶风控 + 真实 CLOB 排队位置/深度耗尽/15ms撤单竞态延迟 + 批量合并改单统计
// 用法：./options_mm_tick_replay --wal data/ticks/latest.twal

#include "mm/hist.hpp"
#include "options/async_exec.hpp"
#include "options/engine.hpp"
#include "options/tick_wal.hpp"
#include "options/venues.hpp"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace options;

namespace {

void run_mode(const char* name,
              const std::vector<InstrumentSpec>& specs,
              const std::vector<TickRecord>& recs,
              bool use_svi, bool use_ref_okx, bool use_bucket,
              bool use_queue_sim, bool native_amend_mode) {
    PaperExecution exec;
    exec.native_amend = native_amend_mode;

    EngineConfig cfg{};
    cfg.settlement = Settlement::Linear;
    cfg.quoter.base_half_spread = 2.5;
    cfg.quoter.gamma_risk = 8000.0;
    cfg.quoter.inventory_skew = 2.0;
    cfg.quoter.max_inventory = 0.5;
    cfg.quoter.max_size = 0.05;
    cfg.spot_vol.spot_vol_beta = -2.359e-6;
    cfg.hedge_band = 0.02;
    cfg.opt_maker_index_bps = -1.0;  // MM 返佣口径
    cfg.fut_taker_cost_bps = 1.2;
    cfg.cancel_on_move_bps = 10.0;
    cfg.require_live_option_bbo = true;
    cfg.post_only_bbo_clamp = true;
    cfg.use_svi_surface = use_svi;
    cfg.use_bucket_risk = use_bucket;
    cfg.use_amend_protocol = true;
    cfg.queue_sim.enabled = use_queue_sim;
    cfg.queue_sim.order_latency_ns = 15'000'000LL;
    cfg.queue_sim.cancel_latency_ns = 15'000'000LL;
    cfg.queue_sim.trade_depletion_ratio = 0.45;
    cfg.paper_matching = true;

    mm::RiskLimits lim{};
    lim.max_position = to_qty(10.0);
    lim.max_order_qty = to_qty(0.5);
    lim.max_notional = 500'000.0;
    lim.max_orders_per_sec = 1000;
    lim.max_price_deviation_bps = 1500;
    lim.max_open_orders = 32;
    lim.max_loss = 10'000.0;

    OptionsMmEngine<32> eng(cfg, lim, exec);
    for (const auto& sp : specs) eng.book().add_contract(sp);

    mm::LatencyHist hist;
    for (const auto& r : recs) {
        const uint64_t t0 = mm::mono_ns();
        const auto fk = static_cast<TickFeedKind>(r.feed);
        if (fk == TickFeedKind::LocalPerp) {
            eng.on_underlying_bbo_qty(r.bid, r.bid_qty, r.ask, r.ask_qty, r.recv_ns);
            hist.add(mm::Stage::Quote, mm::mono_ns() - t0);
        } else if (fk == TickFeedKind::OptionBbo) {
            eng.on_option_bbo_qty(r.contract_idx, r.bid, r.bid_qty, r.ask, r.ask_qty, r.recv_ns);
            hist.add(mm::Stage::Book, mm::mono_ns() - t0);
        } else if (fk == TickFeedKind::RefPerp && use_ref_okx) {
            eng.on_ref_underlying_bbo(r.bid, r.ask, r.recv_ns);
        }
    }

    const auto& qs = eng.queue_stats();
    std::printf(
        "%-40s | fills=%3llu(q=%2llu/s=%2llu/race=%2llu) | amend=%3llu(prio=%2llu) | svi=%.4f | "
        "fees=$%+.3f | MTM=$%+.3f | p50=%llu ns\n",
        name,
        static_cast<unsigned long long>(eng.fills_count()),
        static_cast<unsigned long long>(qs.passive_queue_fills),
        static_cast<unsigned long long>(qs.sweep_cross_fills),
        static_cast<unsigned long long>(qs.toxic_race_fills),
        static_cast<unsigned long long>(eng.amend_count()),
        static_cast<unsigned long long>(qs.queue_priority_kept),
        eng.svi_surface().rmse_iv,
        eng.fees_usd(), eng.mark_to_market(),
        static_cast<unsigned long long>(hist.percentile(mm::Stage::Quote, 50)));
}

}  // namespace

int main(int argc, char** argv) {
    std::string wal_path = "data/ticks/binance_okx_live.twal";
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::strcmp(argv[i], "--wal") == 0) wal_path = argv[++i];
    }
    std::vector<InstrumentSpec> specs;
    std::vector<TickRecord> recs;
    if (!load_tick_wal(wal_path, specs, recs)) {
        std::fprintf(stderr, "Failed to load tick WAL: %s\n", wal_path.c_str());
        return 1;
    }
    std::printf("=== Real Recorded Tick Replay (3-Way): %s (%zu contracts, %zu ticks) ===\n",
                wal_path.c_str(), specs.size(), recs.size());
    run_mode("A) Per-contract IV (Naive Cross)", specs, recs, false, false, false, false, false);
    run_mode("B) SVI+OKX+Bucket (Naive Cross)", specs, recs, true, true, true, false, false);
    run_mode("C) SVI+OKX+Bucket+QueueDepth(15ms)+Amend", specs, recs, true, true, true, true, true);
    return 0;
}
