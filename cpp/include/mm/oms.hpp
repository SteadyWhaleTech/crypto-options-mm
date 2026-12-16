// 用途：维护固定容量订单状态机、每侧活动报价及成交记账。
// 处理新单、撤单、恢复挂单和执行回报，通过累计成交量去重并更新仓位、现金与费用。

#pragma once

#include "mm/types.hpp"

#include <cstring>
#include <optional>

namespace mm {

enum class OrderState { PendingNew, Live, PendingCancel, Done };

struct Order {
    ClientId client_id{};
    Side side = Side::Buy;
    Px price{};
    Qty qty{};
    Qty filled{};
    OrderState state = OrderState::PendingNew;
    char exch_id[32]{};
};

struct FillDelta {
    ClientId client_id{};
    Side side = Side::Buy;
    Px price{};
    Qty qty{};
    double fee_quote = 0;
    int64_t recv_ns = 0;
};

inline double estimate_fee(Px px, Qty qty, double fee_bps) {
    return px.to_f64() * qty.to_f64() * fee_bps / 10'000.0;
}

/// One working quote per side. The table is fixed so a place does not hit the allocator.
/// Fills apply from cumulative quantity so a private stream and a REST reconcile cannot double-count.
class Oms {
public:
    static constexpr int kCap = 8;

    // Optional live audit sink; no allocation or filesystem work in the OMS.
    using Audit = void (*)(void*, const Order&, const FillDelta*);
    void* audit_context = nullptr;
    Audit audit = nullptr;

    int64_t position = 0;
    double cash = 0;
    double fees = 0;

    void advance_client_id_floor(uint64_t floor) { if (floor > next_id_) next_id_ = floor; }
    ClientId alloc_id() { return ClientId{next_id_++}; }

    bool insert_pending(const NewOrder& order) {
        if (working(order.side) != nullptr) return false;
        Slot* slot = nullptr;
        for (Slot& row : slots_) {
            if (!row.used) {
                slot = &row;
                break;
            }
        }
        if (!slot) return false;
        slot->used = true;
        Order& row = slot->order;
        row = Order{};
        row.client_id = order.client_id;
        row.side = order.side;
        row.price = order.price;
        row.qty = order.qty;
        row.state = OrderState::PendingNew;
        if (order.side == Side::Buy) bid_ = order.client_id;
        else ask_ = order.client_id;
        notify(row);
        return true;
    }

    const Order* working(Side side) const {
        const auto slot = side == Side::Buy ? bid_ : ask_;
        if (!slot) return nullptr;
        const Order* order = find(*slot);
        if (!order || order->state == OrderState::Done) return nullptr;
        return order;
    }

    std::size_t open_count() const {
        std::size_t n = 0;
        for (const Slot& slot : slots_) {
            if (slot.used && slot.order.state != OrderState::Done) ++n;
        }
        return n;
    }

    bool mark_pending_cancel(ClientId id) {
        Order* order = find(id);
        if (!order) return false;
        if (order->state == OrderState::Live || order->state == OrderState::PendingNew) {
            order->state = OrderState::PendingCancel;
            notify(*order);
            return true;
        }
        return false;
    }

    /// 原地改单本地状态同步（用于支持 native amend 的交易所，如 OKX amend-batch-orders）。
    bool amend_local(ClientId id, Px new_price, Qty new_qty) {
        Order* order = find(id);
        if (!order || order->state == OrderState::Done) return false;
        if (new_qty.v <= order->filled.v) return false;
        order->price = new_price;
        order->qty = new_qty;
        notify(*order);
        return true;
    }

    template <typename Fn>
    void for_each_open(Fn&& fn) {
        for (Slot& slot : slots_) {
            if (slot.used && slot.order.state != OrderState::Done) fn(slot.order);
        }
    }

    /// Seed a live order from the exchange. Historical `filled` is the baseline and does not move position.
    bool restore_live(const Order& incoming) {
        if (incoming.client_id.v == 0 || incoming.qty.v <= 0) return false;
        if (incoming.filled.v >= incoming.qty.v) return false;
        if (incoming.client_id.v >= next_id_) next_id_ = incoming.client_id.v + 1;
        if (Order* existing = find(incoming.client_id)) {
            if (incoming.filled.v > existing->filled.v) existing->filled.v = incoming.filled.v;
            if (incoming.exch_id[0] != 0) std::memcpy(existing->exch_id, incoming.exch_id, sizeof(existing->exch_id));
            mark_seen(incoming.client_id);
            notify(*existing);
            return true;
        }
        Slot* slot = nullptr;
        for (Slot& row : slots_) {
            if (!row.used) {
                slot = &row;
                break;
            }
        }
        if (!slot) return false;
        slot->used = true;
        slot->seen_epoch = epoch_;
        slot->order = incoming;
        slot->order.state = OrderState::Live;
        auto& side_slot = incoming.side == Side::Buy ? bid_ : ask_;
        if (!side_slot) side_slot = incoming.client_id;
        notify(slot->order);
        return true;
    }

    /// Start one reconciliation barrier: every local order not seen in the exchange
    /// snapshot is stale and will be dropped by end_reconcile(). The venue adapter must
    /// resolve ambiguous in-flight orders before calling end_reconcile().
    void begin_reconcile() { ++epoch_; }

    /// Drop local-only orders (cancelled/filled while disconnected, or never accepted).
    /// Returns how many slots were released.
    std::size_t end_reconcile() {
        std::size_t dropped = 0;
        for (Slot& slot : slots_) {
            if (!slot.used || slot.seen_epoch == epoch_) continue;
            slot.order.state = OrderState::Done;
            notify(slot.order);
            clear_side(slot.order.side, slot.order.client_id);
            slot.used = false;
            ++dropped;
        }
        return dropped;
    }

    std::optional<FillDelta> apply(const ExecEvent& ev, double fallback_fee_bps) {
        Order* order = find(ev.client_id);
        if (!order) {
            // Check tombstone ring for delayed fills arriving after terminal cancel/reject.
            for (Tombstone& t : tombstones_) {
                if (t.used && t.id == ev.client_id) {
                    const int64_t delta = ev.cum_filled.v > t.filled.v ? ev.cum_filled.v - t.filled.v : 0;
                    if (delta <= 0) return std::nullopt;
                    t.filled.v = ev.cum_filled.v;
                    const Px px = ev.last_px.v > 0 ? ev.last_px : t.price;
                    const double fee = ev.commission_quote.value_or(estimate_fee(px, Qty{delta}, fallback_fee_bps));
                    const double notional = px.to_f64() * (static_cast<double>(delta) / static_cast<double>(kScale));
                    position += sign(t.side) * delta;
                    if (t.side == Side::Buy) cash -= notional + fee;
                    else cash += notional - fee;
                    fees += fee;
                    const FillDelta fill{t.id, t.side, px, Qty{delta}, fee, ev.recv_ns};
                    Order snap{};
                    snap.client_id = t.id;
                    snap.side = t.side;
                    snap.price = t.price;
                    snap.qty = t.filled;
                    snap.filled = t.filled;
                    snap.state = OrderState::Done;
                    notify(snap, &fill);
                    return fill;
                }
            }
            return std::nullopt;
        }
        if (!ev.exch_id.empty()) {
            const std::size_t n = ev.exch_id.size() < 31 ? ev.exch_id.size() : 31;
            std::memcpy(order->exch_id, ev.exch_id.data(), n);
            order->exch_id[n] = 0;
        }
        const int64_t delta = ev.cum_filled.v > order->filled.v ? ev.cum_filled.v - order->filled.v : 0;
        const Px px = ev.last_px.v > 0 ? ev.last_px : order->price;
        const double fee = delta > 0 ? ev.commission_quote.value_or(estimate_fee(px, Qty{delta}, fallback_fee_bps)) : 0;
        if (delta > 0) order->filled.v = ev.cum_filled.v;
        const bool terminal = ev.status == RemoteStatus::Filled || ev.status == RemoteStatus::Canceled ||
                              ev.status == RemoteStatus::Rejected || ev.status == RemoteStatus::Expired ||
                              order->filled.v >= order->qty.v;
        if (terminal) order->state = OrderState::Done;
        else if (order->state != OrderState::PendingCancel) order->state = OrderState::Live;
        const ClientId id = order->client_id;
        const Side side = order->side;
        std::optional<FillDelta> fill;
        if (delta > 0) {
            const double notional = px.to_f64() * (static_cast<double>(delta) / static_cast<double>(kScale));
            position += sign(side) * delta;
            if (side == Side::Buy) cash -= notional + fee;
            else cash += notional - fee;
            fees += fee;
            fill = FillDelta{id, side, px, Qty{delta}, fee, ev.recv_ns};
        }
        notify(*order, fill ? &*fill : nullptr);
        if (terminal) {
            record_tombstone(*order);
            clear_side(side, id);
            release(id);
        }
        return fill;
    }

private:
    void notify(const Order& order, const FillDelta* fill = nullptr) { if (audit) audit(audit_context, order, fill); }
    struct Slot {
        bool used = false;
        uint32_t seen_epoch = 0;
        Order order{};
    };

    void mark_seen(ClientId id) {
        for (Slot& slot : slots_) {
            if (slot.used && slot.order.client_id == id) {
                slot.seen_epoch = epoch_;
                return;
            }
        }
    }

    Order* find(ClientId id) {
        for (Slot& slot : slots_) {
            if (slot.used && slot.order.client_id == id) return &slot.order;
        }
        return nullptr;
    }

    const Order* find(ClientId id) const {
        for (const Slot& slot : slots_) {
            if (slot.used && slot.order.client_id == id) return &slot.order;
        }
        return nullptr;
    }

    void release(ClientId id) {
        for (Slot& slot : slots_) {
            if (slot.used && slot.order.client_id == id) slot.used = false;
        }
    }

    void clear_side(Side side, ClientId id) {
        auto& slot = side == Side::Buy ? bid_ : ask_;
        if (slot && *slot == id) slot.reset();
    }

    struct Tombstone {
        bool used = false;
        ClientId id{};
        Side side = Side::Buy;
        Px price{};
        Qty filled{};
    };
    static constexpr std::size_t kTombstoneCap = 32;

    void record_tombstone(const Order& order) {
        tombstones_[tombstone_next_] = Tombstone{true, order.client_id, order.side, order.price, order.filled};
        tombstone_next_ = (tombstone_next_ + 1) % kTombstoneCap;
    }

    Slot slots_[kCap]{};
    Tombstone tombstones_[kTombstoneCap]{};
    std::size_t tombstone_next_ = 0;
    std::optional<ClientId> bid_;
    std::optional<ClientId> ask_;
    uint64_t next_id_ = 1;
    uint32_t epoch_ = 0;
};

}  // namespace mm
