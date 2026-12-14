// 用途：Binance eapi/fapi 与 Bitget V2 mix REST 下单/撤单实现（复用 mm::https_request）。

#include "options/venues.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace options {
namespace {

int64_t now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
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

std::string BitgetMixHedgeClient::subscribe_payload() const {
    return "{\"op\":\"subscribe\",\"args\":[{\"instType\":\"" + cfg_.product_type +
           "\",\"channel\":\"ticker\",\"instId\":\"" + cfg_.symbol + "\"}]}";
}

bool BitgetMixHedgeClient::hedge_futures(mm::Side side, double qty) {
    if (cfg_.dry_run) return true;
    const std::string path = "/api/v2/mix/order/place-order";
    const std::string body =
        "{\"symbol\":\"" + cfg_.symbol +
        "\",\"productType\":\"" + cfg_.product_type +
        "\",\"marginMode\":\"crossed\",\"marginCoin\":\"" + cfg_.margin_coin +
        "\",\"size\":\"" + fmt_fixed(qty, 4) +
        "\",\"side\":\"" + (side == mm::Side::Buy ? "buy" : "sell") +
        "\",\"orderType\":\"market\"}";
    const auto ts = std::to_string(now_ms());
    const auto hdrs = build_bitget_headers(
        cfg_.api_key, cfg_.api_secret, cfg_.passphrase,
        "POST", path, body, cfg_.demo, ts);
    const auto resp = mm::https_request("POST", "https://api.bitget.com" + path, hdrs, body);
    return resp.ok();
}

double BitgetMixHedgeClient::fetch_futures_position() const {
    if (cfg_.dry_run || cfg_.api_key.empty()) return 0.0;
    const std::string path =
        "/api/v2/mix/position/all-position?productType=" + cfg_.product_type +
        "&marginCoin=" + cfg_.margin_coin;
    const auto ts = std::to_string(now_ms());
    const auto hdrs = build_bitget_headers(
        cfg_.api_key, cfg_.api_secret, cfg_.passphrase,
        "GET", path, "", cfg_.demo, ts);
    const auto resp = mm::https_request("GET", "https://api.bitget.com" + path, hdrs, "");
    return resp.ok() ? parse_bitget_position_amt(resp.body, cfg_.symbol) : 0.0;
}

std::string BinanceEapiFapiExecution::eapi_subscribe_payload(
    const std::vector<std::string>& symbols) const {
    std::string out = "{\"method\":\"SUBSCRIBE\",\"params\":[";
    for (std::size_t i = 0; i < symbols.size(); ++i) {
        if (i > 0) out += ',';
        out += '"';
        for (char c : symbols[i]) {
            out.push_back(static_cast<char>(c >= 'A' && c <= 'Z' ? (c - 'A' + 'a') : c));
        }
        out += "@bookTicker\"";
    }
    out += "],\"id\":1}";
    return out;
}

std::vector<InstrumentSpec> parse_eapi_exchange_info_cpp(
    std::string_view json,
    std::string_view underlying,
    double spot_ref,
    std::size_t max_contracts,
    int64_t now_ms,
    double default_lot,
    double iv_fallback) {
    struct Candidate {
        InstrumentSpec spec;
        int64_t expiry_ms = 0;
    };
    std::vector<Candidate> cands;
    const std::size_t arr_pos = json.find("\"optionSymbols\"");
    if (arr_pos == std::string_view::npos) return {};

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
    auto get_num = [](std::string_view obj, std::string_view key) -> double {
        const std::size_t p = obj.find(key);
        if (p == std::string_view::npos) return 0.0;
        std::size_t i = p + key.size();
        while (i < obj.size() && (obj[i] == ' ' || obj[i] == ':' || obj[i] == '\t' || obj[i] == '"')) ++i;
        std::size_t e = i;
        while (e < obj.size() && (std::isdigit(static_cast<unsigned char>(obj[e])) ||
                                  obj[e] == '.' || obj[e] == '-' || obj[e] == 'e' || obj[e] == 'E')) {
            ++e;
        }
        const std::string s(obj.substr(i, e - i));
        return s.empty() ? 0.0 : std::strtod(s.c_str(), nullptr);
    };

    const std::size_t lb = json.find('[', arr_pos);
    if (lb == std::string_view::npos) return {};
    int64_t nearest_expiry = 0;

    // 顺序单遍扫描 "optionSymbols":[ {...}, {...} ] 顶层对象，不依赖字段先后顺序（filters 在 underlying 前也能正确解析）
    std::size_t i = lb + 1;
    while (i < json.size()) {
        while (i < json.size() && json[i] != '{' && json[i] != ']') ++i;
        if (i >= json.size() || json[i] == ']') break;
        const std::size_t obj_start = i;
        int depth = 0;
        bool in_str = false;
        for (; i < json.size(); ++i) {
            if (json[i] == '"' && (i == 0 || json[i - 1] != '\\')) in_str = !in_str;
            if (in_str) continue;
            if (json[i] == '{') ++depth;
            else if (json[i] == '}') {
                --depth;
                if (depth == 0) { ++i; break; }
            }
        }
        const std::string_view obj = json.substr(obj_start, i - obj_start);
        if (get_str(obj, "\"underlying\"") != underlying) continue;

        const auto sym = get_str(obj, "\"symbol\"");
        const auto side_s = get_str(obj, "\"side\"");
        const int64_t exp_ms = static_cast<int64_t>(get_num(obj, "\"expiryDate\""));
        const double strike = get_num(obj, "\"strikePrice\"");
        if (sym.empty() || strike <= 0.0 || exp_ms <= now_ms + 3'600'000LL) continue;

        if (nearest_expiry == 0 || exp_ms < nearest_expiry) nearest_expiry = exp_ms;
        InstrumentSpec sp{};
        sp.set_symbol(sym);
        sp.strike = strike;
        sp.kind = (side_s == "PUT") ? OptionKind::Put : OptionKind::Call;
        sp.tau = static_cast<double>(exp_ms - now_ms) / (365.0 * 24.0 * 3600.0 * 1000.0);
        sp.iv_fallback = iv_fallback;
        const double tick = get_num(obj, "\"tickSize\"");
        const double step = get_num(obj, "\"stepSize\"");
        const double unit = get_num(obj, "\"unit\"");
        sp.tick = tick > 0.0 ? tick : 5.0;
        sp.step = step > 0.0 ? step : 0.01;
        sp.lot = std::max(default_lot, sp.step);
        sp.contract_size = unit > 0.0 ? unit : 1.0;
        cands.push_back(Candidate{sp, exp_ms});
    }

    if (nearest_expiry == 0) return {};
    std::vector<InstrumentSpec> filtered;
    for (const auto& c : cands) {
        if (c.expiry_ms == nearest_expiry) filtered.push_back(c.spec);
    }
    std::sort(filtered.begin(), filtered.end(), [&](const InstrumentSpec& a, const InstrumentSpec& b) {
        const double da = std::fabs(a.strike - spot_ref);
        const double db = std::fabs(b.strike - spot_ref);
        if (da != db) return da < db;
        return static_cast<int>(a.kind) < static_cast<int>(b.kind);
    });
    if (filtered.size() > max_contracts) filtered.resize(max_contracts);
    return filtered;
}

double BinanceEapiFapiExecution::fetch_fapi_mid() const {
    const auto resp = mm::https_request(
        "GET", fapi_rest() + "/fapi/v1/ticker/bookTicker?symbol=" + cfg_.underlying, {}, "");
    if (!resp.ok()) return 0.0;
    auto get_str = [&](std::string_view key) -> std::string_view {
        const std::size_t p = resp.body.find(key);
        if (p == std::string_view::npos) return {};
        const std::size_t q1 = resp.body.find('"', p + key.size());
        if (q1 == std::string_view::npos) return {};
        const std::size_t q2 = resp.body.find('"', q1 + 1);
        return q2 == std::string_view::npos ? std::string_view{} : std::string_view(resp.body).substr(q1 + 1, q2 - q1 - 1);
    };
    const auto bp = mm::Px::from_decimal(get_str("\"bidPrice\""));
    const auto ap = mm::Px::from_decimal(get_str("\"askPrice\""));
    if (!bp || !ap) return 0.0;
    return 0.5 * (bp->to_f64() + ap->to_f64());
}

std::vector<InstrumentSpec> BinanceEapiFapiExecution::fetch_active_chain(
    double spot_ref, std::size_t max_contracts, double default_lot) const {
    const auto resp = mm::https_request("GET", eapi_rest() + "/eapi/v1/exchangeInfo", {}, "");
    if (!resp.ok()) return {};
    return parse_eapi_exchange_info_cpp(resp.body, cfg_.underlying, spot_ref, max_contracts, now_ms(), default_lot);
}

std::vector<std::pair<std::string, double>> BinanceEapiFapiExecution::fetch_option_positions() const {
    if (cfg_.dry_run || cfg_.api_key.empty()) return {};
    const std::string q = "recvWindow=5000&timestamp=" + std::to_string(now_ms());
    const std::string url = eapi_rest() + "/eapi/v1/position?" + sign_binance_query(q, cfg_.api_secret);
    const auto resp = mm::https_request("GET", url, {{"X-MBX-APIKEY", cfg_.api_key}}, "");
    return resp.ok() ? parse_eapi_positions_cpp(resp.body) : std::vector<std::pair<std::string, double>>{};
}

std::string BinanceEapiFapiExecution::create_eapi_listen_key() const {
    if (cfg_.dry_run || cfg_.api_key.empty()) return {};
    const auto resp = mm::https_request("POST", eapi_rest() + "/eapi/v1/listenKey",
                                        {{"X-MBX-APIKEY", cfg_.api_key}}, "");
    if (!resp.ok()) return {};
    const std::size_t k = resp.body.find("\"listenKey\"");
    if (k == std::string::npos) return {};
    const std::size_t q1 = resp.body.find('"', k + 11);
    if (q1 == std::string::npos) return {};
    const std::size_t q2 = resp.body.find('"', q1 + 1);
    return q2 == std::string::npos ? std::string{} : resp.body.substr(q1 + 1, q2 - q1 - 1);
}

bool BinanceEapiFapiExecution::keepalive_eapi_listen_key(std::string_view listen_key) const {
    if (cfg_.dry_run || cfg_.api_key.empty() || listen_key.empty()) return false;
    const auto resp = mm::https_request(
        "PUT", eapi_rest() + "/eapi/v1/listenKey?listenKey=" + std::string(listen_key),
        {{"X-MBX-APIKEY", cfg_.api_key}}, "");
    return resp.ok();
}

double BinanceEapiFapiExecution::fetch_futures_position() const {
    if (cfg_.dry_run || cfg_.api_key.empty()) return 0.0;
    const std::string q =
        "symbol=" + cfg_.underlying +
        "&recvWindow=5000&timestamp=" + std::to_string(now_ms());
    const std::string url = fapi_rest() + "/fapi/v2/positionRisk?" + sign_binance_query(q, cfg_.api_secret);
    const auto resp = mm::https_request("GET", url, {{"X-MBX-APIKEY", cfg_.api_key}}, "");
    return resp.ok() ? parse_fapi_position_amt(resp.body, cfg_.underlying) : 0.0;
}

bool BinanceEapiFapiExecution::place_option_post_only(int, std::string_view symbol,
                                                      mm::Side side, double price_venue,
                                                      double qty, mm::ClientId cid) {
    if (cfg_.dry_run) return true;
    const std::string q =
        "symbol=" + std::string(symbol) +
        "&side=" + (side == mm::Side::Buy ? "BUY" : "SELL") +
        "&type=LIMIT&timeInForce=GTC&postOnly=true" +
        "&quantity=" + fmt_fixed(qty, 4) +
        "&price=" + fmt_fixed(price_venue, 4) +
        "&clientOrderId=" + cid.wire() +
        "&recvWindow=5000&timestamp=" + std::to_string(now_ms());
    const std::string url = eapi_rest() + "/eapi/v1/order?" + sign_binance_query(q, cfg_.api_secret);
    const auto resp = mm::https_request("POST", url, {{"X-MBX-APIKEY", cfg_.api_key}}, "");
    return resp.ok();
}

bool BinanceEapiFapiExecution::cancel_option(int, std::string_view symbol, mm::ClientId cid) {
    if (cfg_.dry_run) return true;
    const std::string q =
        "symbol=" + std::string(symbol) +
        "&clientOrderId=" + cid.wire() +
        "&recvWindow=5000&timestamp=" + std::to_string(now_ms());
    const std::string url = eapi_rest() + "/eapi/v1/order?" + sign_binance_query(q, cfg_.api_secret);
    const auto resp = mm::https_request("DELETE", url, {{"X-MBX-APIKEY", cfg_.api_key}}, "");
    return resp.ok();
}

void BinanceEapiFapiExecution::cancel_all_options() {
    if (cfg_.dry_run) return;
    const std::string q =
        "underlying=" + cfg_.underlying +
        "&recvWindow=5000&timestamp=" + std::to_string(now_ms());
    const std::string url =
        eapi_rest() + "/eapi/v1/allOpenOrdersByUnderlying?" + sign_binance_query(q, cfg_.api_secret);
    (void)mm::https_request("DELETE", url, {{"X-MBX-APIKEY", cfg_.api_key}}, "");
}

bool BinanceEapiFapiExecution::hedge_futures(mm::Side side, double qty, double) {
    if (cfg_.dry_run) return true;
    const std::string q =
        "symbol=" + cfg_.underlying +
        "&side=" + (side == mm::Side::Buy ? "BUY" : "SELL") +
        "&type=MARKET&quantity=" + fmt_fixed(qty, 4) +
        "&recvWindow=5000&timestamp=" + std::to_string(now_ms());
    const std::string url = fapi_rest() + "/fapi/v1/order?" + sign_binance_query(q, cfg_.api_secret);
    const auto resp = mm::https_request("POST", url, {{"X-MBX-APIKEY", cfg_.api_key}}, "");
    return resp.ok();
}

}  // namespace options
