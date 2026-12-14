// 用途：C++20 低延迟期权做市热路径引擎（复用 CEX_MarketMaking 的 mm::RiskGate 与 mm::Oms）。
// 支持：
// 1. 标的跳动触发 cancel-on-move（微秒级防毒流扫单）；
// 2. 整条链聚合希腊字母账簿 + 影子 Delta + 均值-方差永续对冲；
// 3. 零堆分配报单/撤单/对冲动作派发至任意 IOptionsExecution（Binance eapi+fapi / Bitget mix / Paper）。

#pragma once

#include "mm/fixed.hpp"
#include "mm/risk.hpp"
#include "options/book.hpp"
#include "options/shadow_hedge.hpp"

#include <cmath>
#include <cstddef>
#include <cstdint>

namespace options {

struct EngineConfig {
    Settlement settlement = Settlement::Linear;
    QuoteEngine quoter{};
    SpotVolModel spot_vol{};
    RiskModel risk_model{};
    double hedge_band = 0.05;
    double r = 0.0;
    double fee_bps = 2.0;
    double opt_maker_index_bps = 0.0;  // !=0 时按 Binance/OKX 真实标的指数口径计费（封顶 10% 权利金，负值=MM 返佣）
    double fut_taker_cost_bps = 0.0;   // 永续对冲 taker 费 + 滑点（bps）
    double cancel_on_move_bps = 8.0;   // 标的瞬间跳动超过该 bps 时先撤全链挂单（0 关闭）
    bool paper_matching = true;
};

struct IOptionsExecution {
    virtual ~IOptionsExecution() = default;
    virtual bool place_option_post_only(int contract_idx, std::string_view symbol,
                                        mm::Side side, double price_venue, double qty,
                                        mm::ClientId cid) = 0;
    virtual bool cancel_option(int contract_idx, std::string_view symbol, mm::ClientId cid) = 0;
    virtual void cancel_all_options() = 0;
    virtual bool hedge_futures(mm::Side side, double qty, double ref_price) = 0;
};

inline mm::Px to_px(double v) noexcept {
    return mm::Px{static_cast<int64_t>(std::llround(v * static_cast<double>(mm::kScale)))};
}

inline mm::Qty to_qty(double v) noexcept {
    return mm::Qty{static_cast<int64_t>(std::llround(v * static_cast<double>(mm::kScale)))};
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
        : cfg_(cfg), book_(cfg.settlement), risk_(limits), exec_(exec) {}

    ChainBook<kMaxContracts>& book() noexcept { return book_; }
    const ChainBook<kMaxContracts>& book() const noexcept { return book_; }
    mm::RiskGate& risk() noexcept { return risk_; }
    const PortfolioGreeks& portfolio() const noexcept { return portfolio_; }
    double futures_pos() const noexcept { return futures_pos_; }
    double cash_usd() const noexcept { return cash_usd_; }
    double fees_usd() const noexcept { return fees_usd_; }
    bool halted() const noexcept { return halted_; }
    uint64_t fills_count() const noexcept { return fills_count_; }
    uint64_t cancel_on_move_count() const noexcept { return cancel_on_move_count_; }

    void set_futures_pos(double pos) noexcept { futures_pos_ = pos; }

    /// 标的（永续）BBO 到达：低延迟热路径入口。
    void on_underlying_bbo(double bid, double ask, int64_t now_ns) noexcept {
        if (bid <= 0.0 || ask < bid) return;
        const double prev_mid = underlying_.valid() ? underlying_.mid() : 0.0;
        underlying_ = Bbo{bid, ask, now_ns};
        const double f = underlying_.mid();

        // 1) Cancel-on-move：标的瞬间大幅跳动，第一时间撤掉全链挂单防被毒流扫单
        if (!halted_ && prev_mid > 0.0 && cfg_.cancel_on_move_bps > 0.0) {
            const double move_bps = std::fabs(f - prev_mid) / prev_mid * 10'000.0;
            if (move_bps >= cfg_.cancel_on_move_bps) {
                cancel_all_working();
                ++cancel_on_move_count_;
            }
        }

        // 2) 重算全链 Greeks（沿用各合约最新 IV，极快）并聚合组合账簿
        book_.update_all(f, cfg_.r, /*recompute_iv=*/false);
        portfolio_ = book_.aggregate();

        if (!halted_) {
            refresh_quotes(f, now_ns);
            run_hedge(f);
        }
        check_risk_and_mtm(f, now_ns);
    }

    /// 单个期权合约 BBO 到达：更新 IV、纸面成交结算并刷新该合约报价。
    void on_option_bbo(std::size_t idx, double bid, double ask, int64_t now_ns) noexcept {
        if (idx >= book_.size() || bid <= 0.0 || ask < bid) return;
        ContractSlot& c = book_.slot(idx);
        c.bbo = Bbo{bid, ask, now_ns};
        if (!underlying_.valid()) return;
        const double f = underlying_.mid();

        if (cfg_.paper_matching) {
            settle_paper_fills(idx, f, now_ns);
        }
        book_.update_contract(idx, f, cfg_.r, /*recompute_iv=*/true);
        portfolio_ = book_.aggregate();

        if (!halted_) {
            refresh_contract_quotes(idx, f, now_ns);
            run_hedge(f);
        }
        check_risk_and_mtm(f, now_ns);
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
        risk_.on_fill_markout(fill->side, px_usd, now_ns);
        ++fills_count_;

        portfolio_ = book_.aggregate();
        if (!halted_ && underlying_.valid()) {
            run_hedge(f);
        }
        check_risk_and_mtm(f, now_ns);
    }

    double mark_to_market() const noexcept {
        double fut_mtm = 0.0;
        if (prev_hedge_mid_ > 0.0 && underlying_.valid()) {
            fut_mtm = futures_pos_ * (underlying_.mid() - prev_hedge_mid_);
        }
        return cash_usd_ - fees_usd_ + portfolio_.option_mv_usd + fut_mtm;
    }

private:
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
            risk_.on_fill_markout(o.side, px_usd, now_ns);
            ++fills_count_;
        });
    }

    void refresh_quotes(double f, int64_t now_ns) noexcept {
        for (std::size_t i = 0; i < book_.size(); ++i) {
            refresh_contract_quotes(i, f, now_ns);
        }
    }

    void refresh_contract_quotes(std::size_t idx, double f, int64_t now_ns) noexcept {
        ContractSlot& c = book_.slot(idx);
        if (!c.active) return;
        SpotVolModel sm = cfg_.spot_vol;
        sm.forward = f;
        const Quote q = cfg_.quoter.quote(c.greeks, c.position, sm);

        const mm::Side sides[2] = {mm::Side::Buy, mm::Side::Sell};
        const double px_usds[2] = {q.bid, q.ask};
        const double szs[2] = {q.bid_size, q.ask_size};

        for (int k = 0; k < 2; ++k) {
            const mm::Side side = sides[k];
            const mm::Order* working = c.oms.working(side);
            if (szs[k] <= 0.0 || px_usds[k] <= 0.0) {
                if (working) cancel_one(idx, working->client_id);
                continue;
            }
            const double qty = round_step_down(
                std::min(c.spec.lot, szs[k]) * risk_.size_scale(), c.spec.step);
            if (qty <= 0.0) continue;

            const double px_v = round_tick_passive(
                usd_to_venue_price(px_usds[k], f, cfg_.settlement), c.spec.tick, side);
            if (px_v <= 0.0) continue;

            const double px_usd_q = venue_price_to_usd(px_v, f, cfg_.settlement);
            const auto rej = risk_.check_place(
                side,
                to_px(px_usd_q),
                to_qty(qty * c.spec.contract_size),
                static_cast<int64_t>(std::llround(portfolio_.net_contracts * static_cast<double>(mm::kScale))),
                c.mark_usd,
                book_.total_open_orders(),
                now_ns);
            if (rej != mm::RiskReject::None) continue;

            if (working && std::fabs(working->price.to_f64() - px_v) < c.spec.tick * 0.5) {
                continue;
            }
            if (working) cancel_one(idx, working->client_id);

            const mm::ClientId cid = c.oms.alloc_id();
            mm::NewOrder venue_ord{};
            venue_ord.client_id = cid;
            venue_ord.side = side;
            venue_ord.price = to_px(px_v);
            venue_ord.qty = to_qty(qty);
            if (exec_.place_option_post_only(static_cast<int>(idx), c.spec.symbol_view(),
                                             side, px_v, qty, cid)) {
                if (c.oms.insert_pending(venue_ord) && cfg_.paper_matching) {
                    mm::ExecEvent ack{};
                    ack.client_id = cid;
                    ack.status = mm::RemoteStatus::New;
                    ack.recv_ns = now_ns;
                    c.oms.apply(ack, cfg_.fee_bps);
                }
            }
        }
    }

    void cancel_one(std::size_t idx, mm::ClientId cid) noexcept {
        ContractSlot& c = book_.slot(idx);
        c.oms.mark_pending_cancel(cid);
        if (exec_.cancel_option(static_cast<int>(idx), c.spec.symbol_view(), cid) && cfg_.paper_matching) {
            mm::ExecEvent rep{};
            rep.client_id = cid;
            rep.status = mm::RemoteStatus::Canceled;
            c.oms.apply(rep, cfg_.fee_bps);
        }
    }

    void cancel_all_working() noexcept {
        for (std::size_t i = 0; i < book_.size(); ++i) {
            ContractSlot& c = book_.slot(i);
            mm::ClientId to_cancel[mm::Oms::kCap]{};
            std::size_t n = 0;
            c.oms.for_each_open([&](mm::Order& o) {
                if (n < mm::Oms::kCap) to_cancel[n++] = o.client_id;
            });
            for (std::size_t j = 0; j < n; ++j) cancel_one(i, to_cancel[j]);
        }
    }

    void run_hedge(double f) noexcept {
        SpotVolModel sm = cfg_.spot_vol;
        sm.forward = f;
        const HedgePlan plan = hedge_target(portfolio_.total, sm, cfg_.risk_model);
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
        const double eq = mark_to_market();
        risk_.on_equity(eq, now_ns);
        risk_.on_mid_markout(f, now_ns);
        if (risk_.killed && !halted_) {
            halted_ = true;
            cancel_all_working();
            exec_.cancel_all_options();
        }
    }

    EngineConfig cfg_;
    ChainBook<kMaxContracts> book_;
    mm::RiskGate risk_;
    IOptionsExecution& exec_;
    Bbo underlying_{};
    PortfolioGreeks portfolio_{};
    double futures_pos_ = 0.0;
    double prev_hedge_mid_ = 0.0;
    double cash_usd_ = 0.0;
    double fees_usd_ = 0.0;
    bool halted_ = false;
    uint64_t fills_count_ = 0;
    uint64_t cancel_on_move_count_ = 0;
};

}  // namespace options
