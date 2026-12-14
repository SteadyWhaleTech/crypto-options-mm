#include "options/async_exec.hpp"
#include "options/book.hpp"
#include "options/config.hpp"
#include "options/engine.hpp"
#include "options/okx.hpp"
#include "options/pricing.hpp"
#include "options/shadow_hedge.hpp"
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
    check(sink.places == 40, "sink places == 40");
    check(sink.cancels == 2, "sink cancels == 2");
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
    if (g_failures == 0) {
        std::printf("ALL C++ OPTIONS CORE TESTS PASSED\n");
        return 0;
    }
    std::fprintf(stderr, "%d test(s) FAILED\n", g_failures);
    return 1;
}
