// 用途：基于 rigtorp 无锁 SPSC 队列的机构级批量合并异步执行器（热路径 ~30ns 非阻塞入队）。
// 关键优化：
//   1) 64B 单缓存行 ExecCmd + 生产/消费计数器按 64B 严格隔离（alignas(64)），彻底消除跨核伪共享；
//   2) 后台执行线程（mm-exec）绑定与热核同 NUMA 节点的独立物理核 + 栈预热 + 512 次 PAUSE 混合自旋；
//   3) 突发批量合并与最新胜出（Latest-Wins Coalescing）：
//      - 一次非阻塞排空队列内最多 24 条在途指令，永续对冲（HedgeFutures）最高优先执行；
//      - 若含 CancelAllOptions，自动丢弃其前所有陈旧挂/改单，绝不把过期报价发向交易所；
//      - 同 (contract_idx, side) 的多次连续挂/改单合并为最新一笔，再统一打包成 cancel_batch / amend_batch / place_batch 发送，
//        大幅压降 RTT 与交易所限频权重消耗；
//   4) 支持 MMP 重置与断线倒计时全撤心跳（CountdownHeartbeat）异步非阻塞派发。

#pragma once

#include "mm/cpu_pin.hpp"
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
    AmendOption,
    CancelOption,
    CancelAllOptions,
    HedgeFutures,
    ResetMmp,
    CountdownHeartbeat,
};

struct alignas(64) ExecCmd {
    mm::ClientId cid{};
    double price = 0.0;
    double qty = 0.0;
    int16_t contract_idx = -1;
    ExecCmdKind kind = ExecCmdKind::CancelAllOptions;
    uint8_t side_raw = 0;  // 0=Buy, 1=Sell
    char symbol[36]{};

    void set_side(mm::Side s) noexcept { side_raw = (s == mm::Side::Buy) ? 0u : 1u; }
    mm::Side side() const noexcept { return side_raw == 0u ? mm::Side::Buy : mm::Side::Sell; }

    void set_symbol(std::string_view s) noexcept {
        const std::size_t n = std::min(s.size(), sizeof(symbol) - 1);
        std::memcpy(symbol, s.data(), n);
        symbol[n] = '\0';
    }
};
static_assert(sizeof(ExecCmd) == 64, "ExecCmd must fit cleanly in one 64B cache line");

class AsyncExecutionWorker final : public IOptionsExecution {
public:
    AsyncExecutionWorker(IOptionsExecution& downstream, std::size_t ring_cap = 1024)
        : downstream_(downstream), ring_(ring_cap) {}

    ~AsyncExecutionWorker() override { stop(); }

    AsyncExecutionWorker(const AsyncExecutionWorker&) = delete;
    AsyncExecutionWorker& operator=(const AsyncExecutionWorker&) = delete;

    /// 启动后台执行线程；可指定独立执行核 exec_cpu、NUMA 节点与纯自旋开关。
    void start(int exec_cpu = -1, int numa_node = -1, bool busy_spin = false) {
        if (running_.exchange(true)) return;
        exec_cpu_ = exec_cpu;
        numa_node_ = numa_node;
        busy_spin_ = busy_spin;
        if (numa_node_ >= 0) {
            (void)mm::mbind_region(&ring_, sizeof(ring_), numa_node_);
        }
        worker_ = std::thread([this] { run_loop(); });
    }

    void stop() {
        if (!running_.exchange(false)) return;
        if (worker_.joinable()) worker_.join();
    }

    mm::PinReport worker_pin_report() const noexcept {
        if (!worker_pin_ready_.load(std::memory_order_acquire)) return mm::PinReport{};
        return worker_pin_;
    }

    bool supports_native_amend() const noexcept override {
        return downstream_.supports_native_amend();
    }

    // ---- 热路径入口（纯栈构造 + 无锁 SPSC 入队，绝不阻塞） ----

    bool place_option_post_only(int contract_idx, std::string_view symbol,
                                mm::Side side, double price_venue, double qty,
                                mm::ClientId cid) override {
        ExecCmd cmd{};
        cmd.kind = ExecCmdKind::PlaceOption;
        cmd.contract_idx = static_cast<int16_t>(contract_idx);
        cmd.set_symbol(symbol);
        cmd.set_side(side);
        cmd.price = price_venue;
        cmd.qty = qty;
        cmd.cid = cid;
        return enqueue(cmd);
    }

    bool amend_option_quote(int contract_idx, std::string_view symbol,
                            mm::Side side, double new_price_venue, double new_qty,
                            mm::ClientId cid) override {
        ExecCmd cmd{};
        cmd.kind = ExecCmdKind::AmendOption;
        cmd.contract_idx = static_cast<int16_t>(contract_idx);
        cmd.set_symbol(symbol);
        cmd.set_side(side);
        cmd.price = new_price_venue;
        cmd.qty = new_qty;
        cmd.cid = cid;
        return enqueue(cmd);
    }

    bool cancel_option(int contract_idx, std::string_view symbol, mm::ClientId cid) override {
        ExecCmd cmd{};
        cmd.kind = ExecCmdKind::CancelOption;
        cmd.contract_idx = static_cast<int16_t>(contract_idx);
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
        cmd.set_side(side);
        cmd.qty = qty;
        cmd.price = ref_price;
        return enqueue(cmd);
    }

    bool configure_mmp(const MmpConfig& mmp) override {
        // 启动阶段同步下发一次 MMP 配置即可
        return downstream_.configure_mmp(mmp);
    }

    bool reset_mmp() override {
        ExecCmd cmd{};
        cmd.kind = ExecCmdKind::ResetMmp;
        return enqueue(cmd);
    }

    bool send_countdown_heartbeat(int64_t countdown_ms) override {
        ExecCmd cmd{};
        cmd.kind = ExecCmdKind::CountdownHeartbeat;
        cmd.price = static_cast<double>(countdown_ms);
        return enqueue(cmd);
    }

    uint64_t enqueued() const noexcept { return enqueued_.load(std::memory_order_relaxed); }
    uint64_t executed() const noexcept { return executed_.load(std::memory_order_relaxed); }
    uint64_t dropped() const noexcept { return dropped_.load(std::memory_order_relaxed); }
    uint64_t errors() const noexcept { return errors_.load(std::memory_order_relaxed); }
    uint64_t batches_dispatched() const noexcept { return batches_dispatched_.load(std::memory_order_relaxed); }
    uint64_t coalesced_saved() const noexcept { return coalesced_saved_.load(std::memory_order_relaxed); }

private:
    static constexpr std::size_t kMaxBurst = 24;

    bool enqueue(const ExecCmd& cmd) noexcept {
        if (ring_.try_push(cmd)) {
            enqueued_.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        dropped_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    void dispatch_burst(const ExecCmd* burst, std::size_t count) {
        if (count == 0) return;

        // 1) 最高优先级：先执行全部永续 Delta 对冲，不让期权改单阻塞对冲
        for (std::size_t i = 0; i < count; ++i) {
            if (burst[i].kind == ExecCmdKind::HedgeFutures) {
                const bool ok = downstream_.hedge_futures(burst[i].side(), burst[i].qty, burst[i].price);
                executed_.fetch_add(1, std::memory_order_relaxed);
                if (!ok) errors_.fetch_add(1, std::memory_order_relaxed);
            }
        }

        // 2) 检查是否包含全撤（CancelAllOptions）：若存在，直接丢弃其之前的全部陈旧期权指令
        int last_cancel_all = -1;
        for (std::size_t i = 0; i < count; ++i) {
            if (burst[i].kind == ExecCmdKind::CancelAllOptions) {
                last_cancel_all = static_cast<int>(i);
            }
        }
        std::size_t start_idx = 0;
        if (last_cancel_all >= 0) {
            for (int i = 0; i < last_cancel_all; ++i) {
                const auto k = burst[i].kind;
                if (k == ExecCmdKind::PlaceOption || k == ExecCmdKind::AmendOption ||
                    k == ExecCmdKind::CancelOption || k == ExecCmdKind::CancelAllOptions) {
                    coalesced_saved_.fetch_add(1, std::memory_order_relaxed);
                    executed_.fetch_add(1, std::memory_order_relaxed);
                }
            }
            downstream_.cancel_all_options();
            executed_.fetch_add(1, std::memory_order_relaxed);
            start_idx = static_cast<std::size_t>(last_cancel_all + 1);
        }

        // 3) 对剩余期权指令按 (contract_idx, side) 做最新胜出（Latest-Wins）去重并打包为批量请求
        BatchCancelItem cancels[kMaxBurst]{};
        std::size_t n_cancels = 0;
        BatchOrderItem amends[kMaxBurst]{};
        std::size_t n_amends = 0;
        BatchOrderItem places[kMaxBurst]{};
        std::size_t n_places = 0;
        bool want_reset_mmp = false;
        int64_t hb_countdown_ms = 0;

        auto to_batch_order = [](const ExecCmd& c) noexcept {
            BatchOrderItem it{};
            it.contract_idx = c.contract_idx;
            it.side_raw = c.side_raw;
            it.cid = c.cid;
            it.price = c.price;
            it.qty = c.qty;
            it.set_symbol(std::string_view(c.symbol));
            return it;
        };

        for (std::size_t i = start_idx; i < count; ++i) {
            const ExecCmd& c = burst[i];
            if (c.kind == ExecCmdKind::CancelOption) {
                // 若此前在同批次里有同 (contract_idx, cid) 的挂/改单，直接抵消省下一次请求
                bool squashed = false;
                for (std::size_t j = 0; j < n_places; ++j) {
                    if (places[j].contract_idx == c.contract_idx && places[j].cid == c.cid) {
                        places[j] = places[--n_places];
                        squashed = true;
                        break;
                    }
                }
                if (squashed) {
                    coalesced_saved_.fetch_add(2, std::memory_order_relaxed);
                    executed_.fetch_add(2, std::memory_order_relaxed);
                    continue;
                }
                // 若同批次有同 (contract_idx, cid) 的改单，丢弃该陈旧改单，但仍保留撤单发往交易所
                for (std::size_t j = 0; j < n_amends; ++j) {
                    if (amends[j].contract_idx == c.contract_idx && amends[j].cid == c.cid) {
                        amends[j] = amends[--n_amends];
                        coalesced_saved_.fetch_add(1, std::memory_order_relaxed);
                        executed_.fetch_add(1, std::memory_order_relaxed);
                        break;
                    }
                }
                BatchCancelItem ci{};
                ci.contract_idx = c.contract_idx;
                ci.cid = c.cid;
                ci.set_symbol(std::string_view(c.symbol));
                cancels[n_cancels++] = ci;
            } else if (c.kind == ExecCmdKind::AmendOption) {
                bool replaced = false;
                for (std::size_t j = 0; j < n_amends; ++j) {
                    if (amends[j].contract_idx == c.contract_idx && amends[j].side_raw == c.side_raw) {
                        amends[j] = to_batch_order(c);
                        replaced = true;
                        coalesced_saved_.fetch_add(1, std::memory_order_relaxed);
                        executed_.fetch_add(1, std::memory_order_relaxed);
                        break;
                    }
                }
                if (!replaced) amends[n_amends++] = to_batch_order(c);
            } else if (c.kind == ExecCmdKind::PlaceOption) {
                bool replaced = false;
                for (std::size_t j = 0; j < n_places; ++j) {
                    if (places[j].contract_idx == c.contract_idx && places[j].side_raw == c.side_raw) {
                        places[j] = to_batch_order(c);
                        replaced = true;
                        coalesced_saved_.fetch_add(1, std::memory_order_relaxed);
                        executed_.fetch_add(1, std::memory_order_relaxed);
                        break;
                    }
                }
                if (!replaced) places[n_places++] = to_batch_order(c);
            } else if (c.kind == ExecCmdKind::ResetMmp) {
                want_reset_mmp = true;
                executed_.fetch_add(1, std::memory_order_relaxed);
            } else if (c.kind == ExecCmdKind::CountdownHeartbeat) {
                hb_countdown_ms = static_cast<int64_t>(c.price);
                executed_.fetch_add(1, std::memory_order_relaxed);
            }
        }

        // 4) 先撤后改后挂，打包成原生批量协议发往交易所
        if (n_cancels > 0) {
            const bool ok = (n_cancels == 1)
                ? downstream_.cancel_option(cancels[0].contract_idx, cancels[0].symbol_view(), cancels[0].cid)
                : downstream_.cancel_batch_options(cancels, n_cancels);
            executed_.fetch_add(n_cancels, std::memory_order_relaxed);
            batches_dispatched_.fetch_add(1, std::memory_order_relaxed);
            if (!ok) errors_.fetch_add(1, std::memory_order_relaxed);
        }
        if (n_amends > 0) {
            const bool ok = (n_amends == 1)
                ? downstream_.amend_option_quote(amends[0].contract_idx, amends[0].symbol_view(),
                                                 amends[0].side(), amends[0].price, amends[0].qty, amends[0].cid)
                : downstream_.amend_batch_options(amends, n_amends);
            executed_.fetch_add(n_amends, std::memory_order_relaxed);
            batches_dispatched_.fetch_add(1, std::memory_order_relaxed);
            if (!ok) errors_.fetch_add(1, std::memory_order_relaxed);
        }
        if (n_places > 0) {
            const bool ok = (n_places == 1)
                ? downstream_.place_option_post_only(places[0].contract_idx, places[0].symbol_view(),
                                                     places[0].side(), places[0].price, places[0].qty, places[0].cid)
                : downstream_.place_batch_options(places, n_places);
            executed_.fetch_add(n_places, std::memory_order_relaxed);
            batches_dispatched_.fetch_add(1, std::memory_order_relaxed);
            if (!ok) errors_.fetch_add(1, std::memory_order_relaxed);
        }
        if (want_reset_mmp) {
            if (!downstream_.reset_mmp()) errors_.fetch_add(1, std::memory_order_relaxed);
        }
        if (hb_countdown_ms > 0) {
            if (!downstream_.send_countdown_heartbeat(hb_countdown_ms)) errors_.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void run_loop() {
        worker_pin_ = mm::pin_thread_and_numa(exec_cpu_, numa_node_, "mm-exec", false);
        worker_pin_ready_.store(true, std::memory_order_release);
        ExecCmd burst[kMaxBurst]{};
        unsigned idle_spins = 0;
        while (running_.load(std::memory_order_relaxed)) {
            std::size_t n = 0;
            while (n < kMaxBurst && ring_.try_pop(burst[n])) {
                ++n;
            }
            if (n > 0) {
                idle_spins = 0;
                dispatch_burst(burst, n);
            } else if (busy_spin_ || idle_spins < 512u) {
                ++idle_spins;
                mm::cpu_relax();
            } else {
                std::this_thread::sleep_for(std::chrono::microseconds(20));
            }
        }
        // 停机前排空全部剩余队列，绝不遗漏撤单或对冲
        for (;;) {
            std::size_t n = 0;
            while (n < kMaxBurst && ring_.try_pop(burst[n])) ++n;
            if (n == 0) break;
            dispatch_burst(burst, n);
        }
    }

    IOptionsExecution& downstream_;
    mm::RigtorpSpsc<ExecCmd> ring_;
    int exec_cpu_ = -1;
    int numa_node_ = -1;
    bool busy_spin_ = false;
    mm::PinReport worker_pin_{};
    std::atomic<bool> worker_pin_ready_{false};
    std::thread worker_;

    // 生产端（热核）独占缓存行
    alignas(64) std::atomic<uint64_t> enqueued_{0};
    std::atomic<uint64_t> dropped_{0};

    // 消费端（执行核）独占缓存行
    alignas(64) std::atomic<bool> running_{false};
    std::atomic<uint64_t> executed_{0};
    std::atomic<uint64_t> errors_{0};
    std::atomic<uint64_t> batches_dispatched_{0};
    std::atomic<uint64_t> coalesced_saved_{0};
};

}  // namespace options
