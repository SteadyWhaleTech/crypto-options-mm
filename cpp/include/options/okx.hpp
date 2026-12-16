// 用途：OKX V5 统一账户（OPTION 期权 + SWAP 永续）C++20 低延迟适配器。
// 特性：
// - 单条 WS 连接复用订阅 SWAP 与整条 OPTION 链（bbo-tbt / tickers），零分配解析；
// - 支持 post_only / mmp_and_post_only（做市商保护）与模拟盘 Header（x-simulated-trading: 1）；
// - 复用 CEX_MarketMaking 的 mm::hmac_sha256_b64 与 mm::https_request。

#pragma once

#include "mm/fixed.hpp"
#include "mm/hmac.hpp"
#include "mm/tls.hpp"
#include "options/engine.hpp"

#include <cmath>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace options {

// ---------- 零分配热路径行情解析（兼容 OKX tickers 与 bbo-tbt） ----------

/// 解析 OKX V5 public WS `tickers` 或 `bbo-tbt` 推送，提取 instId 与 bid/ask。
inline bool fast_parse_okx_bbo(std::string_view text,
                               std::string_view& inst_out,
                               double& bid_out,
                               double& ask_out) noexcept {
    if (text == "pong" || text.find("\"event\"") != std::string_view::npos) return false;

    auto find_str_after = [&](std::size_t start, std::string_view key) -> std::string_view {
        const std::size_t pos = text.find(key, start);
        if (pos == std::string_view::npos) return {};
        std::size_t i = pos + key.size();
        while (i < text.size() && (text[i] == ' ' || text[i] == ':' || text[i] == '\t')) ++i;
        if (i >= text.size() || text[i] != '"') return {};
        ++i;
        const std::size_t end = text.find('"', i);
        if (end == std::string_view::npos) return {};
        return text.substr(i, end - i);
    };

    const auto inst = find_str_after(0, "\"instId\"");
    if (inst.empty()) return false;

    const std::size_t data_pos = text.find("\"data\"");
    if (data_pos == std::string_view::npos) return false;

    // 1) tickers 频道：bidPx / askPx
    const auto b_tk = find_str_after(data_pos, "\"bidPx\"");
    const auto a_tk = find_str_after(data_pos, "\"askPx\"");
    if (!b_tk.empty() && !a_tk.empty()) {
        const auto bp = mm::Px::from_decimal(b_tk);
        const auto ap = mm::Px::from_decimal(a_tk);
        if (!bp || !ap) return false;
        bid_out = bp->to_f64();
        ask_out = ap->to_f64();
        if (bid_out <= 0.0 || ask_out < bid_out) return false;
        inst_out = inst;
        return true;
    }

    // 2) bbo-tbt 频道：bids:[["px","sz",...]] / asks:[["px","sz",...]]（检查空数组 [] 防越界跨字段读取）
    auto find_first_level_px = [&](std::string_view key) -> std::string_view {
        const std::size_t pos = text.find(key, data_pos);
        if (pos == std::string_view::npos) return {};
        const std::size_t lb = text.find('[', pos + key.size());
        if (lb == std::string_view::npos) return {};
        const std::size_t rb = text.find(']', lb + 1);
        const std::size_t q1 = text.find('"', lb + 1);
        if (q1 == std::string_view::npos || (rb != std::string_view::npos && q1 > rb)) return {};
        const std::size_t q2 = text.find('"', q1 + 1);
        if (q2 == std::string_view::npos) return {};
        return text.substr(q1 + 1, q2 - q1 - 1);
    };
    const auto b_lv = find_first_level_px("\"bids\"");
    const auto a_lv = find_first_level_px("\"asks\"");
    if (b_lv.empty() || a_lv.empty()) return false;
    const auto bp = mm::Px::from_decimal(b_lv);
    const auto ap = mm::Px::from_decimal(a_lv);
    if (!bp || !ap) return false;
    bid_out = bp->to_f64();
    ask_out = ap->to_f64();
    if (bid_out <= 0.0 || ask_out < bid_out) return false;
    inst_out = inst;
    return true;
}

/// 解析 OKX `/api/v5/account/positions` JSON 中指定 instId 的净仓位（考虑 posSide=short 符号与 ctVal 换算为标的币数）。
inline double parse_okx_position_amt(std::string_view json, std::string_view inst_id,
                                     double ct_val = 1.0) noexcept {
    double total = 0.0;
    const std::string needle = "\"instId\":\"" + std::string(inst_id) + "\"";
    std::size_t pos = 0;
    auto get_str = [](std::string_view obj, std::string_view key) -> std::string_view {
        const std::size_t k = obj.find(key);
        if (k == std::string_view::npos) return {};
        std::size_t i = k + key.size();
        while (i < obj.size() && (obj[i] == ' ' || obj[i] == ':' || obj[i] == '\t')) ++i;
        if (i >= obj.size() || obj[i] != '"') return {};
        ++i;
        const std::size_t e = obj.find('"', i);
        return e == std::string_view::npos ? std::string_view{} : obj.substr(i, e - i);
    };
    while ((pos = json.find(needle, pos)) != std::string_view::npos) {
        const std::size_t obj_start = json.rfind('{', pos);
        const std::size_t obj_end = json.find('}', pos);
        if (obj_start == std::string_view::npos || obj_end == std::string_view::npos) break;
        const std::string_view obj = json.substr(obj_start, obj_end - obj_start + 1);
        if (auto q = mm::parse_fixed(get_str(obj, "\"pos\""))) {
            double v = static_cast<double>(*q) / static_cast<double>(mm::kScale);
            if (get_str(obj, "\"posSide\"") == "short") v = -std::fabs(v);
            total += v * ct_val;
        }
        pos = obj_end + 1;
    }
    return total;
}

/// 校验 OKX V5 JSON 业务返回码（HTTP 200 下需 code=="0" 且数据项无非 "0" 的 sCode）。
inline bool okx_response_ok(std::string_view body) noexcept {
    if (body.find("\"code\":\"0\"") == std::string_view::npos) return false;
    std::size_t pos = 0;
    while ((pos = body.find("\"sCode\"", pos)) != std::string_view::npos) {
        std::size_t i = pos + 7;
        while (i < body.size() && (body[i] == ' ' || body[i] == ':' || body[i] == '\t')) ++i;
        if (i < body.size() && body[i] == '"') {
            ++i;
            const std::size_t e = body.find('"', i);
            if (e != std::string_view::npos && body.substr(i, e - i) != "0") return false;
        }
        pos += 7;
    }
    return true;
}

// ---------- 纯函数：OKX V5 批量挂单/原地改单/批量撤单与 MMP 负载构造 ----------

inline std::string fmt_okx_num(double v, int decimals = 6) {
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

/// 构造 OKX V5 `POST /api/v5/trade/batch-orders` JSON 数组（单批最多 20 笔）。
inline std::string build_okx_batch_orders_json(const BatchOrderItem* items, std::size_t n, bool use_mmp) {
    const std::string ord_type = use_mmp ? "mmp_and_post_only" : "post_only";
    std::string out = "[";
    for (std::size_t i = 0; i < n; ++i) {
        if (i > 0) out += ',';
        const auto& it = items[i];
        out += "{\"instId\":\"";
        out.append(it.symbol_view());
        out += "\",\"tdMode\":\"cross\",\"side\":\"";
        out += (it.side() == mm::Side::Buy ? "buy" : "sell");
        out += "\",\"ordType\":\"" + ord_type +
               "\",\"px\":\"" + fmt_okx_num(it.price, 4) +
               "\",\"sz\":\"" + fmt_okx_num(it.qty, 4) +
               "\",\"clOrdId\":\"" + it.cid.wire() + "\"}";
    }
    out += ']';
    return out;
}

/// 构造 OKX V5 `POST /api/v5/trade/amend-batch-orders` 原地批量改单 JSON（单批最多 20 笔，同价减量保留排队）。
inline std::string build_okx_batch_amend_json(const BatchOrderItem* items, std::size_t n) {
    std::string out = "[";
    for (std::size_t i = 0; i < n; ++i) {
        if (i > 0) out += ',';
        const auto& it = items[i];
        out += "{\"instId\":\"";
        out.append(it.symbol_view());
        out += "\",\"clOrdId\":\"" + it.cid.wire() +
               "\",\"newPx\":\"" + fmt_okx_num(it.price, 4) +
               "\",\"newSz\":\"" + fmt_okx_num(it.qty, 4) + "\"}";
    }
    out += ']';
    return out;
}

/// 构造 OKX V5 `POST /api/v5/trade/cancel-batch-orders` JSON 数组（单批最多 20 笔）。
inline std::string build_okx_batch_cancel_json(const BatchCancelItem* items, std::size_t n) {
    std::string out = "[";
    for (std::size_t i = 0; i < n; ++i) {
        if (i > 0) out += ',';
        out += "{\"instId\":\"";
        out.append(items[i].symbol_view());
        out += "\",\"clOrdId\":\"" + items[i].cid.wire() + "\"}";
    }
    out += ']';
    return out;
}

/// 构造 OKX V5 `POST /api/v5/account/mmp-config` 做市商保护配置 JSON。
inline std::string build_okx_mmp_config_json(std::string_view inst_family, const MmpConfig& mmp) {
    return "{\"instFamily\":\"" + std::string(inst_family) +
           "\",\"timeInterval\":\"" + std::to_string(std::max<int64_t>(0, mmp.window_ms)) +
           "\",\"frozenInterval\":\"" + std::to_string(std::max<int64_t>(0, mmp.frozen_ms)) +
           "\",\"qtyLimit\":\"" + fmt_okx_num(mmp.qty_limit, 4) + "\"}";
}

// ---------- 纯函数：OKX V5 签名与请求头 ----------

inline std::vector<std::pair<std::string, std::string>> build_okx_headers(
    std::string_view api_key,
    std::string_view api_secret,
    std::string_view passphrase,
    std::string_view method,
    std::string_view request_path,
    std::string_view body,
    bool demo,
    std::string_view iso_timestamp) {
    std::string prehash;
    prehash.reserve(iso_timestamp.size() + method.size() + request_path.size() + body.size());
    prehash.append(iso_timestamp);
    prehash.append(method);
    prehash.append(request_path);
    prehash.append(body);

    std::vector<std::pair<std::string, std::string>> hdrs = {
        {"OK-ACCESS-KEY", std::string(api_key)},
        {"OK-ACCESS-SIGN", mm::hmac_sha256_b64(api_secret, prehash)},
        {"OK-ACCESS-TIMESTAMP", std::string(iso_timestamp)},
        {"OK-ACCESS-PASSPHRASE", std::string(passphrase)},
        {"Content-Type", "application/json"},
    };
    if (demo) hdrs.emplace_back("x-simulated-trading", "1");
    return hdrs;
}

struct OkxConfig {
    std::string api_key;
    std::string api_secret;
    std::string passphrase;
    std::string inst_family = "BTC-USD";
    std::string hedge_symbol = "BTC-USDT-SWAP";
    double hedge_ct_val = 0.01;  // OKX BTC-USDT-SWAP 每张合约面值 = 0.01 BTC（防止 100x 对冲偏差）
    bool demo = true;
    bool dry_run = true;
    bool use_mmp = false;  // true 时报单用 mmp_and_post_only
};

/// OKX V5 统一账户执行器（期权卖权/做市 + 永续对冲同账户 Portfolio Margin）。
class OkxV5Execution final : public IOptionsExecution {
public:
    explicit OkxV5Execution(OkxConfig cfg) : cfg_(std::move(cfg)) {}

    std::string ws_url() const {
        return cfg_.demo ? "wss://wspap.okx.com:8443/ws/v5/public"
                         : "wss://ws.okx.com:8443/ws/v5/public";
    }
    std::string subscribe_payload(const std::vector<std::string>& option_symbols) const;
    double fetch_futures_position() const;

    bool supports_native_amend() const noexcept override { return true; }

    bool place_option_post_only(int contract_idx, std::string_view symbol,
                                mm::Side side, double price_venue, double qty,
                                mm::ClientId cid) override;
    bool amend_option_quote(int contract_idx, std::string_view symbol,
                            mm::Side side, double new_price_venue, double new_qty,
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

private:
    OkxConfig cfg_;
};

}  // namespace options
