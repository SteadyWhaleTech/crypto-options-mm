// 用途：基于 rigtorp 无锁 SPSC 队列的异步执行器（热路径 ~30ns 非阻塞入队，后台线程执行 REST 下单/撤单/对冲）。
// 隔离 TLS/HTTP 20~80ms 网络往返，保证 WS 行情与定价热路径始终保持微秒级。

#pragma once

#include "mm/spsc.hpp"
#include "options/engine.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <thread>

namespace options {

enum class ExecCmdKind : uint8_t {
    PlaceOption,
    CancelOption,
    CancelAllOptions,
    HedgeFutures,
};

struct ExecCmd {
    ExecCmdKind kind = ExecCmdKind::CancelAllOptions;
    int contract_idx = -1;
    char symbol[40]{};
    mm::Side side = mm::Side::Buy;
    double price = 0.0;
    double qty = 0.0;
    mm::ClientId cid{};

    void set_symbol(std::string_view s) noexcept {
        const std::size_t n = std::min(s.size(), sizeof(symbol) - 1);
        std::memcpy(symbol, s.data(), n);
        symbol[n] = '\0';
    }
};

class AsyncExecutionWorker final : public IOptionsExecution {
public:
    AsyncExecutionWorker(IOptionsExecution& downstream, std::size_t ring_cap = 1024)
        : downstream_(downstream), ring_(ring_cap) {}

    ~AsyncExecutionWorker() override { stop(); }

    AsyncExecutionWorker(const AsyncExecutionWorker&) = delete;
    AsyncExecutionWorker& operator=(const AsyncExecutionWorker&) = delete;

    void start() {
        if (running_.exchange(true)) return;
        worker_ = std::thread([this] { run_loop(); });
    }

    void stop() {
        if (!running_.exchange(false)) return;
        if (worker_.joinable()) worker_.join();
    }

    // ---- 热路径入口（纯栈构造 + 无锁 SPSC 入队，绝不阻塞） ----

    bool place_option_post_only(int contract_idx, std::string_view symbol,
                                mm::Side side, double price_venue, double qty,
                                mm::ClientId cid) override {
        ExecCmd cmd{};
        cmd.kind = ExecCmdKind::PlaceOption;
        cmd.contract_idx = contract_idx;
        cmd.set_symbol(symbol);
        cmd.side = side;
        cmd.price = price_venue;
        cmd.qty = qty;
        cmd.cid = cid;
        return enqueue(cmd);
    }

    bool cancel_option(int contract_idx, std::string_view symbol, mm::ClientId cid) override {
        ExecCmd cmd{};
        cmd.kind = ExecCmdKind::CancelOption;
        cmd.contract_idx = contract_idx;
        cmd.set_symbol(symbol);
        cmd.cid = cid;
        return enqueue(cmd);
    }

    void cancel_all_options() override {
        ExecCmd cmd{};
        cmd.kind = ExecCmdKind::CancelAllOptions;
        (void)enqueue(cmd);
    }

    bool hedge_futures(mm::Side side, double qty, double ref_price) override {
        ExecCmd cmd{};
        cmd.kind = ExecCmdKind::HedgeFutures;
        cmd.side = side;
        cmd.qty = qty;
        cmd.price = ref_price;
        return enqueue(cmd);
    }

    uint64_t enqueued() const noexcept { return enqueued_.load(std::memory_order_relaxed); }
    uint64_t executed() const noexcept { return executed_.load(std::memory_order_relaxed); }
    uint64_t dropped() const noexcept { return dropped_.load(std::memory_order_relaxed); }
    uint64_t errors() const noexcept { return errors_.load(std::memory_order_relaxed); }

private:
    bool enqueue(const ExecCmd& cmd) noexcept {
        if (ring_.try_push(cmd)) {
            enqueued_.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        dropped_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    void dispatch_one(const ExecCmd& cmd) {
        bool ok = true;
        switch (cmd.kind) {
            case ExecCmdKind::PlaceOption:
                ok = downstream_.place_option_post_only(
                    cmd.contract_idx, std::string_view(cmd.symbol),
                    cmd.side, cmd.price, cmd.qty, cmd.cid);
                break;
            case ExecCmdKind::CancelOption:
                ok = downstream_.cancel_option(
                    cmd.contract_idx, std::string_view(cmd.symbol), cmd.cid);
                break;
            case ExecCmdKind::CancelAllOptions:
                downstream_.cancel_all_options();
                break;
            case ExecCmdKind::HedgeFutures:
                ok = downstream_.hedge_futures(cmd.side, cmd.qty, cmd.price);
                break;
        }
        executed_.fetch_add(1, std::memory_order_relaxed);
        if (!ok) errors_.fetch_add(1, std::memory_order_relaxed);
    }

    void run_loop() {
        ExecCmd cmd{};
        while (running_.load(std::memory_order_relaxed)) {
            if (ring_.try_pop(cmd)) {
                dispatch_one(cmd);
            } else {
                std::this_thread::sleep_for(std::chrono::microseconds(50));
            }
        }
        // 停机前排空队列，避免遗漏撤单或对冲指令
        while (ring_.try_pop(cmd)) {
            dispatch_one(cmd);
        }
    }

    IOptionsExecution& downstream_;
    mm::RigtorpSpsc<ExecCmd> ring_;
    std::atomic<bool> running_{false};
    std::thread worker_;
    std::atomic<uint64_t> enqueued_{0};
    std::atomic<uint64_t> executed_{0};
    std::atomic<uint64_t> dropped_{0};
    std::atomic<uint64_t> errors_{0};
};

}  // namespace options
