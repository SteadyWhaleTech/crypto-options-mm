// 用途：定义做市各模块共用的领域类型与事件协议。
// 包含交易标识、方向、产品和精度规则，以及订单、行情、执行回报与固定容量动作缓冲区。

#pragma once

#include "mm/fixed.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace mm {

struct SymbolId {
    uint16_t v = 0;
    friend constexpr auto operator<=>(SymbolId, SymbolId) = default;
};

struct ClientId {
    uint64_t v = 0;
    friend constexpr auto operator<=>(ClientId, ClientId) = default;
    std::string wire() const { return "mm" + std::to_string(v); }
    static std::optional<ClientId> parse_wire(std::string_view s) {
        if (s.size() < 3 || s.substr(0, 2) != "mm") return std::nullopt;
        uint64_t n = 0;
        for (char c : s.substr(2)) {
            if (c < '0' || c > '9') return std::nullopt;
            n = n * 10 + static_cast<uint64_t>(c - '0');
        }
        return ClientId{n};
    }
};

enum class Side { Buy, Sell };

inline constexpr Side opposite(Side side) { return side == Side::Buy ? Side::Sell : Side::Buy; }

inline constexpr int64_t sign(Side side) { return side == Side::Buy ? 1 : -1; }

/// Spot and linear perpetual share events. They do not share order entry.
enum class ProductKind { Spot, LinearPerp };

struct InstrumentRules {
    std::string symbol;
    Px tick{};
    Qty lot{};
    Qty min_qty{};
    double min_notional = 0;
    uint32_t price_decimals = 8;
    uint32_t qty_decimals = 8;
    /// Maker fee in basis points of notional. 10 = 0.10%. Negative is a rebate.
    double maker_fee_bps = 0;
    double taker_fee_bps = 0;
};

struct NewOrder {
    ClientId client_id{};
    SymbolId symbol{};
    std::string symbol_str;
    Side side = Side::Buy;
    Px price{};
    Qty qty{};
};

struct Level {
    Px price{};
    Qty qty{};
    friend bool operator==(const Level& a, const Level& b) {
        return a.price == b.price && a.qty == b.qty;
    }
};

enum class RemoteStatus { New, Partial, Filled, Canceled, Rejected, Expired };

/// Authoritative exchange state captured at one reconciliation barrier. All money is
/// in quote currency; `position_qty` is fixed-point net base inventory (negative for short).
/// The engine uses it to re-anchor local accounting, never as a hint: a failed snapshot
/// keeps the quote gate closed.
struct AccountSnapshot {
    int64_t position_qty = 0;
    double wallet_balance = 0;
    double available_balance = 0;
    double margin_used = 0;
    double maint_margin = 0;
    double equity_quote = 0;
    double mark_price = 0;
    uint64_t exch_ms = 0;
    uint64_t trades_since_ms = 0;
    uint64_t trade_count = 0;
    double trade_net_qty = 0;
    std::string source;
};

struct MarketEvent {
    SymbolId symbol{};
    int64_t recv_ns = 0;
    int64_t exch_ns = 0;
    enum class Kind { Snapshot, Delta, Trade, Ticker, Desync, Mark } kind = Kind::Desync;
    std::vector<Level> bids;
    std::vector<Level> asks;
    uint64_t seq = 0;
    uint64_t first_seq = 0;
    uint64_t last_seq = 0;
    std::optional<uint64_t> prev_seq;
    Px trade_px{};
    Qty trade_qty{};
    Side taker_side = Side::Buy;
    uint64_t trade_id = 0;
    Px bid{};
    Qty bid_qty{};
    Px ask{};
    Qty ask_qty{};
    std::string reason;
    Px mark{};
    Px index{};
    double funding_rate = 0;
    int64_t next_funding_ns = 0;
};

/// Best bid/ask print. Plain bytes so it can sit in the SPSC ring.
struct BboMsg {
    SymbolId symbol{};
    int64_t recv_ns = 0;
    int64_t exch_ns = 0;
    Px bid{};
    Qty bid_qty{};
    Px ask{};
    Qty ask_qty{};
    uint64_t seq = 0;
};

struct ExecEvent {
    ClientId client_id{};
    std::string exch_id;
    Qty cum_filled{};
    Px last_px{};
    Qty last_qty{};
    std::optional<double> commission_quote;
    RemoteStatus status = RemoteStatus::New;
    int64_t recv_ns = 0;
};

inline int64_t ts_to_ns(int64_t ts) {
    if (ts >= 1'000'000'000'000'000'000LL) return ts;
    if (ts >= 1'000'000'000'000'000LL) return ts > INT64_MAX / 1'000 ? INT64_MAX : ts * 1'000;
    if (ts >= 1'000'000'000'000LL) return ts > INT64_MAX / 1'000'000 ? INT64_MAX : ts * 1'000'000;
    if (ts > 0) return ts > INT64_MAX / 1'000'000'000LL ? INT64_MAX : ts * 1'000'000'000LL;
    return 0;
}

enum class ActionKind { Place, Cancel };

struct Action {
    ActionKind kind = ActionKind::Cancel;
    NewOrder order{};
    ClientId cancel_id{};
    static Action place(NewOrder order) {
        Action a;
        a.kind = ActionKind::Place;
        a.order = std::move(order);
        return a;
    }
    static Action cancel(ClientId id) {
        Action a;
        a.kind = ActionKind::Cancel;
        a.cancel_id = id;
        return a;
    }
};

/// Quote actions for one event. The strategy loop does not allocate this.
struct ActionBuf {
    static constexpr int kCap = 8;
    Action items[kCap]{};
    uint8_t n = 0;
    void clear() { n = 0; }
    void push(Action action) {
        if (n < kCap) items[n++] = std::move(action);
    }
};

}  // namespace mm
