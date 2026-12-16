// 用途：C++20 Binance（eapi 期权 + fapi 永续）与 Bitget V2（mix USDT-M 永续）
// 低延迟行情解析、OpenSSL HMAC 签名与 REST/WS 执行适配器（复用 CEX_MarketMaking mm::tls / mm::hmac）。

#pragma once

#include "mm/fixed.hpp"
#include "mm/hmac.hpp"
#include "mm/tls.hpp"
#include "options/engine.hpp"

#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace options {

// ---------- 零分配热路径行情解析 ----------

/// 单遍扫描 Binance eoptions / fstream bookTicker JSON，零分配提取 symbol、bid/ask 与买卖一档挂单量。
inline bool fast_parse_eapi_bbo_qty(std::string_view text,
                                    std::string_view& sym_out,
                                    double& bid_out,
                                    double& bid_qty_out,
                                    double& ask_out,
                                    double& ask_qty_out) noexcept {
    const char* p = text.data();
    const char* const end = p + text.size();
    std::string_view s_v, b_v, bq_v, a_v, aq_v;
    unsigned mask = 0;

    while (p < end) {
        const void* qp = std::memchr(p, '"', static_cast<std::size_t>(end - p));
        if (!qp) break;
        const char* ks = static_cast<const char*>(qp) + 1;
        if (ks + 2 >= end) break;
        if (ks[1] == '"') {
            const char key = ks[0];
            if (key == 's' || key == 'b' || key == 'B' || key == 'a' || key == 'A') {
                const char* v = ks + 2;
                while (v < end && (*v == ' ' || *v == '\t')) ++v;
                if (v < end && *v == ':') {
                    ++v;
                    while (v < end && (*v == ' ' || *v == '\t')) ++v;
                    if (v < end && *v == '"') {
                        const char* vs = v + 1;
                        const void* ve = std::memchr(vs, '"', static_cast<std::size_t>(end - vs));
                        if (!ve) return false;
                        const std::string_view sv(vs, static_cast<std::size_t>(static_cast<const char*>(ve) - vs));
                        if (key == 's') { s_v = sv; mask |= 1u; }
                        else if (key == 'b') { b_v = sv; mask |= 2u; }
                        else if (key == 'a') { a_v = sv; mask |= 4u; }
                        else if (key == 'B') { bq_v = sv; mask |= 8u; }
                        else { aq_v = sv; mask |= 16u; }
                        p = static_cast<const char*>(ve) + 1;
                        if (mask == 31u) break;
                        continue;
                    }
                }
            }
        }
        const void* nq = std::memchr(ks, '"', static_cast<std::size_t>(end - ks));
        if (!nq) break;
        p = static_cast<const char*>(nq) + 1;
    }
    if ((mask & 7u) != 7u) return false;
    const auto bp = mm::Px::from_decimal(b_v);
    const auto ap = mm::Px::from_decimal(a_v);
    if (!bp || !ap) return false;
    bid_out = bp->to_f64();
    ask_out = ap->to_f64();
    if (bid_out <= 0.0 || ask_out < bid_out) return false;
    const auto bq = bq_v.empty() ? std::optional<mm::Qty>{} : mm::Qty::from_decimal(bq_v);
    const auto aq = aq_v.empty() ? std::optional<mm::Qty>{} : mm::Qty::from_decimal(aq_v);
    bid_qty_out = bq ? bq->to_f64() : 1.0;
    ask_qty_out = aq ? aq->to_f64() : 1.0;
    sym_out = s_v;
    return true;
}

/// 单遍扫描 Binance eoptions / fstream bookTicker JSON，提取 symbol 与 bid/ask。
inline bool fast_parse_eapi_bbo(std::string_view text,
                                std::string_view& sym_out,
                                double& bid_out,
                                double& ask_out) noexcept {
    double bq = 0.0, aq = 0.0;
    return fast_parse_eapi_bbo_qty(text, sym_out, bid_out, bq, ask_out, aq);
}

/// 单遍扫描 Bitget V2 public WS `ticker` JSON，提取 bidPr / askPr。
inline bool fast_parse_bitget_bbo(std::string_view text,
                                  double& bid_out,
                                  double& ask_out) noexcept {
    auto find_str_field = [&](std::string_view key) -> std::string_view {
        const std::size_t pos = text.find(key);
        if (pos == std::string_view::npos) return {};
        std::size_t i = pos + key.size();
        while (i < text.size() && (text[i] == ' ' || text[i] == ':' || text[i] == '\t')) ++i;
        if (i >= text.size() || text[i] != '"') return {};
        ++i;
        const std::size_t end = text.find('"', i);
        if (end == std::string_view::npos) return {};
        return text.substr(i, end - i);
    };
    const auto b_v = find_str_field("\"bidPr\"");
    const auto a_v = find_str_field("\"askPr\"");
    if (b_v.empty() || a_v.empty()) return false;
    const auto bp = mm::Px::from_decimal(b_v);
    const auto ap = mm::Px::from_decimal(a_v);
    if (!bp || !ap) return false;
    bid_out = bp->to_f64();
    ask_out = ap->to_f64();
    return bid_out > 0.0 && ask_out >= bid_out;
}

/// 零分配解析 Binance eapi 私有流 `ORDER_TRADE_UPDATE` 订单回报（支持 `"o":[{...},{...}]` 批量数组，兼容 EXPIRED_IN_MATCH）。
template <typename Fn>
inline std::size_t fast_parse_eapi_order_updates(std::string_view text, Fn&& on_order) noexcept {
    if (text.find("ORDER_TRADE_UPDATE") == std::string_view::npos) return 0;
    const std::size_t o_pos = text.find("\"o\"");
    if (o_pos == std::string_view::npos) return 0;
    const std::string_view body = text.substr(o_pos);

    auto get_str = [](std::string_view obj, std::string_view key) -> std::string_view {
        const std::size_t p = obj.find(key);
        if (p == std::string_view::npos) return {};
        std::size_t i = p + key.size();
        while (i < obj.size() && (obj[i] == ' ' || obj[i] == ':' || obj[i] == '\t')) ++i;
        if (i >= obj.size() || obj[i] != '"') return {};
        ++i;
        const std::size_t e = obj.find('"', i);
        if (e == std::string_view::npos) return {};
        return obj.substr(i, e - i);
    };

    std::size_t parsed = 0;
    std::size_t pos = 0;
    while (pos < body.size()) {
        const std::size_t lb = body.find('{', pos);
        if (lb == std::string_view::npos) break;
        const std::size_t rb = body.find('}', lb + 1);
        if (rb == std::string_view::npos) break;
        const std::string_view obj = body.substr(lb, rb - lb + 1);
        pos = rb + 1;

        const auto sym = get_str(obj, "\"s\"");
        const auto cid_s = get_str(obj, "\"c\"");
        const auto st_s = get_str(obj, "\"X\"");
        if (sym.empty() || cid_s.empty() || st_s.empty()) continue;

        const auto cid = mm::ClientId::parse_wire(cid_s);
        if (!cid) continue;

        mm::ExecEvent ev{};
        ev.client_id = *cid;
        if (st_s == "NEW" || st_s == "ACCEPTED") ev.status = mm::RemoteStatus::New;
        else if (st_s == "PARTIALLY_FILLED") ev.status = mm::RemoteStatus::Partial;
        else if (st_s == "FILLED") ev.status = mm::RemoteStatus::Filled;
        else if (st_s == "CANCELED" || st_s == "CANCELLED") ev.status = mm::RemoteStatus::Canceled;
        else if (st_s == "REJECTED") ev.status = mm::RemoteStatus::Rejected;
        else if (st_s == "EXPIRED" || st_s == "EXPIRED_IN_MATCH") ev.status = mm::RemoteStatus::Expired;
        else continue;

        // 优先取末笔成交价 "L" > 均价 "ap" > 限价 "p"（按定点数值 >0 判断，避免 "0.00" 误判）
        const auto pick_px = [&](std::string_view s) -> std::optional<mm::Px> {
            if (s.empty()) return std::nullopt;
            const auto v = mm::Px::from_decimal(s);
            return (v && v->v > 0) ? v : std::nullopt;
        };
        if (auto p = pick_px(get_str(obj, "\"L\""))) ev.last_px = *p;
        else if (auto p = pick_px(get_str(obj, "\"ap\""))) ev.last_px = *p;
        else if (auto p = pick_px(get_str(obj, "\"p\""))) ev.last_px = *p;

        if (auto cq = mm::Qty::from_decimal(get_str(obj, "\"z\""))) ev.cum_filled = *cq;
        const auto oid = get_str(obj, "\"i\"");
        if (!oid.empty()) ev.exch_id = std::string(oid);
        on_order(sym, ev);
        ++parsed;
    }
    return parsed;
}

/// 零分配解析 Binance eapi 私有流 `ORDER_TRADE_UPDATE` 首条订单回报（兼容旧接口）。
inline bool fast_parse_eapi_order_update(std::string_view text,
                                         std::string_view& sym_out,
                                         mm::ExecEvent& ev_out) noexcept {
    bool got = false;
    (void)fast_parse_eapi_order_updates(text, [&](std::string_view s, const mm::ExecEvent& e) noexcept {
        if (!got) {
            sym_out = s;
            ev_out = e;
            got = true;
        }
    });
    return got;
}

/// 从 Binance `/eapi/v1/exchangeInfo` JSON 自动筛选最近到期、最接近 ATM 的活跃期权链。
std::vector<InstrumentSpec> parse_eapi_exchange_info_cpp(
    std::string_view json,
    std::string_view underlying,
    double spot_ref,
    std::size_t max_contracts,
    int64_t now_ms,
    double default_lot = 0.1,
    double iv_fallback = 0.6);

// ---------- 纯函数：持仓对账响应解析 ----------

/// 解析 Binance `/eapi/v1/position` JSON 为 `(symbol, signed_qty)` 列表（LONG 正、SHORT 负）。
inline std::vector<std::pair<std::string, double>> parse_eapi_positions_cpp(std::string_view json) {
    std::vector<std::pair<std::string, double>> out;
    auto get_str = [](std::string_view obj, std::string_view key) -> std::string_view {
        const std::size_t p = obj.find(key);
        if (p == std::string_view::npos) return {};
        std::size_t i = p + key.size();
        while (i < obj.size() && (obj[i] == ' ' || obj[i] == ':' || obj[i] == '\t')) ++i;
        if (i >= obj.size() || obj[i] != '"') return {};
        ++i;
        const std::size_t e = obj.find('"', i);
        return e == std::string_view::npos ? std::string_view{} : obj.substr(i, e - i);
    };
    std::size_t pos = 0;
    while ((pos = json.find("\"symbol\"", pos)) != std::string_view::npos) {
        const std::size_t obj_start = json.rfind('{', pos);
        const std::size_t obj_end = json.find('}', pos);
        if (obj_start == std::string_view::npos || obj_end == std::string_view::npos) break;
        const std::string_view obj = json.substr(obj_start, obj_end - obj_start + 1);
        pos = obj_end + 1;
        const auto sym = get_str(obj, "\"symbol\"");
        const auto qty_s = get_str(obj, "\"quantity\"");
        const auto side_s = get_str(obj, "\"side\"");
        if (sym.empty() || qty_s.empty()) continue;
        if (auto q = mm::parse_fixed(qty_s)) {
            const double signed_raw = static_cast<double>(*q) / static_cast<double>(mm::kScale);
            if (signed_raw != 0.0) {
                const double val = (side_s == "SHORT") ? -std::fabs(signed_raw)
                                 : (side_s == "LONG") ? std::fabs(signed_raw)
                                 : signed_raw;
                out.emplace_back(std::string(sym), val);
            }
        }
    }
    return out;
}

/// 解析 Binance `/fapi/v2/positionRisk` JSON 中指定 symbol 的净永续仓位（不依赖字段顺序）。
inline double parse_fapi_position_amt(std::string_view json, std::string_view symbol) noexcept {
    double total = 0.0;
    auto get_str = [](std::string_view obj, std::string_view key) -> std::string_view {
        const std::size_t p = obj.find(key);
        if (p == std::string_view::npos) return {};
        std::size_t i = p + key.size();
        while (i < obj.size() && (obj[i] == ' ' || obj[i] == ':' || obj[i] == '\t')) ++i;
        if (i >= obj.size() || obj[i] != '"') return {};
        ++i;
        const std::size_t e = obj.find('"', i);
        return e == std::string_view::npos ? std::string_view{} : obj.substr(i, e - i);
    };
    std::size_t pos = 0;
    while (pos < json.size()) {
        const std::size_t lb = json.find('{', pos);
        if (lb == std::string_view::npos) break;
        const std::size_t rb = json.find('}', lb + 1);
        if (rb == std::string_view::npos) break;
        const std::string_view obj = json.substr(lb, rb - lb + 1);
        pos = rb + 1;
        if (get_str(obj, "\"symbol\"") != symbol) continue;
        if (auto q = mm::parse_fixed(get_str(obj, "\"positionAmt\""))) {
            total += static_cast<double>(*q) / static_cast<double>(mm::kScale);
        }
    }
    return total;
}

/// 解析 Bitget `/api/v2/mix/position/all-position` JSON 中指定 symbol 的净永续仓位（多正空负）。
inline double parse_bitget_position_amt(std::string_view json, std::string_view symbol) noexcept {
    double total = 0.0;
    const std::string needle = "\"symbol\":\"" + std::string(symbol) + "\"";
    std::size_t pos = 0;
    while ((pos = json.find(needle, pos)) != std::string_view::npos) {
        const std::size_t obj_start = json.rfind('{', pos);
        const std::size_t obj_end = json.find('}', pos);
        if (obj_start == std::string_view::npos || obj_end == std::string_view::npos) break;
        const std::string_view obj = json.substr(obj_start, obj_end - obj_start + 1);
        auto get_str = [&](std::string_view key) -> std::string_view {
            const std::size_t k = obj.find(key);
            if (k == std::string_view::npos) return {};
            const std::size_t q1 = obj.find('"', k + key.size());
            if (q1 == std::string_view::npos) return {};
            const std::size_t q2 = obj.find('"', q1 + 1);
            if (q2 == std::string_view::npos) return {};
            return obj.substr(q1 + 1, q2 - q1 - 1);
        };
        const auto tot_s = get_str("\"total\"");
        const auto side_s = get_str("\"holdSide\"");
        if (auto q = mm::parse_fixed(tot_s)) {
            const double sz = std::fabs(static_cast<double>(*q) / static_cast<double>(mm::kScale));
            total += (side_s == "short") ? -sz : sz;
        }
        pos = obj_end + 1;
    }
    return total;
}

// ---------- 纯函数：Binance eapi/v1 MM 协议负载构造（批量挂撤单 / MMP / 断线倒计时全撤） ----------

inline std::string url_encode_query_val(std::string_view s) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 2);
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0xF]);
            out.push_back(kHex[c & 0xF]);
        }
    }
    return out;
}

inline std::string fmt_wire_num(double v, int decimals = 4) {
    if (!std::isfinite(v) || std::fabs(v) < 1e-12) return "0";
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.*f", decimals, v);
    std::string s(buf);
    if (s.find('.') != std::string::npos) {
        while (!s.empty() && s.back() == '0') s.pop_back();
        if (!s.empty() && s.back() == '.') s.pop_back();
    }
    return (s.empty() || s == "-0") ? "0" : s;
}

/// 构造 Binance `POST /eapi/v1/batchOrders` 的 JSON 数组（单批最多 5 笔，支持 postOnly + isMmp）。
inline std::string build_binance_batch_orders_json(const BatchOrderItem* items, std::size_t n,
                                                   bool enable_mmp = false) {
    std::string out = "[";
    for (std::size_t i = 0; i < n; ++i) {
        if (i > 0) out += ',';
        const auto& it = items[i];
        out += "{\"symbol\":\"";
        out.append(it.symbol_view());
        out += "\",\"side\":\"";
        out += (it.side() == mm::Side::Buy ? "BUY" : "SELL");
        out += "\",\"type\":\"LIMIT\",\"timeInForce\":\"GTC\",\"postOnly\":\"true\"";
        if (enable_mmp || it.is_mmp) out += ",\"isMmp\":\"true\"";
        out += ",\"quantity\":\"" + fmt_wire_num(it.qty, 4) +
               "\",\"price\":\"" + fmt_wire_num(it.price, 4) +
               "\",\"clientOrderId\":\"" + it.cid.wire() + "\"}";
    }
    out += ']';
    return out;
}

/// 构造 Binance `POST /eapi/v1/mmpSet` 签名查询串。
inline std::string build_binance_mmp_set_query(std::string_view underlying, const MmpConfig& mmp, int64_t ts_ms) {
    return "underlying=" + std::string(underlying) +
           "&windowTimeInMilliseconds=" + std::to_string(std::clamp<int64_t>(mmp.window_ms, 0, 5000)) +
           "&frozenTimeInMilliseconds=" + std::to_string(std::max<int64_t>(0, mmp.frozen_ms)) +
           "&qtyLimit=" + fmt_wire_num(mmp.qty_limit, 4) +
           "&deltaLimit=" + fmt_wire_num(mmp.delta_limit, 4) +
           "&recvWindow=5000&timestamp=" + std::to_string(ts_ms);
}

/// 构造 Binance `POST /eapi/v1/countdownCancelAll` 断线自动全撤（Dead-Man's Switch）查询串。
inline std::string build_binance_countdown_query(std::string_view underlying, int64_t countdown_ms, int64_t ts_ms) {
    return "underlying=" + std::string(underlying) +
           "&countdownTime=" + std::to_string(std::max<int64_t>(0, countdown_ms)) +
           "&recvWindow=5000&timestamp=" + std::to_string(ts_ms);
}

// ---------- 纯函数：签名与请求头 ----------

inline std::string sign_binance_query(std::string_view query, std::string_view api_secret) {
    std::string out(query);
    out += "&signature=";
    out += mm::hmac_sha256_hex(api_secret, query);
    return out;
}

inline std::vector<std::pair<std::string, std::string>> build_bitget_headers(
    std::string_view api_key,
    std::string_view api_secret,
    std::string_view passphrase,
    std::string_view method,
    std::string_view request_path,
    std::string_view body,
    bool demo,
    std::string_view timestamp_ms) {
    std::string prehash;
    prehash.reserve(timestamp_ms.size() + method.size() + request_path.size() + body.size());
    prehash.append(timestamp_ms);
    prehash.append(method);
    prehash.append(request_path);
    prehash.append(body);
    std::vector<std::pair<std::string, std::string>> hdrs = {
        {"ACCESS-KEY", std::string(api_key)},
        {"ACCESS-SIGN", mm::hmac_sha256_b64(api_secret, prehash)},
        {"ACCESS-TIMESTAMP", std::string(timestamp_ms)},
        {"ACCESS-PASSPHRASE", std::string(passphrase)},
        {"Content-Type", "application/json"},
        {"locale", "en-US"},
    };
    if (demo) hdrs.emplace_back("paptrading", "1");
    return hdrs;
}

// ---------- 执行器实现 ----------

class PaperExecution final : public IOptionsExecution {
public:
    uint64_t places = 0;
    uint64_t amends = 0;
    uint64_t cancels = 0;
    uint64_t batch_places = 0;
    uint64_t batch_amends = 0;
    uint64_t batch_cancels = 0;
    uint64_t hedges = 0;
    bool native_amend = false;

    bool supports_native_amend() const noexcept override { return native_amend; }

    bool place_option_post_only(int, std::string_view, mm::Side, double, double, mm::ClientId) override {
        ++places;
        return true;
    }
    bool amend_option_quote(int, std::string_view, mm::Side, double, double, mm::ClientId) override {
        ++amends;
        return true;
    }
    bool cancel_option(int, std::string_view, mm::ClientId) override {
        ++cancels;
        return true;
    }
    bool place_batch_options(const BatchOrderItem*, std::size_t n) override {
        if (n > 0) { ++batch_places; places += n; }
        return true;
    }
    bool amend_batch_options(const BatchOrderItem*, std::size_t n) override {
        if (n > 0) { ++batch_amends; amends += n; }
        return true;
    }
    bool cancel_batch_options(const BatchCancelItem*, std::size_t n) override {
        if (n > 0) { ++batch_cancels; cancels += n; }
        return true;
    }
    void cancel_all_options() override { ++cancels; }
    bool hedge_futures(mm::Side, double, double) override {
        ++hedges;
        return true;
    }
};

struct BinanceConfig {
    std::string api_key;
    std::string api_secret;
    std::string underlying = "BTCUSDT";
    bool testnet = true;
    bool dry_run = true;
    bool use_mmp = false;
    double fapi_step_size = 0.001;     // BTCUSDT fapi 永续最小数量步长（避免 -1111 精度拒单）
    double fapi_min_notional = 100.0;  // Binance fapi 最小名义金额（USDT）
};

struct BitgetConfig {
    std::string api_key;
    std::string api_secret;
    std::string passphrase;
    std::string symbol = "BTCUSDT";
    std::string product_type = "USDT-FUTURES";
    std::string margin_coin = "USDT";
    bool demo = true;
    bool dry_run = true;
};

class BitgetMixHedgeClient {
public:
    explicit BitgetMixHedgeClient(BitgetConfig cfg) : cfg_(std::move(cfg)) {}

    std::string ws_url() const {
        return cfg_.demo ? "wss://wspap.bitget.com/v2/ws/public"
                         : "wss://ws.bitget.com/v2/ws/public";
    }
    std::string subscribe_payload() const;
    bool hedge_futures(mm::Side side, double qty);
    double fetch_futures_position() const;

private:
    BitgetConfig cfg_;
};

class BinanceEapiFapiExecution : public IOptionsExecution {
public:
    explicit BinanceEapiFapiExecution(BinanceConfig cfg) : cfg_(std::move(cfg)) {}

    std::string eapi_rest() const {
        return cfg_.testnet ? "https://testnet.binancefuture.com" : "https://eapi.binance.com";
    }
    std::string fapi_rest() const {
        return cfg_.testnet ? "https://testnet.binancefuture.com" : "https://fapi.binance.com";
    }
    std::string eapi_ws() const {
        return cfg_.testnet ? "wss://testnet.binancefuture.com/public/stream"
                            : "wss://fstream.binance.com/public/stream";
    }
    std::string eapi_private_ws(std::string_view listen_key) const {
        const std::string base = cfg_.testnet ? "wss://testnet.binancefuture.com/private/ws/"
                                              : "wss://fstream.binance.com/private/ws/";
        return base + std::string(listen_key);
    }
    std::string fapi_ws() const {
        return cfg_.testnet ? "wss://stream.binancefuture.com/ws"
                            : "wss://fstream.binance.com/ws";
    }
    std::string eapi_subscribe_payload(const std::vector<std::string>& symbols) const;
    double fetch_fapi_mid() const;
    std::vector<InstrumentSpec> fetch_active_chain(double spot_ref, std::size_t max_contracts = 8,
                                                   double default_lot = 0.01) const;
    std::vector<std::pair<std::string, double>> fetch_option_positions() const;
    std::string create_eapi_listen_key() const;
    bool keepalive_eapi_listen_key(std::string_view listen_key) const;
    double fetch_futures_position() const;

    bool place_option_post_only(int contract_idx, std::string_view symbol,
                                mm::Side side, double price_venue, double qty,
                                mm::ClientId cid) override;
    bool cancel_option(int contract_idx, std::string_view symbol, mm::ClientId cid) override;
    bool place_batch_options(const BatchOrderItem* items, std::size_t n) override;
    bool amend_batch_options(const BatchOrderItem* items, std::size_t n) override;
    bool cancel_batch_options(const BatchCancelItem* items, std::size_t n) override;
    bool configure_mmp(const MmpConfig& mmp) override;
    bool reset_mmp() override;
    bool send_countdown_heartbeat(int64_t countdown_ms) override;
    void cancel_all_options() override;
    bool hedge_futures(mm::Side side, double qty, double ref_price) override;

protected:
    BinanceConfig cfg_;
};

/// 跨所组合执行器：期权腿走 Binance eapi，永续对冲腿走 Bitget V2 mix。
class CompositeBinanceBitgetExecution final : public BinanceEapiFapiExecution {
public:
    CompositeBinanceBitgetExecution(BinanceConfig bn, BitgetConfig bg)
        : BinanceEapiFapiExecution(std::move(bn)), bitget_(std::move(bg)) {}

    BitgetMixHedgeClient& bitget() noexcept { return bitget_; }
    bool hedge_futures(mm::Side side, double qty, double) override {
        return bitget_.hedge_futures(side, qty);
    }

private:
    BitgetMixHedgeClient bitget_;
};

}  // namespace options
