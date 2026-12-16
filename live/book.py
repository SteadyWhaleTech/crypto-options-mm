"""链聚合希腊字母账簿与币种统一层（linear USDT / inverse 币本位）。

设计原则：
1. 引擎内部定价、希腊字母、组合风险、现金与权益**一律以 USD（线性名义）**计量：
   - Binance eapi（USDT 线性期权）：交易所报价本身即 USD/USDT，直接进 Black-76；
   - Deribit（币本位反向期权）：通过 ``pricing.inverse_to_linear`` 把币价换算为 USD
     后统一进 Black-76 与组合账簿，报单前再换回币价。
2. 账簿逐合约维护隐含波动率（Newton-Raphson + 二分保底）、单张希腊字母与持仓，
   并线性聚合为组合 ``Greeks``，直接喂给 ``crypto_options_mm.hedge.hedge_target``。
"""

from __future__ import annotations

from dataclasses import dataclass, field
from typing import Literal, Mapping

from crypto_options_mm.pricing import Greeks, black76_greeks, inverse_to_linear
from crypto_options_mm.shadow import SpotVolModel, shadow_delta, shadow_gamma, shadow_vanna

SettlementMode = Literal["linear", "inverse"]

ZERO_GREEKS = Greeks(0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0)


# ---------- 币种换算（交易所报价货币 <-> 内部线性 USD） ----------

def venue_price_to_usd(
    price_venue: float,
    spot: float,
    settlement: SettlementMode = "linear",
) -> float:
    """将单单位标的的交易所期权报价换算为线性 USD 价格。

    - ``linear``（Binance eapi）：报价本就是 USDT/USD，原样返回。
    - ``inverse``（Deribit）：报价为标的币（如 BTC），乘以 ``spot`` 换为 USD。
    """
    if settlement == "linear":
        return price_venue
    if settlement == "inverse":
        if spot <= 0:
            raise ValueError("spot must be positive for inverse settlement")
        return inverse_to_linear(price_venue, spot, multiplier=1.0)
    raise ValueError(f"unsupported settlement mode: {settlement!r}")


def usd_to_venue_price(
    price_usd: float,
    spot: float,
    settlement: SettlementMode = "linear",
) -> float:
    """将内部线性 USD 价格换回交易所报价货币。"""
    if settlement == "linear":
        return price_usd
    if settlement == "inverse":
        if spot <= 0:
            raise ValueError("spot must be positive for inverse settlement")
        return price_usd / spot
    raise ValueError(f"unsupported settlement mode: {settlement!r}")


# ---------- 隐含波动率反推（Newton-Raphson + 二分保底） ----------

def implied_vol(
    price_usd: float,
    forward: float,
    strike: float,
    tau: float,
    r: float,
    kind: Literal["call", "put"],
    lo: float = 0.01,
    hi: float = 5.0,
    tol: float = 1e-8,
    max_newton: int = 12,
    bisect_iters: int = 40,
) -> float:
    """由线性 USD 期权价格反推 Black-76 隐含波动率。

    优先使用带区间保护的 Newton-Raphson（利用精确 Vega，通常 3~5 步收敛到 1e-8），
    在 Vega 过小或越界时自动退回二分步，保证单调收敛。
    """
    if price_usd <= 0.0 or tau <= 0.0 or forward <= 0.0 or strike <= 0.0:
        return lo

    g_lo = black76_greeks(forward, strike, tau, lo, r, kind)
    if g_lo.price >= price_usd:
        return lo
    g_hi = black76_greeks(forward, strike, tau, hi, r, kind)
    if g_hi.price <= price_usd:
        return hi

    a, b = lo, hi
    sigma = 0.5 * (a + b)

    for _ in range(max_newton):
        g = black76_greeks(forward, strike, tau, sigma, r, kind)
        diff = g.price - price_usd
        if abs(diff) <= tol * max(1.0, price_usd):
            return sigma
        if diff < 0.0:
            a = sigma
        else:
            b = sigma
        if g.vega > 1e-12:
            cand = sigma - diff / g.vega
            if a < cand < b:
                sigma = cand
                continue
        sigma = 0.5 * (a + b)

    # 二分保底
    for _ in range(bisect_iters):
        mid = 0.5 * (a + b)
        if b - a <= tol:
            return mid
        if black76_greeks(forward, strike, tau, mid, r, kind).price < price_usd:
            a = mid
        else:
            b = mid
    return 0.5 * (a + b)


# ---------- 逐合约快照与链聚合账簿 ----------

@dataclass(frozen=True)
class ContractSnapshot:
    """单个期权合约在当前时刻的定价与希腊字母快照（均按 1 单位标的线性 USD 计）。"""

    instrument: str
    strike: float
    kind: Literal["call", "put"]
    tau: float
    contract_size: float
    iv: float
    mark_usd: float
    greeks: Greeks


@dataclass(frozen=True)
class PortfolioGreeks:
    """整条期权链按持仓与合约乘数聚合后的组合希腊字母（线性 USD 口径）。"""

    total: Greeks                       # 可直接喂给 hedge_target(total, spot_model, risk_model)
    option_mv_usd: float                # 按 mark_usd 估值的期权持仓市值（USD）
    gross_contracts: float              # sum(|qty|)
    net_contracts: float                # sum(qty)
    by_instrument: dict[str, Greeks] = field(default_factory=dict)

    def shadow_summary(self, model: SpotVolModel) -> dict[str, float]:
        """返回组合在给定现货-波动率联动模型下的影子希腊字母摘要。"""
        return {
            "delta": self.total.delta,
            "shadow_delta": shadow_delta(self.total, model),
            "gamma": self.total.gamma,
            "shadow_gamma": shadow_gamma(self.total, model),
            "vega": self.total.vega,
            "theta": self.total.theta,
            "vanna": self.total.vanna,
            "shadow_vanna": shadow_vanna(self.total, model),
            "vomma": self.total.vomma,
            "option_mv_usd": self.option_mv_usd,
        }


def scale_greeks(g: Greeks, factor: float) -> Greeks:
    return Greeks(
        price=g.price * factor,
        delta=g.delta * factor,
        gamma=g.gamma * factor,
        vega=g.vega * factor,
        theta=g.theta * factor,
        rho=g.rho * factor,
        vanna=g.vanna * factor,
        vomma=g.vomma * factor,
    )


def add_greeks(a: Greeks, b: Greeks) -> Greeks:
    return Greeks(
        price=a.price + b.price,
        delta=a.delta + b.delta,
        gamma=a.gamma + b.gamma,
        vega=a.vega + b.vega,
        theta=a.theta + b.theta,
        rho=a.rho + b.rho,
        vanna=a.vanna + b.vanna,
        vomma=a.vomma + b.vomma,
    )


@dataclass
class GreeksBook:
    """维护整条期权链的逐合约快照并聚合组合希腊字母。"""

    settlement: SettlementMode = "linear"
    snapshots: dict[str, ContractSnapshot] = field(default_factory=dict)

    def update_contract(
        self,
        instrument: str,
        strike: float,
        kind: Literal["call", "put"],
        tau: float,
        forward: float,
        r: float = 0.0,
        mid_venue: float | None = None,
        iv_fallback: float = 0.6,
        contract_size: float = 1.0,
    ) -> ContractSnapshot:
        """刷新单个合约的 IV 与 Black-76 希腊字母（自动完成币种统一）。"""
        if forward <= 0.0 or strike <= 0.0 or tau <= 0.0:
            snap = ContractSnapshot(
                instrument=instrument,
                strike=strike,
                kind=kind,
                tau=tau,
                contract_size=contract_size,
                iv=iv_fallback,
                mark_usd=0.0,
                greeks=ZERO_GREEKS,
            )
            self.snapshots[instrument] = snap
            return snap

        sigma = iv_fallback
        mark_usd: float | None = None
        if mid_venue is not None and mid_venue > 0.0:
            mark_usd = venue_price_to_usd(mid_venue, forward, self.settlement)
            iv_est = implied_vol(mark_usd, forward, strike, tau, r, kind)
            # 若盘口中间价贴近或低于内在价值导致反推贴边，回退至 iv_fallback 避免希腊字母失真
            sigma = iv_fallback if (iv_est <= 0.01 + 1e-9 or iv_est >= 5.0 - 1e-9) else iv_est

        g = black76_greeks(
            forward=forward,
            strike=strike,
            tau=tau,
            sigma=sigma,
            r=r,
            kind=kind,
        )
        snap = ContractSnapshot(
            instrument=instrument,
            strike=strike,
            kind=kind,
            tau=tau,
            contract_size=contract_size,
            iv=sigma,
            mark_usd=mark_usd if mark_usd is not None else g.price,
            greeks=g,
        )
        self.snapshots[instrument] = snap
        return snap

    def get(self, instrument: str) -> ContractSnapshot | None:
        return self.snapshots.get(instrument)

    def aggregate(self, positions: Mapping[str, float]) -> PortfolioGreeks:
        """按逐合约持仓数量 * contract_size 线性聚合整条链的希腊字母与市值。"""
        total = ZERO_GREEKS
        option_mv_usd = 0.0
        gross = 0.0
        net = 0.0
        by_inst: dict[str, Greeks] = {}

        for name, qty in positions.items():
            if qty == 0.0:
                continue
            snap = self.snapshots.get(name)
            if snap is None:
                continue
            units = qty * snap.contract_size
            contrib = scale_greeks(snap.greeks, units)
            total = add_greeks(total, contrib)
            option_mv_usd += units * snap.mark_usd
            gross += abs(qty)
            net += qty
            by_inst[name] = contrib

        return PortfolioGreeks(
            total=total,
            option_mv_usd=option_mv_usd,
            gross_contracts=gross,
            net_contracts=net,
            by_instrument=by_inst,
        )
