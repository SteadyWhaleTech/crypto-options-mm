// 用途：C++20 低延迟期权做市实盘/纸面入口（双 WS wait_sockets + rigtorp SPSC 异步执行线程）。
// 用法：
//   ./options_mm_live --paper --steps 500 [--config config/binance.paper.example.toml]
//   ./options_mm_live --config config/binance.paper.example.toml --dry-run --steps 50
//   ./options_mm_live --config config/binance_bitget.paper.example.toml --dry-run --steps 50

#include "mm/cpu_pin.hpp"
#include "mm/hist.hpp"
#include "mm/tls.hpp"
#include "options/async_exec.hpp"
#include "options/config.hpp"
#include "options/engine.hpp"
#include "options/okx.hpp"
#include "options/venues.hpp"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <random>
#include <string>
#include <unistd.h>
#include <vector>

using namespace options;

namespace {

std::atomic<bool> g_stop{false};

void on_signal(int) { g_stop.store(true, std::memory_order_relaxed); }

void seed_default_chain(ChainBook<64>& book) {
    struct Row { const char* sym; double k; OptionKind kind; double iv; };
    const Row rows[] = {
        {"BTC-260130-95000-P",  95'000.0,  OptionKind::Put,  0.62},
        {"BTC-260130-100000-C", 100'000.0, OptionKind::Call, 0.60},
        {"BTC-260130-100000-P", 100'000.0, OptionKind::Put,  0.60},
        {"BTC-260130-105000-C", 105'000.0, OptionKind::Call, 0.58},
    };
    for (const auto& r : rows) {
        InstrumentSpec sp{};
        sp.set_symbol(r.sym);
        sp.strike = r.k;
        sp.kind = r.kind;
        sp.tau = 30.0 / 365.0;
        sp.iv_fallback = r.iv;
        sp.lot = 0.1;
        sp.tick = 5.0;
        sp.step = 0.01;
        book.add_contract(sp);
    }
}

void load_chain_into_book(const LoadedConfig& lc, ChainBook<64>& book) {
    if (lc.instruments.empty()) {
        seed_default_chain(book);
        return;
    }
    for (const auto& sp : lc.instruments) {
        book.add_contract(sp);
    }
}

int run_paper(const LoadedConfig& lc, int steps) {
    PaperExecution exec;
    EngineConfig cfg = lc.engine;
    cfg.paper_matching = true;
    OptionsMmEngine<64> eng(cfg, lc.limits, exec);
    load_chain_into_book(lc, eng.book());

    std::mt19937_64 rng(42);
    std::normal_distribution<double> norm(0.0, 0.0008);
    double f = 100'000.0;
    mm::LatencyHist hist;

    for (int i = 0; i < steps && !g_stop.load(std::memory_order_relaxed); ++i) {
        f *= (1.0 + norm(rng));
        const uint64_t t0 = mm::mono_ns();
        eng.on_underlying_bbo(f * 0.9999, f * 1.0001, static_cast<int64_t>(t0));
        for (std::size_t j = 0; j < eng.book().size(); ++j) {
            const auto& sp = eng.book().slot(j).spec;
            const Greeks g = black76_greeks(f, sp.strike, sp.tau, sp.iv_fallback, cfg.r, sp.kind);
            const double half = cfg.quoter.base_half_spread;
            eng.on_option_bbo(
                j,
                usd_to_venue_price(std::max(0.0, g.price - half), f, cfg.settlement),
                usd_to_venue_price(g.price + half, f, cfg.settlement),
                static_cast<int64_t>(mm::mono_ns()));
        }
        hist.add(mm::Stage::Quote, mm::mono_ns() - t0);
    }

    std::printf(
        "C++ paper venue=%s steps=%d  contracts=%zu  port_delta=%+.4f  futures_pos=%+.4f  "
        "fills=%llu  cancel_on_move=%llu  p50=%llu ns  p99=%llu ns\n",
        lc.venue.c_str(), steps, eng.book().size(), eng.portfolio().total.delta, eng.futures_pos(),
        static_cast<unsigned long long>(eng.fills_count()),
        static_cast<unsigned long long>(eng.cancel_on_move_count()),
        static_cast<unsigned long long>(hist.percentile(mm::Stage::Quote, 50)),
        static_cast<unsigned long long>(hist.percentile(mm::Stage::Quote, 99)));
    return 0;
}

inline int64_t wall_now_ms() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

/// 根据 Binance underlying（如 BTCUSDT / ETHUSDT）推导 OKX SWAP 参考合约名（BTC-USDT-SWAP）。
inline std::string derive_okx_swap_inst(const std::string& underlying) {
    if (underlying.size() > 4 && underlying.substr(underlying.size() - 4) == "USDT") {
        return underlying.substr(0, underlying.size() - 4) + "-USDT-SWAP";
    }
    return "BTC-USDT-SWAP";
}

struct RuntimeAffinity {
    int hot_cpu = -1;
    int exec_cpu = -1;
    int numa_node = 0;
    int busy_poll_us = 0;
    bool mlock = true;
    bool busy_spin = false;
    bool rt_fifo = false;
};

int run_okx_live(const LoadedConfig& lc, bool dry_run, int max_events,
                 const std::string& fee_tier, const RuntimeAffinity& aff) {
    OkxConfig okx{};
    okx.inst_family = lc.okx_inst_family;
    okx.hedge_symbol = lc.hedge_symbol;
    okx.demo = lc.okx_demo;
    okx.dry_run = dry_run;
    okx.use_mmp = lc.okx_use_mmp;
    if (const char* k = std::getenv("OKX_API_KEY")) okx.api_key = k;
    if (const char* s = std::getenv("OKX_API_SECRET")) okx.api_secret = s;
    if (const char* p = std::getenv("OKX_API_PASSPHRASE")) okx.passphrase = p;

    if (!dry_run) {
        const char* env_confirm = std::getenv("CONFIRM_LIVE");
        const bool ok_confirm = (lc.confirm_live == "I_UNDERSTAND") ||
                                (env_confirm && std::strcmp(env_confirm, "I_UNDERSTAND") == 0);
        if (lc.mode != "live" || !ok_confirm || okx.api_key.empty() ||
            okx.api_secret.empty() || okx.passphrase.empty()) {
            std::fprintf(stderr, "REFUSED: OKX live mode requires mode='live', confirm_live='I_UNDERSTAND', and OKX API keys\n");
            return 2;
        }
    }

    OkxV5Execution sync_exec(okx);
    AsyncExecutionWorker async_exec(sync_exec, 1024);
    async_exec.start(aff.exec_cpu, aff.numa_node, aff.busy_spin);

    EngineConfig cfg = lc.engine;
    cfg.paper_matching = dry_run;
    if (fee_tier == "vip0") { cfg.opt_maker_index_bps = 3.0; cfg.fut_taker_cost_bps = 5.5; }
    else if (fee_tier == "vip4") { cfg.opt_maker_index_bps = 1.5; cfg.fut_taker_cost_bps = 3.5; }
    else if (fee_tier == "vip8") { cfg.opt_maker_index_bps = 0.0; cfg.fut_taker_cost_bps = 2.0; cfg.fee_bps = 0.0; }
    else if (fee_tier == "mm") { cfg.opt_maker_index_bps = -1.0; cfg.fut_taker_cost_bps = 1.2; }
    OptionsMmEngine<64> eng(cfg, lc.limits, async_exec);
    (void)mm::mbind_region(&eng, sizeof(eng), aff.numa_node);
    load_chain_into_book(lc, eng.book());

    if (!dry_run) {
        eng.set_futures_pos(sync_exec.fetch_futures_position());
    }

    std::vector<std::string> opt_syms;
    opt_syms.reserve(eng.book().size());
    for (std::size_t i = 0; i < eng.book().size(); ++i) {
        opt_syms.emplace_back(eng.book().slot(i).spec.symbol_view());
    }

    mm::WsClient ws;
    ws.set_busy_poll_us(aff.busy_poll_us);
    ws.connect(sync_exec.ws_url());
    ws.send_text(sync_exec.subscribe_payload(opt_syms));

    mm::WsClient* socks[1] = {&ws};
    bool ready[1] = {false};
    uint64_t last_ping_ns = mm::mono_ns();
    mm::LatencyHist hist;
    int seen = 0;

    bool okx_disconnected = false;
    while (!g_stop.load(std::memory_order_relaxed) && (max_events <= 0 || seen < max_events)) {
        mm::wait_sockets(socks, 1, 500, ready);
        const uint64_t now_ns = mm::mono_ns();
        if (now_ns - last_ping_ns >= 25'000'000'000ull) {
            try {
                ws.send_text("ping");
            } catch (...) {
                okx_disconnected = true;
                break;
            }
            last_ping_ns = now_ns;
        }
        if (!ready[0]) continue;
        for (int burst = 0; burst < 8; ++burst) {
            const auto msg = mm::read_frame_view(ws, 5);
            if (msg.kind == mm::WsReadKind::Closed) {
                okx_disconnected = true;
                break;
            }
            if (msg.kind != mm::WsReadKind::Message) break;
            std::string_view inst;
            double bid = 0.0, ask = 0.0;
            if (fast_parse_okx_bbo(msg.text, inst, bid, ask)) {
                const uint64_t t0 = mm::mono_ns();
                if (inst == okx.hedge_symbol) {
                    eng.on_underlying_bbo(bid, ask, static_cast<int64_t>(t0));
                    hist.add(mm::Stage::Quote, mm::mono_ns() - t0);
                    ++seen;
                } else {
                    const int idx = eng.book().find_symbol(inst);
                    if (idx >= 0) {
                        eng.on_option_bbo(static_cast<std::size_t>(idx), bid, ask, static_cast<int64_t>(t0));
                        hist.add(mm::Stage::Book, mm::mono_ns() - t0);
                        ++seen;
                    }
                }
            }
            if (!ws.tls_pending()) break;
        }
        if (okx_disconnected) break;
    }

    ws.close();
    async_exec.stop();
    if (!dry_run) {
        sync_exec.cancel_all_options();
    }
    std::printf(
        "C++ live venue=okx dry_run=%d events=%d futures_pos=%+.4f  "
        "enqueued=%llu executed=%llu dropped=%llu  p50=%llu ns  p99=%llu ns\n",
        dry_run ? 1 : 0, seen, eng.futures_pos(),
        static_cast<unsigned long long>(async_exec.enqueued()),
        static_cast<unsigned long long>(async_exec.executed()),
        static_cast<unsigned long long>(async_exec.dropped()),
        static_cast<unsigned long long>(hist.percentile(mm::Stage::Quote, 50)),
        static_cast<unsigned long long>(hist.percentile(mm::Stage::Quote, 99)));
    return 0;
}

int run_ws_live(const LoadedConfig& lc, bool dry_run, int max_events,
                bool auto_chain, std::size_t max_contracts, double default_lot,
                int duration_secs, int report_secs, const std::string& sim_log_path,
                const std::string& fee_tier, const RuntimeAffinity& aff) {
    const bool use_bitget = (lc.venue == "binance+bitget");

    BinanceConfig bn{};
    bn.underlying = lc.underlying;
    bn.testnet = lc.testnet;
    bn.dry_run = dry_run;
    bn.use_mmp = lc.engine.mmp.enabled;
    if (const char* k = std::getenv("BINANCE_API_KEY")) bn.api_key = k;
    if (const char* s = std::getenv("BINANCE_API_SECRET")) bn.api_secret = s;

    BitgetConfig bg{};
    bg.symbol = lc.hedge_symbol;
    bg.product_type = lc.bitget_product_type;
    bg.margin_coin = lc.currency;
    bg.demo = lc.bitget_demo;
    bg.dry_run = dry_run;
    if (const char* k = std::getenv("BITGET_API_KEY")) bg.api_key = k;
    if (const char* s = std::getenv("BITGET_API_SECRET")) bg.api_secret = s;
    if (const char* p = std::getenv("BITGET_API_PASSPHRASE")) bg.passphrase = p;

    if (!dry_run) {
        const char* env_confirm = std::getenv("CONFIRM_LIVE");
        const bool ok_confirm = (lc.confirm_live == "I_UNDERSTAND") ||
                                (env_confirm && std::strcmp(env_confirm, "I_UNDERSTAND") == 0);
        if (lc.mode != "live" || !ok_confirm || bn.api_key.empty() || bn.api_secret.empty()) {
            std::fprintf(stderr, "REFUSED: live mode requires mode='live', confirm_live='I_UNDERSTAND', and API keys\n");
            return 2;
        }
        if (use_bitget && (bg.api_key.empty() || bg.api_secret.empty() || bg.passphrase.empty())) {
            std::fprintf(stderr, "REFUSED: binance+bitget live mode requires BITGET API keys\n");
            return 2;
        }
    }

    CompositeBinanceBitgetExecution comp_exec(bn, bg);
    BinanceEapiFapiExecution bn_exec(bn);
    IOptionsExecution& sync_exec = use_bitget ? static_cast<IOptionsExecution&>(comp_exec)
                                              : static_cast<IOptionsExecution&>(bn_exec);

    // 无锁 SPSC 异步执行线程：绑定同 NUMA 节点独立执行核，绝不抢占行情定价热核
    AsyncExecutionWorker async_exec(sync_exec, 1024);
    async_exec.start(aff.exec_cpu, aff.numa_node, aff.busy_spin);

    EngineConfig cfg = lc.engine;
    cfg.paper_matching = dry_run;
    if (fee_tier == "vip0") { cfg.opt_maker_index_bps = 3.0; cfg.fut_taker_cost_bps = 5.5; }
    else if (fee_tier == "vip4") { cfg.opt_maker_index_bps = 1.5; cfg.fut_taker_cost_bps = 3.5; }
    else if (fee_tier == "vip8") { cfg.opt_maker_index_bps = 0.0; cfg.fut_taker_cost_bps = 2.0; cfg.fee_bps = 0.0; }
    else if (fee_tier == "mm") { cfg.opt_maker_index_bps = -1.0; cfg.fut_taker_cost_bps = 1.2; }
    OptionsMmEngine<64> eng(cfg, lc.limits, async_exec);
    (void)mm::mbind_region(&eng, sizeof(eng), aff.numa_node);

    double spot_ref = bn_exec.fetch_fapi_mid();
    if (spot_ref <= 0.0) spot_ref = 50'000.0;
    // 自动从 Binance /eapi/v1/exchangeInfo 拉取当周 ATM 活跃期权链
    if (auto_chain || lc.instruments.empty()) {
        const auto discovered = bn_exec.fetch_active_chain(spot_ref, max_contracts, default_lot);
        if (!discovered.empty()) {
            std::printf("auto-chain: spot_ref=%.2f discovered %zu contracts (first=%s)\n",
                        spot_ref, discovered.size(), std::string(discovered[0].symbol_view()).c_str());
            for (const auto& sp : discovered) eng.book().add_contract(sp);
        } else {
            load_chain_into_book(lc, eng.book());
        }
    } else {
        load_chain_into_book(lc, eng.book());
    }

    // 启动对账：实盘模式先清理历史残留挂单，再恢复期权链持仓 + 永续仓位基线并锚定会话 PnL 起点
    std::string listen_key;
    if (!dry_run) {
        sync_exec.cancel_all_options();
        const double init_fut = use_bitget ? comp_exec.bitget().fetch_futures_position()
                                           : bn_exec.fetch_futures_position();
        eng.set_futures_pos(init_fut, spot_ref);
        const auto opt_pos = bn_exec.fetch_option_positions();
        for (const auto& [sym, qty] : opt_pos) {
            const int idx = eng.book().find_symbol(sym);
            if (idx >= 0) eng.book().slot(static_cast<std::size_t>(idx)).position = qty;
        }
        eng.anchor_startup_positions(spot_ref);
        listen_key = bn_exec.create_eapi_listen_key();
        if (listen_key.empty()) {
            std::fprintf(stderr, "REFUSED: failed to create Binance eapi listenKey for live private exec stream\n");
            async_exec.stop();
            return 3;
        }
        // 实盘启动下发 MMP 做市商保护配置（失败即 fail-closed）与首次断线倒计时全撤（Dead-Man's Switch）
        if (cfg.mmp.enabled && !async_exec.configure_mmp(cfg.mmp)) {
            std::fprintf(stderr, "REFUSED: failed to configure Binance MMP protection\n");
            async_exec.stop();
            return 3;
        }
        if (cfg.mmp.countdown_cancel_ms > 0) (void)async_exec.send_countdown_heartbeat(cfg.mmp.countdown_cancel_ms);
    }

    std::vector<std::string> opt_syms;
    opt_syms.reserve(eng.book().size());
    for (std::size_t i = 0; i < eng.book().size(); ++i) {
        opt_syms.emplace_back(eng.book().slot(i).spec.symbol_view());
    }

    mm::WsClient ws_perp;
    mm::WsClient ws_eapi;
    mm::WsClient ws_priv;
    mm::WsClient ws_okx_ref;
    ws_perp.set_busy_poll_us(aff.busy_poll_us);
    ws_eapi.set_busy_poll_us(aff.busy_poll_us);
    ws_priv.set_busy_poll_us(aff.busy_poll_us);
    ws_okx_ref.set_busy_poll_us(aff.busy_poll_us);

    auto sub_perp_str = [&]() -> std::string {
        if (use_bitget) return comp_exec.bitget().subscribe_payload();
        std::string low = lc.underlying;
        for (char& c : low) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        return "{\"method\":\"SUBSCRIBE\",\"params\":[\"" + low + "@bookTicker\"],\"id\":2}";
    };
    const std::string perp_url = use_bitget ? comp_exec.bitget().ws_url() : bn_exec.fapi_ws();
    ws_perp.connect(perp_url);
    ws_perp.send_text(sub_perp_str());

    bool eapi_open = false;
    if (!opt_syms.empty()) {
        try {
            ws_eapi.connect(bn_exec.eapi_ws());
            ws_eapi.send_text(bn_exec.eapi_subscribe_payload(opt_syms));
            eapi_open = true;
        } catch (...) {
            eapi_open = false;
        }
    }

    bool priv_open = false;
    if (!dry_run && !listen_key.empty()) {
        ws_priv.connect(bn_exec.eapi_private_ws(listen_key));
        priv_open = true;
    }

    // Socket 3：跨所领先参考流（按标的自动推导 OKX SWAP，如 BTC-USDT-SWAP / ETH-USDT-SWAP）
    const std::string okx_ref_inst = derive_okx_swap_inst(lc.underlying);
    const std::string okx_ref_sub =
        "{\"op\":\"subscribe\",\"args\":[{\"channel\":\"bbo-tbt\",\"instId\":\"" + okx_ref_inst + "\"}]}";
    bool okx_ref_open = false;
    if (!lc.testnet) {
        try {
            ws_okx_ref.connect("wss://ws.okx.com:8443/ws/v5/public");
            ws_okx_ref.send_text(okx_ref_sub);
            okx_ref_open = true;
        } catch (...) {
            okx_ref_open = false;
        }
    }

    mm::WsClient* socks[4] = {
        &ws_perp,
        eapi_open ? &ws_eapi : nullptr,
        priv_open ? &ws_priv : nullptr,
        okx_ref_open ? &ws_okx_ref : nullptr,
    };
    bool ready[4] = {false, false, false, false};
    const uint64_t start_ns = mm::mono_ns();
    uint64_t last_bg_ping_ns = start_ns;
    uint64_t last_okx_ping_ns = start_ns;
    uint64_t last_lk_keepalive_ns = start_ns;
    uint64_t last_cod_hb_ns = start_ns;
    uint64_t last_tau_tick_ns = start_ns;
    uint64_t last_perp_rx_ns = start_ns;
    uint64_t last_eapi_rx_ns = start_ns;
    uint64_t last_okx_rx_ns = start_ns;
    uint64_t next_eapi_retry_ns = 0;
    uint64_t next_okx_retry_ns = 0;
    uint64_t last_report_ns = start_ns;
    double last_spot_mid = spot_ref;
    mm::LatencyHist hist;
    int seen = 0;
    int opt_events = 0;
    int ref_events = 0;
    bool disconnected = false;
    const long self_pid = static_cast<long>(::getpid());

    std::ofstream sim_log;
    if (!sim_log_path.empty()) {
        sim_log.open(sim_log_path, std::ios::app);
    }

    auto emit_status = [&](uint64_t now_ns) {
        const double elapsed_s = static_cast<double>(now_ns - start_ns) / 1e9;
        const double mtm = eng.mark_to_market();
        const auto& pg = eng.portfolio().total;
        const auto& qs = eng.queue_stats();
        const char* kr = eng.risk().kill_reason.c_str();
        std::printf(
            "[实盘仿真] t=%5.1fs | 档位=%s | BTC=%.2f | 行情=%d(期权=%d,OKX=%d) | 成交=%llu(排队=%llu,扫盘=%llu,竞态=%llu) | "
            "撤单=%llu(预测=%llu) | 批=%llu(省=%llu) | SVI=%.4f | Δ=%+.4f | 永续=%+.4f | 净费=$%+.2f | MTM=$%+.2f | p50=%llu ns%s%s\n",
            elapsed_s, fee_tier.empty() ? "default" : fee_tier.c_str(), last_spot_mid,
            seen, opt_events, ref_events,
            static_cast<unsigned long long>(eng.fills_count()),
            static_cast<unsigned long long>(qs.passive_queue_fills),
            static_cast<unsigned long long>(qs.sweep_cross_fills),
            static_cast<unsigned long long>(qs.toxic_race_fills),
            static_cast<unsigned long long>(eng.cancel_on_move_count()),
            static_cast<unsigned long long>(eng.predictive_cancel_count()),
            static_cast<unsigned long long>(async_exec.batches_dispatched()),
            static_cast<unsigned long long>(async_exec.coalesced_saved()),
            eng.svi_surface().rmse_iv,
            pg.delta, eng.futures_pos(), eng.fees_usd(), mtm,
            static_cast<unsigned long long>(hist.percentile(mm::Stage::Quote, 50)),
            eng.halted() ? " | HALTED:" : "", eng.halted() ? kr : "");
        std::fflush(stdout);
        if (sim_log.is_open()) {
            const double wall_s = std::chrono::duration<double>(
                std::chrono::system_clock::now().time_since_epoch()).count();
            char ts_buf[32];
            std::snprintf(ts_buf, sizeof(ts_buf), "%.3f", wall_s);
            sim_log << "{\"ts_epoch_s\":" << ts_buf
                    << ",\"pid\":" << self_pid
                    << ",\"elapsed_s\":" << elapsed_s
                    << ",\"fee_tier\":\"" << (fee_tier.empty() ? "default" : fee_tier) << "\""
                    << ",\"halted\":" << (eng.halted() ? "true" : "false")
                    << ",\"kill_reason\":\"" << eng.risk().kill_reason << "\""
                    << ",\"btc_mid\":" << last_spot_mid
                    << ",\"events\":" << seen << ",\"opt_events\":" << opt_events
                    << ",\"ref_events\":" << ref_events
                    << ",\"fills\":" << eng.fills_count()
                    << ",\"q_passive\":" << qs.passive_queue_fills
                    << ",\"q_sweep\":" << qs.sweep_cross_fills
                    << ",\"q_race\":" << qs.toxic_race_fills
                    << ",\"batches\":" << async_exec.batches_dispatched()
                    << ",\"coalesced\":" << async_exec.coalesced_saved()
                    << ",\"cancel_on_move\":" << (eng.cancel_on_move_count() + eng.predictive_cancel_count())
                    << ",\"pred_cancel\":" << eng.predictive_cancel_count()
                    << ",\"svi_rmse\":" << eng.svi_surface().rmse_iv
                    << ",\"port_delta\":" << pg.delta << ",\"port_vega\":" << pg.vega
                    << ",\"futures_pos\":" << eng.futures_pos()
                    << ",\"leverage\":" << eng.current_leverage()
                    << ",\"fees_usd\":" << eng.fees_usd()
                    << ",\"mtm_usd\":" << mtm
                    << ",\"p50_ns\":" << hist.percentile(mm::Stage::Quote, 50)
                    << ",\"p99_ns\":" << hist.percentile(mm::Stage::Quote, 99) << "}\n";
            sim_log.flush();
        }
    };

    while (!g_stop.load(std::memory_order_relaxed) && (max_events <= 0 || seen < max_events)) {
        const uint64_t loop_ns = mm::mono_ns();
        if (duration_secs > 0 && loop_ns - start_ns >= static_cast<uint64_t>(duration_secs) * 1'000'000'000ull) {
            break;
        }
        mm::wait_sockets(socks, 4, 500, ready);
        const uint64_t now_ns = mm::mono_ns();
        if (report_secs > 0 && now_ns - last_report_ns >= static_cast<uint64_t>(report_secs) * 1'000'000'000ull) {
            emit_status(now_ns);
            last_report_ns = now_ns;
        }
        if (use_bitget && now_ns - last_bg_ping_ns >= 25'000'000'000ull) {
            try { ws_perp.send_text("ping"); } catch (...) {}
            last_bg_ping_ns = now_ns;
        }
        if (okx_ref_open && now_ns - last_okx_ping_ns >= 25'000'000'000ull) {
            try { ws_okx_ref.send_text("ping"); } catch (...) {}
            last_okx_ping_ns = now_ns;
        }
        // 每 1 秒按真实 UTC 时间戳衰减全链 tau；距到期不足 5 分钟时自动滚动切换至下一活跃到期合约链
        if (now_ns - last_tau_tick_ns >= 1'000'000'000ull) {
            const int64_t wms = wall_now_ms();
            eng.update_wall_clock_ms(wms, static_cast<int64_t>(now_ns));
            if (auto_chain && eng.book().min_expiry_remaining_ms(wms) <= 5LL * 60LL * 1000LL) {
                const double ref_f = last_spot_mid > 0.0 ? last_spot_mid : bn_exec.fetch_fapi_mid();
                const auto next_specs = bn_exec.fetch_active_chain(ref_f > 0.0 ? ref_f : 50'000.0, max_contracts, default_lot);
                if (!next_specs.empty() && next_specs[0].expiry_ms > wms + 10LL * 60LL * 1000LL) {
                    eng.roll_chain(next_specs, ref_f, static_cast<int64_t>(now_ns));
                    opt_syms.clear();
                    for (std::size_t i = 0; i < eng.book().size(); ++i) {
                        opt_syms.emplace_back(eng.book().slot(i).spec.symbol_view());
                    }
                    std::printf("[roll-chain] rolled to %zu new contracts (first=%s)\n",
                                opt_syms.size(), opt_syms.empty() ? "" : opt_syms[0].c_str());
                    std::fflush(stdout);
                    try {
                        ws_eapi.connect(bn_exec.eapi_ws());
                        ws_eapi.send_text(bn_exec.eapi_subscribe_payload(opt_syms));
                        eapi_open = true;
                        socks[1] = &ws_eapi;
                        last_eapi_rx_ns = now_ns;
                    } catch (...) {
                        eapi_open = false;
                        socks[1] = nullptr;
                        next_eapi_retry_ns = now_ns + 5'000'000'000ull;
                    }
                }
            }
            last_tau_tick_ns = now_ns;
        }

        // 静默看门狗 + 断线自动退避重连（彻底防止半开 TCP 僵尸或单次重连失败永久失明）
        if (now_ns - last_perp_rx_ns >= 30'000'000'000ull) {
            if (!dry_run) { disconnected = true; break; }
            try {
                ws_perp.connect(perp_url);
                ws_perp.send_text(sub_perp_str());
                last_perp_rx_ns = now_ns;
            } catch (...) {
                last_perp_rx_ns = now_ns - 25'000'000'000ull;  // 5s 后重试
            }
        }
        if ((!eapi_open && !opt_syms.empty() && now_ns >= next_eapi_retry_ns) ||
            (eapi_open && now_ns - last_eapi_rx_ns >= 180'000'000'000ull)) {
            try {
                ws_eapi.connect(bn_exec.eapi_ws());
                ws_eapi.send_text(bn_exec.eapi_subscribe_payload(opt_syms));
                eapi_open = true;
                socks[1] = &ws_eapi;
                last_eapi_rx_ns = now_ns;
            } catch (...) {
                eapi_open = false;
                socks[1] = nullptr;
                next_eapi_retry_ns = now_ns + 5'000'000'000ull;
            }
        }
        if (!lc.testnet && ((!okx_ref_open && now_ns >= next_okx_retry_ns) ||
                            (okx_ref_open && now_ns - last_okx_rx_ns >= 30'000'000'000ull))) {
            try {
                ws_okx_ref.connect("wss://ws.okx.com:8443/ws/v5/public");
                ws_okx_ref.send_text(okx_ref_sub);
                okx_ref_open = true;
                socks[3] = &ws_okx_ref;
                last_okx_rx_ns = now_ns;
            } catch (...) {
                okx_ref_open = false;
                socks[3] = nullptr;
                next_okx_retry_ns = now_ns + 5'000'000'000ull;
            }
        }

        // 每 25 分钟为 Binance eapi listenKey 续期（失败则 fail-closed 停机全撤）
        if (priv_open && now_ns - last_lk_keepalive_ns >= 1500'000'000'000ull) {
            if (!bn_exec.keepalive_eapi_listen_key(listen_key)) {
                disconnected = true;
                break;
            }
            last_lk_keepalive_ns = now_ns;
        }
        // 每 5 秒发送一次断线倒计时全撤心跳（Dead-Man's Switch），宕机断网 15s 内由交易所自动全撤
        if (!dry_run && cfg.mmp.countdown_cancel_ms > 0 && now_ns - last_cod_hb_ns >= 5'000'000'000ull) {
            (void)async_exec.send_countdown_heartbeat(cfg.mmp.countdown_cancel_ms);
            last_cod_hb_ns = now_ns;
        }

        // Socket 2（最高优先级）：私有成交/撤单回报直接进 OMS 并立即触发对冲（支持批量 "o":[...] 数组）
        if (priv_open && ready[2]) {
            for (int burst = 0; burst < 8; ++burst) {
                const auto msg = mm::read_frame_view(ws_priv, 5);
                if (msg.kind == mm::WsReadKind::Closed) {
                    disconnected = true;
                    break;
                }
                if (msg.kind == mm::WsReadKind::Timeout) break;
                if (msg.kind == mm::WsReadKind::Message) {
                    const int64_t ts = static_cast<int64_t>(mm::mono_ns());
                    (void)fast_parse_eapi_order_updates(msg.text, [&](std::string_view sym, const mm::ExecEvent& ev) {
                        eng.on_exec_report(sym, ev, ts);
                    });
                }
                if (!ws_priv.tls_pending()) break;
            }
            if (disconnected) break;
        }

        // Socket 3：OKX 跨所领先参考流（抢先撤单 + 跨所微价修正，零拷贝非阻塞突发排空）
        if (okx_ref_open && ready[3]) {
            for (int burst = 0; burst < 8; ++burst) {
                const auto msg = mm::read_frame_view(ws_okx_ref, 5);
                if (msg.kind == mm::WsReadKind::Closed) {
                    okx_ref_open = false;
                    socks[3] = nullptr;
                    next_okx_retry_ns = now_ns + 2'000'000'000ull;
                    break;
                }
                if (msg.kind == mm::WsReadKind::Timeout) break;
                if (msg.kind == mm::WsReadKind::Message) {
                    last_okx_rx_ns = mm::mono_ns();
                    std::string_view inst;
                    double b = 0.0, a = 0.0;
                    if (fast_parse_okx_bbo(msg.text, inst, b, a)) {
                        eng.on_ref_underlying_bbo(b, a, static_cast<int64_t>(last_okx_rx_ns));
                        ++ref_events;
                    }
                }
                if (!ws_okx_ref.tls_pending()) break;
            }
        }

        // Socket 0：永续标的盘口（零拷贝 + 买卖挂单量 → 微价/OFI + cancel-on-move + 全链重算 + 对冲）
        if (ready[0]) {
            for (int burst = 0; burst < 8; ++burst) {
                const auto msg = mm::read_frame_view(ws_perp, 5);
                if (msg.kind == mm::WsReadKind::Closed) {
                    if (!dry_run) {
                        disconnected = true;
                        break;
                    }
                    try {
                        ws_perp.connect(perp_url);
                        ws_perp.send_text(sub_perp_str());
                        last_perp_rx_ns = mm::mono_ns();
                    } catch (...) {
                        last_perp_rx_ns = 0;  // 触发看门狗退避重连
                    }
                    break;
                }
                if (msg.kind == mm::WsReadKind::Timeout) break;
                if (msg.kind == mm::WsReadKind::Message) {
                    last_perp_rx_ns = mm::mono_ns();
                    double bid = 0.0, bid_q = 1.0, ask = 0.0, ask_q = 1.0;
                    std::string_view sym;
                    const bool ok = use_bitget ? fast_parse_bitget_bbo(msg.text, bid, ask)
                                               : fast_parse_eapi_bbo_qty(msg.text, sym, bid, bid_q, ask, ask_q);
                    if (ok) {
                        last_spot_mid = 0.5 * (bid + ask);
                        const uint64_t t0 = mm::mono_ns();
                        eng.on_underlying_bbo_qty(bid, bid_q, ask, ask_q, static_cast<int64_t>(t0));
                        hist.add(mm::Stage::Quote, mm::mono_ns() - t0);
                        ++seen;
                    }
                }
                if (!ws_perp.tls_pending()) break;
            }
            if (disconnected) break;
        }

        // Socket 1：期权链盘口（零拷贝 + SVI 曲面重拟合 + 真实排队深度撮合 + 报价刷新）
        if (eapi_open && ready[1]) {
            for (int burst = 0; burst < 8; ++burst) {
                const auto msg = mm::read_frame_view(ws_eapi, 5);
                if (msg.kind == mm::WsReadKind::Closed) {
                    if (!dry_run) {
                        disconnected = true;
                        break;
                    }
                    eapi_open = false;
                    socks[1] = nullptr;
                    next_eapi_retry_ns = now_ns + 2'000'000'000ull;
                    break;
                }
                if (msg.kind == mm::WsReadKind::Timeout) break;
                if (msg.kind == mm::WsReadKind::Message) {
                    last_eapi_rx_ns = mm::mono_ns();
                    double bid = 0.0, bid_q = 1.0, ask = 0.0, ask_q = 1.0;
                    std::string_view sym;
                    if (fast_parse_eapi_bbo_qty(msg.text, sym, bid, bid_q, ask, ask_q)) {
                        const int idx = eng.book().find_symbol(sym);
                        if (idx >= 0) {
                            const uint64_t t0 = mm::mono_ns();
                            eng.on_option_bbo_qty(static_cast<std::size_t>(idx), bid, bid_q, ask, ask_q,
                                                  static_cast<int64_t>(t0));
                            hist.add(mm::Stage::Book, mm::mono_ns() - t0);
                            ++seen;
                            ++opt_events;
                        }
                    }
                }
                if (!ws_eapi.tls_pending()) break;
            }
            if (disconnected) break;
        }
    }

    ws_perp.close();
    if (eapi_open) ws_eapi.close();
    if (priv_open) ws_priv.close();
    if (okx_ref_open) ws_okx_ref.close();
    async_exec.stop();
    if (report_secs > 0 || !sim_log_path.empty()) {
        emit_status(mm::mono_ns());
    }

    // 实盘退出或断线强制全撤，杜绝裸挂卖权遗留盘口
    if (!dry_run) {
        sync_exec.cancel_all_options();
    }

    std::printf(
        "C++ live venue=%s testnet=%d dry_run=%d contracts=%zu events=%d (opt=%d) disconnected=%d "
        "futures_pos=%+.4f  enqueued=%llu executed=%llu dropped=%llu  p50=%llu ns  p99=%llu ns\n",
        lc.venue.c_str(), lc.testnet ? 1 : 0, dry_run ? 1 : 0, eng.book().size(),
        seen, opt_events, disconnected ? 1 : 0, eng.futures_pos(),
        static_cast<unsigned long long>(async_exec.enqueued()),
        static_cast<unsigned long long>(async_exec.executed()),
        static_cast<unsigned long long>(async_exec.dropped()),
        static_cast<unsigned long long>(hist.percentile(mm::Stage::Quote, 50)),
        static_cast<unsigned long long>(hist.percentile(mm::Stage::Quote, 99)));
    return disconnected ? 4 : 0;
}

}  // namespace

int main(int argc, char** argv) {
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);

    bool paper = false, binance = false, binance_bitget = false, okx = false, dry_run = false;
    bool cli_auto_chain = false;
    std::size_t cli_max_contracts = 0;
    double cli_lot = 0.0;
    int steps = 500;
    int duration_secs = 0;
    int report_secs = 0;
    int pin_cpu = -1;
    int exec_cpu = -1;
    int numa_node = -1;
    int busy_poll_us = 0;
    bool use_mlock = true;
    bool busy_spin = false;
    bool try_rt = false;
    std::string config_path;
    std::string sim_log_path;
    std::string fee_tier;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--paper") == 0) paper = true;
        else if (std::strcmp(argv[i], "--binance") == 0) binance = true;
        else if (std::strcmp(argv[i], "--binance-bitget") == 0) binance_bitget = true;
        else if (std::strcmp(argv[i], "--okx") == 0) okx = true;
        else if (std::strcmp(argv[i], "--dry-run") == 0) dry_run = true;
        else if (std::strcmp(argv[i], "--auto-chain") == 0) cli_auto_chain = true;
        else if (std::strcmp(argv[i], "--mlock") == 0) use_mlock = true;
        else if (std::strcmp(argv[i], "--no-mlock") == 0) use_mlock = false;
        else if (std::strcmp(argv[i], "--busy-spin") == 0) busy_spin = true;
        else if (std::strcmp(argv[i], "--rt-fifo") == 0) try_rt = true;
        else if (std::strcmp(argv[i], "--max-contracts") == 0 && i + 1 < argc) {
            cli_max_contracts = static_cast<std::size_t>(std::atoi(argv[++i]));
        } else if (std::strcmp(argv[i], "--lot") == 0 && i + 1 < argc) {
            cli_lot = std::atof(argv[++i]);
        } else if (std::strcmp(argv[i], "--duration-secs") == 0 && i + 1 < argc) {
            duration_secs = std::atoi(argv[++i]);
        } else if (std::strcmp(argv[i], "--report-secs") == 0 && i + 1 < argc) {
            report_secs = std::atoi(argv[++i]);
        } else if (std::strcmp(argv[i], "--pin-cpu") == 0 && i + 1 < argc) {
            pin_cpu = std::atoi(argv[++i]);
        } else if (std::strcmp(argv[i], "--exec-cpu") == 0 && i + 1 < argc) {
            exec_cpu = std::atoi(argv[++i]);
        } else if (std::strcmp(argv[i], "--numa-node") == 0 && i + 1 < argc) {
            numa_node = std::atoi(argv[++i]);
        } else if (std::strcmp(argv[i], "--busy-poll-us") == 0 && i + 1 < argc) {
            busy_poll_us = std::atoi(argv[++i]);
        } else if (std::strcmp(argv[i], "--sim-log") == 0 && i + 1 < argc) {
            sim_log_path = argv[++i];
        } else if (std::strcmp(argv[i], "--fee-tier") == 0 && i + 1 < argc) {
            fee_tier = argv[++i];
        } else if (std::strcmp(argv[i], "--steps") == 0 && i + 1 < argc) steps = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--config") == 0 && i + 1 < argc) config_path = argv[++i];
    }

    const auto topo = mm::detect_numa_topology();
    RuntimeAffinity aff{};
    aff.hot_cpu = pin_cpu;
    aff.numa_node = (numa_node >= 0) ? numa_node : (pin_cpu >= 0 ? topo.node_of_cpu(pin_cpu) : 0);
    aff.exec_cpu = (exec_cpu >= 0) ? exec_cpu : (pin_cpu >= 0 ? topo.pick_sibling_cpu(pin_cpu) : -1);
    aff.busy_poll_us = busy_poll_us;
    aff.mlock = use_mlock;
    aff.busy_spin = busy_spin;
    aff.rt_fifo = try_rt;

    auto pin_rep = mm::pin_thread_and_numa(aff.hot_cpu, aff.numa_node, "mm-hot", aff.rt_fifo);
    if (aff.mlock) {
        pin_rep.mlock_ok = mm::lock_process_memory();
    }
    std::printf(
        "[affinity] cpus=%d numa_nodes=%d hot_cpu=%d(actual=%d,ok=%d) exec_cpu=%d numa_node=%d(mem_ok=%d) mlock=%d rt_fifo=%d busy_poll=%dus\n",
        topo.num_cpus, topo.num_nodes, aff.hot_cpu, mm::current_cpu_id(), pin_rep.affinity_ok ? 1 : 0,
        aff.exec_cpu, aff.numa_node, pin_rep.numa_mem_ok ? 1 : 0,
        pin_rep.mlock_ok ? 1 : 0, pin_rep.rt_fifo_ok ? 1 : 0, aff.busy_poll_us);
    std::fflush(stdout);

    LoadedConfig lc{};
    lc.limits.max_position = to_qty(100.0);
    lc.limits.max_order_qty = to_qty(10.0);
    lc.limits.max_notional = 500'000.0;
    lc.limits.max_orders_per_sec = 50;
    lc.limits.max_price_deviation_bps = 200;
    lc.limits.max_open_orders = 16;
    lc.limits.max_loss = 100'000.0;

    if (!config_path.empty()) {
        std::string err;
        if (!load_toml_config(config_path, lc, err)) {
            std::fprintf(stderr, "config error: %s\n", err.c_str());
            return 1;
        }
    }
    if (okx) lc.venue = "okx";
    else if (binance_bitget) lc.venue = "binance+bitget";
    else if (binance) lc.venue = "binance";

    const bool use_auto_chain = cli_auto_chain || lc.auto_chain;
    const std::size_t max_c = cli_max_contracts > 0 ? cli_max_contracts : lc.max_contracts;
    const double lot = cli_lot > 0.0 ? cli_lot : lc.default_lot;

    if (paper) return run_paper(lc, steps);
    if (lc.venue == "okx") return run_okx_live(lc, dry_run, steps, fee_tier, aff);
    if (!config_path.empty() || binance || binance_bitget) {
        return run_ws_live(lc, dry_run, steps, use_auto_chain, max_c, lot,
                           duration_secs, report_secs, sim_log_path, fee_tier, aff);
    }
    return run_paper(lc, steps);
}
