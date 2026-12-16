// 用途：定长零分配、64B 缓存行对齐的期权链聚合希腊字母账簿（每合约内嵌 CEX_MarketMaking 的 mm::Oms）。
// 极致优化：预计算 log_strike / inv_strike / sqrt_tau 与 64-bit FNV-1a symbol_hash，
// update_all 全链仅调用 1 次 std::log(forward)，find_symbol 单次整型哈希剪枝，热路径无堆分配。

#pragma once

#include "mm/oms.hpp"
#include "options/pricing.hpp"
#include "options/queue_sim.hpp"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace options {

constexpr uint64_t fnv1a_hash64(std::string_view s) noexcept {
    uint64_t h = 14695981039346656037ull;
    for (char c : s) {
        h ^= static_cast<uint8_t>(c);
        h *= 1099511628211ull;
    }
    return h;
}

struct Bbo {
    double bid = 0.0;
    double ask = 0.0;
    int64_t ts_ns = 0;
    double bid_qty = 0.0;
    double ask_qty = 0.0;

    constexpr bool valid() const noexcept { return bid > 0.0 && ask >= bid; }
    constexpr double mid() const noexcept { return 0.5 * (bid + ask); }
};

struct InstrumentSpec {
    char symbol[40]{};
    double strike = 0.0;
    OptionKind kind = OptionKind::Call;
    double tau = 30.0 / 365.0;
    double iv_fallback = 0.6;
    double lot = 0.1;
    double tick = 5.0;
    double step = 0.01;
    double contract_size = 1.0;
    int64_t expiry_ms = 0;  // >0 时由 wall-clock 实时衰减 tau，并在到期时结算/换月

    std::string_view symbol_view() const noexcept { return std::string_view(symbol); }
    void set_symbol(std::string_view s) noexcept {
        const std::size_t n = std::min(s.size(), sizeof(symbol) - 1);
        std::memcpy(symbol, s.data(), n);
        symbol[n] = '\0';
    }
};

struct alignas(64) ContractSlot {
    // 热字段前置（打包在同一连续 L1 缓存行区间）
    bool active = false;
    uint64_t symbol_hash = 0;
    double log_strike = 0.0;
    double inv_strike = 0.0;
    double sqrt_tau = 0.0;
    double cached_tau = -1.0;
    double iv = 0.6;
    double mark_usd = 0.0;
    double position = 0.0;  // 净张数（正=多头）
    Bbo bbo{};
    Greeks greeks{};
    InstrumentSpec spec{};
    mm::Oms oms{};               // 复用 CEX_MarketMaking 无分配 OMS（每合约每侧一笔）
    ContractQueueSim queue_sim{}; // 真实 CLOB 排队位置 + 深度耗尽 + 撤单竞态仿真状态机

    void refresh_cache() noexcept {
        symbol_hash = fnv1a_hash64(spec.symbol_view());
        log_strike = spec.strike > 0.0 ? std::log(spec.strike) : 0.0;
        inv_strike = spec.strike > 0.0 ? (1.0 / spec.strike) : 0.0;
        sqrt_tau = spec.tau > 0.0 ? std::sqrt(spec.tau) : 0.0;
        cached_tau = spec.tau;
    }
};

struct PortfolioGreeks {
    Greeks total{};
    double option_mv_usd = 0.0;
    double gross_contracts = 0.0;
    double net_contracts = 0.0;
};

template <std::size_t kMaxContracts = 64>
class ChainBook {
public:
    explicit ChainBook(Settlement s = Settlement::Linear) : settlement_(s) {}

    Settlement settlement() const noexcept { return settlement_; }
    void set_settlement(Settlement s) noexcept { settlement_ = s; }

    /// 注册合约并返回整型槽位索引（失败返回 -1）。
    int add_contract(const InstrumentSpec& spec) noexcept {
        if (count_ >= kMaxContracts) return -1;
        const int idx = static_cast<int>(count_++);
        slots_[idx].active = true;
        slots_[idx].spec = spec;
        slots_[idx].iv = spec.iv_fallback;
        slots_[idx].refresh_cache();
        return idx;
    }

    int find_symbol(std::string_view sym) const noexcept {
        const uint64_t h = fnv1a_hash64(sym);
        for (std::size_t i = 0; i < count_; ++i) {
            if (slots_[i].active && slots_[i].symbol_hash == h && slots_[i].spec.symbol_view() == sym) {
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    void clear() noexcept {
        for (std::size_t i = 0; i < count_; ++i) {
            slots_[i] = ContractSlot{};
        }
        count_ = 0;
    }

    /// 按当前真实 UTC 毫秒时间戳衰减全链剩余期限 tau（仅对 expiry_ms > 0 的实盘/自动链合约生效）。
    void update_tau_from_wall_ms(int64_t wall_now_ms) noexcept {
        if (wall_now_ms <= 0) return;
        for (std::size_t i = 0; i < count_; ++i) {
            ContractSlot& c = slots_[i];
            if (!c.active || c.spec.expiry_ms <= 0) continue;
            const int64_t rem_ms = std::max<int64_t>(0, c.spec.expiry_ms - wall_now_ms);
            c.spec.tau = static_cast<double>(rem_ms) / (365.0 * 24.0 * 3600.0 * 1000.0);
        }
    }

    /// 返回活跃链中最接近到期合约的剩余毫秒数（无 expiry_ms 返回 INT64_MAX）。
    int64_t min_expiry_remaining_ms(int64_t wall_now_ms) const noexcept {
        int64_t best = INT64_MAX;
        for (std::size_t i = 0; i < count_; ++i) {
            const auto& c = slots_[i];
            if (!c.active || c.spec.expiry_ms <= 0) continue;
            best = std::min(best, c.spec.expiry_ms - wall_now_ms);
        }
        return best;
    }

    std::size_t size() const noexcept { return count_; }
    ContractSlot& slot(std::size_t idx) noexcept { return slots_[idx]; }
    const ContractSlot& slot(std::size_t idx) const noexcept { return slots_[idx]; }

    void update_contract_fast(std::size_t idx, double forward, double log_f, double r,
                              bool recompute_iv = true, bool skip_greeks = false) noexcept {
        ContractSlot& c = slots_[idx];
        if (!c.active || forward <= 0.0) return;
        if (c.cached_tau != c.spec.tau) {
            c.sqrt_tau = c.spec.tau > 0.0 ? std::sqrt(c.spec.tau) : 0.0;
            c.cached_tau = c.spec.tau;
        }
        double mark = 0.0;
        const bool has_bbo = c.bbo.valid();
        if (has_bbo) {
            mark = venue_price_to_usd(c.bbo.mid(), forward, settlement_);
            if (recompute_iv && c.spec.tau > 0.0) {
                const double intr = (c.spec.kind == OptionKind::Call)
                    ? std::max(forward - c.spec.strike, 0.0)
                    : std::max(c.spec.strike - forward, 0.0);
                if (mark > intr + 1e-6) {
                    const double iv_new = implied_vol(mark, forward, c.spec.strike, c.spec.tau, r, c.spec.kind,
                                                      0.01, 5.0, 1e-8, 12, 40, c.iv);
                    if (iv_new > 0.0101 && iv_new < 4.99) c.iv = iv_new;
                }
            }
        } else {
            c.iv = c.spec.iv_fallback;
        }
        if (!skip_greeks) {
            const double disc = (r == 0.0) ? 1.0 : std::exp(-r * c.spec.tau);
            c.greeks = black76_greeks_precomp(
                forward, c.spec.strike, log_f - c.log_strike, forward * c.inv_strike,
                c.spec.tau, c.sqrt_tau, c.iv, disc, r, c.spec.kind);
            // 始终用一致的模型价作为 mark_usd，消除期权/标的交替事件导致 MTM 在 BBO 与 SVI 模型间来回跳变
            c.mark_usd = c.greeks.price;
        } else {
            c.mark_usd = (has_bbo && recompute_iv) ? mark : c.greeks.price;
        }
    }

    void update_contract(std::size_t idx, double forward, double r, bool recompute_iv = true) noexcept {
        if (forward <= 0.0) return;
        update_contract_fast(idx, forward, std::log(forward), r, recompute_iv, false);
    }

    void update_all(double forward, double r, bool recompute_iv = true) noexcept {
        if (forward <= 0.0 || count_ == 0) return;
        const double log_f = std::log(forward);
        for (std::size_t i = 0; i < count_; ++i) {
            update_contract_fast(i, forward, log_f, r, recompute_iv, false);
        }
    }

    PortfolioGreeks aggregate() const noexcept {
        PortfolioGreeks out{};
        for (std::size_t i = 0; i < count_; ++i) {
            const ContractSlot& c = slots_[i];
            if (!c.active || c.position == 0.0) continue;
            const double units = c.position * c.spec.contract_size;
            out.total += scale_greeks(c.greeks, units);
            out.option_mv_usd += units * c.mark_usd;
            out.gross_contracts += std::fabs(c.position);
            out.net_contracts += c.position;
        }
        return out;
    }

    std::size_t total_open_orders() const noexcept {
        std::size_t n = 0;
        for (std::size_t i = 0; i < count_; ++i) {
            if (slots_[i].active) n += slots_[i].oms.open_count();
        }
        return n;
    }

private:
    Settlement settlement_;
    std::size_t count_ = 0;
    std::array<ContractSlot, kMaxContracts> slots_{};
};

}  // namespace options
