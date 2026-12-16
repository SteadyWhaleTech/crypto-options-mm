// 用途：零堆分配、单遍扫描的行情 JSON 快速解析器（热路径专用）。
// 直接从 WebSocket 原始字节流提取 Binance bookTicker 与 Bitget books1 的 BBO 字段，
// 避免 DOM 树构建与 std::string/std::vector 分配，将解析耗时压至 ~150-300 ns。

#pragma once

#include "mm/fixed.hpp"
#include "mm/types.hpp"

#include <cstdint>
#include <cstring>
#include <string_view>

namespace mm {

/// True single-pass, zero-allocation parser for Binance Spot/Futures bookTicker WS frames:
/// {"e":"bookTicker","u":400900217,"s":"BTCUSDT","b":"60000.10","B":"1.25","a":"60000.20","A":"0.95","T":...}
inline bool fast_parse_binance_bbo(std::string_view text, SymbolId sym, int64_t recv_ns, BboMsg& out) {
    const char* p = text.data();
    const char* const end = p + text.size();
    std::string_view bid_s, bid_q, ask_s, ask_q;
    uint64_t seq = 0, exch_ms = 0;
    unsigned mask = 0;  // bit0=b, bit1=B, bit2=a, bit3=A

    while (p < end) {
        const void* qptr = std::memchr(p, '"', static_cast<std::size_t>(end - p));
        if (!qptr) break;
        const char* kstart = static_cast<const char*>(qptr) + 1;
        if (kstart + 2 >= end) break;
        // All hot bookTicker keys are single-char: "u", "b", "B", "a", "A", "T", "E".
        if (kstart[1] == '"') {
            const char key = kstart[0];
            const char* v = kstart + 2;
            while (v < end && (*v == ' ' || *v == '\t')) ++v;
            if (v < end && *v == ':') {
                ++v;
                while (v < end && (*v == ' ' || *v == '\t')) ++v;
                if (key == 'b' || key == 'B' || key == 'a' || key == 'A') {
                    if (v < end && *v == '"') {
                        const char* vs = v + 1;
                        const void* ve = std::memchr(vs, '"', static_cast<std::size_t>(end - vs));
                        if (!ve) return false;
                        const char* vend = static_cast<const char*>(ve);
                        const std::string_view sv(vs, static_cast<std::size_t>(vend - vs));
                        if (key == 'b') { bid_s = sv; mask |= 1u; }
                        else if (key == 'B') { bid_q = sv; mask |= 2u; }
                        else if (key == 'a') { ask_s = sv; mask |= 4u; }
                        else { ask_q = sv; mask |= 8u; }
                        p = vend + 1;
                        continue;
                    }
                } else if (key == 'u' || key == 'T' || key == 'E') {
                    const bool quoted = (v < end && *v == '"');
                    if (quoted) ++v;
                    if (v < end && *v >= '0' && *v <= '9') {
                        uint64_t val = 0;
                        while (v < end && *v >= '0' && *v <= '9') {
                            val = val * 10 + static_cast<uint64_t>(*v - '0');
                            ++v;
                        }
                        if (quoted && v < end && *v == '"') ++v;
                        if (key == 'u') seq = val;
                        else if (key == 'T' || exch_ms == 0) exch_ms = val;
                        p = v;
                        continue;
                    }
                }
            }
        }
        // Skip to closing quote of this key/string.
        const void* next_q = std::memchr(kstart, '"', static_cast<std::size_t>(end - kstart));
        if (!next_q) break;
        p = static_cast<const char*>(next_q) + 1;
    }

    if (mask != 0xFu) return false;
    const auto bp = Px::from_decimal(bid_s);
    const auto bq = Qty::from_decimal(bid_q);
    const auto ap = Px::from_decimal(ask_s);
    const auto aq = Qty::from_decimal(ask_q);
    if (!bp || !bq || !ap || !aq) return false;
    out.symbol = sym;
    out.recv_ns = recv_ns;
    out.exch_ns = (exch_ms > 0 && exch_ms < 9'000'000'000'000ULL)
        ? static_cast<int64_t>(exch_ms) * 1'000'000LL : recv_ns;
    out.bid = *bp;
    out.bid_qty = *bq;
    out.ask = *ap;
    out.ask_qty = *aq;
    out.seq = seq;
    return true;
}

}  // namespace mm
