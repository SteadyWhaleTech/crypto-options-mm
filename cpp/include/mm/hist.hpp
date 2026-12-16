// 用途：提供单调时钟与固定桶延迟直方图，用于观测策略各阶段耗时。
// 按盘口、信号和报价阶段记录样本、最大值与近似分位数，采样时不动态分配内存。

#pragma once

#include <algorithm>
#include <bit>
#include <cstdint>
#include <ctime>

namespace mm {

inline uint64_t mono_ns() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

enum class Stage : int { Book = 0, Signal = 1, Quote = 2, Count = 3 };

/// Fixed log buckets, in nanoseconds. No allocation after construction.
class LatencyHist {
public:
    static constexpr int kBuckets = 48;

    void add(Stage stage, uint64_t ns) {
        const int s = static_cast<int>(stage);
        if (s < 0 || s >= static_cast<int>(Stage::Count)) [[unlikely]] return;
        // Identical buckets, including zero and saturation; maps to CLZ/LZCNT
        // where supported instead of a data-dependent shift/branch loop.
        const int bucket = std::min(static_cast<int>(std::bit_width(ns)), kBuckets - 1);
        ++count_[s][bucket];
        ++n_[s];
        if (ns > max_[s]) max_[s] = ns;
    }

    uint64_t samples(Stage stage) const { return n_[static_cast<int>(stage)]; }
    uint64_t max_ns(Stage stage) const { return max_[static_cast<int>(stage)]; }

    /// Approximate percentile in [0, 100]. Empty samples return 0.
    uint64_t percentile(Stage stage, int pct) const {
        const int s = static_cast<int>(stage);
        if (s < 0 || s >= static_cast<int>(Stage::Count) || n_[s] == 0) return 0;
        const int clamped = std::clamp(pct, 0, 100);
        const uint64_t target = (n_[s] * static_cast<uint64_t>(clamped) + 99) / 100;
        uint64_t seen = 0;
        uint64_t span = 1;
        for (int bucket = 0; bucket < kBuckets; ++bucket) {
            seen += count_[s][bucket];
            if (seen >= target) return span > 1 ? span - 1 : 0;
            span <<= 1;
        }
        return max_[s];
    }

private:
    uint64_t count_[static_cast<int>(Stage::Count)][kBuckets]{};
    uint64_t n_[static_cast<int>(Stage::Count)]{};
    uint64_t max_[static_cast<int>(Stage::Count)]{};
};

}  // namespace mm
