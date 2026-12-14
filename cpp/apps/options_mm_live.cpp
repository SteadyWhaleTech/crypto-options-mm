// 用途：C++20 低延迟期权做市实盘/纸面入口（双 WS wait_sockets + rigtorp SPSC 异步执行线程）。
// 用法：
//   ./options_mm_live --paper --steps 500 [--config config/binance.paper.example.toml]
//   ./options_mm_live --config config/binance.paper.example.toml --dry-run --steps 50
//   ./options_mm_live --config config/binance_bitget.paper.example.toml --dry-run --steps 50

#include "mm/hist.hpp"
#include "mm/tls.hpp"
#include "options/async_exec.hpp"
#include "options/config.hpp"
#include "options/engine.hpp"
#include "options/okx.hpp"
#include "options/venues.hpp"

#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <random>
#include <string>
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

int run_okx_live(const LoadedConfig& lc, bool dry_run, int max_events, const std::string& fee_tier) {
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
    async_exec.start();

    EngineConfig cfg = lc.engine;
    cfg.paper_matching = dry_run;
    if (fee_tier == "vip0") { cfg.opt_maker_index_bps = 3.0; cfg.fut_taker_cost_bps = 5.5; }
    else if (fee_tier == "vip4") { cfg.opt_maker_index_bps = 1.5; cfg.fut_taker_cost_bps = 3.5; }
    else if (fee_tier == "vip8") { cfg.opt_maker_index_bps = 0.0; cfg.fut_taker_cost_bps = 2.0; cfg.fee_bps = 0.0; }
    else if (fee_tier == "mm") { cfg.opt_maker_index_bps = -1.0; cfg.fut_taker_cost_bps = 1.2; }
    OptionsMmEngine<64> eng(cfg, lc.limits, async_exec);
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
    ws.connect(sync_exec.ws_url());
    ws.send_text(sync_exec.subscribe_payload(opt_syms));

    mm::WsClient* socks[1] = {&ws};
    bool ready[1] = {false};
    uint64_t last_ping_ns = mm::mono_ns();
    mm::LatencyHist hist;
    int seen = 0;

    while (!g_stop.load(std::memory_order_relaxed) && (max_events <= 0 || seen < max_events)) {
        mm::wait_sockets(socks, 1, 500, ready);
        const uint64_t now_ns = mm::mono_ns();
        if (now_ns - last_ping_ns >= 25'000'000'000ull) {
            ws.send_text("ping");
            last_ping_ns = now_ns;
        }
        if (!ready[0]) continue;
        const auto msg = mm::read_frame(ws, 50);
        if (msg.kind != mm::WsReadKind::Message) continue;
        std::string_view inst;
        double bid = 0.0, ask = 0.0;
        if (!fast_parse_okx_bbo(msg.text, inst, bid, ask)) continue;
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

    ws.close();
    async_exec.stop();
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
                const std::string& fee_tier) {
    const bool use_bitget = (lc.venue == "binance+bitget");

    BinanceConfig bn{};
    bn.underlying = lc.underlying;
    bn.testnet = lc.testnet;
    bn.dry_run = dry_run;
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

    // 无锁 SPSC 异步执行线程：保证热路径 WS 循环不阻塞于 REST 网络 RTT
    AsyncExecutionWorker async_exec(sync_exec, 1024);
    async_exec.start();

    EngineConfig cfg = lc.engine;
    cfg.paper_matching = dry_run;
    if (fee_tier == "vip0") { cfg.opt_maker_index_bps = 3.0; cfg.fut_taker_cost_bps = 5.5; }
    else if (fee_tier == "vip4") { cfg.opt_maker_index_bps = 1.5; cfg.fut_taker_cost_bps = 3.5; }
    else if (fee_tier == "vip8") { cfg.opt_maker_index_bps = 0.0; cfg.fut_taker_cost_bps = 2.0; cfg.fee_bps = 0.0; }
    else if (fee_tier == "mm") { cfg.opt_maker_index_bps = -1.0; cfg.fut_taker_cost_bps = 1.2; }
    OptionsMmEngine<64> eng(cfg, lc.limits, async_exec);

    // 自动从 Binance /eapi/v1/exchangeInfo 拉取当周 ATM 活跃期权链
    if (auto_chain || lc.instruments.empty()) {
        double spot_ref = bn_exec.fetch_fapi_mid();
        if (spot_ref <= 0.0) spot_ref = 50'000.0;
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

    // 启动对账：实盘模式恢复期权链持仓 + 永续仓位基线
    std::string listen_key;
    if (!dry_run) {
        const double init_fut = use_bitget ? comp_exec.bitget().fetch_futures_position()
                                           : bn_exec.fetch_futures_position();
        eng.set_futures_pos(init_fut);
        const auto opt_pos = bn_exec.fetch_option_positions();
        for (const auto& [sym, qty] : opt_pos) {
            const int idx = eng.book().find_symbol(sym);
            if (idx >= 0) eng.book().slot(static_cast<std::size_t>(idx)).position = qty;
        }
        listen_key = bn_exec.create_eapi_listen_key();
        if (listen_key.empty()) {
            std::fprintf(stderr, "REFUSED: failed to create Binance eapi listenKey for live private exec stream\n");
            async_exec.stop();
            return 3;
        }
    }

    std::vector<std::string> opt_syms;
    opt_syms.reserve(eng.book().size());
    for (std::size_t i = 0; i < eng.book().size(); ++i) {
        opt_syms.emplace_back(eng.book().slot(i).spec.symbol_view());
    }

    mm::WsClient ws_perp;
    mm::WsClient ws_eapi;
    mm::WsClient ws_priv;

    if (use_bitget) {
        ws_perp.connect(comp_exec.bitget().ws_url());
        ws_perp.send_text(comp_exec.bitget().subscribe_payload());
    } else {
        ws_perp.connect(bn_exec.fapi_ws());
        std::string low = lc.underlying;
        for (char& c : low) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        ws_perp.send_text("{\"method\":\"SUBSCRIBE\",\"params\":[\"" + low + "@bookTicker\"],\"id\":2}");
    }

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

    mm::WsClient* socks[3] = {
        &ws_perp,
        eapi_open ? &ws_eapi : nullptr,
        priv_open ? &ws_priv : nullptr,
    };
    bool ready[3] = {false, false, false};
    uint64_t last_bg_ping_ns = mm::mono_ns();
    uint64_t last_lk_keepalive_ns = mm::mono_ns();
    const uint64_t start_ns = mm::mono_ns();
    uint64_t last_report_ns = start_ns;
    double last_spot_mid = 0.0;
    mm::LatencyHist hist;
    int seen = 0;
    int opt_events = 0;
    bool disconnected = false;

    std::ofstream sim_log;
    if (!sim_log_path.empty()) {
        sim_log.open(sim_log_path, std::ios::app);
    }

    auto emit_status = [&](uint64_t now_ns) {
        const double elapsed_s = static_cast<double>(now_ns - start_ns) / 1e9;
        const double mtm = eng.mark_to_market();
        const auto& pg = eng.portfolio().total;
        std::printf(
            "[实盘仿真] t=%5.1fs | 档位=%s | BTC=%.2f | 行情=%d(期权=%d) | 成交=%llu | 跳动全撤=%llu | "
            "组合Delta=%+.4f | 永续=%+.4f | 净费=$%+.2f | 仿真MTM=$%+.2f | p50=%llu ns\n",
            elapsed_s, fee_tier.empty() ? "default" : fee_tier.c_str(), last_spot_mid,
            seen, opt_events,
            static_cast<unsigned long long>(eng.fills_count()),
            static_cast<unsigned long long>(eng.cancel_on_move_count()),
            pg.delta, eng.futures_pos(), eng.fees_usd(), mtm,
            static_cast<unsigned long long>(hist.percentile(mm::Stage::Quote, 50)));
        std::fflush(stdout);
        if (sim_log.is_open()) {
            sim_log << "{\"elapsed_s\":" << elapsed_s
                    << ",\"fee_tier\":\"" << (fee_tier.empty() ? "default" : fee_tier) << "\""
                    << ",\"btc_mid\":" << last_spot_mid
                    << ",\"events\":" << seen << ",\"opt_events\":" << opt_events
                    << ",\"fills\":" << eng.fills_count()
                    << ",\"cancel_on_move\":" << eng.cancel_on_move_count()
                    << ",\"port_delta\":" << pg.delta << ",\"port_vega\":" << pg.vega
                    << ",\"futures_pos\":" << eng.futures_pos()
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
        mm::wait_sockets(socks, 3, 500, ready);
        const uint64_t now_ns = mm::mono_ns();
        if (report_secs > 0 && now_ns - last_report_ns >= static_cast<uint64_t>(report_secs) * 1'000'000'000ull) {
            emit_status(now_ns);
            last_report_ns = now_ns;
        }
        if (use_bitget && now_ns - last_bg_ping_ns >= 25'000'000'000ull) {
            ws_perp.send_text("ping");
            last_bg_ping_ns = now_ns;
        }
        // 每 25 分钟为 Binance eapi listenKey 续期（有效期 60 分钟）
        if (priv_open && now_ns - last_lk_keepalive_ns >= 1500'000'000'000ull) {
            (void)bn_exec.keepalive_eapi_listen_key(listen_key);
            last_lk_keepalive_ns = now_ns;
        }

        // Socket 2（最高优先级）：私有成交/撤单回报直接进 OMS 并立即触发对冲
        if (priv_open && ready[2]) {
            const auto msg = mm::read_frame(ws_priv, 50);
            if (msg.kind == mm::WsReadKind::Closed) {
                disconnected = true;
                break;
            }
            if (msg.kind == mm::WsReadKind::Message) {
                std::string_view sym;
                mm::ExecEvent ev{};
                if (fast_parse_eapi_order_update(msg.text, sym, ev)) {
                    eng.on_exec_report(sym, ev, static_cast<int64_t>(mm::mono_ns()));
                }
            }
        }

        // Socket 0：永续标的盘口（触发 cancel-on-move + 全链重算 + 对冲）
        if (ready[0]) {
            const auto msg = mm::read_frame(ws_perp, 50);
            if (msg.kind == mm::WsReadKind::Closed) {
                disconnected = true;
                break;
            }
            if (msg.kind == mm::WsReadKind::Message) {
                double bid = 0.0, ask = 0.0;
                std::string_view sym;
                const bool ok = use_bitget ? fast_parse_bitget_bbo(msg.text, bid, ask)
                                           : fast_parse_eapi_bbo(msg.text, sym, bid, ask);
                if (ok) {
                    last_spot_mid = 0.5 * (bid + ask);
                    const uint64_t t0 = mm::mono_ns();
                    eng.on_underlying_bbo(bid, ask, static_cast<int64_t>(t0));
                    hist.add(mm::Stage::Quote, mm::mono_ns() - t0);
                    ++seen;
                }
            }
        }

        // Socket 1：期权链盘口
        if (eapi_open && ready[1]) {
            const auto msg = mm::read_frame(ws_eapi, 50);
            if (msg.kind == mm::WsReadKind::Closed) {
                if (!dry_run) {
                    disconnected = true;
                    break;
                }
                eapi_open = false;
                socks[1] = nullptr;
            } else if (msg.kind == mm::WsReadKind::Message) {
                double bid = 0.0, ask = 0.0;
                std::string_view sym;
                if (fast_parse_eapi_bbo(msg.text, sym, bid, ask)) {
                    const int idx = eng.book().find_symbol(sym);
                    if (idx >= 0) {
                        const uint64_t t0 = mm::mono_ns();
                        eng.on_option_bbo(static_cast<std::size_t>(idx), bid, ask, static_cast<int64_t>(t0));
                        hist.add(mm::Stage::Book, mm::mono_ns() - t0);
                        ++seen;
                        ++opt_events;
                    }
                }
            }
        }
    }

    ws_perp.close();
    if (eapi_open) ws_eapi.close();
    if (priv_open) ws_priv.close();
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
        else if (std::strcmp(argv[i], "--max-contracts") == 0 && i + 1 < argc) {
            cli_max_contracts = static_cast<std::size_t>(std::atoi(argv[++i]));
        } else if (std::strcmp(argv[i], "--lot") == 0 && i + 1 < argc) {
            cli_lot = std::atof(argv[++i]);
        } else if (std::strcmp(argv[i], "--duration-secs") == 0 && i + 1 < argc) {
            duration_secs = std::atoi(argv[++i]);
        } else if (std::strcmp(argv[i], "--report-secs") == 0 && i + 1 < argc) {
            report_secs = std::atoi(argv[++i]);
        } else if (std::strcmp(argv[i], "--sim-log") == 0 && i + 1 < argc) {
            sim_log_path = argv[++i];
        } else if (std::strcmp(argv[i], "--fee-tier") == 0 && i + 1 < argc) {
            fee_tier = argv[++i];
        } else if (std::strcmp(argv[i], "--steps") == 0 && i + 1 < argc) steps = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--config") == 0 && i + 1 < argc) config_path = argv[++i];
    }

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
    if (lc.venue == "okx") return run_okx_live(lc, dry_run, steps, fee_tier);
    if (!config_path.empty() || binance || binance_bitget) {
        return run_ws_live(lc, dry_run, steps, use_auto_chain, max_c, lot,
                           duration_secs, report_secs, sim_log_path, fee_tier);
    }
    return run_paper(lc, steps);
}
