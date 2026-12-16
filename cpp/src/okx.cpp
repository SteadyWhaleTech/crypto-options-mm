// 用途：OKX V5 统一账户（期权 + 永续）REST 报撤单、批量撤单与持仓对账实现。

#include "options/okx.hpp"

#include <chrono>
#include <cstdio>
#include <ctime>

namespace options {
namespace {

std::string iso8601_utc_now() {
    using namespace std::chrono;
    const auto now = system_clock::now();
    const auto ms = duration_cast<milliseconds>(now.time_since_epoch()) % 1000;
    const std::time_t t = system_clock::to_time_t(now);
    std::tm tm_utc{};
    gmtime_r(&t, &tm_utc);
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
                  tm_utc.tm_year + 1900, tm_utc.tm_mon + 1, tm_utc.tm_mday,
                  tm_utc.tm_hour, tm_utc.tm_min, tm_utc.tm_sec,
                  static_cast<int>(ms.count()));
    return std::string(buf);
}

std::string fmt_fixed(double v, int decimals = 6) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.*f", decimals, v);
    std::string s(buf);
    if (s.find('.') != std::string::npos) {
        while (!s.empty() && s.back() == '0') s.pop_back();
        if (!s.empty() && s.back() == '.') s.pop_back();
    }
    return s.empty() ? "0" : s;
}

}  // namespace

std::string OkxV5Execution::subscribe_payload(const std::vector<std::string>& option_symbols) const {
    std::string out = "{\"op\":\"subscribe\",\"args\":[";
    out += "{\"channel\":\"bbo-tbt\",\"instId\":\"" + cfg_.hedge_symbol + "\"}";
    for (const auto& sym : option_symbols) {
        out += ",{\"channel\":\"bbo-tbt\",\"instId\":\"" + sym + "\"}";
    }
    out += "]}";
    return out;
}

double OkxV5Execution::fetch_futures_position() const {
    if (cfg_.dry_run || cfg_.api_key.empty()) return 0.0;
    const std::string path = "/api/v5/account/positions?instType=SWAP&instId=" + cfg_.hedge_symbol;
    const auto hdrs = build_okx_headers(
        cfg_.api_key, cfg_.api_secret, cfg_.passphrase,
        "GET", path, "", cfg_.demo, iso8601_utc_now());
    const auto resp = mm::https_request("GET", "https://www.okx.com" + path, hdrs, "");
    return (resp.ok() && okx_response_ok(resp.body))
        ? parse_okx_position_amt(resp.body, cfg_.hedge_symbol, cfg_.hedge_ct_val) : 0.0;
}

bool OkxV5Execution::place_option_post_only(int, std::string_view symbol,
                                            mm::Side side, double price_venue,
                                            double qty, mm::ClientId cid) {
    if (cfg_.dry_run) return true;
    const std::string path = "/api/v5/trade/order";
    const std::string ord_type = cfg_.use_mmp ? "mmp_and_post_only" : "post_only";
    const std::string body =
        "{\"instId\":\"" + std::string(symbol) +
        "\",\"tdMode\":\"cross\",\"side\":\"" + (side == mm::Side::Buy ? "buy" : "sell") +
        "\",\"ordType\":\"" + ord_type +
        "\",\"px\":\"" + fmt_fixed(price_venue, 6) +
        "\",\"sz\":\"" + fmt_fixed(qty, 4) +
        "\",\"clOrdId\":\"" + cid.wire() + "\"}";
    const auto hdrs = build_okx_headers(
        cfg_.api_key, cfg_.api_secret, cfg_.passphrase,
        "POST", path, body, cfg_.demo, iso8601_utc_now());
    const auto resp = mm::https_request("POST", "https://www.okx.com" + path, hdrs, body);
    return resp.ok() && okx_response_ok(resp.body);
}

bool OkxV5Execution::amend_option_quote(int, std::string_view symbol, mm::Side,
                                        double new_price_venue, double new_qty,
                                        mm::ClientId cid) {
    if (cfg_.dry_run) return true;
    const std::string path = "/api/v5/trade/amend-order";
    const std::string body =
        "{\"instId\":\"" + std::string(symbol) +
        "\",\"clOrdId\":\"" + cid.wire() +
        "\",\"newPx\":\"" + fmt_fixed(new_price_venue, 6) +
        "\",\"newSz\":\"" + fmt_fixed(new_qty, 4) + "\"}";
    const auto hdrs = build_okx_headers(
        cfg_.api_key, cfg_.api_secret, cfg_.passphrase,
        "POST", path, body, cfg_.demo, iso8601_utc_now());
    const auto resp = mm::https_request("POST", "https://www.okx.com" + path, hdrs, body);
    return resp.ok() && okx_response_ok(resp.body);
}

bool OkxV5Execution::cancel_option(int, std::string_view symbol, mm::ClientId cid) {
    if (cfg_.dry_run) return true;
    const std::string path = "/api/v5/trade/cancel-order";
    const std::string body =
        "{\"instId\":\"" + std::string(symbol) +
        "\",\"clOrdId\":\"" + cid.wire() + "\"}";
    const auto hdrs = build_okx_headers(
        cfg_.api_key, cfg_.api_secret, cfg_.passphrase,
        "POST", path, body, cfg_.demo, iso8601_utc_now());
    const auto resp = mm::https_request("POST", "https://www.okx.com" + path, hdrs, body);
    return resp.ok() && okx_response_ok(resp.body);
}

bool OkxV5Execution::place_batch_options(const BatchOrderItem* items, std::size_t n) {
    if (cfg_.dry_run || !items || n == 0) return true;
    const std::string path = "/api/v5/trade/batch-orders";
    bool all_ok = true;
    for (std::size_t off = 0; off < n; off += 20) {
        const std::size_t cnt = std::min<std::size_t>(20, n - off);
        const std::string body = build_okx_batch_orders_json(items + off, cnt, cfg_.use_mmp);
        const auto hdrs = build_okx_headers(
            cfg_.api_key, cfg_.api_secret, cfg_.passphrase,
            "POST", path, body, cfg_.demo, iso8601_utc_now());
        const auto resp = mm::https_request("POST", "https://www.okx.com" + path, hdrs, body);
        all_ok = all_ok && resp.ok() && okx_response_ok(resp.body);
    }
    return all_ok;
}

bool OkxV5Execution::amend_batch_options(const BatchOrderItem* items, std::size_t n) {
    if (cfg_.dry_run || !items || n == 0) return true;
    const std::string path = "/api/v5/trade/amend-batch-orders";
    bool all_ok = true;
    for (std::size_t off = 0; off < n; off += 20) {
        const std::size_t cnt = std::min<std::size_t>(20, n - off);
        const std::string body = build_okx_batch_amend_json(items + off, cnt);
        const auto hdrs = build_okx_headers(
            cfg_.api_key, cfg_.api_secret, cfg_.passphrase,
            "POST", path, body, cfg_.demo, iso8601_utc_now());
        const auto resp = mm::https_request("POST", "https://www.okx.com" + path, hdrs, body);
        all_ok = all_ok && resp.ok() && okx_response_ok(resp.body);
    }
    return all_ok;
}

bool OkxV5Execution::cancel_batch_options(const BatchCancelItem* items, std::size_t n) {
    if (cfg_.dry_run || !items || n == 0) return true;
    const std::string path = "/api/v5/trade/cancel-batch-orders";
    bool all_ok = true;
    for (std::size_t off = 0; off < n; off += 20) {
        const std::size_t cnt = std::min<std::size_t>(20, n - off);
        const std::string body = build_okx_batch_cancel_json(items + off, cnt);
        const auto hdrs = build_okx_headers(
            cfg_.api_key, cfg_.api_secret, cfg_.passphrase,
            "POST", path, body, cfg_.demo, iso8601_utc_now());
        const auto resp = mm::https_request("POST", "https://www.okx.com" + path, hdrs, body);
        all_ok = all_ok && resp.ok() && okx_response_ok(resp.body);
    }
    return all_ok;
}

bool OkxV5Execution::configure_mmp(const MmpConfig& mmp) {
    if (cfg_.dry_run || !mmp.enabled || cfg_.api_key.empty()) return true;
    const std::string path = "/api/v5/account/mmp-config";
    const std::string body = build_okx_mmp_config_json(cfg_.inst_family, mmp);
    const auto hdrs = build_okx_headers(
        cfg_.api_key, cfg_.api_secret, cfg_.passphrase,
        "POST", path, body, cfg_.demo, iso8601_utc_now());
    const auto resp = mm::https_request("POST", "https://www.okx.com" + path, hdrs, body);
    return resp.ok() && okx_response_ok(resp.body);
}

bool OkxV5Execution::reset_mmp() {
    if (cfg_.dry_run || cfg_.api_key.empty()) return true;
    const std::string path = "/api/v5/account/mmp-reset";
    const std::string body =
        "{\"instType\":\"OPTION\",\"instFamily\":\"" + cfg_.inst_family + "\"}";
    const auto hdrs = build_okx_headers(
        cfg_.api_key, cfg_.api_secret, cfg_.passphrase,
        "POST", path, body, cfg_.demo, iso8601_utc_now());
    const auto resp = mm::https_request("POST", "https://www.okx.com" + path, hdrs, body);
    return resp.ok() && okx_response_ok(resp.body);
}

bool OkxV5Execution::send_countdown_heartbeat(int64_t countdown_ms) {
    if (cfg_.dry_run || cfg_.api_key.empty() || countdown_ms <= 0) return true;
    const std::string path = "/api/v5/trade/cancel-all-after";
    const int64_t secs = std::max<int64_t>(10, countdown_ms / 1000);
    const std::string body = "{\"timeOut\":\"" + std::to_string(secs) + "\"}";
    const auto hdrs = build_okx_headers(
        cfg_.api_key, cfg_.api_secret, cfg_.passphrase,
        "POST", path, body, cfg_.demo, iso8601_utc_now());
    const auto resp = mm::https_request("POST", "https://www.okx.com" + path, hdrs, body);
    return resp.ok() && okx_response_ok(resp.body);
}

void OkxV5Execution::cancel_all_options() {
    if (cfg_.dry_run) return;
    const std::string path = "/api/v5/trade/mass-cancel";
    const std::string body =
        "{\"instType\":\"OPTION\",\"instFamily\":\"" + cfg_.inst_family + "\"}";
    const auto hdrs = build_okx_headers(
        cfg_.api_key, cfg_.api_secret, cfg_.passphrase,
        "POST", path, body, cfg_.demo, iso8601_utc_now());
    (void)mm::https_request("POST", "https://www.okx.com" + path, hdrs, body);
}

bool OkxV5Execution::hedge_futures(mm::Side side, double qty_base, double) {
    if (cfg_.dry_run) return true;
    // 将标的币数按 ctVal（BTC-USDT-SWAP=0.01 BTC/张）换算为 OKX 整数张数，消除 100x 错配
    const double ct = cfg_.hedge_ct_val > 0.0 ? cfg_.hedge_ct_val : 0.01;
    const double contracts = std::floor(qty_base / ct + 1e-9);
    if (contracts < 1.0) return false;
    const std::string path = "/api/v5/trade/order";
    const std::string body =
        "{\"instId\":\"" + cfg_.hedge_symbol +
        "\",\"tdMode\":\"cross\",\"side\":\"" + (side == mm::Side::Buy ? "buy" : "sell") +
        "\",\"ordType\":\"market\",\"sz\":\"" + fmt_fixed(contracts, 0) + "\"}";
    const auto hdrs = build_okx_headers(
        cfg_.api_key, cfg_.api_secret, cfg_.passphrase,
        "POST", path, body, cfg_.demo, iso8601_utc_now());
    const auto resp = mm::https_request("POST", "https://www.okx.com" + path, hdrs, body);
    return resp.ok() && okx_response_ok(resp.body);
}

}  // namespace options
