// 用途：定长零分配的期权链聚合希腊字母账簿（每合约内嵌 CEX_MarketMaking 的 mm::Oms）。
// 热路径无 std::map/std::unordered_map 查找，按整型合约槽位 O(1) 索引，聚合整条链 < 1us。

#pragma once

#include "mm/oms.hpp"
#include "options/pricing.hpp"

#include <array>
#include <cstddef>
#include <cstring>
#include <string_view>

namespace options {

struct Bbo {
    double bid = 0.0;
    double ask = 0.0;
    int64_t ts_ns = 0;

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

    std::string_view symbol_view() const noexcept { return std::string_view(symbol); }
    void set_symbol(std::string_view s) noexcept {
        const std::size_t n = std::min(s.size(), sizeof(symbol) - 1);
        std::memcpy(symbol, s.data(), n);
        symbol[n] = '\0';
    }
};

struct ContractSlot {
    bool active = false;
    InstrumentSpec spec{};
    Bbo bbo{};
    double iv = 0.6;
    double mark_usd = 0.0;
    Greeks greeks{};
    double position = 0.0;  // 净张数（正=多头）
    mm::Oms oms{};          // 复用 CEX_MarketMaking 无分配 OMS（每合约每侧一笔）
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
        return idx;
    }

    int find_symbol(std::string_view sym) const noexcept {
        for (std::size_t i = 0; i < count_; ++i) {
            if (slots_[i].active && slots_[i].spec.symbol_view() == sym) {
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    std::size_t size() const noexcept { return count_; }
    ContractSlot& slot(std::size_t idx) noexcept { return slots_[idx]; }
    const ContractSlot& slot(std::size_t idx) const noexcept { return slots_[idx]; }

    void update_contract(std::size_t idx, double forward, double r, bool recompute_iv = true) noexcept {
        ContractSlot& c = slots_[idx];
        if (!c.active || forward <= 0.0) return;
        double mark = 0.0;
        bool has_bbo = c.bbo.valid();
        if (has_bbo) {
            mark = venue_price_to_usd(c.bbo.mid(), forward, settlement_);
            if (recompute_iv) {
                c.iv = implied_vol(mark, forward, c.spec.strike, c.spec.tau, r, c.spec.kind);
            }
        } else {
            c.iv = c.spec.iv_fallback;
        }
        c.greeks = black76_greeks(forward, c.spec.strike, c.spec.tau, c.iv, r, c.spec.kind);
        // 标的跳动重算（recompute_iv=false）时以最新理论价更新 mark_usd，避免旧盘口价误触发 PriceDeviation 风控
        c.mark_usd = (has_bbo && recompute_iv) ? mark : c.greeks.price;
    }

    void update_all(double forward, double r, bool recompute_iv = true) noexcept {
        for (std::size_t i = 0; i < count_; ++i) {
            update_contract(i, forward, r, recompute_iv);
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
