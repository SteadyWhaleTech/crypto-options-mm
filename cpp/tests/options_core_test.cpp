#include "options/async_exec.hpp"
#include "options/book.hpp"
#include "options/bucket_risk.hpp"
#include "options/config.hpp"
#include "options/engine.hpp"
#include "options/microprice.hpp"
#include "options/okx.hpp"
#include "options/pricing.hpp"
#include "options/shadow_hedge.hpp"
#include "options/svi_surface.hpp"
#include "options/tick_wal.hpp"
#include "options/venues.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

using namespace options;

namespace {

int g_failures = 0;

void check(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        ++g_failures;
    }
}

void check_near(double a, double b, double eps, const char* msg) {
    if (!(std::fabs(a - b) <= eps)) {
        std::fprintf(stderr, "FAIL: %s (got=%.10g expected=%.10g eps=%.3g)\n", msg, a, b, eps);
        ++g_failures;
    }
}

void test_pricing_and_iv() {
    const double f = 100'000.0, k = 100'000.0, tau = 30.0 / 365.0, sigma = 0.60;
    const Greeks c = black76_greeks(f, k, tau, sigma, 0.0, OptionKind::Call);
    const Greeks p = black76_greeks(f, k, tau, sigma, 0.0, OptionKind::Put);
    // Put-Call Parity: C - P = F - K = 0
    check_near(c.price - p.price, 0.0, 1e-6, "put-call parity ATM");
    check_near(c.delta - p.delta, 1.0, 1e-6, "delta parity ATM");

    // IV recovery across strikes & kinds
    for (double strike : {85'000.0, 100'000.0, 115'000.0}) {
        for (OptionKind kind : {OptionKind::Call, OptionKind::Put}) {
            const Greeks g = black76_greeks(f, strike, tau, 0.72, 0.0, kind);
            const double iv = implied_vol(g.price, f, strike, tau, 0.0, kind);
            check_near(iv, 0.72, 1e-6, "implied_vol recovery");
        }
    }
}

void test_chain_book_and_currency_equivalence() {
    const double f = 100'000.0, tau = 30.0 / 365.0, sigma = 0.60;
    ChainBook<16> lin(Settlement::Linear);
    ChainBook<16> inv(Settlement::Inverse);

    InstrumentSpec sc{};
    sc.set_symbol("BTC-260130-100000-C");
    sc.strike = 100'000.0;
    sc.kind = OptionKind::Call;
    sc.tau = tau;
    sc.contract_size = 1.0;

    InstrumentSpec sp = sc;
    sp.set_symbol("BTC-260130-100000-P");
    sp.kind = OptionKind::Put;

    const int ic = lin.add_contract(sc);
    const int ip = lin.add_contract(sp);
    const int iic = inv.add_contract(sc);
    const int iip = inv.add_contract(sp);

    const double c_usd = black76_greeks(f, 100'000.0, tau, sigma, 0.0, OptionKind::Call).price;
    const double p_usd = black76_greeks(f, 100'000.0, tau, sigma, 0.0, OptionKind::Put).price;

    lin.slot(ic).bbo = Bbo{c_usd, c_usd, 1};
    lin.slot(ip).bbo = Bbo{p_usd, p_usd, 1};
    lin.slot(ic).position = 1.0;
    lin.slot(ip).position = -1.0;
    lin.update_all(f, 0.0);

    inv.slot(iic).bbo = Bbo{c_usd / f, c_usd / f, 1};
    inv.slot(iip).bbo = Bbo{p_usd / f, p_usd / f, 1};
    inv.slot(iic).position = 1.0;
    inv.slot(iip).position = -1.0;
    inv.update_all(f, 0.0);

    const PortfolioGreeks pl = lin.aggregate();
    const PortfolioGreeks pi = inv.aggregate();
    check_near(pl.total.delta, 1.0, 1e-5, "synthetic forward delta=1");
    check_near(pl.total.gamma, 0.0, 1e-9, "synthetic forward gamma=0");
    check_near(pl.total.vega, 0.0, 1e-4, "synthetic forward vega=0");
    check_near(pl.total.delta, pi.total.delta, 1e-8, "linear vs inverse delta match");
    check_near(pl.option_mv_usd, pi.option_mv_usd, 1e-6, "linear vs inverse mv match");
}

void test_engine_cancel_on_move_and_portfolio_hedge() {
    PaperExecution exec;
    EngineConfig cfg{};
    cfg.settlement = Settlement::Linear;
    cfg.quoter.base_half_spread = 10.0;
    cfg.quoter.max_size = 1.0;
    cfg.spot_vol.spot_vol_beta = 0.0;
    cfg.hedge_band = 0.01;
    cfg.cancel_on_move_bps = 10.0;

    mm::RiskLimits lim{};
    lim.max_position = to_qty(100.0);
    lim.max_order_qty = to_qty(10.0);
    lim.max_notional = 1'000'000.0;
    lim.max_orders_per_sec = 100;
    lim.max_price_deviation_bps = 500;
    lim.max_open_orders = 16;
    lim.max_loss = 100'000.0;

    OptionsMmEngine<16> eng(cfg, lim, exec);
    InstrumentSpec sc{};
    sc.set_symbol("BTC-260130-100000-C");
    sc.strike = 100'000.0;
    sc.kind = OptionKind::Call;
    sc.tau = 30.0 / 365.0;
    sc.lot = 0.1;
    sc.tick = 5.0;
    sc.step = 0.01;
    InstrumentSpec sp = sc;
    sp.set_symbol("BTC-260130-100000-P");
    sp.kind = OptionKind::Put;

    const int ic = eng.book().add_contract(sc);
    const int ip = eng.book().add_contract(sp);

    eng.on_underlying_bbo(99'995.0, 100'005.0, 1'000'000'000LL);
    check(eng.book().total_open_orders() == 4, "2 contracts x 2 sides = 4 live orders");
    check_near(eng.futures_pos(), 0.0, 1e-6, "zero pos => zero hedge");

    // 注入合成远期仓位（+1 Call, -1 Put）并触发标的跳动 > 10 bps
    eng.book().slot(ic).position = 1.0;
    eng.book().slot(ip).position = -1.0;
    eng.on_underlying_bbo(100'195.0, 100'205.0, 2'000'000'000LL);
    check(eng.cancel_on_move_count() == 1, "cancel-on-move fired on 20bps jump");
    check_near(eng.futures_pos(), -1.0, 1e-4, "portfolio delta hedged to -1.0");
    check(exec.hedges >= 1, "hedge order dispatched to execution");
}

void test_fast_parsers_and_signatures() {
    // Binance eapi fast parser
    std::string_view sym;
    double bid = 0.0, ask = 0.0;
    const std::string_view bn_msg =
        R"({"stream":"btc-260130-100000-c@bookTicker","data":{"e":"bookTicker","s":"BTC-260130-100000-C","b":"2495.5","B":"1.2","a":"2505.0","A":"0.8"}})";
    check(fast_parse_eapi_bbo(bn_msg, sym, bid, ask), "fast_parse_eapi_bbo ok");
    check(sym == "BTC-260130-100000-C", "eapi symbol");
    check_near(bid, 2495.5, 1e-8, "eapi bid");
    check_near(ask, 2505.0, 1e-8, "eapi ask");

    // Bitget ticker fast parser
    double bg_b = 0.0, bg_a = 0.0;
    const std::string_view bg_msg =
        R"({"arg":{"instType":"USDT-FUTURES","channel":"ticker","instId":"BTCUSDT"},"data":[{"instId":"BTCUSDT","bidPr":"99998.5","askPr":"100000.5","ts":"1700000000500"}]})";
    check(fast_parse_bitget_bbo(bg_msg, bg_b, bg_a), "fast_parse_bitget_bbo ok");
    check_near(bg_b, 99'998.5, 1e-8, "bitget bid");
    check_near(bg_a, 100'000.5, 1e-8, "bitget ask");

    // Binance HMAC-SHA256 & Bitget Base64 HMAC-SHA256
    const std::string signed_q = sign_binance_query("symbol=BTCUSDT&timestamp=1700000000000", "sec123");
    check(signed_q.find("&signature=") != std::string::npos, "binance sig present");
    const auto hdrs = build_bitget_headers("k", "s", "p", "POST", "/api/v2/mix/order/place-order", "{}", true, "1700000000000");
    bool has_pap = false;
    for (const auto& [k, v] : hdrs) {
        if (k == "paptrading" && v == "1") has_pap = true;
    }
    check(has_pap, "bitget demo header paptrading=1");
}

void test_async_spsc_execution_worker() {
    PaperExecution sink;
    AsyncExecutionWorker worker(sink, 128);
    worker.start();
    for (int i = 0; i < 40; ++i) {
        check(worker.place_option_post_only(0, "BTC-260130-100000-C", mm::Side::Buy, 2500.0, 0.1, mm::ClientId{static_cast<uint64_t>(i + 1)}), "spsc place");
    }
    check(worker.cancel_option(0, "BTC-260130-100000-C", mm::ClientId{1}), "spsc cancel");
    check(worker.hedge_futures(mm::Side::Sell, 0.25, 100'000.0), "spsc hedge");
    worker.cancel_all_options();
    worker.stop();

    check(worker.dropped() == 0, "spsc zero drops");
    check(worker.executed() == 43, "spsc drained all 43 cmds");
    check(sink.cancels >= 1, "cancel_all_options executed");
    check(sink.places + sink.cancels + worker.coalesced_saved() == 42,
          "spsc coalescing conservation (dispatched + saved == 42)");
    check(sink.hedges == 1, "sink hedges == 1");
}

void test_reconcile_parsers_and_toml_config() {
    const double fpos = parse_fapi_position_amt(
        R"([{"symbol":"ETHUSDT","positionAmt":"1.5"},{"symbol":"BTCUSDT","positionAmt":"-0.375"}])",
        "BTCUSDT");
    check_near(fpos, -0.375, 1e-8, "parse_fapi_position_amt");

    const double bpos = parse_bitget_position_amt(
        R"({"code":"00000","data":[{"symbol":"BTCUSDT","holdSide":"long","total":"0.20"},{"symbol":"BTCUSDT","holdSide":"short","total":"0.75"}]})",
        "BTCUSDT");
    check_near(bpos, -0.55, 1e-8, "parse_bitget_position_amt");

    // 尝试从项目根目录或 build 目录加载真实示例配置
    LoadedConfig lc{};
    std::string err;
    const char* paths[] = {
        "config/binance_bitget.paper.example.toml",
        "../config/binance_bitget.paper.example.toml",
        "../../config/binance_bitget.paper.example.toml",
    };
    bool loaded = false;
    for (const char* p : paths) {
        if (load_toml_config(p, lc, err)) { loaded = true; break; }
    }
    check(loaded, "load binance_bitget.paper.example.toml");
    if (loaded) {
        check(lc.venue == "binance+bitget", "toml venue == binance+bitget");
        check(lc.bitget_demo, "toml bitget_demo == true");
        check(lc.instruments.size() == 4, "toml 4 option instruments");
        check_near(lc.engine.quoter.base_half_spread, 10.0, 1e-9, "toml base_half_spread");
    }
}

void test_okx_protocol_and_config() {
    // OKX bbo-tbt & tickers fast parser
    std::string_view inst;
    double bid = 0.0, ask = 0.0;
    const std::string_view bbo_msg =
        R"({"arg":{"channel":"bbo-tbt","instId":"BTC-USDT-SWAP"},"data":[{"asks":[["47050.5","12","0","2"]],"bids":[["47050.1","8","0","1"]],"ts":"1700000000123"}]})";
    check(fast_parse_okx_bbo(bbo_msg, inst, bid, ask), "okx bbo-tbt parse");
    check(inst == "BTC-USDT-SWAP", "okx bbo-tbt instId");
    check_near(bid, 47050.1, 1e-8, "okx bbo-tbt bid");
    check_near(ask, 47050.5, 1e-8, "okx bbo-tbt ask");

    const std::string_view tk_msg =
        R"({"arg":{"channel":"tickers","instId":"BTC-USD-261225-47000-C"},"data":[{"instId":"BTC-USD-261225-47000-C","bidPx":"0.025","askPx":"0.026"}]})";
    check(fast_parse_okx_bbo(tk_msg, inst, bid, ask), "okx tickers parse");
    check(inst == "BTC-USD-261225-47000-C", "okx tickers instId");
    check_near(bid, 0.025, 1e-9, "okx tickers bid");
    check_near(ask, 0.026, 1e-9, "okx tickers ask");

    // OKX headers & x-simulated-trading: 1
    const auto hdrs = build_okx_headers("k", "s", "p", "POST", "/api/v5/trade/order", "{}", true, "2026-12-15T00:00:00.000Z");
    bool has_sim = false;
    for (const auto& [k, v] : hdrs) {
        if (k == "x-simulated-trading" && v == "1") has_sim = true;
    }
    check(has_sim, "okx demo header x-simulated-trading=1");

    // OKX position parser
    const double opos = parse_okx_position_amt(
        R"({"code":"0","data":[{"instId":"BTC-USDT-SWAP","pos":"-2.5"}]})",
        "BTC-USDT-SWAP");
    check_near(opos, -2.5, 1e-8, "parse_okx_position_amt");

    // OKX config load
    LoadedConfig lc{};
    std::string err;
    const char* paths[] = {
        "config/okx.paper.example.toml",
        "../config/okx.paper.example.toml",
        "../../config/okx.paper.example.toml",
    };
    bool loaded = false;
    for (const char* p : paths) {
        if (load_toml_config(p, lc, err)) { loaded = true; break; }
    }
    check(loaded, "load okx.paper.example.toml");
    if (loaded) {
        check(lc.venue == "okx", "okx toml venue");
        check(lc.engine.settlement == Settlement::Inverse, "okx toml inverse settlement");
        check(lc.okx_demo, "okx toml demo=true");
        check(lc.instruments.size() == 4, "okx toml 4 contracts");
    }
}

void test_binance_auto_chain_and_exec_report() {
    const int64_t now_ms = 1'700'000'000'000LL;
    const int64_t exp1 = now_ms + 7 * 86'400'000LL;
    const int64_t exp2 = now_ms + 30 * 86'400'000LL;
    char ex_json[1024];
    std::snprintf(
        ex_json, sizeof(ex_json),
        R"({"optionSymbols":[)"
        R"({"expiryDate":%lld,"filters":[{"filterType":"PRICE_FILTER","tickSize":"5"},{"filterType":"LOT_SIZE","stepSize":"0.01"}],"symbol":"BTC-NEAR-45000-P","side":"PUT","strikePrice":"45000","underlying":"BTCUSDT","unit":1},)"
        R"({"expiryDate":%lld,"filters":[{"filterType":"PRICE_FILTER","tickSize":"5"},{"filterType":"LOT_SIZE","stepSize":"0.01"}],"symbol":"BTC-NEAR-47000-C","side":"CALL","strikePrice":"47000","underlying":"BTCUSDT","unit":1},)"
        R"({"expiryDate":%lld,"filters":[],"symbol":"BTC-FAR-47000-C","side":"CALL","strikePrice":"47000","underlying":"BTCUSDT","unit":1}])"
        R"(})",
        static_cast<long long>(exp1), static_cast<long long>(exp1), static_cast<long long>(exp2));
    const auto specs = parse_eapi_exchange_info_cpp(ex_json, "BTCUSDT", 47'000.0, 4, now_ms);
    check(specs.size() == 2, "auto-chain selects nearest expiry only");
    if (!specs.empty()) {
        check(specs[0].symbol_view() == "BTC-NEAR-47000-C", "auto-chain sorts ATM first");
    }

    // ORDER_TRADE_UPDATE 零分配解析 + on_exec_report 触发 OMS 成交与永续对冲
    std::string_view sym;
    mm::ExecEvent ev{};
    const std::string_view upd =
        R"({"e":"ORDER_TRADE_UPDATE","E":1700000000500,"o":[{"s":"BTC-NEAR-47000-C","c":"mm1","X":"FILLED","p":"2500","ap":"2500","z":"0.5"}]})";
    check(fast_parse_eapi_order_update(upd, sym, ev), "fast_parse_eapi_order_update ok");
    check(sym == "BTC-NEAR-47000-C", "exec report symbol");
    check(ev.client_id.v == 1 && ev.status == mm::RemoteStatus::Filled, "exec report status");

    PaperExecution exec;
    EngineConfig cfg{};
    cfg.paper_matching = false;
    cfg.hedge_band = 0.01;
    cfg.spot_vol.spot_vol_beta = 0.0;
    mm::RiskLimits lim{};
    lim.max_position = to_qty(100.0);
    lim.max_order_qty = to_qty(10.0);
    lim.max_notional = 1'000'000.0;
    lim.max_orders_per_sec = 50;
    lim.max_price_deviation_bps = 500;
    lim.max_open_orders = 16;
    lim.max_loss = 100'000.0;

    OptionsMmEngine<16> eng(cfg, lim, exec);
    const int idx = eng.book().add_contract(specs[0]);
    eng.on_underlying_bbo(46'995.0, 47'005.0, 1'000'000'000LL);
    // 手动确认 mm1 存在后喂入成交回报
    check(eng.book().slot(idx).oms.working(mm::Side::Buy) != nullptr, "working buy order exists");
    ev.client_id = eng.book().slot(idx).oms.working(mm::Side::Buy)->client_id;
    eng.on_exec_report("BTC-NEAR-47000-C", ev, 2'000'000'000LL);
    check(eng.fills_count() == 1, "on_exec_report recorded 1 fill");
    check_near(eng.book().slot(idx).position, 0.5, 1e-8, "position updated to +0.5");
    check(eng.futures_pos() < -0.2, "futures hedge triggered on private fill");

    // eapi 持仓对账解析 & 私有 WS URL & binance.live.example.toml
    const auto opos = parse_eapi_positions_cpp(
        R"([{"symbol":"BTC-NEAR-47000-C","side":"LONG","quantity":"0.25"},{"symbol":"BTC-NEAR-45000-P","side":"SHORT","quantity":"0.40"}])");
    check(opos.size() == 2, "parse_eapi_positions_cpp 2 rows");
    if (opos.size() == 2) {
        check_near(opos[0].second, 0.25, 1e-8, "eapi long pos");
        check_near(opos[1].second, -0.40, 1e-8, "eapi short pos");
    }

    BinanceConfig bn_live{};
    bn_live.testnet = false;
    BinanceEapiFapiExecution bn_exec(bn_live);
    check(bn_exec.eapi_private_ws("lk123") == "wss://fstream.binance.com/private/ws/lk123",
          "eapi mainnet private ws url");

    LoadedConfig lcfg{};
    std::string lerr;
    const char* lpaths[] = {
        "config/binance.live.example.toml",
        "../config/binance.live.example.toml",
        "../../config/binance.live.example.toml",
    };
    bool lloaded = false;
    for (const char* p : lpaths) {
        if (load_toml_config(p, lcfg, lerr)) { lloaded = true; break; }
    }
    check(lloaded, "load binance.live.example.toml");
    if (lloaded) {
        check(lcfg.mode == "live" && lcfg.confirm_live.empty(), "live config fail-closed by default");
        check(!lcfg.testnet && lcfg.auto_chain && lcfg.max_contracts == 6, "live mainnet auto_chain=true");
        check_near(lcfg.default_lot, 0.01, 1e-9, "live starter lot=0.01");
        check_near(lcfg.limits.max_loss, 50.0, 1e-9, "live max_loss=50");
        check(lcfg.engine.require_live_option_bbo && lcfg.engine.post_only_bbo_clamp,
              "live BBO gate & post-only clamp enabled");
        check_near(lcfg.engine.max_leverage, 1.50, 1e-9, "live L_max=1.5");
    }
}

void test_live_bbo_gate_post_only_clamp_and_leverage_cap() {
    PaperExecution exec;
    EngineConfig cfg{};
    cfg.require_live_option_bbo = true;
    cfg.post_only_bbo_clamp = true;
    cfg.account_equity_usd = 10'000.0;
    cfg.max_leverage = 0.50;
    cfg.quoter.base_half_spread = 5.0;
    cfg.quoter.max_size = 1.0;

    mm::RiskLimits lim{};
    lim.max_position = to_qty(100.0);
    lim.max_order_qty = to_qty(10.0);
    lim.max_notional = 1'000'000.0;
    lim.max_orders_per_sec = 100;
    lim.max_price_deviation_bps = 2000;
    lim.max_open_orders = 16;
    lim.max_loss = 100'000.0;

    OptionsMmEngine<8> eng(cfg, lim, exec);
    InstrumentSpec sp{};
    sp.set_symbol("BTC-TEST-50000-C");
    sp.strike = 50'000.0;
    sp.kind = OptionKind::Call;
    sp.tau = 7.0 / 365.0;
    sp.iv_fallback = 0.80;  // 故意设高 fallback IV
    sp.lot = 0.1;
    sp.tick = 5.0;
    sp.step = 0.01;
    const int idx = eng.book().add_contract(sp);

    // 1) 未收到真实期权 BBO 前，绝不挂单（防冷启动被扫）
    eng.on_underlying_bbo(49'995.0, 50'005.0, 1'000'000'000LL);
    check(eng.book().total_open_orders() == 0, "require_live_option_bbo blocks pre-BBO quote");

    // 2) 收到真实期权 BBO（bid=1000, ask=1010）后才挂单，且 post-only 严格不穿价
    eng.on_option_bbo(idx, 1000.0, 1010.0, 2'000'000'000LL);
    const mm::Order* bid_o = eng.book().slot(idx).oms.working(mm::Side::Buy);
    const mm::Order* ask_o = eng.book().slot(idx).oms.working(mm::Side::Sell);
    check(bid_o != nullptr && ask_o != nullptr, "quotes placed after live BBO");
    if (bid_o && ask_o) {
        check(bid_o->price.to_f64() < 1010.0, "post-only bid strictly below live ask");
        check(ask_o->price.to_f64() > 1000.0, "post-only ask strictly above live bid");
    }

    // 3) 注入大空头仓位突破 max_leverage=0.5 → 禁止继续卖（扩仓），只保留买（减仓）
    eng.book().slot(idx).position = -2.0;  // margin ≈ 2*(5000+1005)=12010 > 0.5*10000
    eng.on_underlying_bbo(49'995.0, 50'005.0, 3'000'000'000LL);
    check(eng.book().slot(idx).oms.working(mm::Side::Sell) == nullptr, "L_max blocks expanding sell");
    check(eng.book().slot(idx).oms.working(mm::Side::Buy) != nullptr, "L_max keeps reducing buy");
}

void test_svi_surface_microprice_bucket_and_wal() {
    // 1) Gatheral SVI 无套利拟合与局部偏斜
    const double f = 50'000.0, tau = 7.0 / 365.0;
    SviParams truth{};
    truth.a = 0.004; truth.b = 0.04; truth.rho = -0.35; truth.m = 0.01; truth.sigma = 0.14; truth.tau = tau;
    truth.project_no_arb();
    SviObs obs[5]{};
    const double ks[5] = {44'000.0, 47'000.0, 50'000.0, 53'000.0, 56'000.0};
    for (int i = 0; i < 5; ++i) {
        const double iv = truth.iv(f, ks[i]);
        obs[i] = SviObs{std::log(ks[i] / f), iv * iv * tau, 1.0};
    }
    const SviParams fitted = SviSurfaceFitter::fit(obs, 5, tau);
    check(fitted.calibrated, "SVI calibrated");
    check(fitted.rmse_iv < 0.005, "SVI RMSE < 0.5 vol pts");
    check(fitted.b * (1.0 + std::fabs(fitted.rho)) <= 2.0, "SVI satisfies Roger Lee no-arb bound");
    check(fitted.local_spot_vol_beta(f, 50'000.0) > 0.0 || std::isfinite(fitted.local_spot_vol_beta(f, 50'000.0)),
          "SVI local spot_vol_beta finite");

    // 2) 跨所微价领先与预测性撤单
    PaperExecution exec;
    EngineConfig cfg{};
    cfg.use_svi_surface = true;
    cfg.use_bucket_risk = true;
    cfg.micro_cfg.lead_cancel_bps = 6.0;
    cfg.bucket_limits.max_abs_vega = {500.0, 500.0, 500.0};  // 允许 0.1 lot ATM (Vega~276)，阻断 2.0 lot (Vega~5520)
    mm::RiskLimits lim{};
    lim.max_position = to_qty(100.0);
    lim.max_order_qty = to_qty(10.0);
    lim.max_notional = 1'000'000.0;
    lim.max_orders_per_sec = 200;
    lim.max_price_deviation_bps = 1500;
    lim.max_open_orders = 16;
    lim.max_loss = 100'000.0;

    OptionsMmEngine<8> eng(cfg, lim, exec);
    InstrumentSpec sp{};
    sp.set_symbol("BTC-SVI-50000-C");
    sp.strike = 50'000.0; sp.kind = OptionKind::Call; sp.tau = tau; sp.lot = 0.1; sp.tick = 5.0; sp.step = 0.01;
    const int idx = eng.book().add_contract(sp);

    eng.on_underlying_bbo_qty(49'999.0, 5.0, 50'001.0, 1.0, 1'000'000'000LL);
    check(eng.micro_state().microprice > 50'000.0, "bid-heavy microprice > mid");
    eng.on_ref_underlying_bbo(49'999.0, 50'001.0, 1'000'100'000LL);  // 建立基差
    // OKX 突然领先跳涨 +15 bps → 应立刻触发预测性撤单
    eng.on_ref_underlying_bbo(50'074.0, 50'076.0, 1'000'200'000LL);
    check(eng.predictive_cancel_count() >= 1, "OKX lead-lag triggers predictive cancel");

    // 3) 分桶 Vega 限额阻断扩风险侧
    eng.book().slot(idx).position = 2.0;  // 2 BTC ATM Vega >> 50 USD
    eng.on_underlying_bbo_qty(49'999.0, 2.0, 50'001.0, 2.0, 2'000'000'000LL);
    check(eng.book().slot(idx).oms.working(mm::Side::Buy) == nullptr, "bucket Vega cap blocks expanding Buy");

    // 4) 二进制 Tick WAL 读写闭环
    const std::string wal_p = "/tmp/options_mm_test_wal.bin";
    {
        TickWalWriter w;
        check(w.open(wal_p, {sp}, 12345), "TickWalWriter open");
        TickRecord r{};
        r.recv_ns = 123456; r.feed = 0; r.bid = 49999.0; r.bid_qty = 2.5; r.ask = 50001.0; r.ask_qty = 1.5;
        w.write(r);
        r.recv_ns = 123457; r.feed = 1; r.contract_idx = 0; r.bid = 1200.0; r.ask = 1210.0;
        w.write(r);
    }
    std::vector<InstrumentSpec> loaded_specs;
    std::vector<TickRecord> loaded_recs;
    check(load_tick_wal(wal_p, loaded_specs, loaded_recs), "load_tick_wal ok");
    check(loaded_specs.size() == 1 && loaded_recs.size() == 2, "TickWal roundtrip count");
    std::remove(wal_p.c_str());
}

void test_numa_pin_fast_pricing_and_warm_iv() {
    // 1) Black-76 恒等式 phi(d2)=phi(d1)*F/K 数值无损校验（ITM / ATM / OTM Call & Put）
    const double f = 92'500.0;
    const double tau = 14.0 / 365.0;
    const double sigma = 0.68;
    const double strikes[5] = {75'000.0, 85'000.0, 92'500.0, 100'000.0, 115'000.0};
    for (double k : strikes) {
        for (OptionKind kind : {OptionKind::Call, OptionKind::Put}) {
            const Greeks ref = black76_greeks(f, k, tau, sigma, 0.0, kind);
            const double d1 = (std::log(f / k) + 0.5 * sigma * sigma * tau) / (sigma * std::sqrt(tau));
            const double d2 = d1 - sigma * std::sqrt(tau);
            const double pdf1 = norm_pdf(d1);
            const double pdf2_direct = norm_pdf(d2);
            const double pdf2_ident = pdf1 * (f / k);
            check_near(pdf2_ident, pdf2_direct, 1e-12, "Black-76 phi(d2) identity");
            // 暖启动 IV 必须与冷启动 IV 精度完全一致
            const double iv_cold = implied_vol(ref.price, f, k, tau, 0.0, kind);
            const double iv_warm = implied_vol(ref.price, f, k, tau, 0.0, kind, 0.01, 5.0, 1e-8, 12, 40, sigma * 1.03);
            check_near(iv_warm, sigma, 1e-7, "warm-start IV accuracy");
            check_near(iv_warm, iv_cold, 1e-7, "warm vs cold IV parity");
        }
    }

    // 2) NUMA 拓扑探测 + 线程绑核 + 同 NUMA 兄弟核选择 + ExecCmd 64B 单缓存行校验
    static_assert(sizeof(ExecCmd) == 64, "ExecCmd 64B cache line");
    const auto topo = mm::detect_numa_topology();
    check(topo.num_cpus >= 1 && topo.num_nodes >= 1, "NUMA topology detected");
    const int sib = topo.pick_sibling_cpu(0);
    if (topo.num_cpus >= 2) {
        check(sib != 0 && topo.node_of_cpu(sib) == topo.node_of_cpu(0), "sibling CPU on same NUMA node");
    }
    const auto pin_rep = mm::pin_thread_and_numa(0, topo.node_of_cpu(0), "mm-test", false);
    check(pin_rep.affinity_ok, "pin_thread_and_numa affinity_ok");

    // 3) 跨核同 NUMA 节点 AsyncExecutionWorker 压测排空
    PaperExecution downstream;
    AsyncExecutionWorker worker(downstream, 256);
    worker.start(sib, topo.node_of_cpu(0), false);
    for (int i = 0; i < 64; ++i) {
        check(worker.cancel_option(0, "BTC-261225-92500-C", mm::ClientId{static_cast<uint64_t>(i + 1)}),
              "spsc cancel enqueue");
    }
    worker.stop();
    check(worker.enqueued() == 64 && worker.executed() == 64 && worker.dropped() == 0,
          "pinned dual-core SPSC worker drained 64/64");
}

void test_mm_protocol_batch_mmp_and_queue_sim() {
    // 1) Binance eapi/v1 批量挂单 + MMP + 断线倒计时全撤负载精确校验
    BatchOrderItem items[2]{};
    items[0].contract_idx = 0; items[0].set_symbol("BTC-261225-90000-C");
    items[0].set_side(mm::Side::Buy); items[0].price = 1200.0; items[0].qty = 0.05; items[0].cid = mm::ClientId{11};
    items[1].contract_idx = 0; items[1].set_symbol("BTC-261225-90000-C");
    items[1].set_side(mm::Side::Sell); items[1].price = 1220.0; items[1].qty = 0.05; items[1].cid = mm::ClientId{12};

    const std::string bn_batch = build_binance_batch_orders_json(items, 2, /*enable_mmp=*/true);
    check(bn_batch.find("\"postOnly\":\"true\"") != std::string::npos, "Binance batch postOnly=true");
    check(bn_batch.find("\"isMmp\":\"true\"") != std::string::npos, "Binance batch isMmp=true");
    check(bn_batch.find("\"clientOrderId\":\"mm12\"") != std::string::npos, "Binance batch clientOrderId");

    MmpConfig mmp{};
    mmp.enabled = true; mmp.window_ms = 5000; mmp.frozen_ms = 3000; mmp.qty_limit = 2.5; mmp.delta_limit = 1.2;
    const std::string bn_mmp = build_binance_mmp_set_query("BTCUSDT", mmp, 1700000000000LL);
    check(bn_mmp.find("windowTimeInMilliseconds=5000") != std::string::npos &&
          bn_mmp.find("deltaLimit=1.2") != std::string::npos, "Binance mmpSet query");
    const std::string bn_cod = build_binance_countdown_query("BTCUSDT", 15000, 1700000000000LL);
    check(bn_cod.find("countdownTime=15000") != std::string::npos, "Binance countdownCancelAll query");

    // 2) OKX V5 批量挂单 / 原地批量改单 / 批量撤单 / MMP 配置 JSON 校验
    const std::string okx_amend = build_okx_batch_amend_json(items, 2);
    check(okx_amend.find("\"newPx\":\"1200\"") != std::string::npos &&
          okx_amend.find("\"clOrdId\":\"mm11\"") != std::string::npos, "OKX amend-batch-orders payload");
    const std::string okx_mmp = build_okx_mmp_config_json("BTC-USD", mmp);
    check(okx_mmp.find("\"instFamily\":\"BTC-USD\"") != std::string::npos &&
          okx_mmp.find("\"qtyLimit\":\"2.5\"") != std::string::npos, "OKX mmp-config payload");

    // 3) AsyncExecutionWorker 突发合并（Latest-Wins Coalescing）与陈旧单丢弃校验
    {
        PaperExecution downstream;
        downstream.native_amend = true;
        AsyncExecutionWorker worker(downstream, 256);
        // 先入队再启动后台线程，确保整组突发指令在同一 batch 内被排空并触发合并
        (void)worker.place_option_post_only(0, "BTC-261225-90000-C", mm::Side::Buy, 1100.0, 0.05, mm::ClientId{1});
        (void)worker.place_option_post_only(0, "BTC-261225-90000-C", mm::Side::Sell, 1150.0, 0.05, mm::ClientId{2});
        worker.cancel_all_options();  // 应直接作废前面的 2 笔陈旧挂单！
        (void)worker.amend_option_quote(0, "BTC-261225-90000-C", mm::Side::Buy, 1200.0, 0.05, mm::ClientId{3});
        (void)worker.amend_option_quote(0, "BTC-261225-90000-C", mm::Side::Buy, 1205.0, 0.05, mm::ClientId{3});
        (void)worker.amend_option_quote(1, "BTC-261225-90000-P", mm::Side::Sell, 1300.0, 0.05, mm::ClientId{4});
        (void)worker.hedge_futures(mm::Side::Sell, 0.10, 90'000.0);
        worker.start();
        worker.stop();
        check(downstream.hedges == 1, "coalescer executes hedge_futures");
        check(downstream.places == 0, "CancelAll squashed stale pre-cancel places");
        check(downstream.batch_amends == 1 && downstream.amends == 2,
              "coalescer merged 3 amends into 1 batch of 2 unique sides");
        check(worker.coalesced_saved() >= 3, "coalescer recorded saved requests >= 3");
    }

    // 4) 真实 CLOB 排队位置 + 深度耗尽部分/全部被动成交 + 原地改单保排队 + 撤单竞态有毒成交
    {
        QueueSimConfig qcfg{};
        qcfg.enabled = true;
        qcfg.order_latency_ns = 10'000'000LL;   // 10ms 挂单延迟
        qcfg.cancel_latency_ns = 15'000'000LL;  // 15ms 撤单竞态窗口
        qcfg.trade_depletion_ratio = 0.50;

        ContractQueueSim qsim;
        QueueSimStats stats{};
        QueueFillResult bf{}, sf{};

        // t=0: 在买一 1000 加入排队，当时买一展示量 2.0 张 → q_ahead = 2.0
        qsim.on_place(mm::ClientId{1}, mm::Side::Buy, 1000.0, 0.40, 5.0,
                      1000.0, 2.0, 1010.0, 2.0, 0LL, qcfg);
        check_near(qsim.side_state(mm::Side::Buy).q_ahead, 2.0, 1e-9, "initial q_ahead equals touch depth");

        // t=5ms (< 10ms order_latency): 即使穿价也不能成交（订单还在网络路上）
        qsim.on_bbo_update(1000.0, 2.0, 1010.0, 2.0, 995.0, 1.0, 1000.0, 1.0, 5.0, 5'000'000LL, qcfg, stats, bf, sf);
        check(!bf.filled, "order in flight cannot fill before order_latency_ns");

        // 原地同价减量（0.40 -> 0.30）：必须保留排队优先权 q_ahead=2.0
        qsim.on_amend(mm::ClientId{1}, mm::Side::Buy, 1000.0, 0.30, 5.0,
                      1000.0, 5.0, 1010.0, 2.0, 8'000'000LL, qcfg, stats);
        check(stats.queue_priority_kept == 1, "native size-reduce amend preserves queue priority");
        check_near(qsim.side_state(mm::Side::Buy).q_ahead, 2.0, 1e-9, "q_ahead unchanged after size-reduce amend");

        // t=20ms: 买一量从 2.0 消耗至 0.5（dq=1.5 -> trade=0.75 + cancel_ahead=0.75 = 1.5 -> q_ahead=0.5，尚未成交）
        qsim.on_bbo_update(1000.0, 2.0, 1010.0, 2.0, 1000.0, 0.5, 1010.0, 2.0, 5.0, 20'000'000LL, qcfg, stats, bf, sf);
        check(!bf.filled && qsim.side_state(mm::Side::Buy).q_ahead > 0.0, "queue advances without premature fill");

        // t=30ms: 买一量从 0.5 缩至 0.0（dq=0.5，q_ahead=0.5 -> 先穿透 0.0，再补一次缩量触发部分/全部被动成交）
        // 设 prev_qty=1.0, cur_qty=0.3 (dq=0.7), q_ahead=0.5 -> trade=0.35, cancel_ahead=0.35*0.5=0.175 -> new_q=-0.025 -> 部分成交 0.025！
        qsim.on_bbo_update(1000.0, 1.0, 1010.0, 2.0, 1000.0, 0.3, 1010.0, 2.0, 5.0, 30'000'000LL, qcfg, stats, bf, sf);
        check(bf.filled && !bf.full_fill && bf.fill_qty < 0.30 && stats.partial_fills == 1,
              "queue depletion triggers realistic partial passive fill");

        // t=40ms: 发出撤单（生效时刻 t=55ms），但 t=45ms 竞态窗口内卖一瞬间跌穿至 995 → 真实有毒竞态成交！
        qsim.on_cancel(mm::Side::Buy, mm::ClientId{1}, 40'000'000LL, qcfg);
        qsim.on_bbo_update(1000.0, 0.3, 1010.0, 2.0, 990.0, 1.0, 995.0, 1.0, 5.0, 45'000'000LL, qcfg, stats, bf, sf);
        check(bf.filled && bf.toxic_race && stats.toxic_race_fills == 1,
              "sweep during cancel_latency window triggers toxic_race fill");

        // 反幻影成交校验：在 bid=250/ask=265 挂价优买单 260，随后盘口静止仍为 250/265 时绝不可误判成交！
        qsim.on_place(mm::ClientId{2}, mm::Side::Buy, 260.0, 0.1, 5.0, 250.0, 2.0, 265.0, 2.0, 100'000'000LL, qcfg);
        qsim.on_bbo_update(250.0, 2.0, 265.0, 2.0, 250.0, 1.8, 265.0, 2.0, 5.0, 130'000'000LL, qcfg, stats, bf, sf);
        check(!bf.filled, "price-improving order does NOT phantom-fill on static book");
    }
}

void test_audit_bug_regressions() {
    // 1) C4: QuoteEngine max_inventory 方向修复（多头上限停买保留卖，空头上限停卖保留买）
    {
        const Greeks g = black76_greeks(100'000.0, 100'000.0, 30.0 / 365.0, 0.60, 0.0, OptionKind::Call);
        QuoteEngine qe{};
        qe.max_inventory = 5.0;
        qe.max_size = 1.0;
        const Quote ql = qe.quote(g, 5.0, SpotVolModel{});
        check_near(ql.bid_size, 0.0, 1e-12, "C4: max long sets bid_size=0");
        check(ql.ask_size > 0.0, "C4: max long keeps ask_size>0");
        const Quote qs = qe.quote(g, -5.0, SpotVolModel{});
        check_near(qs.ask_size, 0.0, 1e-12, "C4: max short sets ask_size=0");
        check(qs.bid_size > 0.0, "C4: max short keeps bid_size>0");
    }

    // 2) M2/C9: hedge_target 正漂移在 shadow < 0（多头期权）时仍产生正倾斜，且 var=0 不产生 NaN
    {
        const Greeks g = black76_greeks(100'000.0, 100'000.0, 30.0 / 365.0, 0.60, 0.0, OptionKind::Call);
        SpotVolModel sm{};
        sm.forward = 100'000.0;
        sm.spot_vol_beta = 0.0;
        RiskModel rm{};
        rm.risk_aversion = 1.0;
        rm.futures_sigma = 0.60;
        rm.futures_drift = 0.30;
        const HedgePlan hp = hedge_target(g, sm, rm);
        check(hp.shadow_component < 0.0, "M2: long call has negative shadow futures");
        check(hp.tilt_component > 0.0, "M2: positive drift yields positive tilt even when shadow < 0");
        check(hp.target_futures > hp.shadow_component, "M2: positive drift retains positive net delta");

        RiskModel rm_zero{};
        rm_zero.risk_aversion = 1.0;
        rm_zero.futures_sigma = 0.0;
        rm_zero.futures_drift = 0.30;
        const HedgePlan hp0 = hedge_target(g, sm, rm_zero);
        check(std::isfinite(hp0.target_futures) && hp0.tilt_component == 0.0,
              "M2: zero variance yields finite zero tilt");
    }

    // 3) C5: 分合约 Delta 对冲后 Markout（$250 期权 vs $46,400 BTC 绝不误杀！）
    {
        PaperExecution exec;
        EngineConfig cfg{};
        cfg.paper_matching = true;
        cfg.queue_sim.enabled = false;
        cfg.require_live_option_bbo = true;
        cfg.post_only_bbo_clamp = false;
        cfg.quoter.base_half_spread = 5.0;
        cfg.quoter.max_size = 0.1;
        cfg.hedge_band = 0.001;
        cfg.spot_vol.spot_vol_beta = 0.0;

        mm::RiskLimits lim{};
        lim.max_position = to_qty(100.0);
        lim.max_order_qty = to_qty(10.0);
        lim.max_notional = 1'000'000.0;
        lim.max_orders_per_sec = 200;
        lim.max_price_deviation_bps = 5000;
        lim.max_open_orders = 16;
        lim.max_loss = 100'000.0;
        lim.markout_horizon_secs = 1;
        lim.markout_window_fills = 10;
        lim.markout_min_fills = 2;
        lim.markout_cooldown_bps = -20.0;
        lim.markout_max_trips = 2;

        OptionsMmEngine<8> eng(cfg, lim, exec);
        InstrumentSpec sp{};
        sp.set_symbol("BTC-261215-47000-C");
        sp.strike = 47'000.0;
        sp.kind = OptionKind::Call;
        sp.tau = 1.0 / 365.0;
        sp.lot = 0.05;
        sp.tick = 5.0;
        sp.step = 0.01;
        const int idx = eng.book().add_contract(sp);

        eng.on_underlying_bbo(46'395.0, 46'405.0, 1'000'000'000LL);
        eng.on_option_bbo(idx, 245.0, 255.0, 1'100'000'000LL);
        // 触发 3 次买入成交（在 ~250 附近），随后 2s 后盘口仍在 245/255
        for (int k = 0; k < 3; ++k) {
            const int64_t t = 2'000'000'000LL + k * 3'000'000'000LL;
            eng.on_option_bbo(idx, 230.0, 240.0, t);          // 穿买单成交
            eng.on_option_bbo(idx, 245.0, 255.0, t + 1'500'000'000LL); // 1.5s 后恢复正常价位
        }
        check(eng.fills_count() >= 2, "C5: recorded >=2 paper fills");
        check(!eng.halted(), "C5: option markout vs BTC spot does NOT false-kill engine");
        check(std::fabs(eng.risk().last_markout_mean_bps()) < 5000.0,
              "C5: last_markout_mean_bps is in option-scale, not -1,846,000 bps");
    }

    // 4) C6: 熔断后仍持续执行纯风险最小化 Delta 对冲，避免裸仓漂移
    {
        PaperExecution exec;
        EngineConfig cfg{};
        cfg.paper_matching = false;
        cfg.hedge_band = 0.01;
        cfg.spot_vol.spot_vol_beta = 0.0;
        mm::RiskLimits lim{};
        lim.max_position = to_qty(100.0);
        lim.max_order_qty = to_qty(10.0);
        lim.max_notional = 1'000'000.0;
        lim.max_orders_per_sec = 100;
        lim.max_price_deviation_bps = 1000;
        lim.max_open_orders = 16;
        lim.max_loss = 10.0;  // 极低止损阈值

        OptionsMmEngine<8> eng(cfg, lim, exec);
        InstrumentSpec sc{};
        sc.set_symbol("BTC-HALT-100000-C");
        sc.strike = 100'000.0; sc.kind = OptionKind::Call; sc.tau = 30.0 / 365.0; sc.lot = 0.1; sc.tick = 5.0; sc.step = 0.01;
        InstrumentSpec sp = sc;
        sp.set_symbol("BTC-HALT-100000-P"); sp.kind = OptionKind::Put;
        const int ic = eng.book().add_contract(sc);
        const int ip = eng.book().add_contract(sp);

        eng.on_underlying_bbo(99'995.0, 100'005.0, 1'000'000'000LL);
        // 触发亏损熔断，但账簿留有 +1 合成远期敞口
        eng.book().slot(ic).position = 1.0;
        eng.book().slot(ip).position = -1.0;
        eng.risk().on_equity(-100.0, 2'000'000'000LL);
        eng.on_underlying_bbo(100'000.0, 100'010.0, 2'000'000'000LL);
        check(eng.halted(), "C6: engine halted on max_loss");
        check(exec.cancels >= 1, "C6: halted engine dispatched cancel_all_options");
        check_near(eng.futures_pos(), -1.0, 1e-4, "C6: halted engine STILL hedges open delta to -1.0");
    }

    // 5) C2 & C3: 实盘模式跨合约全局唯一 ClientId，且 PendingNew/PendingCancel 期间绝不刷孤儿单
    {
        PaperExecution exec;
        EngineConfig cfg{};
        cfg.paper_matching = false;
        cfg.quoter.base_half_spread = 10.0;
        cfg.quoter.max_size = 0.1;
        cfg.cancel_on_move_bps = 5000.0;
        mm::RiskLimits lim{};
        lim.max_position = to_qty(100.0);
        lim.max_order_qty = to_qty(10.0);
        lim.max_notional = 1'000'000.0;
        lim.max_orders_per_sec = 200;
        lim.max_price_deviation_bps = 2000;
        lim.max_open_orders = 16;
        lim.max_loss = 100'000.0;

        OptionsMmEngine<8> eng(cfg, lim, exec);
        InstrumentSpec c1{};
        c1.set_symbol("BTC-LIVE-100000-C");
        c1.strike = 100'000.0; c1.kind = OptionKind::Call; c1.tau = 30.0 / 365.0; c1.lot = 0.1; c1.tick = 5.0; c1.step = 0.01;
        InstrumentSpec c2 = c1;
        c2.set_symbol("BTC-LIVE-100000-P"); c2.kind = OptionKind::Put;
        const int i1 = eng.book().add_contract(c1);
        const int i2 = eng.book().add_contract(c2);

        eng.on_underlying_bbo(99'995.0, 100'005.0, 1'000'000'000LL);
        check(exec.places == 4, "C2: initial live tick places 4 orders");
        const auto cid1 = eng.book().slot(i1).oms.working(mm::Side::Buy)->client_id.v;
        const auto cid2 = eng.book().slot(i2).oms.working(mm::Side::Buy)->client_id.v;
        check(cid1 != cid2, "C3: ClientId is unique across contracts");

        // 未收到交易所 New 回报前，标的再变动 -> 处于 PendingNew，不应撤单也不应重发新单
        eng.on_underlying_bbo(100'500.0, 100'510.0, 2'000'000'000LL);
        check(exec.places == 4, "C2: PendingNew blocks orphan place spam");

        // 模拟交易所确认 c1 Buy New -> 标的变动后发出 Cancel（进入 PendingCancel）
        mm::ExecEvent ack{};
        ack.client_id = mm::ClientId{cid1};
        ack.status = mm::RemoteStatus::New;
        eng.on_exec_report("BTC-LIVE-100000-C", ack, 2'100'000'000LL);
        eng.on_underlying_bbo(101'000.0, 101'010.0, 3'000'000'000LL);
        check(exec.cancels >= 1, "C2: live requote sends cancel for acked order");
        const uint64_t places_during_cancel = exec.places;
        // PendingCancel 未收到 Canceled 前，再收到行情也绝不提前发新单
        eng.on_underlying_bbo(101'100.0, 101'110.0, 3'500'000'000LL);
        check(exec.places == places_during_cancel, "C2: PendingCancel waits for Canceled ack before placing");

        // 交易所确认 Canceled -> 下一帧立即补挂新单
        mm::ExecEvent cxl{};
        cxl.client_id = mm::ClientId{cid1};
        cxl.status = mm::RemoteStatus::Canceled;
        eng.on_exec_report("BTC-LIVE-100000-C", cxl, 3'600'000'000LL);
        eng.on_underlying_bbo(101'100.0, 101'110.0, 4'000'000'000LL);
        check(exec.places == places_during_cancel + 1, "C2: places fresh quote cleanly after Canceled ack");
    }

    // 6) 实时 tau 衰减 + 到期结算 + roll_chain 自动换月
    {
        PaperExecution exec;
        EngineConfig cfg{};
        mm::RiskLimits lim{};
        lim.max_position = to_qty(100.0);
        lim.max_order_qty = to_qty(10.0);
        lim.max_notional = 1'000'000.0;
        lim.max_orders_per_sec = 100;
        lim.max_price_deviation_bps = 2000;
        lim.max_open_orders = 16;
        lim.max_loss = 100'000.0;
        OptionsMmEngine<8> eng(cfg, lim, exec);

        const int64_t t0_ms = 1'700'000'000'000LL;
        InstrumentSpec old_sp{};
        old_sp.set_symbol("BTC-OLD-95000-C");
        old_sp.strike = 95'000.0; old_sp.kind = OptionKind::Call;
        old_sp.expiry_ms = t0_ms + 3'600'000LL;  // 1 hour left
        old_sp.tau = 1.0 / (365.0 * 24.0);
        old_sp.lot = 0.1; old_sp.tick = 5.0; old_sp.step = 0.01;
        eng.book().add_contract(old_sp);
        eng.on_underlying_bbo(99'995.0, 100'005.0, 1'000'000'000LL);

        // 推进 30 分钟：tau 应严格减半
        eng.update_wall_clock_ms(t0_ms + 1'800'000LL, 2'000'000'000LL);
        check(eng.book().slot(0).spec.tau < old_sp.tau * 0.6, "real-time tau decayed by half");
        check(eng.book().min_expiry_remaining_ms(t0_ms + 1'800'000LL) == 1'800'000LL, "expiry remaining 30m");

        // 推进至到期后：自动滚换到新合约链
        InstrumentSpec new_sp = old_sp;
        new_sp.set_symbol("BTC-NEW-100000-C");
        new_sp.strike = 100'000.0;
        new_sp.expiry_ms = t0_ms + 2 * 86'400'000LL;
        new_sp.tau = 2.0 / 365.0;
        eng.roll_chain({new_sp}, 100'000.0, 3'000'000'000LL);
        check(eng.book().size() == 1 && eng.book().slot(0).spec.symbol_view() == "BTC-NEW-100000-C",
              "roll_chain replaced expired chain cleanly");
    }

    // 7) H5: QueueSim 撤单不计成交 + buy_canceling_ 独立槽位保留撤单竞态
    {
        QueueSimConfig qcfg{};
        qcfg.enabled = true;
        qcfg.order_latency_ns = 1'000'000LL;
        qcfg.cancel_latency_ns = 10'000'000LL;
        qcfg.trade_depletion_ratio = 0.0;  // 100% 为撤单缩量，0 真实成交量

        ContractQueueSim qsim;
        QueueSimStats stats{};
        QueueFillResult bf{}, sf{};
        qsim.on_place(mm::ClientId{10}, mm::Side::Buy, 1000.0, 0.2, 5.0,
                      1000.0, 0.2, 1010.0, 1.0, 0LL, qcfg);
        qsim.on_bbo_update(1000.0, 1.0, 1010.0, 1.0, 1000.0, 0.1, 1010.0, 1.0, 5.0, 5'000'000LL, qcfg, stats, bf, sf);
        check(!bf.filled, "H5: pure cancellations ahead (trade_ratio=0) NEVER trigger phantom fill");

        // 撤单 cid=10 后立刻在下一微秒挂新单 cid=11，随后竞态窗口内穿价 995 -> cid=10 仍被捕获为 toxic_race！
        qsim.on_cancel(mm::Side::Buy, mm::ClientId{10}, 10'000'000LL, qcfg);
        qsim.on_place(mm::ClientId{11}, mm::Side::Buy, 980.0, 0.2, 5.0,
                      1000.0, 0.1, 1010.0, 1.0, 10'001'000LL, qcfg);
        QueueFillResult bf_race{}, sf_race{};
        qsim.on_bbo_update(1000.0, 0.1, 1010.0, 1.0, 990.0, 1.0, 995.0, 1.0, 5.0, 15'000'000LL, qcfg, stats, bf, sf, &bf_race, &sf_race);
        check(bf_race.filled && bf_race.toxic_race && bf_race.cid.v == 10,
              "H5: separate canceling slot preserves cancel-race even after new on_place");
    }

    // 8) C7/C8/H9: 多单 ORDER_TRADE_UPDATE、EXPIRED_IN_MATCH、乱序 fapi 仓位、OKX sCode 校验与 ctVal/short
    {
        const std::string_view multi_upd =
            R"({"e":"ORDER_TRADE_UPDATE","E":1700000000500,"o":[)"
            R"({"s":"BTC-A","c":"mm10","X":"FILLED","p":"250","L":"255","ap":"252","z":"0.1"},)"
            R"({"s":"BTC-B","c":"mm11","X":"EXPIRED_IN_MATCH","p":"300","z":"0"}]})";
        std::vector<std::pair<std::string_view, mm::ExecEvent>> parsed;
        const size_t n = fast_parse_eapi_order_updates(
            multi_upd, [&](std::string_view sym, const mm::ExecEvent& ev) {
                parsed.emplace_back(sym, ev);
            });
        check(n == 2, "H9: multi-order array parses 2 events");
        if (n == 2) {
            check(parsed[0].first == "BTC-A" && parsed[0].second.client_id.v == 10 &&
                  parsed[0].second.status == mm::RemoteStatus::Filled, "H9: event 0 filled");
            check_near(parsed[0].second.last_px.to_f64(), 255.0, 1e-6, "H9: prefers last fill price L");
            check(parsed[1].first == "BTC-B" && parsed[1].second.client_id.v == 11 &&
                  parsed[1].second.status == mm::RemoteStatus::Expired, "H9: EXPIRED_IN_MATCH -> Expired");
        }

        // positionAmt 在 symbol 之前的 JSON 顺序
        const double fpos_rev = parse_fapi_position_amt(
            R"([{"positionAmt":"-0.425","symbol":"BTCUSDT"},{"positionAmt":"2.0","symbol":"ETHUSDT"}])",
            "BTCUSDT");
        check_near(fpos_rev, -0.425, 1e-8, "H9: parse_fapi_position_amt order-independent");

        // OKX sCode 错误校验（HTTP 200 + code=0 但 data[0].sCode=51008）
        check(!okx_response_ok(R"({"code":"0","data":[{"clOrdId":"mm1","sCode":"51008","sMsg":"Insufficient"}]})"),
              "C8: okx_response_ok rejects non-zero sCode");
        check(okx_response_ok(R"({"code":"0","data":[{"clOrdId":"mm1","sCode":"0","sMsg":""}]})"),
              "C8: okx_response_ok accepts sCode=0");

        // OKX ctVal=0.01 与 posSide="short"
        const double okx_btc = parse_okx_position_amt(
            R"({"code":"0","data":[{"instId":"BTC-USDT-SWAP","posSide":"short","pos":"25"}]})",
            "BTC-USDT-SWAP", 0.01);
        check_near(okx_btc, -0.25, 1e-8, "C7: OKX ctVal=0.01 and posSide=short");

        // parse_eapi_exchange_info_cpp 过滤 EXPIRED 状态
        const int64_t now_ms = 1'700'000'000'000LL;
        const int64_t exp1 = now_ms + 7 * 86'400'000LL;
        char ex_json[512];
        std::snprintf(
            ex_json, sizeof(ex_json),
            R"({"optionSymbols":[)"
            R"({"expiryDate":%lld,"status":"EXPIRED","filters":[],"symbol":"BTC-DEAD-47000-C","side":"CALL","strikePrice":"47000","underlying":"BTCUSDT","unit":1},)"
            R"({"expiryDate":%lld,"status":"TRADING","filters":[],"symbol":"BTC-LIVE-47000-C","side":"CALL","strikePrice":"47000","underlying":"BTCUSDT","unit":1}]})",
            static_cast<long long>(exp1), static_cast<long long>(exp1));
        const auto specs = parse_eapi_exchange_info_cpp(ex_json, "BTCUSDT", 47'000.0, 4, now_ms);
        check(specs.size() == 1 && specs[0].symbol_view() == "BTC-LIVE-47000-C" && specs[0].expiry_ms == exp1,
              "H9: exchangeInfo filters EXPIRED and stores expiry_ms");
    }
}

void dump_parity_json() {
    const double f = 100'000.0, k = 105'000.0, tau = 30.0 / 365.0, sigma = 0.65;
    const Greeks g = black76_greeks(f, k, tau, sigma, 0.0, OptionKind::Call);
    const double iv = implied_vol(g.price, f, k, tau, 0.0, OptionKind::Call);
    SpotVolModel sm{};
    sm.forward = f;
    sm.spot_vol_beta = -2e-6;
    RiskModel rm{};
    rm.risk_aversion = 1.0;
    rm.futures_sigma = 0.6;
    rm.futures_drift = 0.1;
    const HedgePlan hp = hedge_target(g, sm, rm);
    std::printf(
        "{\"price\":%.12f,\"delta\":%.12f,\"gamma\":%.15f,\"vega\":%.12f,"
        "\"vanna\":%.12f,\"vomma\":%.12f,\"iv\":%.12f,\"shadow_delta\":%.12f,"
        "\"target_futures\":%.12f}\n",
        g.price, g.delta, g.gamma, g.vega, g.vanna, g.vomma, iv,
        shadow_delta(g, sm), hp.target_futures);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::strcmp(argv[1], "--parity-dump") == 0) {
        dump_parity_json();
        return 0;
    }
    test_pricing_and_iv();
    test_chain_book_and_currency_equivalence();
    test_engine_cancel_on_move_and_portfolio_hedge();
    test_fast_parsers_and_signatures();
    test_async_spsc_execution_worker();
    test_reconcile_parsers_and_toml_config();
    test_okx_protocol_and_config();
    test_binance_auto_chain_and_exec_report();
    test_live_bbo_gate_post_only_clamp_and_leverage_cap();
    test_svi_surface_microprice_bucket_and_wal();
    test_numa_pin_fast_pricing_and_warm_iv();
    test_mm_protocol_batch_mmp_and_queue_sim();
    test_audit_bug_regressions();
    if (g_failures == 0) {
        std::printf("ALL C++ OPTIONS CORE TESTS PASSED\n");
        return 0;
    }
    std::fprintf(stderr, "%d test(s) FAILED\n", g_failures);
    return 1;
}
