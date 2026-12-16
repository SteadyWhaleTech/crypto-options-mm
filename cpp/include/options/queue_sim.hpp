// 用途：真实 CLOB 排队位置 + 深度耗尽 + 撤单竞态延迟（Cancel-Race Adverse Selection）撮合仿真引擎。
// 模型依据 Cont-Kukanov-Stoikov / Moallemi-Yuan L1 队列动力学：
//   1) 挂单入队：价优于盘口（price improve）q_ahead=0；跟盘口一档（join touch）q_ahead=当前展示量；更深档按深度梯度外推；
//   2) 同价位队列推进：一档挂单量缩减 dQ 拆分为前端主动成交 alpha_trade*dQ + 均匀分布撤单 (1-alpha_trade)*dQ*(q_ahead/Q_prev)，
//      当 q_ahead 跌破 0 时触发真实部分/全部被动成交（Passive Fill）；
//   3) 穿价扫盘：盘口对手价穿过我方挂单价时全额成交；
//   4) 挂单与撤单在途延迟（order_latency_ns / cancel_latency_ns）：
//      - 新单需等待 order_latency_ns 到达撮合引擎后才可排队成交；
//      - 撤单发出后在 [t_cancel, t_cancel + cancel_latency_ns] 竞态窗口内若遭遇扫盘，按真实逆向选择计为有毒成交（toxic_race_fills）；
//   5) 原地减量改单（OKX native amend）严格保留 q_ahead 排队优先权，改价或加量重置队尾。

#pragma once

#include "mm/types.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace options {

struct QueueSimConfig {
    bool enabled = false;
    int64_t order_latency_ns = 15'000'000LL;   // 挂单单程网络+撮合延迟（默认 15ms）
    int64_t cancel_latency_ns = 15'000'000LL;  // 撤单单程网络+撮合延迟（默认 15ms，模拟竞态扫单）
    double trade_depletion_ratio = 0.45;       // 一档缩量中由主动吃单（队首消耗）贡献的比例 alpha_trade
    double hidden_depth_per_tick = 1.5;        // 挂在盘口后方每远离 1 tick 的保守前置队列估计（张）
};

struct QueueOrderState {
    bool active = false;
    mm::ClientId cid{};
    mm::Side side = mm::Side::Buy;
    double price = 0.0;
    double orig_qty = 0.0;
    double rem_qty = 0.0;
    double q_ahead = 0.0;            // 排在我方订单之前的估计挂单量（张）
    int64_t live_from_ns = 0;        // 到达撮合引擎生效时间
    bool cancel_in_flight = false;   // 是否正在撤单在途（竞态窗口内仍可能被扫）
    int64_t cancel_done_ns = 0;      // 撤单抵达撮合引擎并彻底移除时间

    void reset() noexcept { *this = QueueOrderState{}; }
};

struct QueueFillResult {
    bool filled = false;
    bool full_fill = false;
    bool toxic_race = false;  // true 表示在撤单在途竞态窗口内被扫（逆向选择）
    mm::ClientId cid{};
    mm::Side side = mm::Side::Buy;
    double fill_px = 0.0;
    double fill_qty = 0.0;
    double cum_filled = 0.0;  // 该笔委托累计成交量（供 OMS 精确去重）
};

struct QueueSimStats {
    uint64_t passive_queue_fills = 0;   // 同价位排队耗尽触发的被动成交
    uint64_t sweep_cross_fills = 0;     // 对手盘穿价扫单成交
    uint64_t toxic_race_fills = 0;      // 撤单在途竞态窗口内被扫的逆向选择成交
    uint64_t partial_fills = 0;         // 部分成交次数
    uint64_t queue_priority_kept = 0;   // 原地改单成功保留排队优先权次数
};

/// 单合约双侧（Buy/Sell）排队撮合状态机（纯栈，零堆分配）。
class ContractQueueSim {
public:
    QueueOrderState& side_state(mm::Side s) noexcept {
        return s == mm::Side::Buy ? buy_ : sell_;
    }
    const QueueOrderState& side_state(mm::Side s) const noexcept {
        return s == mm::Side::Buy ? buy_ : sell_;
    }

    /// 新挂单进入仿真队列，根据当前盘口与挂单量初始化 q_ahead 和到达撮合时间。
    /// 若同侧存在正在撤单在途的旧单，保留在 cancel_slot 中继续接受竞态窗口检验，绝不静默覆盖。
    void on_place(mm::ClientId cid, mm::Side side, double price, double qty,
                  double tick, double cur_bid, double cur_bid_qty,
                  double cur_ask, double cur_ask_qty,
                  int64_t now_ns, const QueueSimConfig& cfg) noexcept {
        QueueOrderState& st = side_state(side);
        if (st.active && st.cancel_in_flight) {
            cancel_slot(side) = st;
        }
        st.active = true;
        st.cid = cid;
        st.side = side;
        st.price = price;
        st.orig_qty = qty;
        st.rem_qty = qty;
        st.live_from_ns = now_ns + std::max<int64_t>(0, cfg.order_latency_ns);
        st.cancel_in_flight = false;
        st.cancel_done_ns = 0;
        st.q_ahead = estimate_initial_queue(side, price, tick, cur_bid, cur_bid_qty, cur_ask, cur_ask_qty, cfg);
    }

    /// 原地改单：若同价且仅减量，严格保留排队位置 q_ahead；改价或加量则重置队尾。
    void on_amend(mm::ClientId cid, mm::Side side, double new_price, double new_qty,
                  double tick, double cur_bid, double cur_bid_qty,
                  double cur_ask, double cur_ask_qty,
                  int64_t now_ns, const QueueSimConfig& cfg, QueueSimStats& stats) noexcept {
        QueueOrderState& st = side_state(side);
        if (!st.active || st.cid != cid) {
            on_place(cid, side, new_price, new_qty, tick, cur_bid, cur_bid_qty, cur_ask, cur_ask_qty, now_ns, cfg);
            return;
        }
        const double filled_so_far = std::max(0.0, st.orig_qty - st.rem_qty);
        const double new_rem = std::max(0.0, new_qty - filled_so_far);
        if (new_rem <= 1e-12) {
            st.reset();
            return;
        }
        const bool same_price = std::fabs(new_price - st.price) < std::max(1e-9, tick * 0.25);
        if (same_price && new_qty <= st.orig_qty + 1e-12) {
            // 同价减量：严格保留排队优先权（q_ahead 不变）
            st.orig_qty = new_qty;
            st.rem_qty = new_rem;
            st.cancel_in_flight = false;
            ++stats.queue_priority_kept;
        } else {
            // 改价或加量：失去队首位置，重新排至队尾并计入网络延迟
            st.price = new_price;
            st.orig_qty = new_qty;
            st.rem_qty = new_rem;
            st.live_from_ns = now_ns + std::max<int64_t>(0, cfg.order_latency_ns);
            st.cancel_in_flight = false;
            st.q_ahead = estimate_initial_queue(side, new_price, tick, cur_bid, cur_bid_qty, cur_ask, cur_ask_qty, cfg);
        }
    }

    /// 撤单发出：若配置了撤单在途延迟，则在 [now_ns, now_ns + cancel_latency_ns] 期间保持竞态暴露。
    void on_cancel(mm::Side side, mm::ClientId cid, int64_t now_ns, const QueueSimConfig& cfg) noexcept {
        QueueOrderState& st = side_state(side);
        if (!st.active || st.cid != cid) return;
        if (cfg.cancel_latency_ns <= 0) {
            st.reset();
            return;
        }
        st.cancel_in_flight = true;
        st.cancel_done_ns = now_ns + cfg.cancel_latency_ns;
    }

    /// 收到新一帧期权 BBO + 挂单量，推进双侧队列（含独立撤单在途槽位）并输出最多 4 笔成交。
    void on_bbo_update(double prev_bid, double prev_bid_qty, double prev_ask, double prev_ask_qty,
                       double cur_bid, double cur_bid_qty, double cur_ask, double cur_ask_qty,
                       double tick, int64_t now_ns, const QueueSimConfig& cfg,
                       QueueSimStats& stats,
                       QueueFillResult& out_buy, QueueFillResult& out_sell,
                       QueueFillResult* out_buy_race = nullptr,
                       QueueFillResult* out_sell_race = nullptr) noexcept {
        out_buy = step_side(buy_, prev_bid, prev_bid_qty, cur_bid, cur_bid_qty, cur_ask, tick, now_ns, cfg, stats);
        out_sell = step_side(sell_, prev_ask, prev_ask_qty, cur_ask, cur_ask_qty, cur_bid, tick, now_ns, cfg, stats);
        const auto rb = step_side(buy_canceling_, prev_bid, prev_bid_qty, cur_bid, cur_bid_qty, cur_ask, tick, now_ns, cfg, stats);
        const auto rs = step_side(sell_canceling_, prev_ask, prev_ask_qty, cur_ask, cur_ask_qty, cur_bid, tick, now_ns, cfg, stats);
        if (out_buy_race) *out_buy_race = rb;
        if (out_sell_race) *out_sell_race = rs;
    }

private:
    static double estimate_initial_queue(mm::Side side, double price, double tick,
                                         double cur_bid, double cur_bid_qty,
                                         double cur_ask, double cur_ask_qty,
                                         const QueueSimConfig& cfg) noexcept {
        const double t = std::max(1e-6, tick);
        if (side == mm::Side::Buy) {
            if (cur_bid <= 0.0 || price > cur_bid + t * 0.25) return 0.0;  // 价优排最前
            if (std::fabs(price - cur_bid) <= t * 0.25) return std::max(0.0, cur_bid_qty);  // 排在当前买一队尾
            const double ticks_behind = std::max(1.0, (cur_bid - price) / t);
            return std::max(0.0, cur_bid_qty) + ticks_behind * cfg.hidden_depth_per_tick;
        } else {
            if (cur_ask <= 0.0 || price < cur_ask - t * 0.25) return 0.0;  // 价优排最前
            if (std::fabs(price - cur_ask) <= t * 0.25) return std::max(0.0, cur_ask_qty);  // 排在当前卖一队尾
            const double ticks_behind = std::max(1.0, (price - cur_ask) / t);
            return std::max(0.0, cur_ask_qty) + ticks_behind * cfg.hidden_depth_per_tick;
        }
    }

    static QueueFillResult step_side(QueueOrderState& st,
                                     double prev_same_px, double prev_same_qty,
                                     double cur_same_px, double cur_same_qty,
                                     double cur_opp_px, double tick,
                                     int64_t now_ns, const QueueSimConfig& cfg,
                                     QueueSimStats& stats) noexcept {
        QueueFillResult res{};
        if (!st.active) return res;

        // 1) 若在途撤单已抵达撮合引擎，正式清除挂单
        if (st.cancel_in_flight && now_ns >= st.cancel_done_ns) {
            st.reset();
            return res;
        }
        // 2) 新挂单尚未抵达撮合引擎（网络在途），不可成交
        if (now_ns < st.live_from_ns) return res;

        const double eps = std::max(1e-9, tick * 0.25);
        const bool is_buy = (st.side == mm::Side::Buy);
        // 严格穿价（对手价 <= 我方买价，或对手价 >= 我方卖价）
        const bool crossed = is_buy ? (cur_opp_px > 0.0 && cur_opp_px <= st.price + 1e-9)
                                    : (cur_opp_px > 0.0 && cur_opp_px >= st.price - 1e-9);
        // 真实同侧击穿：必须伴随盘口最优价本身向不利方向移动（杜绝价优单在盘口静止时被误判成交！）
        const bool book_moved_through = is_buy
            ? (prev_same_px > 0.0 && cur_same_px > 0.0 && cur_same_px < prev_same_px - eps && cur_same_px < st.price - eps)
            : (prev_same_px > 0.0 && cur_same_px > 0.0 && cur_same_px > prev_same_px + eps && cur_same_px > st.price + eps);

        // Case A：对手盘穿价或盘口真实向不利方向击穿我方价位 → 全额扫盘成交
        if (crossed || book_moved_through) {
            res.filled = true;
            res.full_fill = true;
            res.toxic_race = st.cancel_in_flight;
            res.cid = st.cid;
            res.side = st.side;
            res.fill_px = st.price;
            res.fill_qty = st.rem_qty;
            res.cum_filled = st.orig_qty;
            if (st.cancel_in_flight) ++stats.toxic_race_fills;
            else ++stats.sweep_cross_fills;
            st.reset();
            return res;
        }

        // Case B：我方挂单正处于同侧最优档（Touch），依据挂单量缩减推进排队位置
        const bool at_touch = (cur_same_px > 0.0 && std::fabs(cur_same_px - st.price) <= eps);
        const bool was_at_touch = (prev_same_px > 0.0 && std::fabs(prev_same_px - st.price) <= eps);
        if (at_touch && was_at_touch) {
            const double dq = prev_same_qty - cur_same_qty;
            if (dq > 1e-12) {
                const double alpha = std::clamp(cfg.trade_depletion_ratio, 0.0, 1.0);
                const double trade_vol = alpha * dq;
                const double frac_ahead = (prev_same_qty > 1e-12)
                    ? std::clamp(st.q_ahead / prev_same_qty, 0.0, 1.0)
                    : 1.0;
                const double cancel_ahead = (1.0 - alpha) * dq * frac_ahead;
                // 关键修正：前置撤单仅缩减排队位置 q_ahead 至 0，绝不可把撤单量算作我方成交！
                // 只有真实前端主动成交量 trade_vol 穿透剩余队列时才触发被动成交。
                const double q_after_cancel = std::max(0.0, st.q_ahead - cancel_ahead);
                const double new_q = q_after_cancel - trade_vol;

                if (new_q < -1e-12) {
                    const double available = -new_q;
                    const double fill_q = std::min(st.rem_qty, available);
                    if (fill_q > 1e-9) {
                        res.filled = true;
                        res.toxic_race = st.cancel_in_flight;
                        res.cid = st.cid;
                        res.side = st.side;
                        res.fill_px = st.price;
                        res.fill_qty = fill_q;
                        st.rem_qty -= fill_q;
                        res.cum_filled = std::max(0.0, st.orig_qty - st.rem_qty);
                        st.q_ahead = 0.0;
                        if (st.rem_qty <= 1e-9) {
                            res.full_fill = true;
                            if (st.cancel_in_flight) ++stats.toxic_race_fills;
                            else ++stats.passive_queue_fills;
                            st.reset();
                        } else {
                            res.full_fill = false;
                            ++stats.partial_fills;
                            if (st.cancel_in_flight) ++stats.toxic_race_fills;
                            else ++stats.passive_queue_fills;
                        }
                        return res;
                    }
                } else {
                    // 尚未轮到我方，推进队列并钳制不超过当前展示挂单量
                    st.q_ahead = std::min(std::max(0.0, new_q), std::max(0.0, cur_same_qty));
                }
            }
        } else if (at_touch && !was_at_touch) {
            // 盘口刚移回我方价位（此前我们是价优单或后台单），以当前展示量下限平滑更新
            st.q_ahead = std::min(st.q_ahead, std::max(0.0, cur_same_qty));
        }
        return res;
    }

    QueueOrderState& cancel_slot(mm::Side s) noexcept {
        return s == mm::Side::Buy ? buy_canceling_ : sell_canceling_;
    }

    QueueOrderState buy_{};
    QueueOrderState sell_{};
    QueueOrderState buy_canceling_{};
    QueueOrderState sell_canceling_{};
};

}  // namespace options
