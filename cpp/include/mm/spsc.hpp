// 用途：封装 rigtorp 单生产者单消费者队列，供跨线程消息传递和压测使用。
// 构造时分配固定容量存储，提供非阻塞入队与出队操作，队列满时立即返回失败。

#pragma once

// Primary SPSC: rigtorp::SPSCQueue.
// Header-only, storage allocated once in the constructor, fixed capacity.
// The hot path is try_push / try_emplace and returns false when the ring is full.

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winterference-size"
#endif
#include <rigtorp/SPSCQueue.h>
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

#include <cstddef>
#include <utility>

namespace mm {

template <typename T>
class RigtorpSpsc {
public:
    explicit RigtorpSpsc(std::size_t capacity) : queue_(capacity) {}

    bool try_push(const T& value) { return queue_.try_push(value); }
    bool try_push(T&& value) { return queue_.try_emplace(std::move(value)); }

    template <typename... Args>
    bool try_emplace(Args&&... args) {
        return queue_.try_emplace(std::forward<Args>(args)...);
    }

    bool try_pop(T& out) {
        T* slot = queue_.front();
        if (slot == nullptr) return false;
        out = std::move(*slot);
        queue_.pop();
        return true;
    }

    std::size_t size() const { return queue_.size(); }
    std::size_t capacity() const { return queue_.capacity(); }

private:
    rigtorp::SPSCQueue<T> queue_;
};

}  // namespace mm
