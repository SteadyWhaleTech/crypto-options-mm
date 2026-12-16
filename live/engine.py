"""期权做市实盘引擎（链聚合希腊字母账簿 + 线性 USD 统一口径）。

每一拍：
1. 用上一拍挂出的报价对照当前 BBO 做纸面成交结算（OMS 累计量去重，USD 统一记账）；
2. 用当前 BBO 中间价换算为 USD 后反推 IV，Black-76 重算整条链各合约希腊字母并聚合组合账簿；
3. QuoteEngine 产出双边报价（USD）→ 换算交易所报价货币并贴 tick/step → 过 RiskGate 后由 OMS 按 (合约, 方向) 挂/撤；
4. 用整条链聚合后的组合 Greeks 喂给影子 Delta + 均值-方差对冲，得到期货目标仓位，超区间则对冲；
5. 盯市权益（USD）、亏损/回撤/markout 检查，JSONL 记账并原子落盘（含组合希腊字母快照）。

定价、影子 Delta、对冲口径全部复用 crypto_options_mm 研究层。
"""

from __future__ import annotations

import time
from dataclasses import dataclass, field
from typing import Literal

from crypto_options_mm.pricing import Greeks
from crypto_options_mm.shadow import SpotVolModel
from crypto_options_mm.hedge import RiskModel, hedge_band, hedge_target
from crypto_options_mm.marketmaker import QuoteEngine

from .book import (
    GreeksBook,
    PortfolioGreeks,
    SettlementMode,
    ZERO_GREEKS,
    implied_vol,
    usd_to_venue_price,
    venue_price_to_usd,
)
from .journal import Journal
from .oms import Oms, OrderState, Side
from .paper import passive_fill
from .quantize import round_step_down, round_tick
from .risk import RiskGate, RiskLimits
from .venue import BBO, VenueAdapter, PaperVenue


# 兼容旧符号：委托给 book.implied_vol（Newton-Raphson + 二分保底）
def implied_vol_bisect(mid: float, forward: float, strike: float, tau: float,
                      r: float, kind: Literal["call", "put"], lo: float = 0.01, hi: float = 5.0,
                      iters: int = 40) -> float:
    """由线性 USD 期权中间价反推 IV。"""
    return implied_vol(mid, forward, strike, tau, r, kind, lo=lo, hi=hi, bisect_iters=iters)


@dataclass
class InstrumentSpec:
    instrument: str
    strike: float
    kind: Literal["call", "put"]
    tau: float                  # 到期时间（年）
    iv_fallback: float = 0.6    # 无 BBO 或反推失败时的波动率
    lot: float = 0.1            # 单笔目标张数
    tick: float = 0.0001        # 交易所报价货币的最小价格变动
    step: float = 0.1           # 交易所最小数量步长
    contract_size: float = 1.0  # 每张合约对应的标的单位（Binance BTC 期权=1.0）


@dataclass
class EngineSettings:
    # 结算口径：linear=USDT 线性（Binance eapi）；inverse=币本位反向（Deribit）
    settlement: SettlementMode = "linear"
    # 报价（对接 QuoteEngine，内部一律以线性 USD 计）
    base_half_spread: float = 5.0
    gamma_risk: float = 0.0
    vega_risk: float = 0.0
    inventory_skew: float = 0.0
    max_inventory: float = 100.0
    max_size: float = 1.0
    # 现货-波动率联动（ShadowDelta）
    spot_vol_beta: float = -2e-6
    spot_drift: float = 0.0
    vol_drift: float = 0.0
    # 均值-方差对冲（RiskModel）
    futures_drift: float = 0.0
    futures_sigma: float = 0.6
    jump_intensity: float = 0.0
    jump_mean: float = 0.0
    jump_sigma: float = 0.0
    basis_sigma: float = 0.0
    risk_aversion: float = 1.0
    hedge_band: float = 0.05     # 期货对冲不交易区间（标的单位，如 BTC）
    r: float = 0.0
    fee_bps: float = 1.0


@dataclass
class MmEngine:
    venue: VenueAdapter
    specs: dict[str, InstrumentSpec]
    settings: EngineSettings = field(default_factory=EngineSettings)
    limits: RiskLimits = field(default_factory=RiskLimits)
    journal: Journal | None = None
    oms: Oms = field(default_factory=Oms)
    risk: RiskGate = field(default_factory=RiskGate)
    futures_pos: float = 0.0
    _prev_underlying_mid: float | None = None
    _startup_anchor_usd: float = 0.0
    _greeks: dict[str, Greeks] = field(default_factory=dict)
    book: GreeksBook = field(init=False)
    portfolio: PortfolioGreeks = field(
        default_factory=lambda: PortfolioGreeks(ZERO_GREEKS, 0.0, 0.0, 0.0)
    )
    halted: bool = False
    halt_reason: str = ""

    def __post_init__(self):
        self.oms.fee_bps = self.settings.fee_bps
        self.oms.max_open = max(self.oms.max_open, self.limits.max_open_orders)
        self.risk.limits = self.limits
        self.book = GreeksBook(settlement=self.settings.settlement)
        self._quoter = QuoteEngine(
            base_half_spread=self.settings.base_half_spread,
            gamma_risk=self.settings.gamma_risk,
            vega_risk=self.settings.vega_risk,
            inventory_skew=self.settings.inventory_skew,
            max_inventory=self.settings.max_inventory,
            max_size=self.settings.max_size,
        )

    # ---------- 市场输入与链聚合希腊字母 ----------

    def _spot_model(self, forward: float) -> SpotVolModel:
        s = self.settings
        return SpotVolModel(
            spot_drift=s.spot_drift,
            vol_drift=s.vol_drift,
            spot_vol_beta=s.spot_vol_beta,
            forward=forward,
        )

    def _is_paper_venue(self) -> bool:
        return isinstance(self.venue, PaperVenue) or bool(getattr(self.venue, "dry_run", False))

    def anchor_startup_positions(self, option_bbos: dict[str, BBO], underlying: BBO) -> None:
        """实盘启动对账后锚定既有期权持仓市值，避免历史仓位计为虚假本会话盈亏。"""
        positions = self.venue.positions()
        self.update_greeks(option_bbos, underlying, positions=positions)
        self._startup_anchor_usd = self.portfolio.option_mv_usd
        if underlying.mid > 0.0:
            self._prev_underlying_mid = underlying.mid

    def update_greeks(
        self,
        option_bbos: dict[str, BBO],
        underlying: BBO,
        positions: dict[str, float] | None = None,
    ) -> PortfolioGreeks:
        f = underlying.mid
        if f <= 0.0:
            return self.portfolio
        for name, spec in self.specs.items():
            bbo = option_bbos.get(name)
            mid_venue = (
                bbo.mid if (bbo is not None and bbo.bid > 0 and bbo.ask >= bbo.bid) else None
            )
            snap = self.book.update_contract(
                instrument=name,
                strike=spec.strike,
                kind=spec.kind,
                tau=spec.tau,
                forward=f,
                r=self.settings.r,
                mid_venue=mid_venue,
                iv_fallback=spec.iv_fallback,
                contract_size=spec.contract_size,
            )
            self._greeks[name] = snap.greeks
        pos_map = self.venue.positions() if positions is None else positions
        self.portfolio = self.book.aggregate(pos_map)
        return self.portfolio

    # ---------- 成交结算 ----------

    def settle_fills(self, option_bbos: dict[str, BBO], now_ns: int,
                     underlying: BBO | None = None) -> int:
        # 仅在纸面或 dry_run 模式下做本地被动撮合；实盘绝不可编造虚假成交！
        if not self._is_paper_venue():
            return 0
        fills = 0
        f = (underlying.mid if underlying is not None else self.venue.underlying_bbo().mid) or 1.0
        for o in list(self.oms.for_each_open()):
            if o.state is not OrderState.LIVE:
                continue
            inst = o.instrument
            if not inst:
                continue
            bbo = option_bbos.get(inst)
            if bbo is None or not passive_fill(o.side.value, o.price, bbo):
                continue
            spec = self.specs.get(inst)
            csize = spec.contract_size if spec else 1.0
            price_usd = venue_price_to_usd(o.price, f, self.settings.settlement)
            delta = self.oms.apply_fill(
                o.client_id, o.price, o.qty,
                price_usd=price_usd, contract_size=csize,
            )
            if delta > 0:
                if isinstance(self.venue, PaperVenue):
                    self.venue.settle_fill(
                        o.exch_id, o.side.value, o.price, delta,
                        price_usd=price_usd, contract_size=csize,
                    )
                snap = self.book.get(inst)
                unit_delta = snap.greeks.delta if snap is not None else 0.0
                self.risk.on_fill_markout_contract(inst, o.side, price_usd, f, unit_delta, now_ns)
                fills += 1
                self._log("fill", instrument=inst, side=o.side.value,
                          price=o.price, price_usd=price_usd,
                          qty=delta, client_id=o.client_id)
        return fills

    # ---------- 报价 ----------

    def place_quotes(self, option_bbos: dict[str, BBO], now_ns: int,
                     underlying: BBO | None = None,
                     positions: dict[str, float] | None = None) -> None:
        pos_map = self.venue.positions() if positions is None else positions
        u_bbo = underlying if underlying is not None else self.venue.underlying_bbo()
        f = u_bbo.mid
        if f <= 0.0:
            return
        # 真实墙钟时间戳（Unix epoch >= 1e18 ns）超龄即撤单停报
        if u_bbo.ts_ns >= 1_000_000_000_000_000_000 and self.risk.book_stale(u_bbo.ts_ns, now_ns):
            for o in list(self.oms.for_each_open()):
                self._cancel_working(o)
            return
        spot_model = self._spot_model(f)
        net_pos = sum(pos_map.values())
        scale = self.risk.size_scale(now_ns)

        for name, spec in self.specs.items():
            snap = self.book.get(name)
            if snap is None:
                continue
            inventory = pos_map.get(name, 0.0)
            q = self._quoter.quote(snap.greeks, inventory, spot_model)
            for side, price_usd, side_size in (
                (Side.BUY, q.bid, q.bid_size),
                (Side.SELL, q.ask, q.ask_size),
            ):
                working = self.oms.working(side, name)
                if working is not None and working.state is OrderState.PENDING_CANCEL:
                    continue
                if side_size <= 0.0 or price_usd <= 0.0:
                    if working:
                        self._cancel_working(working)
                    continue
                qty = round_step_down(min(spec.lot, side_size) * scale, spec.step)
                if qty <= 0.0:
                    if working:
                        self._cancel_working(working)
                    continue
                price_venue = round_tick(
                    usd_to_venue_price(price_usd, f, self.settings.settlement),
                    spec.tick,
                    side.value,
                )
                if price_venue <= 0.0:
                    if working:
                        self._cancel_working(working)
                    continue
                # 价格与数量均未变化 → 直接保留挂单，不消耗风控频率预算
                if (
                    working
                    and abs(working.price - price_venue) < spec.tick * 0.5
                    and abs(working.qty - qty) < spec.step * 0.5
                ):
                    continue
                price_usd_q = venue_price_to_usd(price_venue, f, self.settings.settlement)
                eff_open = max(0, self.oms.open_count() - (1 if working else 0))
                reject = self.risk.check_place(
                    side, price_usd_q, qty * spec.contract_size,
                    position=net_pos,
                    mid=snap.mark_usd,
                    open_orders=eff_open,
                    now_ns=now_ns,
                )
                if reject:
                    if working:
                        self._cancel_working(working)
                    continue
                if working:
                    if not self._cancel_working(working):
                        # 撤单未确认前绝不提前发新单，防实盘孤儿挂单
                        continue
                cid = self.oms.alloc_id()
                exch_id = self.venue.place_post_only(name, side.value, qty, price_venue)
                if not exch_id:
                    continue
                if self.oms.insert_pending(side, price_venue, qty, cid, exch_id, instrument=name):
                    self.oms.mark_live(cid)
                    self._log("quote", instrument=name, side=side.value,
                              price=price_venue, price_usd=price_usd_q,
                              qty=qty, client_id=cid)

    def _cancel_working(self, working) -> bool:
        self.oms.mark_pending_cancel(working.client_id)
        try:
            ok = bool(self.venue.cancel(working.exch_id))
        except Exception:
            ok = False
        if ok:
            self.oms.mark_done(working.client_id)
        return ok

    # ---------- 期货对冲腿（基于整条链聚合组合 Greeks） ----------

    def hedge_leg(
        self,
        underlying: BBO,
        now_ns: int,
        positions: dict[str, float] | None = None,
        pure_risk_min: bool = False,
    ) -> None:
        f = underlying.mid
        if f <= 0.0:
            return
        pos_map = self.venue.positions() if positions is None else positions
        self.portfolio = self.book.aggregate(pos_map)
        risk_model = RiskModel(
            risk_aversion=self.settings.risk_aversion,
            futures_sigma=self.settings.futures_sigma,
            jump_intensity=self.settings.jump_intensity,
            jump_mean=self.settings.jump_mean,
            jump_sigma=self.settings.jump_sigma,
            basis_sigma=self.settings.basis_sigma,
            futures_drift=0.0 if pure_risk_min else self.settings.futures_drift,
        )
        plan = hedge_target(self.portfolio.total, self._spot_model(f), risk_model)
        banded = hedge_band(plan, self.futures_pos, band=self.settings.hedge_band)
        trade = banded.trade
        perp_step = float(getattr(self.venue, "perp_step", 0.0) or 0.0)
        if perp_step > 0.0 and trade != 0.0:
            q_abs = round_step_down(abs(trade), perp_step)
            trade = q_abs if trade > 0.0 else -q_abs
        if trade == 0.0:
            if self._prev_underlying_mid is None:
                self._prev_underlying_mid = f
            return
        # 实盘适配器执行真实永续对冲腿下单（需确认返回有效订单号再更新本地期货仓位）
        hedge_oid = ""
        if not isinstance(self.venue, PaperVenue):
            h_side = "BUY" if trade > 0 else "SELL"
            hedge_oid = self.venue.hedge_futures(h_side, abs(trade), price=f)
            if not hedge_oid and not getattr(self.venue, "dry_run", False):
                return
        # 线性 USDT 永续合约按中间价结算已实现盈亏
        if self._prev_underlying_mid and self._prev_underlying_mid > 0.0:
            self.oms.cash += self.futures_pos * (f - self._prev_underlying_mid)
        self.futures_pos += trade
        self._prev_underlying_mid = f
        self._log(
            "hedge",
            port_delta=self.portfolio.total.delta,
            port_gamma=self.portfolio.total.gamma,
            port_vega=self.portfolio.total.vega,
            shadow_component=banded.shadow_component,
            tilt_component=banded.tilt_component,
            target_futures=self.futures_pos,
            delta_trade=trade,
            mid=f,
            order_id=hedge_oid,
        )

    # ---------- 一拍 ----------

    def step(self, option_bbos: dict[str, BBO] | None = None,
             underlying: BBO | None = None,
             now_ns: int | None = None) -> None:
        now_ns = time.time_ns() if now_ns is None else now_ns
        option_bbos = option_bbos or self.venue.option_bbo()
        underlying = underlying or self.venue.underlying_bbo()

        # 1) 纸面/dry_run 结算上一拍挂单（统一 USD 记账）
        self.settle_fills(option_bbos, now_ns, underlying)
        # 每拍只拉取一次持仓快照，避免在实盘每拍重复发 4 次 REST 查询
        positions = self.venue.positions()
        # 2) 重算整条链希腊字母与组合账簿
        self.update_greeks(option_bbos, underlying, positions=positions)
        # 3) 挂/撤报价（按 (合约, 方向) 独立维护）
        if not self.halted:
            self.place_quotes(option_bbos, now_ns, underlying, positions=positions)
        # 4) 按组合净希腊字母对冲永续腿（即使 halted 也保持纯风险最小化对冲，防裸仓漂移）
        has_open_risk = (
            abs(self.portfolio.gross_contracts) > 1e-12 or abs(self.futures_pos) > 1e-12
        )
        if not self.halted or has_open_risk:
            self.hedge_leg(underlying, now_ns, positions=positions, pure_risk_min=self.halted)
        # 5) 盯市与风控：权益亏损/滚动回撤/硬 kill 触发停机；期权 markout 按单合约扣除 Delta 对冲后评估
        equity = self._mark_to_market(option_bbos, underlying)
        self.risk.on_equity(equity, now_ns)
        self.risk.on_options_markout(
            underlying.mid,
            now_ns,
            lambda inst: (self.book.get(inst).mark_usd if self.book.get(inst) is not None else None),
        )
        if self.risk.killed and not self.halted:
            self._halt(self.risk.kill_reason or "risk killed")
        if self.journal:
            f = underlying.mid or 1.0
            self.journal.persist_state({
                "halted": self.halted,
                "halt_reason": self.halt_reason,
                "settlement": self.settings.settlement,
                "futures_pos": self.futures_pos,
                "positions": positions,
                "oms_cash": self.oms.cash,
                "oms_fees": self.oms.fees,
                "equity": equity,
                "portfolio_greeks": self.portfolio.shadow_summary(self._spot_model(f)),
            })

    def _mark_to_market(self, option_bbos: dict[str, BBO], underlying: BBO) -> float:
        futures_mtm = 0.0
        if self._prev_underlying_mid:
            futures_mtm = self.futures_pos * (underlying.mid - self._prev_underlying_mid)
        return (
            self.oms.cash
            - self.oms.fees
            + (self.portfolio.option_mv_usd - self._startup_anchor_usd)
            + futures_mtm
        )

    def _halt(self, reason: str) -> None:
        self.halted = True
        self.halt_reason = reason
        n = self.venue.cancel_all()
        self.oms.cancel_all()
        self._log("halt", reason=reason, cancelled=n)

    def _log(self, event: str, **fields) -> None:
        if self.journal:
            self.journal.log(event, **fields)
