"""Monte Carlo harness for comparing hedge policies under normal / stress regimes.

Policies
--------
delta_only   hedge Black-Scholes delta (the naive baseline)
shadow       hedge Delta_shadow (vega * beta slippage correction)
mv_full      hedge Delta_hedge + expected-return tilt, with jump risk priced
             into the effective variance (the paper's rationalisation)

The harness simulates a market maker who has sold options to clients and hedges
in the futures market at each minute.  It records realised hedge error, P&L
volatility and the retained net delta.  Under a stress regime with positive
futures drift, ``mv_full`` retains more delta and reduces hedge-trading cost,
matching the paper's April 2025 finding.
"""

from __future__ import annotations

import math
import random
from dataclasses import dataclass, field
from typing import Literal

from .hedge import RiskModel, hedge_band, hedge_target
from .pricing import Greeks, black76_greeks
from .shadow import SpotVolModel, hedge_delta, shadow_delta

Policy = Literal["delta_only", "shadow", "mv_full"]


@dataclass(frozen=True)
class SimConfig:
    seed: int = 42
    steps: int = 2000
    dt: float = 1.0 / (365.0 * 24.0 * 60.0)
    forward0: float = 100_000.0
    strike: float = 100_000.0
    tau: float = 30.0 / 365.0
    sigma0: float = 0.55
    base_rate: float = 0.05
    contract_size: float = 0.01   # BTC per linear option unit
    hedge_band: float = 0.002     # in underlying units
    min_trade: float = 0.0
    is_call: bool = True
    n_short: int = 50             # contracts sold to clients
    stress: bool = False


@dataclass
class SimResult:
    policy: str
    pnl: list[float] = field(default_factory=list)
    hedge_error: list[float] = field(default_factory=list)
    net_delta: list[float] = field(default_factory=list)
    turnover: float = 0.0

    @property
    def total_pnl(self) -> float:
        return sum(self.pnl)

    @property
    def pnl_std(self) -> float:
        if len(self.pnl) < 2:
            return 0.0
        m = sum(self.pnl) / len(self.pnl)
        return math.sqrt(sum((x - m) ** 2 for x in self.pnl) / (len(self.pnl) - 1))

    @property
    def mean_abs_hedge_error(self) -> float:
        return sum(abs(x) for x in self.edge_clean()) / max(len(self.pnl), 1)

    def edge_clean(self) -> list[float]:
        return self.hedge_error[: len(self.pnl)]


def _regime(cfg: SimConfig) -> tuple[float, float, SpotVolModel, RiskModel]:
    if cfg.stress:
        # "Liberation day" style: jump risk up, vol-spot beta more negative,
        # expected futures drift positive (retaining long delta is rewarded).
        spot_model = SpotVolModel(
            spot_drift=-0.4,
            vol_drift=0.9,
            spot_vol_beta=-0.0000025,
            forward=cfg.forward0,
            dt=cfg.dt,
            jump_intensity=60.0,
            jump_mean_frac=-0.0004,
        )
        risk = RiskModel(
            risk_aversion=1.0,
            futures_sigma=0.95,
            jump_intensity=60.0,
            jump_mean=-0.0004,
            jump_sigma=0.006,
            basis_sigma=0.02,
            futures_drift=0.35,
        )
    else:
        spot_model = SpotVolModel(
            spot_drift=0.05,
            vol_drift=0.0,
            spot_vol_beta=-0.0000015,
            forward=cfg.forward0,
            dt=cfg.dt,
            jump_intensity=2.0,
            jump_mean_frac=0.0,
        )
        risk = RiskModel(
            risk_aversion=1.5,
            futures_sigma=0.6,
            jump_intensity=2.0,
            jump_mean=0.0,
            jump_sigma=0.004,
            basis_sigma=0.005,
            futures_drift=0.02,
        )
    return cfg.sigma0, cfg.base_rate, spot_model, risk


def simulate(cfg: SimConfig, policy: Policy) -> SimResult:
    """Run one hedge policy over a simulated minute-level path."""
    if policy not in ("delta_only", "shadow", "mv_full"):
        raise ValueError(f"unknown policy: {policy}")

    rng = random.Random(cfg.seed)
    _, _, sm_base, risk = _regime(cfg)
    res = SimResult(policy=policy)
    F = cfg.forward0
    sigma = cfg.sigma0
    futures_pos = 0.0
    remaining_tau = cfg.tau

    for step in range(cfg.steps):
        # Update local model with current forward/vol.
        sm = SpotVolModel(
            spot_drift=sm_base.spot_drift,
            vol_drift=sm_base.vol_drift,
            spot_vol_beta=sm_base.spot_vol_beta,
            forward=F,
            dt=cfg.dt,
            jump_intensity=sm_base.jump_intensity,
            jump_mean_frac=sm_base.jump_mean_frac,
        )
        g = black76_greeks(F, cfg.strike, remaining_tau, sigma, cfg.base_rate,
                           "call" if cfg.is_call else "put")
        book = _scale(g, -cfg.n_short * cfg.contract_size)

        if policy == "delta_only":
            target = -book.delta
        elif policy == "shadow":
            target = -shadow_delta(book, sm)
        else:
            plan = hedge_target(book, sm, risk)
            plan = hedge_band(plan, futures_pos, cfg.hedge_band, cfg.min_trade)
            target = plan.target_futures

        trade = target - futures_pos
        F_before, sigma_before = F, sigma
        F, sigma = _step(F, sigma, cfg, sm_base, risk, rng)
        remaining_tau = max(remaining_tau - cfg.dt, 1e-6)

        g_new = black76_greeks(F, cfg.strike, remaining_tau, sigma, cfg.base_rate,
                               "call" if cfg.is_call else "put")
        book_new = _scale(g_new, -cfg.n_short * cfg.contract_size)
        d_option = book_new.price - book.price  # USD, already scaled by contract qty
        # Futures P&L: position is in underlying units, so multiply by dF.
        d_futures = futures_pos * (F - F_before)
        res.pnl.append(d_option + d_futures - abs(trade) * cfg.forward0 * 0.00001)
        res.hedge_error.append(book_new.delta - futures_pos)
        res.net_delta.append(book_new.delta - futures_pos)
        res.turnover += abs(trade)
        futures_pos = target

        # Keep sigma in a sane range.
        sigma = min(max(sigma, 0.05), 3.0)

    return res


def _scale(g: Greeks, qty: float) -> Greeks:
    return Greeks(*(getattr(g, f) * qty for f in
                    ("price", "delta", "gamma", "vega", "theta", "rho", "vanna", "vomma")))


def _step(F: float, sigma: float, cfg: SimConfig, sm: SpotVolModel,
          risk: RiskModel, rng: random.Random) -> tuple[float, float]:
    sqdt = math.sqrt(cfg.dt)
    z_s = rng.gauss(0.0, 1.0)
    z_v = rng.gauss(0.0, 1.0)
    rho = -0.4 if cfg.stress else -0.2
    vol_of_vol = 0.6 if cfg.stress else 0.4

    # Jump component.
    n_jumps = _poisson(rng, sm.jump_intensity * cfg.dt)
    jump = 0.0
    for _ in range(n_jumps):
        jump += sm.jump_mean_frac + rng.gauss(0.0, 0.004 if cfg.stress else 0.002)

    ret = (sm.spot_drift - 0.5 * risk.futures_sigma**2) * cfg.dt \
        + risk.futures_sigma * sqdt * z_s + jump
    F_new = F * math.exp(ret)

    vol_shock = sm.vol_drift * cfg.dt \
        + vol_of_vol * (rho * z_s + math.sqrt(1 - rho * rho) * z_v) * sqdt \
        + sm.jump_intensity * cfg.dt * sm.jump_mean_frac
    sigma_new = sigma + vol_shock + sm.spot_vol_beta * (F_new - F)
    return F_new, sigma_new


def _poisson(rng: random.Random, lam: float) -> int:
    """Knuth's algorithm for small lambda (no numpy dependency)."""
    if lam <= 0:
        return 0
    limit = math.exp(-lam)
    k, p = 0, 1.0
    while p > limit:
        k += 1
        p *= rng.random()
    return k - 1


def compare(cfg: SimConfig | None = None) -> list[SimResult]:
    cfg = cfg or SimConfig()
    return [simulate(cfg, p) for p in ("delta_only", "shadow", "mv_full")]
