// 用途：零堆分配二进制逐笔盘口录盘格式（Tick WAL），供 options_mm_recorder 录盘与 options_mm_tick_replay 回放。
// 每笔 TickRecord 仅 48 字节定长 POD，单核可无压力录制 >100k ticks/s 并直接按真实时序回放。

#pragma once

#include "options/book.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace options {

constexpr uint32_t kTickWalMagic = 0x5457414Cu;  // "TWAL"
constexpr uint32_t kTickWalVersion = 1;

enum class TickFeedKind : uint8_t {
    LocalPerp = 0,   // Binance fapi BTCUSDT
    OptionBbo = 1,   // Binance eapi 期权链合约
    RefPerp   = 2,   // OKX BTC-USDT-SWAP（跨所领先参考流）
};

struct TickWalHeader {
    uint32_t magic = kTickWalMagic;
    uint32_t version = kTickWalVersion;
    uint32_t num_contracts = 0;
    uint32_t reserved = 0;
    int64_t created_ns = 0;
};

struct TickContractMeta {
    char symbol[40]{};
    double strike = 0.0;
    double tau = 0.0;
    double tick = 5.0;
    double step = 0.01;
    double contract_size = 1.0;
    uint8_t kind = 0;  // 0=Call, 1=Put
    uint8_t pad[7]{};
};

struct TickRecord {
    int64_t recv_ns = 0;
    uint8_t feed = 0;
    uint8_t contract_idx = 0;
    uint8_t pad[6]{};
    double bid = 0.0;
    double bid_qty = 0.0;
    double ask = 0.0;
    double ask_qty = 0.0;
};

static_assert(sizeof(TickRecord) == 48, "TickRecord must be compact 48-byte POD");

class TickWalWriter {
public:
    ~TickWalWriter() { close(); }

    bool open(const std::string& path, const std::vector<InstrumentSpec>& specs, int64_t created_ns) {
        close();
        fp_ = std::fopen(path.c_str(), "wb");
        if (!fp_) return false;
        count_ = 0;
        TickWalHeader hdr{};
        hdr.num_contracts = static_cast<uint32_t>(specs.size());
        hdr.created_ns = created_ns;
        if (std::fwrite(&hdr, sizeof(hdr), 1, fp_) != 1) { close(); return false; }
        for (const auto& sp : specs) {
            TickContractMeta m{};
            std::memcpy(m.symbol, sp.symbol, sizeof(m.symbol));
            m.symbol[sizeof(m.symbol) - 1] = '\0';
            m.strike = sp.strike;
            m.tau = sp.tau;
            m.tick = sp.tick;
            m.step = sp.step;
            m.contract_size = sp.contract_size;
            m.kind = (sp.kind == OptionKind::Put) ? 1 : 0;
            if (std::fwrite(&m, sizeof(m), 1, fp_) != 1) { close(); return false; }
        }
        std::fflush(fp_);
        return true;
    }

    void write(const TickRecord& rec) noexcept {
        if (!fp_) return;
        (void)std::fwrite(&rec, sizeof(rec), 1, fp_);
        if ((++count_ & 1023u) == 0u) std::fflush(fp_);
    }

    void flush() noexcept {
        if (fp_) std::fflush(fp_);
    }

    void close() noexcept {
        if (fp_) {
            std::fflush(fp_);
            std::fclose(fp_);
            fp_ = nullptr;
        }
    }

    uint64_t count() const noexcept { return count_; }

private:
    std::FILE* fp_ = nullptr;
    uint64_t count_ = 0;
};

inline bool load_tick_wal(const std::string& path,
                          std::vector<InstrumentSpec>& specs_out,
                          std::vector<TickRecord>& recs_out) {
    std::FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) return false;
    TickWalHeader hdr{};
    if (std::fread(&hdr, sizeof(hdr), 1, fp) != 1 || hdr.magic != kTickWalMagic ||
        hdr.version != kTickWalVersion || hdr.num_contracts > 256u) {
        std::fclose(fp);
        return false;
    }
    specs_out.clear();
    specs_out.reserve(hdr.num_contracts);
    for (uint32_t i = 0; i < hdr.num_contracts; ++i) {
        TickContractMeta m{};
        if (std::fread(&m, sizeof(m), 1, fp) != 1) { std::fclose(fp); return false; }
        InstrumentSpec sp{};
        std::memcpy(sp.symbol, m.symbol, sizeof(sp.symbol));
        sp.symbol[sizeof(sp.symbol) - 1] = '\0';
        sp.strike = m.strike;
        sp.tau = m.tau;
        sp.tick = m.tick > 0.0 ? m.tick : 5.0;
        sp.step = m.step > 0.0 ? m.step : 0.01;
        sp.contract_size = m.contract_size > 0.0 ? m.contract_size : 1.0;
        sp.kind = (m.kind == 1) ? OptionKind::Put : OptionKind::Call;
        sp.lot = std::max(0.01, sp.step);
        specs_out.push_back(sp);
    }
    recs_out.clear();
    TickRecord rec{};
    while (std::fread(&rec, sizeof(rec), 1, fp) == 1) {
        recs_out.push_back(rec);
    }
    std::fclose(fp);
    return true;
}

}  // namespace options
