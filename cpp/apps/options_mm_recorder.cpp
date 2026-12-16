// 用途：C++20 真实逐笔盘口录盘器（三路 WS：Binance fapi + Binance eapi ATM链 + OKX BTC-USDT-SWAP）。
// 自动发现 Binance 主网近月 ATM 合约，以 48B 二进制 TickRecord 无损录制，供 options_mm_tick_replay 真实逐笔回放。

#include "mm/cpu_pin.hpp"
#include "mm/hist.hpp"
#include "mm/tls.hpp"
#include "options/okx.hpp"
#include "options/tick_wal.hpp"
#include "options/venues.hpp"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace options;

namespace {
std::atomic<bool> g_stop{false};
void on_sig(int) { g_stop.store(true, std::memory_order_relaxed); }
}  // namespace

int main(int argc, char** argv) {
    std::signal(SIGINT, on_sig);
    std::signal(SIGTERM, on_sig);

    std::string out_path = "data/ticks/binance_okx_live.twal";
    int duration_secs = 0;
    std::size_t max_contracts = 8;
    int pin_cpu = -1;
    int numa_node = -1;
    bool use_mlock = true;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--out") == 0 && i + 1 < argc) out_path = argv[++i];
        else if (std::strcmp(argv[i], "--duration-secs") == 0 && i + 1 < argc) duration_secs = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--pin-cpu") == 0 && i + 1 < argc) pin_cpu = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--numa-node") == 0 && i + 1 < argc) numa_node = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--no-mlock") == 0) use_mlock = false;
        else if (std::strcmp(argv[i], "--max-contracts") == 0 && i + 1 < argc) {
            max_contracts = static_cast<std::size_t>(std::atoi(argv[++i]));
        }
    }
    auto rep = mm::pin_thread_and_numa(pin_cpu, numa_node, "mm-rec", false);
    if (use_mlock) rep.mlock_ok = mm::lock_process_memory();
    std::printf("[recorder] affinity cpu=%d(actual=%d,ok=%d) numa_node=%d(mem_ok=%d) mlock=%d\n",
                pin_cpu, mm::current_cpu_id(), rep.affinity_ok ? 1 : 0,
                rep.numa_node, rep.numa_mem_ok ? 1 : 0, rep.mlock_ok ? 1 : 0);
    std::fflush(stdout);

    BinanceConfig bn{};
    bn.underlying = "BTCUSDT";
    bn.testnet = false;
    bn.dry_run = true;
    BinanceEapiFapiExecution bn_exec(bn);

    double spot_ref = bn_exec.fetch_fapi_mid();
    if (spot_ref <= 0.0) spot_ref = 50'000.0;
    auto specs = bn_exec.fetch_active_chain(spot_ref, max_contracts, 0.01);
    if (specs.empty()) {
        std::fprintf(stderr, "recorder: failed to discover Binance eapi active chain\n");
        return 1;
    }

    TickWalWriter writer;
    const uint64_t start_ns = mm::mono_ns();
    if (!writer.open(out_path, specs, static_cast<int64_t>(start_ns))) {
        std::fprintf(stderr, "recorder: cannot open %s for writing\n", out_path.c_str());
        return 1;
    }

    std::vector<std::string> opt_syms;
    opt_syms.reserve(specs.size());
    for (const auto& sp : specs) opt_syms.emplace_back(sp.symbol_view());

    mm::WsClient ws_fapi, ws_eapi, ws_okx;
    ws_fapi.connect(bn_exec.fapi_ws());
    ws_fapi.send_text(R"({"method":"SUBSCRIBE","params":["btcusdt@bookTicker"],"id":1})");

    ws_eapi.connect(bn_exec.eapi_ws());
    ws_eapi.send_text(bn_exec.eapi_subscribe_payload(opt_syms));

    bool okx_open = false;
    try {
        ws_okx.connect("wss://ws.okx.com:8443/ws/v5/public");
        ws_okx.send_text(R"({"op":"subscribe","args":[{"channel":"bbo-tbt","instId":"BTC-USDT-SWAP"}]})");
        okx_open = true;
    } catch (...) {
        okx_open = false;
    }

    std::printf("[recorder] started out=%s contracts=%zu (first=%s) okx=%d\n",
                out_path.c_str(), specs.size(), opt_syms[0].c_str(), okx_open ? 1 : 0);
    std::fflush(stdout);

    mm::WsClient* socks[3] = {&ws_fapi, &ws_eapi, okx_open ? &ws_okx : nullptr};
    bool ready[3] = {false, false, false};
    uint64_t last_okx_ping = start_ns;
    uint64_t last_flush = start_ns;
    uint64_t last_stat = start_ns;
    uint64_t last_fapi_rx = start_ns;
    uint64_t last_eapi_rx = start_ns;
    uint64_t last_okx_rx = start_ns;
    uint64_t next_fapi_retry = 0;
    uint64_t next_eapi_retry = 0;
    uint64_t next_okx_retry = 0;
    bool fapi_open = true;
    bool eapi_open = true;
    uint64_t n_fapi = 0, n_eapi = 0, n_okx = 0;

    while (!g_stop.load(std::memory_order_relaxed)) {
        const uint64_t now_ns = mm::mono_ns();
        if (duration_secs > 0 && now_ns - start_ns >= static_cast<uint64_t>(duration_secs) * 1'000'000'000ull) {
            break;
        }
        mm::wait_sockets(socks, 3, 500, ready);
        const uint64_t t_ns = mm::mono_ns();
        if (okx_open && t_ns - last_okx_ping >= 25'000'000'000ull) {
            try { ws_okx.send_text("ping"); } catch (...) { okx_open = false; socks[2] = nullptr; next_okx_retry = t_ns + 5'000'000'000ull; }
            last_okx_ping = t_ns;
        }
        // 看门狗 + 退避重连：防止单次重连失败后永久停录
        if ((!fapi_open && t_ns >= next_fapi_retry) || (fapi_open && t_ns - last_fapi_rx >= 30'000'000'000ull)) {
            try {
                ws_fapi.connect(bn_exec.fapi_ws());
                ws_fapi.send_text(R"({"method":"SUBSCRIBE","params":["btcusdt@bookTicker"],"id":1})");
                fapi_open = true; socks[0] = &ws_fapi; last_fapi_rx = t_ns;
            } catch (...) { fapi_open = false; socks[0] = nullptr; next_fapi_retry = t_ns + 5'000'000'000ull; }
        }
        if ((!eapi_open && t_ns >= next_eapi_retry) || (eapi_open && t_ns - last_eapi_rx >= 180'000'000'000ull)) {
            try {
                // 检查合约是否已到期：若距到期不足 5 分钟自动刷新下一活跃合约链
                const int64_t wms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::system_clock::now().time_since_epoch()).count();
                if (!specs.empty() && specs[0].expiry_ms > 0 && specs[0].expiry_ms - wms <= 5LL * 60LL * 1000LL) {
                    const double spot_r = bn_exec.fetch_fapi_mid();
                    const auto fresh = bn_exec.fetch_active_chain(spot_r > 0.0 ? spot_r : 50'000.0, max_contracts, 0.01);
                    if (!fresh.empty()) {
                        specs = fresh;
                        opt_syms.clear();
                        for (const auto& sp : specs) opt_syms.emplace_back(sp.symbol_view());
                    }
                }
                ws_eapi.connect(bn_exec.eapi_ws());
                ws_eapi.send_text(bn_exec.eapi_subscribe_payload(opt_syms));
                eapi_open = true; socks[1] = &ws_eapi; last_eapi_rx = t_ns;
            } catch (...) { eapi_open = false; socks[1] = nullptr; next_eapi_retry = t_ns + 5'000'000'000ull; }
        }
        if ((!okx_open && t_ns >= next_okx_retry) || (okx_open && t_ns - last_okx_rx >= 30'000'000'000ull)) {
            try {
                ws_okx.connect("wss://ws.okx.com:8443/ws/v5/public");
                ws_okx.send_text(R"({"op":"subscribe","args":[{"channel":"bbo-tbt","instId":"BTC-USDT-SWAP"}]})");
                okx_open = true; socks[2] = &ws_okx; last_okx_rx = t_ns;
            } catch (...) { okx_open = false; socks[2] = nullptr; next_okx_retry = t_ns + 5'000'000'000ull; }
        }

        if (fapi_open && ready[0]) {
            for (int burst = 0; burst < 8; ++burst) {
                const auto msg = mm::read_frame_view(ws_fapi, 5);
                if (msg.kind == mm::WsReadKind::Closed) {
                    fapi_open = false; socks[0] = nullptr; next_fapi_retry = t_ns + 2'000'000'000ull;
                    break;
                }
                if (msg.kind == mm::WsReadKind::Timeout) break;
                if (msg.kind == mm::WsReadKind::Message) {
                    last_fapi_rx = mm::mono_ns();
                    std::string_view sym;
                    TickRecord rec{};
                    rec.recv_ns = static_cast<int64_t>(last_fapi_rx);
                    rec.feed = static_cast<uint8_t>(TickFeedKind::LocalPerp);
                    if (fast_parse_eapi_bbo_qty(msg.text, sym, rec.bid, rec.bid_qty, rec.ask, rec.ask_qty)) {
                        writer.write(rec);
                        ++n_fapi;
                    }
                }
                if (!ws_fapi.tls_pending()) break;
            }
        }
        if (eapi_open && ready[1]) {
            for (int burst = 0; burst < 8; ++burst) {
                const auto msg = mm::read_frame_view(ws_eapi, 5);
                if (msg.kind == mm::WsReadKind::Closed) {
                    eapi_open = false; socks[1] = nullptr; next_eapi_retry = t_ns + 2'000'000'000ull;
                    break;
                }
                if (msg.kind == mm::WsReadKind::Timeout) break;
                if (msg.kind == mm::WsReadKind::Message) {
                    last_eapi_rx = mm::mono_ns();
                    std::string_view sym;
                    TickRecord rec{};
                    rec.recv_ns = static_cast<int64_t>(last_eapi_rx);
                    rec.feed = static_cast<uint8_t>(TickFeedKind::OptionBbo);
                    if (fast_parse_eapi_bbo_qty(msg.text, sym, rec.bid, rec.bid_qty, rec.ask, rec.ask_qty)) {
                        for (std::size_t k = 0; k < specs.size(); ++k) {
                            if (specs[k].symbol_view() == sym) {
                                rec.contract_idx = static_cast<uint8_t>(k);
                                writer.write(rec);
                                ++n_eapi;
                                break;
                            }
                        }
                    }
                }
                if (!ws_eapi.tls_pending()) break;
            }
        }
        if (okx_open && ready[2]) {
            for (int burst = 0; burst < 8; ++burst) {
                const auto msg = mm::read_frame_view(ws_okx, 5);
                if (msg.kind == mm::WsReadKind::Closed) {
                    okx_open = false; socks[2] = nullptr; next_okx_retry = t_ns + 2'000'000'000ull;
                    break;
                }
                if (msg.kind == mm::WsReadKind::Timeout) break;
                if (msg.kind == mm::WsReadKind::Message) {
                    last_okx_rx = mm::mono_ns();
                    std::string_view inst;
                    TickRecord rec{};
                    rec.recv_ns = static_cast<int64_t>(last_okx_rx);
                    rec.feed = static_cast<uint8_t>(TickFeedKind::RefPerp);
                    rec.bid_qty = 1.0;
                    rec.ask_qty = 1.0;
                    if (fast_parse_okx_bbo(msg.text, inst, rec.bid, rec.ask)) {
                        writer.write(rec);
                        ++n_okx;
                    }
                }
                if (!ws_okx.tls_pending()) break;
            }
        }
        if (t_ns - last_flush >= 5'000'000'000ull) {
            writer.flush();
            last_flush = t_ns;
        }
        if (t_ns - last_stat >= 30'000'000'000ull) {
            writer.flush();
            std::printf("[recorder] total=%llu (fapi=%llu eapi=%llu okx=%llu)\n",
                        static_cast<unsigned long long>(writer.count()),
                        static_cast<unsigned long long>(n_fapi),
                        static_cast<unsigned long long>(n_eapi),
                        static_cast<unsigned long long>(n_okx));
            std::fflush(stdout);
            last_stat = t_ns;
        }
    }

    writer.close();
    ws_fapi.close();
    ws_eapi.close();
    if (okx_open) ws_okx.close();
    std::printf("[recorder] stopped total=%llu (fapi=%llu eapi=%llu okx=%llu)\n",
                static_cast<unsigned long long>(writer.count()),
                static_cast<unsigned long long>(n_fapi),
                static_cast<unsigned long long>(n_eapi),
                static_cast<unsigned long long>(n_okx));
    return 0;
}
