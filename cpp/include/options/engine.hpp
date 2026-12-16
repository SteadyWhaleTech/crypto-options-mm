// 用途：C++20 低延迟期权做市热路径引擎（复用 CEX_MarketMaking 的 mm::RiskGate 与 mm::Oms）。
// 支持：
// 1. 标的跳动触发 cancel-on-move（微秒级防毒流扫单）；
// 2. 整条链聚合希腊字母账簿 + 影子 Delta + 均值-方差永续对冲；
// 3. 零堆分配报单/撤单/对冲动作派发至任意 IOptionsExecution（Binance eapi+fapi / Bitget mix / Paper）。

#pragma once

#include "mm/fixed.hpp"
#include "mm/risk.hpp"
#include "options/book.hpp"
#include "options/bucket_risk.hpp"
#include "options/microprice.hpp"
#include "options/mm_protocol.hpp"
#include "options/queue_sim.hpp"
#include "options/shadow_hedge.hpp"
#include "options/svi_surface.hpp"

#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace options {

struct EngineConfig {
    Settlement settlement = Settlement::Linear;
    QuoteEngine quoter{};
    SpotVolModel spot_vol{};
    RiskModel risk_model{};
    MicroConfig micro_cfg{};
    BucketLimits bucket_limits{};
    double hedge_band = 0.05;
    double r = 0.0;
    double fee_bps = 2.0;
    double opt_maker_index_bps = 0.0;  // !=0 时按 Binance/OKX 真实标的指数口径计费（封顶 10% 权利金，负值=MM 返佣）
    double fut_taker_cost_bps = 0.0;   // 永续对冲 taker 费 + 滑点（bps）
    double cancel_on_move_bps = 8.0;   // 标的瞬间跳动超过该 bps 时先撤全链挂单（0 关闭）
    // 约束优化与资金效率定价参数（对应 r_t^net 闲资收益、融资成本与 sum(w_i)<=L_max）
    double account_equity_usd = 100'000.0;
    double r_idle_ann = 0.045;         // 闲置资金年化收益率（如 4.5%）
    double r_margin_ann = 0.10;        // 融资年化利率（如 10%）
    double max_leverage = 1.50;        // sum(w_i) <= L_max 硬杠杆上限（0 关闭）
    bool require_live_option_bbo = false;  // 实盘/仿真设为 true：未收到真实期权盘口前绝不用 fallback IV 裸挂单
    bool post_only_bbo_clamp = true;       // 保证 post-only 买单 < live ask 且卖单 > live bid，杜绝冷启动穿价被扫
    bool use_svi_surface = false;          // 开启全链 Gatheral SVI 无套利波动率曲面拟合
    double svi_blend_weight = 0.50;        // SVI 曲面 IV 与单合约反推 IV 的融合权重
    bool use_bucket_risk = false;          // 开启期限分桶 Gamma/Vega 硬风控与被动对冲偏移
    bool use_amend_protocol = true;        // 优先走原生改单 / 批量合并改单协议
    double min_quote_tau = 15.0 / (365.0 * 24.0 * 60.0);  // 距到期不足 15 分钟停止挂新单（规避 Pin Risk）
    QueueSimConfig queue_sim{};            // 真实 CLOB 排队位置 + 深度耗尽 + 撤单竞态延迟仿真
    MmpConfig mmp{};                       // 交易所端 MMP 做市商保护与断线倒计时全撤
    bool paper_matching = true;
};

struct IOptionsExecution {
    virtual ~IOptionsExecution() = default;
    virtual bool supports_native_amend() const noexcept { return false; }
    virtual bool place_option_post_only(int contract_idx, std::string_view symbol,
                                        mm::Side side, double price_venue, double qty,
                                        mm::ClientId cid) = 0;
    virtual bool cancel_option(int contract_idx, std::string_view symbol, mm::ClientId cid) = 0;
    virtual void cancel_all_options() = 0;
    virtual bool hedge_futures(mm::Side side, double qty, double ref_price) = 0;

    // ---- 机构 MM 扩展协议（默认退化到单笔接口，Binance/OKX 覆写为原生批量与 MMP） ----
    virtual bool amend_option_quote(int contract_idx, std::string_view symbol,
                                    mm::Side side, double new_price_venue, double new_qty,
                                    mm::ClientId cid) {
        (void)cancel_option(contract_idx, symbol, cid);
        return place_option_post_only(contract_idx, symbol, side, new_price_venue, new_qty, cid);
    }
    virtual bool place_batch_options(const BatchOrderItem* items, std::size_t n) {
        bool ok = true;
        for (std::size_t i = 0; i < n; ++i) {
            ok = place_option_post_only(items[i].contract_idx, items[i].symbol_view(),
                                        items[i].side(), items[i].price, items[i].qty, items[i].cid) && ok;
        }
        return ok;
    }
    virtual bool amend_batch_options(const BatchOrderItem* items, std::size_t n) {
        bool ok = true;
        for (std::size_t i = 0; i < n; ++i) {
            ok = amend_option_quote(items[i].contract_idx, items[i].symbol_view(),
                                    items[i].side(), items[i].price, items[i].qty, items[i].cid) && ok;
        }
        return ok;
    }
    virtual bool cancel_batch_options(const BatchCancelItem* items, std::size_t n) {
        bool ok = true;
        for (std::size_t i = 0; i < n; ++i) {
            ok = cancel_option(items[i].contract_idx, items[i].symbol_view(), items[i].cid) && ok;
        }
        return ok;
    }
    virtual bool configure_mmp(const MmpConfig&) { return true; }
    virtual bool reset_mmp() { return true; }
    virtual bool send_countdown_heartbeat(int64_t) { return true; }
};

inline mm::Px to_px(double v) noexcept {
    return mm::Px{mm::f64_to_fixed(v)};
}

inline mm::Qty to_qty(double v) noexcept {
    return mm::Qty{mm::f64_to_fixed(v)};
}

inline double round_tick_passive(double px, double tick, mm::Side side) noexcept {
    if (tick <= 0.0 || px <= 0.0 || !std::isfinite(px)) return 0.0;
    const double steps = px / tick;
    const double q = (side == mm::Side::Buy) ? std::floor(steps + 1e-12) : std::ceil(steps - 1e-12);
    return std::max(0.0, q * tick);
}

inline double round_step_down(double qty, double step) noexcept {
    if (step <= 0.0 || qty <= 0.0 || !std::isfinite(qty)) return 0.0;
    return std::floor(qty / step + 1e-12) * step;
}

template <std::size_t kMaxContracts = 64>
class OptionsMmEngine {
public:
    OptionsMmEngine(EngineConfig cfg, mm::RiskLimits limits, IOptionsExecution& exec)
        : cfg_(cfg), book_(cfg.settlement), risk_(limits),
          micro_(cfg.micro_cfg), bucket_risk_(cfg.bucket_limits), exec_(exec) {
        if (cfg_.paper_matching) {
            next_cid_ = 1ULL;
        } else {
            const uint64_t ms = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::system_clock::now().time_since_epoch()).count());
            next_cid_ = (ms << 16) | 1ULL;
        }
    }

    ChainBook<kMaxContracts>& book() noexcept { return book_; }
    const ChainBook<kMaxContracts>& book() const noexcept { return book_; }
    mm::RiskGate& risk() noexcept { return risk_; }
    const PortfolioGreeks& portfolio() const noexcept { return portfolio_; }
    const SviParams& svi_surface() const noexcept { return svi_; }
    const MicroState& micro_state() const noexcept { return micro_.state(); }
    const BucketRiskEngine& bucket_risk() const noexcept { return bucket_risk_; }
    double futures_pos() const noexcept { return futures_pos_; }
    double cash_usd() const noexcept { return cash_usd_; }
    double fees_usd() const noexcept { return fees_usd_; }
    double carry_usd() const noexcept { return carry_usd_; }
    double current_leverage() const noexcept { return last_leverage_; }
    bool halted() const noexcept { return halted_; }
    uint64_t fills_count() const noexcept { return fills_count_; }
    uint64_t cancel_on_move_count() const noexcept { return cancel_on_move_count_; }
    uint64_t predictive_cancel_count() const noexcept { return predictive_cancel_count_; }
    uint64_t amend_count() const noexcept { return amend_count_; }
    const QueueSimStats& queue_stats() const noexcept { return queue_stats_; }

    void set_futures_pos(double pos, double ref_mid = 0.0) noexcept {
        futures_pos_ = pos;
        if (ref_mid > 0.0) prev_hedge_mid_ = ref_mid;
    }

    /// 实盘启动持仓对账锚定：用当前初始期权市值与永续现价把会话 PnL 基线归零，防止重启带仓误触发 max_loss。
    void anchor_startup_positions(double spot_ref) noexcept {
        if (spot_ref <= 0.0) return;
        book_.update_all(spot_ref, cfg_.r, /*recompute_iv=*/false);
        portfolio_ = book_.aggregate();
        cash_usd_ = -portfolio_.option_mv_usd;
        prev_hedge_mid_ = spot_ref;
    }

    /// 实时衰减全链到期时间 tau（毫秒 UTC 时间戳），到期合约自动按内在价值现金交割并停止报价。
    void update_wall_clock_ms(int64_t wall_now_ms, int64_t now_ns) noexcept {
        if (wall_now_ms <= 0) return;
        book_.update_tau_from_wall_ms(wall_now_ms);
        const double f = underlying_.valid() ? underlying_.mid() : 0.0;
        bool settled_any = false;
        for (std::size_t i = 0; i < book_.size(); ++i) {
            ContractSlot& c = book_.slot(i);
            if (!c.active || c.spec.expiry_ms <= 0) continue;
            if (c.spec.tau <= cfg_.min_quote_tau && c.oms.open_count() > 0) {
                cancel_contract_working(i, now_ns);
            }
            if (wall_now_ms >= c.spec.expiry_ms) {
                if (c.position != 0.0 && f > 0.0) {
                    const double intr = (c.spec.kind == OptionKind::Call)
                        ? std::max(f - c.spec.strike, 0.0)
                        : std::max(c.spec.strike - f, 0.0);
                    cash_usd_ += c.position * c.spec.contract_size * intr;
                    c.position = 0.0;
                    settled_any = true;
                }
                c.active = false;
            }
        }
        if (settled_any && f > 0.0) {
            portfolio_ = book_.aggregate();
            if (cfg_.use_bucket_risk) bucket_risk_.recompute(book_);
            run_hedge(f, /*risk_only=*/halted_);
        }
    }

    /// 到期换月滚动：先撤全链、按当前现货内在价值结算到期仓位、切换新合约链并重置 SVI 曲面。
    void roll_chain(const std::vector<InstrumentSpec>& new_specs, double spot_ref, int64_t now_ns) noexcept {
        cancel_all_working(now_ns);
        exec_.cancel_all_options();
        const double f = spot_ref > 0.0 ? spot_ref : (underlying_.valid() ? underlying_.mid() : 0.0);
        for (std::size_t i = 0; i < book_.size(); ++i) {
            ContractSlot& c = book_.slot(i);
            if (c.position != 0.0 && f > 0.0) {
                const double val = (c.spec.tau <= 0.0)
                    ? ((c.spec.kind == OptionKind::Call) ? std::max(f - c.spec.strike, 0.0)
                                                         : std::max(c.spec.strike - f, 0.0))
                    : c.mark_usd;
                cash_usd_ += c.position * c.spec.contract_size * val;
                c.position = 0.0;
            }
        }
        book_.clear();
        for (const auto& sp : new_specs) {
            book_.add_contract(sp);
        }
        svi_ = SviParams{};
        svi_tick_counter_ = 0;
        portfolio_ = book_.aggregate();
        if (cfg_.use_bucket_risk) bucket_risk_.recompute(book_);
        if (f > 0.0) run_hedge(f, /*risk_only=*/halted_);
    }

    /// 标的（永续）BBO 到达（无盘口量兼容入口）。
    void on_underlying_bbo(double bid, double ask, int64_t now_ns) noexcept {
        on_underlying_bbo_qty(bid, 1.0, ask, 1.0, now_ns);
    }

    /// 标的（永续）BBO + 盘口量到达：驱动微价/OFI、cancel-on-move、全链重算与组合对冲。
    void on_underlying_bbo_qty(double bid, double bid_qty, double ask, double ask_qty, int64_t now_ns) noexcept {
        if (bid <= 0.0 || ask < bid) return;
        const double prev_mid = underlying_.valid() ? underlying_.mid() : 0.0;
        underlying_ = Bbo{bid, ask, now_ns};
        const MicroState ms = micro_.on_local_bbo(bid, bid_qty, ask, ask_qty, now_ns);
        const double f = ms.fair_forward > 0.0 ? ms.fair_forward : underlying_.mid();
        accrue_carry(f, now_ns);

        // 1) Cancel-on-move：标的瞬间跳动或跨所毒流警报触发全链撤单
        if (!halted_ && prev_mid > 0.0) {
            const double move_bps = std::fabs(underlying_.mid() - prev_mid) / prev_mid * 10'000.0;
            if (cfg_.cancel_on_move_bps > 0.0 && move_bps >= cfg_.cancel_on_move_bps) {
                cancel_all_working(now_ns);
                ++cancel_on_move_count_;
            } else if (ms.toxic_alert) {
                cancel_all_working(now_ns);
                ++predictive_cancel_count_;
            }
        }

        // 2) 用有效远期 f 重算全链 Greeks（单次 log(f)）并聚合组合与分桶账簿
        const double log_f = std::log(f);
        for (std::size_t i = 0; i < book_.size(); ++i) {
            book_.update_contract_fast(i, f, log_f, cfg_.r, /*recompute_iv=*/false, false);
        }
        portfolio_ = book_.aggregate();
        if (cfg_.use_bucket_risk) bucket_risk_.recompute(book_);

        if (!halted_) {
            refresh_quotes(f, log_f, now_ns);
            run_hedge(underlying_.mid(), false);
        } else if (portfolio_.gross_contracts > 0.0 || std::fabs(futures_pos_) > 1e-9) {
            // 关键风控：即使停止期权报价（halted_），仍必须持续对现有持仓做纯风险最小化 Delta 对冲！
            run_hedge(underlying_.mid(), true);
        }
        check_risk_and_mtm(underlying_.mid(), now_ns);
    }

    /// 外部领先所（如 OKX SWAP）BBO 到达：仅在触发跨所毒流警报时立刻预测性全撤。
    void on_ref_underlying_bbo(double bid, double ask, int64_t now_ns) noexcept {
        if (bid <= 0.0 || ask < bid) return;
        const MicroState ms = micro_.on_ref_bbo(bid, ask, now_ns);
        if (!halted_ && ms.toxic_alert && book_.total_open_orders() > 0) {
            cancel_all_working(now_ns);
            ++predictive_cancel_count_;
        }
    }

    /// 单个期权合约 BBO 到达（无量兼容入口）。
    void on_option_bbo(std::size_t idx, double bid, double ask, int64_t now_ns) noexcept {
        on_option_bbo_qty(idx, bid, 1.0, ask, 1.0, now_ns);
    }

    /// 单个期权合约 BBO + 挂单量到达：推进真实排队/深度/竞态撮合、更新 IV、SVI 曲面并刷新报价。
    void on_option_bbo_qty(std::size_t idx, double bid, double bid_qty, double ask, double ask_qty,
                           int64_t now_ns) noexcept {
        if (idx >= book_.size() || bid <= 0.0 || ask < bid) return;
        ContractSlot& c = book_.slot(idx);
        const Bbo prev_bbo = c.bbo;
        c.bbo = Bbo{bid, ask, now_ns, std::max(0.0, bid_qty), std::max(0.0, ask_qty)};
        if (!underlying_.valid()) return;
        const double f = micro_.state().fair_forward > 0.0 ? micro_.state().fair_forward : underlying_.mid();
        const double log_f = std::log(f);

        if (cfg_.paper_matching) {
            if (cfg_.queue_sim.enabled) {
                settle_queue_fills(idx, prev_bbo, underlying_.mid(), now_ns);
            } else {
                settle_paper_fills(idx, underlying_.mid(), now_ns);
            }
        }

        // 先反推合约 IV（若随后会做 SVI 融合，跳过第一次冗余 Greeks 计算）
        const bool will_blend = cfg_.use_svi_surface;
        book_.update_contract_fast(idx, f, log_f, cfg_.r, /*recompute_iv=*/true, /*skip_greeks=*/will_blend);

        // 全链 Gatheral SVI 曲面拟合（每累计 4 次期权 BBO 或首次校准刷新一次，避免冗余重算）
        if (cfg_.use_svi_surface) {
            ++svi_tick_counter_;
            if (!svi_.calibrated || (svi_tick_counter_ & 3u) == 0u) {
                refit_svi_surface(f, log_f);
            }
            if (svi_.calibrated && std::fabs(c.spec.tau - svi_.tau) <= 1.0 / 365.0) {
                const double iv_svi = svi_.iv_k(c.log_strike - log_f);
                const double w = std::clamp(cfg_.svi_blend_weight, 0.0, 1.0);
                c.iv = (1.0 - w) * c.iv + w * iv_svi;
            }
            const double disc = (cfg_.r == 0.0) ? 1.0 : std::exp(-cfg_.r * c.spec.tau);
            c.greeks = black76_greeks_precomp(
                f, c.spec.strike, log_f - c.log_strike, f * c.inv_strike,
                c.spec.tau, c.sqrt_tau, c.iv, disc, cfg_.r, c.spec.kind);
            c.mark_usd = c.greeks.price;
        }

        portfolio_ = book_.aggregate();
        if (cfg_.use_bucket_risk) bucket_risk_.recompute(book_);

        if (!halted_) {
            last_leverage_ = compute_leverage(f);
            refresh_contract_quotes(idx, f, log_f, now_ns);
            run_hedge(underlying_.mid(), false);
        } else if (portfolio_.gross_contracts > 0.0 || std::fabs(futures_pos_) > 1e-9) {
            run_hedge(underlying_.mid(), true);
        }
        check_risk_and_mtm(underlying_.mid(), now_ns);
    }

    /// 实盘私有 WS 订单/成交回报入口（Binance ORDER_TRADE_UPDATE / OKX orders）。
    void on_exec_report(std::string_view symbol, const mm::ExecEvent& ev, int64_t now_ns) noexcept {
        const int idx = book_.find_symbol(symbol);
        if (idx < 0) return;
        ContractSlot& c = book_.slot(static_cast<std::size_t>(idx));
        const auto fill = c.oms.apply(ev, cfg_.fee_bps);
        if (!fill) return;

        const double f = underlying_.valid() ? underlying_.mid() : 1.0;
        const double qty = static_cast<double>(fill->qty.v) / static_cast<double>(mm::kScale);
        const double signed_q = static_cast<double>(mm::sign(fill->side)) * qty;
        c.position += signed_q;
        const double px_usd = venue_price_to_usd(fill->price.to_f64(), f, cfg_.settlement);
        cash_usd_ -= signed_q * c.spec.contract_size * px_usd;
        fees_usd_ += calc_option_fee_usd(f, px_usd, qty * c.spec.contract_size);
        risk_.on_fill_markout_contract(idx, fill->side, px_usd, f, c.greeks.delta, now_ns);
        ++fills_count_;

        portfolio_ = book_.aggregate();
        if (underlying_.valid()) {
            // 私有成交回报无论是否 halted_ 都必须立即触发对冲，避免迟到成交暴露裸 Delta
            run_hedge(f, halted_);
        }
        check_risk_and_mtm(f, now_ns);
    }

    double trading_pnl_usd() const noexcept {
        double fut_mtm = 0.0;
        if (prev_hedge_mid_ > 0.0 && underlying_.valid()) {
            fut_mtm = futures_pos_ * (underlying_.mid() - prev_hedge_mid_);
        }
        return cash_usd_ - fees_usd_ + portfolio_.option_mv_usd + fut_mtm;
    }

    double mark_to_market() const noexcept {
        return trading_pnl_usd() + (cfg_.paper_matching ? carry_usd_ : 0.0);
    }

private:
    mm::ClientId alloc_engine_cid() noexcept { return mm::ClientId{next_cid_++}; }

    void apply_queue_fill(std::size_t idx, ContractSlot& c, const QueueFillResult& qf, double f, int64_t now_ns) noexcept {
        if (!qf.filled || qf.fill_qty <= 1e-12) return;
        mm::ExecEvent rep{};
        rep.client_id = qf.cid;
        rep.status = qf.full_fill ? mm::RemoteStatus::Filled : mm::RemoteStatus::Partial;
        rep.last_px = to_px(qf.fill_px);
        rep.cum_filled = to_qty(qf.cum_filled > 0.0 ? qf.cum_filled : qf.fill_qty);
        rep.recv_ns = now_ns;
        const auto applied = c.oms.apply(rep, cfg_.fee_bps);
        const double actual_q = applied
            ? (static_cast<double>(applied->qty.v) / static_cast<double>(mm::kScale))
            : qf.fill_qty;
        if (actual_q <= 1e-12) return;

        const double signed_q = static_cast<double>(mm::sign(qf.side)) * actual_q;
        c.position += signed_q;
        const double px_usd = venue_price_to_usd(qf.fill_px, f, cfg_.settlement);
        cash_usd_ -= signed_q * c.spec.contract_size * px_usd;
        fees_usd_ += calc_option_fee_usd(f, px_usd, actual_q * c.spec.contract_size);
        risk_.on_fill_markout_contract(static_cast<int>(idx), qf.side, px_usd, f, c.greeks.delta, now_ns);
        ++fills_count_;
    }

    void settle_queue_fills(std::size_t idx, const Bbo& prev_bbo, double f, int64_t now_ns) noexcept {
        ContractSlot& c = book_.slot(idx);
        QueueFillResult buy_f{}, sell_f{}, buy_race{}, sell_race{};
        c.queue_sim.on_bbo_update(
            prev_bbo.bid, prev_bbo.bid_qty, prev_bbo.ask, prev_bbo.ask_qty,
            c.bbo.bid, c.bbo.bid_qty, c.bbo.ask, c.bbo.ask_qty,
            c.spec.tick, now_ns, cfg_.queue_sim, queue_stats_,
            buy_f, sell_f, &buy_race, &sell_race);
        if (buy_f.filled) apply_queue_fill(idx, c, buy_f, f, now_ns);
        if (sell_f.filled) apply_queue_fill(idx, c, sell_f, f, now_ns);
        if (buy_race.filled) apply_queue_fill(idx, c, buy_race, f, now_ns);
        if (sell_race.filled) apply_queue_fill(idx, c, sell_race, f, now_ns);
    }

    void settle_paper_fills(std::size_t idx, double f, int64_t now_ns) noexcept {
        ContractSlot& c = book_.slot(idx);
        c.oms.for_each_open([&](mm::Order& o) {
            if (o.state != mm::OrderState::Live) return;
            const double px_v = o.price.to_f64();
            const bool crossed = (o.side == mm::Side::Buy)
                ? (c.bbo.ask <= px_v)
                : (c.bbo.bid >= px_v);
            if (!crossed) return;

            const double qty = (o.qty.v - o.filled.v) / static_cast<double>(mm::kScale);
            if (qty <= 0.0) return;
            mm::ExecEvent rep{};
            rep.client_id = o.client_id;
            rep.status = mm::RemoteStatus::Filled;
            rep.last_px = o.price;
            rep.cum_filled = o.qty;
            rep.recv_ns = now_ns;
            c.oms.apply(rep, cfg_.fee_bps);

            const double signed_q = static_cast<double>(mm::sign(o.side)) * qty;
            c.position += signed_q;
            const double px_usd = venue_price_to_usd(px_v, f, cfg_.settlement);
            cash_usd_ -= signed_q * c.spec.contract_size * px_usd;
            fees_usd_ += calc_option_fee_usd(f, px_usd, qty * c.spec.contract_size);
            risk_.on_fill_markout_contract(static_cast<int>(idx), o.side, px_usd, f, c.greeks.delta, now_ns);
            ++fills_count_;
        });
    }

    void refresh_quotes(double f, double log_f, int64_t now_ns) noexcept {
        // 单次 O(N) 杠杆重算，消除原先在合约循环内重复 compute_leverage 造成的 O(N^2) 开销
        last_leverage_ = compute_leverage(f);
        for (std::size_t i = 0; i < book_.size(); ++i) {
            refresh_contract_quotes(i, f, log_f, now_ns);
        }
    }

    double compute_leverage(double f) const noexcept {
        const double eq = std::max(1.0, cfg_.account_equity_usd + mark_to_market());
        double margin = std::fabs(futures_pos_) * f * 0.10;
        for (std::size_t i = 0; i < book_.size(); ++i) {
            const ContractSlot& sl = book_.slot(i);
            if (!sl.active || sl.position == 0.0) continue;
            const double units = std::fabs(sl.position) * sl.spec.contract_size;
            if (sl.position > 0.0) margin += units * sl.greeks.price;
            else margin += units * (0.10 * f + sl.greeks.price);
        }
        return margin / eq;
    }

    void accrue_carry(double f, int64_t now_ns) noexcept {
        last_leverage_ = compute_leverage(f);
        if (last_carry_ns_ <= 0 || now_ns <= last_carry_ns_) {
            last_carry_ns_ = now_ns;
            return;
        }
        const double dt_years = static_cast<double>(now_ns - last_carry_ns_) / (365.0 * 86400.0 * 1e9);
        last_carry_ns_ = now_ns;
        if (dt_years <= 0.0 || dt_years > 0.01) return;
        const double eq = std::max(0.0, cfg_.account_equity_usd + mark_to_market());
        const double idle = std::max(0.0, 1.0 - last_leverage_) * eq * cfg_.r_idle_ann * dt_years;
        const double mcost = std::max(0.0, last_leverage_ - 1.0) * eq * cfg_.r_margin_ann * dt_years;
        carry_usd_ += (idle - mcost);
    }

    void refresh_contract_quotes(std::size_t idx, double f, double log_f, int64_t now_ns) noexcept {
        ContractSlot& c = book_.slot(idx);
        if (!c.active) return;
        // 到期截止保护（Pin Risk）：距到期不足 min_quote_tau 时撤单并停报
        if (c.spec.expiry_ms > 0 && c.spec.tau <= cfg_.min_quote_tau) {
            cancel_contract_working(idx, now_ns);
            return;
        }
        // 行情陈旧门控（stale_book_ms）：标的盘口过旧时暂停报新单并撤单
        if (now_ns > 0 && underlying_.ts_ns > 0 && risk_.book_stale(underlying_.ts_ns, now_ns)) {
            cancel_contract_working(idx, now_ns);
            return;
        }
        // 实盘/仿真门控：尚未收到该合约真实盘口 BBO 前绝不用 fallback IV 裸挂单（避免冷启动被扫）
        if (cfg_.require_live_option_bbo && !c.bbo.valid()) return;

        const bool lev_capped = (cfg_.max_leverage > 0.0 && last_leverage_ >= cfg_.max_leverage);
        const double carry_add = (last_leverage_ > 1.0 && cfg_.r_margin_ann > 0.0)
            ? (0.10 * f * cfg_.r_margin_ann / 365.0) : 0.0;

        SpotVolModel sm = cfg_.spot_vol;
        sm.forward = f;
        if (cfg_.use_svi_surface && svi_.calibrated && std::fabs(c.spec.tau - svi_.tau) <= 1.0 / 365.0) {
            // 仅对同到期日切片融合 SVI 局部偏斜，绝不跨期限污染
            sm.spot_vol_beta = 0.5 * sm.spot_vol_beta + 0.5 * svi_.local_spot_vol_beta_k(c.log_strike - log_f, f);
        }
        QuoteEngine qeng = cfg_.quoter;
        // 叠加融资 carry 与微结构毒性动态加宽
        const double tox_widen = micro_.state().toxicity_bps * cfg_.micro_cfg.toxic_widen_mult *
                                 std::max(0.1, std::fabs(c.greeks.delta)) * (f / 10'000.0);
        qeng.base_half_spread += carry_add + tox_widen;
        Quote q = qeng.quote(c.greeks, c.position, sm);
        // 叠加分桶 Gamma/Vega 被动对冲偏移（按权利金比例限幅，避免把减风险侧压成 <=0 误撤）
        if (cfg_.use_bucket_risk) {
            const double bskew = bucket_risk_.passive_skew_usd(c.spec.tau, c.greeks);
            const double min_floor = venue_price_to_usd(c.spec.tick, f, cfg_.settlement);
            q.bid = (q.bid + bskew > 0.0) ? (q.bid + bskew) : (c.position < 0.0 ? min_floor : 0.0);
            q.ask = std::max(q.ask + bskew, min_floor);
        }

        const mm::Side sides[2] = {mm::Side::Buy, mm::Side::Sell};
        const double px_usds[2] = {q.bid, q.ask};
        const double szs[2] = {q.bid_size, q.ask_size};

        for (int k = 0; k < 2; ++k) {
            const mm::Side side = sides[k];
            const mm::Order* working = c.oms.working(side);
            // 硬杠杆约束 sum(w_i) <= L_max：达到上限时禁止继续扩仓方向挂单，只保留减仓侧
            const bool reduces_pos = (side == mm::Side::Buy) ? (c.position < 0.0) : (c.position > 0.0);
            if (lev_capped && !reduces_pos) {
                if (working && working->state != mm::OrderState::PendingCancel) {
                    cancel_one(idx, working->client_id, side, now_ns);
                }
                continue;
            }
            // 分桶 Gamma/Vega 硬风控：突破该期限桶限额时阻断扩风险方向挂单
            if (cfg_.use_bucket_risk &&
                bucket_risk_.blocks_side(c.spec.tau, c.greeks, c.spec.lot * c.spec.contract_size, side)) {
                if (working && working->state != mm::OrderState::PendingCancel) {
                    cancel_one(idx, working->client_id, side, now_ns);
                }
                continue;
            }
            if (szs[k] <= 0.0 || px_usds[k] <= 0.0) {
                if (working && working->state != mm::OrderState::PendingCancel) {
                    cancel_one(idx, working->client_id, side, now_ns);
                }
                continue;
            }
            const double qty = round_step_down(
                std::min(c.spec.lot, szs[k]) * risk_.size_scale(now_ns), c.spec.step);
            if (qty <= 0.0) {
                if (working && working->state != mm::OrderState::PendingCancel) {
                    cancel_one(idx, working->client_id, side, now_ns);
                }
                continue;
            }

            double px_v = round_tick_passive(
                usd_to_venue_price(px_usds[k], f, cfg_.settlement), c.spec.tick, side);
            // Post-only 盘口钳制：买单必须严格低于盘口卖一，卖单必须严格高于盘口买一，杜绝穿价
            if (cfg_.post_only_bbo_clamp && c.bbo.valid()) {
                if (side == mm::Side::Buy) {
                    const double max_bid = round_tick_passive(c.bbo.ask - c.spec.tick, c.spec.tick, side);
                    if (max_bid <= 0.0) {
                        if (working && working->state != mm::OrderState::PendingCancel) {
                            cancel_one(idx, working->client_id, side, now_ns);
                        }
                        continue;
                    }
                    px_v = std::min(px_v, max_bid);
                } else {
                    const double min_ask = round_tick_passive(c.bbo.bid + c.spec.tick, c.spec.tick, side);
                    px_v = std::max(px_v, min_ask);
                }
            }
            if (px_v <= 0.0) {
                if (working && working->state != mm::OrderState::PendingCancel) {
                    cancel_one(idx, working->client_id, side, now_ns);
                }
                continue;
            }

            // 1) 先检查价量未变，避免无变化报价白白消耗 max_orders_per_sec 限频配额！
            const bool same_px = working && std::fabs(working->price.to_f64() - px_v) < c.spec.tick * 0.5;
            const bool same_qty = working && std::fabs(working->qty.to_f64() - qty) < c.spec.step * 0.5;
            if (same_px && same_qty) {
                continue;
            }

            // 2) 实盘模式下，在途 PendingNew / PendingCancel 尚未收到交易所确认前，绝不发重复孤儿单！
            if (!cfg_.paper_matching && working &&
                (working->state == mm::OrderState::PendingNew || working->state == mm::OrderState::PendingCancel)) {
                continue;
            }

            const double px_usd_q = venue_price_to_usd(px_v, f, cfg_.settlement);
            const std::size_t open_excluding_self = book_.total_open_orders() - (working ? 1u : 0u);
            const auto rej = risk_.check_place(
                side,
                to_px(px_usd_q),
                to_qty(qty * c.spec.contract_size),
                mm::f64_to_fixed(portfolio_.net_contracts),
                c.mark_usd,
                open_excluding_self,
                now_ns);
            if (rej != mm::RiskReject::None) {
                if (working && rej != mm::RiskReject::Rate && working->state != mm::OrderState::PendingCancel) {
                    cancel_one(idx, working->client_id, side, now_ns);
                }
                continue;
            }

            // 3) 机构 MM 原地改单（仅对 Live 订单且先校验本地 OMS amend 合法）
            if (working && cfg_.use_amend_protocol && exec_.supports_native_amend()) {
                const mm::ClientId cid = working->client_id;
                const mm::Px old_px = working->price;
                const mm::Qty old_qty = working->qty;
                if (c.oms.amend_local(cid, to_px(px_v), to_qty(qty))) {
                    if (exec_.amend_option_quote(static_cast<int>(idx), c.spec.symbol_view(), side, px_v, qty, cid)) {
                        if (cfg_.paper_matching && cfg_.queue_sim.enabled) {
                            c.queue_sim.on_amend(cid, side, px_v, qty, c.spec.tick,
                                                 c.bbo.bid, c.bbo.bid_qty, c.bbo.ask, c.bbo.ask_qty,
                                                 now_ns, cfg_.queue_sim, queue_stats_);
                        }
                        ++amend_count_;
                    } else {
                        (void)c.oms.amend_local(cid, old_px, old_qty);
                    }
                }
                continue;
            }

            if (working) {
                cancel_one(idx, working->client_id, side, now_ns);
                // 实盘模式下等待撤单回报释放 OMS 槽位，绝不盲目并发孤儿新单！
                if (!cfg_.paper_matching && c.oms.working(side) != nullptr) {
                    continue;
                }
            }

            const mm::ClientId cid = alloc_engine_cid();
            mm::NewOrder venue_ord{};
            venue_ord.client_id = cid;
            venue_ord.side = side;
            venue_ord.price = to_px(px_v);
            venue_ord.qty = to_qty(qty);
            // 先占位 OMS 再发往执行层，确保绝不会出现发出去却未入账的孤儿单
            if (!c.oms.insert_pending(venue_ord)) continue;
            if (exec_.place_option_post_only(static_cast<int>(idx), c.spec.symbol_view(),
                                             side, px_v, qty, cid)) {
                if (cfg_.paper_matching) {
                    mm::ExecEvent ack{};
                    ack.client_id = cid;
                    ack.status = mm::RemoteStatus::New;
                    ack.recv_ns = now_ns;
                    c.oms.apply(ack, cfg_.fee_bps);
                    if (cfg_.queue_sim.enabled) {
                        c.queue_sim.on_place(cid, side, px_v, qty, c.spec.tick,
                                             c.bbo.bid, c.bbo.bid_qty, c.bbo.ask, c.bbo.ask_qty,
                                             now_ns, cfg_.queue_sim);
                    }
                }
            } else {
                mm::ExecEvent rej_ev{};
                rej_ev.client_id = cid;
                rej_ev.status = mm::RemoteStatus::Rejected;
                rej_ev.recv_ns = now_ns;
                (void)c.oms.apply(rej_ev, cfg_.fee_bps);
            }
        }
    }

    void cancel_contract_working(std::size_t idx, int64_t now_ns) noexcept {
        ContractSlot& c = book_.slot(idx);
        mm::ClientId to_cancel[mm::Oms::kCap]{};
        mm::Side sides_c[mm::Oms::kCap]{};
        std::size_t n = 0;
        c.oms.for_each_open([&](mm::Order& o) {
            if (o.state != mm::OrderState::PendingCancel && n < mm::Oms::kCap) {
                to_cancel[n] = o.client_id;
                sides_c[n] = o.side;
                ++n;
            }
        });
        for (std::size_t j = 0; j < n; ++j) cancel_one(idx, to_cancel[j], sides_c[j], now_ns);
    }

    void cancel_one(std::size_t idx, mm::ClientId cid, mm::Side side, int64_t now_ns) noexcept {
        ContractSlot& c = book_.slot(idx);
        c.oms.mark_pending_cancel(cid);
        if (cfg_.paper_matching && cfg_.queue_sim.enabled) {
            c.queue_sim.on_cancel(side, cid, now_ns, cfg_.queue_sim);
        }
        if (exec_.cancel_option(static_cast<int>(idx), c.spec.symbol_view(), cid) && cfg_.paper_matching) {
            mm::ExecEvent rep{};
            rep.client_id = cid;
            rep.status = mm::RemoteStatus::Canceled;
            c.oms.apply(rep, cfg_.fee_bps);
        }
    }

    void cancel_all_working(int64_t now_ns = 0) noexcept {
        for (std::size_t i = 0; i < book_.size(); ++i) {
            ContractSlot& c = book_.slot(i);
            mm::ClientId to_cancel[mm::Oms::kCap]{};
            mm::Side sides_c[mm::Oms::kCap]{};
            std::size_t n = 0;
            c.oms.for_each_open([&](mm::Order& o) {
                if (n < mm::Oms::kCap) {
                    to_cancel[n] = o.client_id;
                    sides_c[n] = o.side;
                    ++n;
                }
            });
            for (std::size_t j = 0; j < n; ++j) cancel_one(i, to_cancel[j], sides_c[j], now_ns);
        }
    }

    void run_hedge(double f, bool risk_only = false) noexcept {
        SpotVolModel sm = cfg_.spot_vol;
        sm.forward = f;
        RiskModel rm = cfg_.risk_model;
        if (risk_only) rm.futures_drift = 0.0;
        const HedgePlan plan = hedge_target(portfolio_.total, sm, rm);
        const HedgePlan banded = apply_hedge_band(plan, futures_pos_, cfg_.hedge_band);
        if (banded.trade == 0.0) {
            if (prev_hedge_mid_ <= 0.0) prev_hedge_mid_ = f;
            return;
        }
        const mm::Side h_side = banded.trade > 0.0 ? mm::Side::Buy : mm::Side::Sell;
        if (exec_.hedge_futures(h_side, std::fabs(banded.trade), f)) {
            if (prev_hedge_mid_ > 0.0) {
                cash_usd_ += futures_pos_ * (f - prev_hedge_mid_);
            }
            if (cfg_.fut_taker_cost_bps > 0.0) {
                fees_usd_ += std::fabs(banded.trade) * f * cfg_.fut_taker_cost_bps / 10'000.0;
            }
            futures_pos_ = banded.target_futures;
            prev_hedge_mid_ = f;
        }
    }

    double calc_option_fee_usd(double index_px, double opt_px_usd, double units) const noexcept {
        if (cfg_.opt_maker_index_bps > 0.0) {
            return std::min(index_px * (cfg_.opt_maker_index_bps / 10'000.0), 0.10 * opt_px_usd) * units;
        }
        if (cfg_.opt_maker_index_bps < 0.0) {
            return -std::min(index_px * (-cfg_.opt_maker_index_bps / 10'000.0), 0.05 * opt_px_usd) * units;
        }
        return opt_px_usd * units * cfg_.fee_bps / 10'000.0;
    }

    void check_risk_and_mtm(double f, int64_t now_ns) noexcept {
        const double eq = trading_pnl_usd();
        risk_.on_equity(eq, now_ns);
        risk_.on_options_markout(f, now_ns, [&](int ci) noexcept -> double {
            if (ci < 0 || static_cast<std::size_t>(ci) >= book_.size()) return 0.0;
            return book_.slot(static_cast<std::size_t>(ci)).mark_usd;
        });
        if (risk_.killed && !halted_) {
            halted_ = true;
            cancel_all_working(now_ns);
            exec_.cancel_all_options();
        }
    }

    void refit_svi_surface(double f, double log_f) noexcept {
        (void)f;
        SviObs obs[SviSurfaceFitter::kMaxObs]{};
        std::size_t n = 0;
        double tau_ref = 0.0;
        for (std::size_t i = 0; i < book_.size() && n < SviSurfaceFitter::kMaxObs; ++i) {
            const auto& sl = book_.slot(i);
            if (!sl.active || !sl.bbo.valid() || sl.spec.tau <= 0.0 || sl.iv <= 0.01) continue;
            if (tau_ref <= 0.0) tau_ref = sl.spec.tau;
            // 同到期日切片拟合（差异 < 1 天）
            if (std::fabs(sl.spec.tau - tau_ref) > 1.0 / 365.0) continue;
            const double rel_sp = (sl.bbo.ask - sl.bbo.bid) / std::max(1e-6, sl.bbo.mid());
            obs[n++] = SviObs{
                sl.log_strike - log_f,
                sl.iv * sl.iv * sl.spec.tau,
                1.0 / (rel_sp * rel_sp + 1e-4),
            };
        }
        if (n >= 2 && tau_ref > 0.0) {
            svi_ = SviSurfaceFitter::fit(obs, n, tau_ref, svi_.calibrated ? &svi_ : nullptr);
        }
    }

    EngineConfig cfg_;
    ChainBook<kMaxContracts> book_;
    mm::RiskGate risk_;
    CrossVenueMicroEngine micro_;
    BucketRiskEngine bucket_risk_;
    SviParams svi_{};
    uint64_t svi_tick_counter_ = 0;
    IOptionsExecution& exec_;
    Bbo underlying_{};
    PortfolioGreeks portfolio_{};
    double futures_pos_ = 0.0;
    double prev_hedge_mid_ = 0.0;
    double cash_usd_ = 0.0;
    double fees_usd_ = 0.0;
    double carry_usd_ = 0.0;
    double last_leverage_ = 0.0;
    int64_t last_carry_ns_ = 0;
    bool halted_ = false;
    uint64_t next_cid_ = 1ULL;
    uint64_t fills_count_ = 0;
    uint64_t cancel_on_move_count_ = 0;
    uint64_t predictive_cancel_count_ = 0;
    uint64_t amend_count_ = 0;
    QueueSimStats queue_stats_{};
};

}  // namespace options
