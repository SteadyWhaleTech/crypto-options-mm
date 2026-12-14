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

/// 单遍扫描 Binance eoptions / fstream bookTicker JSON，提取 symbol 与 bid/ask。
inline bool fast_parse_eapi_bbo(std::string_view text,
                                std::string_view& sym_out,
                                double& bid_out,
                                double& ask_out) noexcept {
    const char* p = text.data();
    const char* const end = p + text.size();
    std::string_view s_v, b_v, a_v;
    unsigned mask = 0;

    while (p < end) {
        const void* qp = std::memchr(p, '"', static_cast<std::size_t>(end - p));
        if (!qp) break;
        const char* ks = static_cast<const char*>(qp) + 1;
        if (ks + 2 >= end) break;
        if (ks[1] == '"') {
            const char key = ks[0];
            if (key == 's' || key == 'b' || key == 'a') {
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
                        else { a_v = sv; mask |= 4u; }
                        p = static_cast<const char*>(ve) + 1;
                        if (mask == 7u) break;
                        continue;
                    }
                }
            }
        }
        const void* nq = std::memchr(ks, '"', static_cast<std::size_t>(end - ks));
        if (!nq) break;
        p = static_cast<const char*>(nq) + 1;
    }
    if (mask != 7u) return false;
    const auto bp = mm::Px::from_decimal(b_v);
    const auto ap = mm::Px::from_decimal(a_v);
    if (!bp || !ap) return false;
    bid_out = bp->to_f64();
    ask_out = ap->to_f64();
    if (bid_out <= 0.0 || ask_out < bid_out) return false;
    sym_out = s_v;
    return true;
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

/// 零分配解析 Binance eapi 私有流 `ORDER_TRADE_UPDATE` 订单回报。
inline bool fast_parse_eapi_order_update(std::string_view text,
                                         std::string_view& sym_out,
                                         mm::ExecEvent& ev_out) noexcept {
    if (text.find("ORDER_TRADE_UPDATE") == std::string_view::npos) return false;
    const std::size_t o_pos = text.find("\"o\"");
    if (o_pos == std::string_view::npos) return false;
    const std::string_view body = text.substr(o_pos);

    auto get_str = [&](std::string_view key) -> std::string_view {
        const std::size_t p = body.find(key);
        if (p == std::string_view::npos) return {};
        std::size_t i = p + key.size();
        while (i < body.size() && (body[i] == ' ' || body[i] == ':' || body[i] == '\t')) ++i;
        if (i >= body.size() || body[i] != '"') return {};
        ++i;
        const std::size_t e = body.find('"', i);
        if (e == std::string_view::npos) return {};
        return body.substr(i, e - i);
    };

    const auto sym = get_str("\"s\"");
    const auto cid_s = get_str("\"c\"");
    const auto st_s = get_str("\"X\"");
    if (sym.empty() || cid_s.empty() || st_s.empty()) return false;

    const auto cid = mm::ClientId::parse_wire(cid_s);
    if (!cid) return false;

    ev_out = mm::ExecEvent{};
    ev_out.client_id = *cid;
    if (st_s == "NEW" || st_s == "ACCEPTED") ev_out.status = mm::RemoteStatus::New;
    else if (st_s == "PARTIALLY_FILLED") ev_out.status = mm::RemoteStatus::Partial;
    else if (st_s == "FILLED") ev_out.status = mm::RemoteStatus::Filled;
    else if (st_s == "CANCELED" || st_s == "CANCELLED") ev_out.status = mm::RemoteStatus::Canceled;
    else if (st_s == "REJECTED") ev_out.status = mm::RemoteStatus::Rejected;
    else if (st_s == "EXPIRED") ev_out.status = mm::RemoteStatus::Expired;
    else return false;

    const auto px_s = get_str("\"ap\"");
    const auto lim_s = get_str("\"p\"");
    if (auto px = mm::Px::from_decimal(!px_s.empty() && px_s != "0" ? px_s : lim_s)) {
        ev_out.last_px = *px;
    }
    const auto cum_s = get_str("\"z\"");
    if (auto cq = mm::Qty::from_decimal(cum_s)) {
        ev_out.cum_filled = *cq;
    }
    sym_out = sym;
    return true;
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
            const double val = std::fabs(static_cast<double>(*q) / static_cast<double>(mm::kScale));
            if (val > 0.0) {
                out.emplace_back(std::string(sym), (side_s == "SHORT") ? -val : val);
            }
        }
    }
    return out;
}

/// 解析 Binance `/fapi/v2/positionRisk` JSON 中指定 symbol 的净永续仓位。
inline double parse_fapi_position_amt(std::string_view json, std::string_view symbol) noexcept {
    double total = 0.0;
    const std::string needle = "\"symbol\":\"" + std::string(symbol) + "\"";
    std::size_t pos = 0;
    while ((pos = json.find(needle, pos)) != std::string_view::npos) {
        const std::size_t obj_end = json.find('}', pos);
        const std::size_t amt_key = json.find("\"positionAmt\"", pos);
        if (amt_key != std::string_view::npos && (obj_end == std::string_view::npos || amt_key < obj_end)) {
            std::size_t q1 = json.find('"', amt_key + 13);
            if (q1 != std::string_view::npos) {
                std::size_t q2 = json.find('"', q1 + 1);
                if (q2 != std::string_view::npos) {
                    if (auto q = mm::parse_fixed(json.substr(q1 + 1, q2 - q1 - 1))) {
                        total += static_cast<double>(*q) / static_cast<double>(mm::kScale);
                    }
                }
            }
        }
        pos += needle.size();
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
    uint64_t cancels = 0;
    uint64_t hedges = 0;

    bool place_option_post_only(int, std::string_view, mm::Side, double, double, mm::ClientId) override {
        ++places;
        return true;
    }
    bool cancel_option(int, std::string_view, mm::ClientId) override {
        ++cancels;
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
