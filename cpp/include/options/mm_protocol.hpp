// 用途：机构级期权做市商协议定义（批量下单、批量原地改单、批量撤单、MMP 做市商保护、断线倒计时全撤）。
// 纯 POD 栈结构，零堆分配，适配 Binance eapi/v1（5笔/批 + mmpSet + countdownCancelAll）
// 与 OKX V5（20笔/批 + amend-batch-orders 原地改单保排队 + mmp-config + cancel-all-after）。

#pragma once

#include "mm/types.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace options {

/// 交易所端做市商保护（MMP）与断线自动全撤（Cancel-on-Disconnect / Dead-Man's Switch）配置。
struct MmpConfig {
    bool enabled = false;
    int64_t window_ms = 5000;            // 统计窗口（ms），Binance eapi 要求 0..5000
    int64_t frozen_ms = 5000;            // 触发后冻结时长（ms），0 表示需手动 mmpReset
    double qty_limit = 2.0;              // 窗口内累计最大成交张数
    double delta_limit = 1.0;            // 窗口内净 Delta 变动上限（Binance eapi 专用）
    int64_t countdown_cancel_ms = 15000; // 断线倒计时全撤（ms），需周期发心跳续期
};

struct BatchOrderItem {
    int16_t contract_idx = -1;
    uint8_t side_raw = 0;  // 0=Buy, 1=Sell
    bool is_mmp = false;
    mm::ClientId cid{};
    double price = 0.0;
    double qty = 0.0;
    char symbol[36]{};

    void set_side(mm::Side s) noexcept { side_raw = (s == mm::Side::Buy) ? 0u : 1u; }
    mm::Side side() const noexcept { return side_raw == 0u ? mm::Side::Buy : mm::Side::Sell; }
    std::string_view symbol_view() const noexcept { return std::string_view(symbol); }
    void set_symbol(std::string_view s) noexcept {
        const std::size_t n = std::min(s.size(), sizeof(symbol) - 1);
        std::memcpy(symbol, s.data(), n);
        symbol[n] = '\0';
    }
};

struct BatchCancelItem {
    int16_t contract_idx = -1;
    mm::ClientId cid{};
    char symbol[36]{};

    std::string_view symbol_view() const noexcept { return std::string_view(symbol); }
    void set_symbol(std::string_view s) noexcept {
        const std::size_t n = std::min(s.size(), sizeof(symbol) - 1);
        std::memcpy(symbol, s.data(), n);
        symbol[n] = '\0';
    }
};

}  // namespace options
