// 用途：生产级低延迟 CPU 绑核、Linux NUMA 拓扑发现与严格内存绑定（SYS_set_mempolicy / SYS_mbind）、
// 内存锁页（mlockall + glibc mallopt 禁 mmap/trim）、栈预热（prefault）与实时调度（SCHED_FIFO）。
// 零外部 libnuma-dev 依赖：直接通过 Linux sysfs 与内核 syscall 工作，兼容单节点云机与多路裸金属服务器。

#pragma once

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#if defined(__linux__)
#include <malloc.h>
#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#include <mach/thread_policy.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <unistd.h>
#endif

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

namespace mm {

/// Low-overhead spin-wait hint inside busy-spin SPSC loops.
inline void cpu_relax() noexcept {
#if defined(__x86_64__) || defined(_M_X64)
    _mm_pause();
#elif defined(__aarch64__) || defined(_M_ARM64)
    asm volatile("yield" ::: "memory");
#endif
}

struct NumaTopology {
    int num_cpus = 1;
    int num_nodes = 1;
    std::array<int, 256> cpu_to_node{};

    NumaTopology() { cpu_to_node.fill(0); }

    int node_of_cpu(int cpu) const noexcept {
        if (cpu < 0 || cpu >= 256) return 0;
        return cpu_to_node[static_cast<std::size_t>(cpu)];
    }

    /// 在同一 NUMA 节点内挑选一个不同于 hot_cpu 的独立物理核给异步执行线程，避免跨节点内存访问与核抢占。
    int pick_sibling_cpu(int hot_cpu) const noexcept {
        if (num_cpus <= 1) return hot_cpu;
        const int target_node = node_of_cpu(hot_cpu);
        for (int offset = 1; offset < num_cpus; ++offset) {
            const int cand = (hot_cpu + offset) % num_cpus;
            if (cand != hot_cpu && node_of_cpu(cand) == target_node) {
                return cand;
            }
        }
        return (hot_cpu + 1) % num_cpus;
    }
};

struct PinReport {
    int cpu = -1;
    int numa_node = 0;
    bool affinity_ok = false;
    bool numa_mem_ok = false;
    bool mlock_ok = false;
    bool rt_fifo_ok = false;
};

namespace detail {

inline void parse_cpulist(const std::string& text, std::vector<int>& out) {
    std::size_t pos = 0;
    while (pos < text.size()) {
        while (pos < text.size() && (text[pos] == ',' || text[pos] == ' ' || text[pos] == '\n' || text[pos] == '\r')) {
            ++pos;
        }
        if (pos >= text.size()) break;
        std::size_t end = text.find(',', pos);
        if (end == std::string::npos) end = text.size();
        const std::string tok = text.substr(pos, end - pos);
        const std::size_t dash = tok.find('-');
        if (dash == std::string::npos) {
            const int v = std::atoi(tok.c_str());
            if (v >= 0 && v < 256) out.push_back(v);
        } else {
            const int lo = std::atoi(tok.substr(0, dash).c_str());
            const int hi = std::atoi(tok.substr(dash + 1).c_str());
            for (int c = lo; c <= hi && c < 256; ++c) {
                if (c >= 0) out.push_back(c);
            }
        }
        pos = end + 1;
    }
}

#if defined(__linux__)
// Linux kernel mempolicy constants (linux/mempolicy.h) — zero libnuma-dev dependency
constexpr int kMpolBind = 2;
constexpr int kMpolPreferred = 1;
constexpr unsigned kMpolMfMove = 1u << 1;  // MPOL_MF_MOVE: migrate existing pages to target NUMA node
#endif

}  // namespace detail

/// 读取系统 CPU 与 NUMA 节点拓扑（Linux 读 /sys/devices/system/node/node*/cpulist；macOS 单 NUMA）。
inline NumaTopology detect_numa_topology() {
    NumaTopology topo{};
#if defined(__linux__)
    const long nproc = ::sysconf(_SC_NPROCESSORS_ONLN);
    topo.num_cpus = nproc > 0 ? static_cast<int>(std::min<long>(nproc, 256)) : 1;
    int max_node_found = -1;
    for (int node = 0; node < 64; ++node) {
        char path[96];
        std::snprintf(path, sizeof(path), "/sys/devices/system/node/node%d/cpulist", node);
        std::ifstream f(path);
        if (!f.is_open()) {
            if (node == 0) break;
            continue;
        }
        std::string line;
        std::getline(f, line);
        std::vector<int> cpus;
        detail::parse_cpulist(line, cpus);
        if (!cpus.empty()) {
            max_node_found = node;
            for (int c : cpus) {
                if (c >= 0 && c < 256) topo.cpu_to_node[static_cast<std::size_t>(c)] = node;
            }
        }
    }
    topo.num_nodes = max_node_found >= 0 ? (max_node_found + 1) : 1;
#elif defined(__APPLE__)
    int ncpu = 1;
    std::size_t len = sizeof(ncpu);
    if (::sysctlbyname("hw.ncpu", &ncpu, &len, nullptr, 0) == 0 && ncpu > 0) {
        topo.num_cpus = std::min(ncpu, 256);
    }
    topo.num_nodes = 1;
#endif
    return topo;
}

/// 将当前线程后续分配的所有内存严格绑定到指定 NUMA 节点（Linux SYS_set_mempolicy MPOL_BIND）。
inline bool bind_numa_memory(int node) noexcept {
    if (node < 0 || node >= 64) return false;
#if defined(__linux__) && defined(SYS_set_mempolicy)
    unsigned long mask = 1UL << static_cast<unsigned>(node);
    const unsigned long maxnode = 65UL;  // bitmask width + 1 per kernel ABI
    if (::syscall(SYS_set_mempolicy, detail::kMpolBind, &mask, maxnode) == 0) {
        return true;
    }
    // 部分受限容器禁止 MPOL_BIND 时自动退化为 MPOL_PREFERRED（仍优先分配在本节点）
    return ::syscall(SYS_set_mempolicy, detail::kMpolPreferred, &mask, maxnode) == 0;
#else
    (void)node;
    return false;
#endif
}

/// 将已分配的内存区间（如 SPSC 队列、ChainBook、Engine）绑定并迁移到目标 NUMA 节点（Linux SYS_mbind）。
inline bool mbind_region(void* addr, std::size_t len, int node) noexcept {
    if (!addr || len == 0 || node < 0 || node >= 64) return false;
#if defined(__linux__) && defined(SYS_mbind)
    const std::size_t page = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
    const uintptr_t p = reinterpret_cast<uintptr_t>(addr);
    const uintptr_t aligned = p & ~(static_cast<uintptr_t>(page) - 1u);
    const std::size_t aligned_len = ((p + len - aligned) + page - 1u) & ~(page - 1u);
    unsigned long mask = 1UL << static_cast<unsigned>(node);
    const unsigned long maxnode = 65UL;
    if (::syscall(SYS_mbind, reinterpret_cast<void*>(aligned), aligned_len,
                  detail::kMpolBind, &mask, maxnode, detail::kMpolMfMove) == 0) {
        return true;
    }
    return ::syscall(SYS_mbind, reinterpret_cast<void*>(aligned), aligned_len,
                     detail::kMpolPreferred, &mask, maxnode, 0u) == 0;
#else
    (void)addr;
    (void)len;
    (void)node;
    return false;
#endif
}

/// Pin the calling thread to a specific core (Linux) or performance-core affinity group (macOS).
inline bool pin_current_thread(int cpu) noexcept {
    if (cpu < 0) return false;
#if defined(__linux__)
    if (cpu >= CPU_SETSIZE) return false;
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    return ::pthread_setaffinity_np(::pthread_self(), sizeof(set), &set) == 0;
#elif defined(__APPLE__)
    const bool qos_ok = ::pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0) == 0;
    thread_affinity_policy_data_t policy{cpu + 1};
    const mach_port_t self_port = ::mach_thread_self();
    const kern_return_t kr = ::thread_policy_set(
        self_port, THREAD_AFFINITY_POLICY,
        reinterpret_cast<thread_policy_t>(&policy), THREAD_AFFINITY_POLICY_COUNT);
    (void)::mach_port_deallocate(::mach_task_self(), self_port);
    return qos_ok || kr == KERN_SUCCESS;
#else
    return false;
#endif
}

/// 设置线程可读名（ps -L / htop 可直接区分 mm-hot / mm-exec / mm-rec）。
inline void set_thread_name(const char* name) noexcept {
    if (!name || !*name) return;
#if defined(__linux__)
    char buf[16]{};
    std::strncpy(buf, name, 15);
    (void)::pthread_setname_np(::pthread_self(), buf);
#elif defined(__APPLE__)
    (void)::pthread_setname_np(name);
#endif
}

/// 尝试将当前线程设为实时调度 SCHED_FIFO（需要 CAP_SYS_NICE/root，无权限时静默退化）。
inline bool try_enable_realtime_fifo(int priority = 50) noexcept {
#if defined(__linux__)
    struct sched_param sp{};
    const int lo = ::sched_get_priority_min(SCHED_FIFO);
    const int hi = ::sched_get_priority_max(SCHED_FIFO);
    sp.sched_priority = std::clamp(priority, lo, hi);
    return ::pthread_setschedparam(::pthread_self(), SCHED_FIFO, &sp) == 0;
#else
    (void)priority;
    return false;
#endif
}

/// 预热当前线程栈页，避免热循环首次压栈触发 minor page fault。
inline void prefault_stack(std::size_t bytes = 64 * 1024) noexcept {
    if (bytes == 0) return;
    volatile uint8_t buf[64 * 1024];
    const std::size_t n = std::min(bytes, sizeof(buf));
    for (std::size_t i = 0; i < n; i += 4096) {
        buf[i] = 0;
    }
    buf[n - 1] = 0;
}

/// 锁页（mlockall）+ 禁止 glibc malloc 动态 mmap/munmap/trim 抖动（经典低延迟加固）。
inline bool lock_process_memory() noexcept {
#if defined(__linux__)
    (void)::mallopt(M_MMAP_MAX, 0);
    (void)::mallopt(M_TRIM_THRESHOLD, -1);
    return ::mlockall(MCL_CURRENT | MCL_FUTURE) == 0;
#elif defined(__APPLE__)
    return ::mlockall(MCL_CURRENT | MCL_FUTURE) == 0;
#else
    return false;
#endif
}

/// 一站式完成线程绑核 + NUMA 本地内存策略绑定 + 栈预热 + 线程命名 + 可选实时调度。
inline PinReport pin_thread_and_numa(int cpu, int numa_node = -1,
                                     const char* thread_name = nullptr,
                                     bool try_rt_fifo = false) noexcept {
    PinReport rep{};
    rep.cpu = cpu;
    if (thread_name) set_thread_name(thread_name);
    if (cpu >= 0) {
        rep.affinity_ok = pin_current_thread(cpu);
    }
    if (numa_node < 0 && cpu >= 0) {
        const auto topo = detect_numa_topology();
        numa_node = topo.node_of_cpu(cpu);
    }
    rep.numa_node = std::max(0, numa_node);
    rep.numa_mem_ok = bind_numa_memory(rep.numa_node);
    if (try_rt_fifo) {
        rep.rt_fifo_ok = try_enable_realtime_fifo(50);
    }
    prefault_stack(64 * 1024);
    return rep;
}

/// 查询当前线程实际运行的逻辑核号（用于验证绑核生效）。
inline int current_cpu_id() noexcept {
#if defined(__linux__)
    return ::sched_getcpu();
#else
    return -1;
#endif
}

}  // namespace mm
