// 用途：零外部依赖的轻量 TOML 配置加载器，直接复用 config/binance*.toml。
// 支持 [section]、key = value（字符串/数字/布尔）与 [chain].instruments 内联表数组。

#pragma once

#include "mm/risk.hpp"
#include "options/book.hpp"
#include "options/engine.hpp"

#include <cctype>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace options {

struct LoadedConfig {
    std::string mode = "paper";
    std::string confirm_live;
    std::string venue = "binance";
    std::string underlying = "BTCUSDT";
    std::string hedge_symbol = "BTCUSDT";
    std::string currency = "USDT";
    std::string bitget_product_type = "USDT-FUTURES";
    std::string okx_inst_family = "BTC-USD";
    bool testnet = true;
    bool bitget_demo = true;
    bool okx_demo = true;
    bool okx_use_mmp = false;
    bool auto_chain = false;
    std::size_t max_contracts = 6;
    double default_lot = 0.01;

    EngineConfig engine{};
    mm::RiskLimits limits{};
    std::vector<InstrumentSpec> instruments;
};

namespace detail {

inline std::string_view trim(std::string_view s) noexcept {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    return s;
}

inline std::string_view strip_comment(std::string_view line) noexcept {
    bool in_str = false;
    for (std::size_t i = 0; i < line.size(); ++i) {
        if (line[i] == '"') in_str = !in_str;
        else if (line[i] == '#' && !in_str) return line.substr(0, i);
    }
    return line;
}

inline std::string unquote(std::string_view v) {
    v = trim(v);
    if (v.size() >= 2 && v.front() == '"' && v.back() == '"') {
        return std::string(v.substr(1, v.size() - 2));
    }
    return std::string(v);
}

inline double to_double(std::string_view v, double fallback = 0.0) {
    v = trim(v);
    if (v.empty()) return fallback;
    std::string s;
    s.reserve(v.size());
    for (char c : v) {
        if (c != '_') s.push_back(c);
    }
    if (s.empty()) return fallback;
    char* end = nullptr;
    const double out = std::strtod(s.c_str(), &end);
    return end != s.c_str() ? out : fallback;
}

inline int64_t to_int64(std::string_view v, int64_t fallback = 0) {
    v = trim(v);
    if (v.empty()) return fallback;
    std::string s;
    s.reserve(v.size());
    for (char c : v) {
        if (c != '_') s.push_back(c);
    }
    if (s.empty()) return fallback;
    char* end = nullptr;
    const long long out = std::strtoll(s.c_str(), &end, 10);
    return end != s.c_str() ? static_cast<int64_t>(out) : fallback;
}

inline bool to_bool(std::string_view v, bool fallback = false) {
    v = trim(v);
    if (v == "true") return true;
    if (v == "false") return false;
    return fallback;
}

inline bool parse_inline_instrument(std::string_view line, InstrumentSpec& out) {
    const std::size_t lb = line.find('{');
    const std::size_t rb = line.rfind('}');
    if (lb == std::string_view::npos || rb == std::string_view::npos || rb <= lb) return false;
    std::string_view body = line.substr(lb + 1, rb - lb - 1);
    out = InstrumentSpec{};
    bool has_sym = false;

    while (!body.empty()) {
        // 逗号切分（跳过引号内部）
        bool in_q = false;
        std::size_t comma = std::string_view::npos;
        for (std::size_t i = 0; i < body.size(); ++i) {
            if (body[i] == '"') in_q = !in_q;
            else if (body[i] == ',' && !in_q) { comma = i; break; }
        }
        std::string_view item = (comma == std::string_view::npos) ? body : body.substr(0, comma);
        body = (comma == std::string_view::npos) ? std::string_view{} : body.substr(comma + 1);
        const std::size_t eq = item.find('=');
        if (eq == std::string_view::npos) continue;
        const std::string_view k = trim(item.substr(0, eq));
        const std::string_view v = trim(item.substr(eq + 1));
        if (k == "instrument") { out.set_symbol(unquote(v)); has_sym = true; }
        else if (k == "strike") out.strike = to_double(v);
        else if (k == "kind") out.kind = (unquote(v) == "put") ? OptionKind::Put : OptionKind::Call;
        else if (k == "tau") out.tau = to_double(v, 30.0 / 365.0);
        else if (k == "iv_fallback") out.iv_fallback = to_double(v, 0.6);
        else if (k == "lot") out.lot = to_double(v, 0.1);
        else if (k == "tick") out.tick = to_double(v, 5.0);
        else if (k == "step") out.step = to_double(v, 0.01);
        else if (k == "contract_size") out.contract_size = to_double(v, 1.0);
    }
    return has_sym;
}

}  // namespace detail

inline bool load_toml_config(const std::string& path, LoadedConfig& out, std::string& err) {
    std::ifstream ifs(path);
    if (!ifs.is_open()) {
        err = "cannot open config: " + path;
        return false;
    }
    out = LoadedConfig{};
    // 为期权链路提供合理的风控默认值（避免缺失 [risk] 字段时回落至现货小额默认）
    out.limits.max_position = to_qty(100.0);
    out.limits.max_order_qty = to_qty(10.0);
    out.limits.max_notional = 500'000.0;
    out.limits.max_orders_per_sec = 50;
    out.limits.max_price_deviation_bps = 500;
    out.limits.max_open_orders = 16;
    out.limits.max_loss = 100'000.0;
    std::string section;
    std::string raw_line;
    bool has_hedge_symbol = false;
    bool has_bitget_demo = false;

    while (std::getline(ifs, raw_line)) {
        const std::string_view line = detail::trim(detail::strip_comment(raw_line));
        if (line.empty()) continue;
        if (line.front() == '[' && line.back() == ']') {
            section = std::string(detail::trim(line.substr(1, line.size() - 2)));
            continue;
        }
        if (section == "chain" && line.find('{') != std::string_view::npos) {
            InstrumentSpec sp{};
            if (detail::parse_inline_instrument(line, sp)) {
                out.instruments.push_back(sp);
            }
            continue;
        }
        const std::size_t eq = line.find('=');
        if (eq == std::string_view::npos) continue;
        const std::string_view k = detail::trim(line.substr(0, eq));
        const std::string_view v = detail::trim(line.substr(eq + 1));

        if (section == "general") {
            if (k == "mode") out.mode = detail::unquote(v);
            else if (k == "confirm_live") out.confirm_live = detail::unquote(v);
            else if (k == "venue") out.venue = detail::unquote(v);
        } else if (section == "venue") {
            if (k == "underlying") out.underlying = detail::unquote(v);
            else if (k == "hedge_symbol") { out.hedge_symbol = detail::unquote(v); has_hedge_symbol = true; }
            else if (k == "currency") out.currency = detail::unquote(v);
            else if (k == "bitget_product_type") out.bitget_product_type = detail::unquote(v);
            else if (k == "okx_inst_family") out.okx_inst_family = detail::unquote(v);
            else if (k == "testnet") out.testnet = detail::to_bool(v, true);
            else if (k == "bitget_demo") { out.bitget_demo = detail::to_bool(v, true); has_bitget_demo = true; }
            else if (k == "okx_demo") out.okx_demo = detail::to_bool(v, true);
            else if (k == "okx_use_mmp") out.okx_use_mmp = detail::to_bool(v, false);
            else if (k == "settlement") {
                out.engine.settlement = (detail::unquote(v) == "inverse") ? Settlement::Inverse : Settlement::Linear;
            }
        } else if (section == "chain") {
            if (k == "auto_chain") out.auto_chain = detail::to_bool(v, false);
            else if (k == "max_contracts") out.max_contracts = static_cast<std::size_t>(detail::to_int64(v, 6));
            else if (k == "default_lot") out.default_lot = detail::to_double(v, 0.01);
        } else if (section == "quoter") {
            if (k == "base_half_spread") out.engine.quoter.base_half_spread = detail::to_double(v, 10.0);
            else if (k == "gamma_risk") out.engine.quoter.gamma_risk = detail::to_double(v);
            else if (k == "vega_risk") out.engine.quoter.vega_risk = detail::to_double(v);
            else if (k == "inventory_skew") out.engine.quoter.inventory_skew = detail::to_double(v);
            else if (k == "max_inventory") out.engine.quoter.max_inventory = detail::to_double(v, 100.0);
            else if (k == "max_size") out.engine.quoter.max_size = detail::to_double(v, 1.0);
            else if (k == "require_live_option_bbo") out.engine.require_live_option_bbo = detail::to_bool(v, false);
            else if (k == "post_only_bbo_clamp") out.engine.post_only_bbo_clamp = detail::to_bool(v, true);
            else if (k == "use_svi_surface") out.engine.use_svi_surface = detail::to_bool(v, false);
            else if (k == "svi_blend_weight") out.engine.svi_blend_weight = detail::to_double(v, 0.50);
            else if (k == "use_bucket_risk") out.engine.use_bucket_risk = detail::to_bool(v, false);
            else if (k == "lead_cancel_bps") out.engine.micro_cfg.lead_cancel_bps = detail::to_double(v, 6.0);
        } else if (section == "finance") {
            if (k == "account_equity_usd") out.engine.account_equity_usd = detail::to_double(v, 100'000.0);
            else if (k == "r_idle_ann") out.engine.r_idle_ann = detail::to_double(v, 0.045);
            else if (k == "r_margin_ann") out.engine.r_margin_ann = detail::to_double(v, 0.10);
            else if (k == "max_leverage") out.engine.max_leverage = detail::to_double(v, 1.50);
        } else if (section == "shadow") {
            if (k == "spot_vol_beta") out.engine.spot_vol.spot_vol_beta = detail::to_double(v, -2e-6);
            else if (k == "spot_drift") out.engine.spot_vol.spot_drift = detail::to_double(v);
            else if (k == "vol_drift") out.engine.spot_vol.vol_drift = detail::to_double(v);
        } else if (section == "hedge") {
            if (k == "risk_aversion") out.engine.risk_model.risk_aversion = detail::to_double(v, 1.0);
            else if (k == "futures_drift") out.engine.risk_model.futures_drift = detail::to_double(v);
            else if (k == "futures_sigma") out.engine.risk_model.futures_sigma = detail::to_double(v, 0.6);
            else if (k == "jump_intensity") out.engine.risk_model.jump_intensity = detail::to_double(v);
            else if (k == "jump_mean") out.engine.risk_model.jump_mean = detail::to_double(v);
            else if (k == "jump_sigma") out.engine.risk_model.jump_sigma = detail::to_double(v);
            else if (k == "basis_sigma") out.engine.risk_model.basis_sigma = detail::to_double(v);
            else if (k == "hedge_band") out.engine.hedge_band = detail::to_double(v, 0.05);
            else if (k == "r") out.engine.r = detail::to_double(v);
            else if (k == "fee_bps") out.engine.fee_bps = detail::to_double(v, 2.0);
            else if (k == "opt_maker_index_bps") out.engine.opt_maker_index_bps = detail::to_double(v, 0.0);
            else if (k == "fut_taker_cost_bps") out.engine.fut_taker_cost_bps = detail::to_double(v, 0.0);
            else if (k == "cancel_on_move_bps") out.engine.cancel_on_move_bps = detail::to_double(v, 8.0);
        } else if (section == "risk") {
            if (k == "max_position") out.limits.max_position = to_qty(detail::to_double(v, 100.0));
            else if (k == "max_order_qty") out.limits.max_order_qty = to_qty(detail::to_double(v, 10.0));
            else if (k == "max_notional") out.limits.max_notional = detail::to_double(v, 500'000.0);
            else if (k == "max_orders_per_sec") out.limits.max_orders_per_sec = static_cast<uint32_t>(std::max<int64_t>(1, detail::to_int64(v, 20)));
            else if (k == "max_price_deviation_bps") out.limits.max_price_deviation_bps = detail::to_int64(v, 150);
            else if (k == "stale_book_ms") out.limits.stale_book_ms = detail::to_int64(v, 2000);
            else if (k == "max_loss") {
                const double ml = detail::to_double(v, 0.0);
                out.limits.max_loss = ml > 0.0 ? ml : 1e12;
            }
            else if (k == "max_open_orders") out.limits.max_open_orders = static_cast<std::size_t>(std::max<int64_t>(1, detail::to_int64(v, 16)));
            else if (k == "rolling_loss_window_secs") out.limits.rolling_loss_window_secs = detail::to_int64(v, 900);
            else if (k == "rolling_max_loss") out.limits.rolling_max_loss = detail::to_double(v, 0.0);
            else if (k == "markout_window_fills") out.limits.markout_window_fills = static_cast<uint32_t>(std::max<int64_t>(0, detail::to_int64(v, 20)));
            else if (k == "markout_min_fills") out.limits.markout_min_fills = static_cast<uint32_t>(std::max<int64_t>(0, detail::to_int64(v, 10)));
            else if (k == "markout_horizon_secs") out.limits.markout_horizon_secs = detail::to_int64(v, 30);
            else if (k == "markout_cooldown_bps") out.limits.markout_cooldown_bps = detail::to_double(v, -0.8);
            else if (k == "markout_cooldown_secs") out.limits.markout_cooldown_secs = detail::to_int64(v, 900);
            else if (k == "markout_max_trips") out.limits.markout_max_trips = static_cast<uint32_t>(std::max<int64_t>(0, detail::to_int64(v, 2)));
        } else if (section == "queue") {
            if (k == "enabled") out.engine.queue_sim.enabled = detail::to_bool(v, false);
            else if (k == "order_latency_ms") out.engine.queue_sim.order_latency_ns = detail::to_int64(v, 15) * 1'000'000LL;
            else if (k == "cancel_latency_ms") out.engine.queue_sim.cancel_latency_ns = detail::to_int64(v, 15) * 1'000'000LL;
            else if (k == "trade_depletion_ratio") out.engine.queue_sim.trade_depletion_ratio = detail::to_double(v, 0.45);
            else if (k == "hidden_depth_per_tick") out.engine.queue_sim.hidden_depth_per_tick = detail::to_double(v, 1.5);
        } else if (section == "mmp") {
            if (k == "enabled") out.engine.mmp.enabled = detail::to_bool(v, false);
            else if (k == "window_ms") out.engine.mmp.window_ms = detail::to_int64(v, 5000);
            else if (k == "frozen_ms") out.engine.mmp.frozen_ms = detail::to_int64(v, 5000);
            else if (k == "qty_limit") out.engine.mmp.qty_limit = detail::to_double(v, 2.0);
            else if (k == "delta_limit") out.engine.mmp.delta_limit = detail::to_double(v, 1.0);
            else if (k == "countdown_cancel_ms") out.engine.mmp.countdown_cancel_ms = detail::to_int64(v, 15000);
        }
    }
    if (!has_hedge_symbol) out.hedge_symbol = out.underlying;
    if (!has_bitget_demo) out.bitget_demo = out.testnet;
    return true;
}

}  // namespace options
