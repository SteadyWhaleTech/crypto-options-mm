"""Mean-variance futures hedging with Gaussian + jump risk and inventory tilt.

Paper's stylised model: the futures hedge separates (i) a risk-minimising
adjustment for nonlinear option exposure from (ii) an expected-return-driven
directional tilt.  During the April 2025 tariff shock the authors find the
futures hedge slope moves from -0.955 to -0.795: market makers deliberately
retain positive net delta rather than mechanically hedging to zero.

Model
-----
Let x be the futures position (units of underlying) and G the option book's
delta to hedge.  One-step P&L:

    dP = (G - x) dF + 0.5 Vomma dsigma^2 + Vanna dF dsigma - cost(x)

Variance of dF is split into a diffusive part sigma_F^2 dt and a compound
Poisson jump part lambda (mu_J^2 + sigma_J^2) dt, plus basis noise.

Minimising Var[dP]/(2 * risk_aversion) - E[dP] gives

    x* = G_shadow + mu_F / (risk_aversion * sigma_eff^2)

where sigma_eff^2 includes both Gaussian and jump second moments, and the
second term is the directional tilt.  A larger expected futures return
(or a lower risk aversion) -> more retained delta.
"""

from __future__ import annotations

from dataclasses import dataclass

from .pricing import Greeks
from .shadow import SpotVolModel, hedge_delta


@dataclass(frozen=True)
class RiskModel:
    """Risk parameters for the mean-variance hedge.

    risk_aversion      lambda (>0); larger -> closer to pure risk minimisation
    futures_sigma      annualised diffusive vol of the futures (decimal)
    jump_intensity     Poisson arrivals per year
    jump_mean          mean jump size in fraction of forward (signed)
    jump_sigma         std of jump size in fraction of forward
    basis_sigma        extra annualised basis/funding noise (decimal)
    futures_drift      annualised expected futures return (decimal), the
                       expected-return signal driving the directional tilt
    """

    risk_aversion: float = 1.0
    futures_sigma: float = 0.6
    jump_intensity: float = 0.0
    jump_mean: float = 0.0
    jump_sigma: float = 0.0
    basis_sigma: float = 0.0
    futures_drift: float = 0.0

    def effective_variance(self, dt: float) -> float:
        if dt <= 0:
            raise ValueError("dt must be positive")
        jump_var = self.jump_intensity * (self.jump_mean**2 + self.jump_sigma**2)
        return (self.futures_sigma**2 + jump_var + self.basis_sigma**2) * dt


@dataclass(frozen=True)
class HedgePlan:
    """Result of a hedge computation (all quantities in underlying units)."""

    target_futures: float     # desired futures position (signed)
    shadow_component: float   # risk-minimising Greek-based component
    tilt_component: float     # expected-return tilt: residual net delta kept
    current_futures: float
    trade: float              # target - current, after band/truncation

    @property
    def net_delta_after(self) -> float:
        """Residual option delta after the futures position is put on."""
        return -self.shadow_component + self.target_futures


def hedge_target(
    greeks: Greeks,
    spot_model: SpotVolModel,
    risk: RiskModel,
) -> HedgePlan:
    """Optimal futures position for one option (or an aggregated Greek book).

    Sign convention: positive ``greeks.delta`` means long option directional
    exposure; a negative futures position offsets it.  ``target_futures`` is
    the signed futures position to hold, not the trade.
    """
    if risk.risk_aversion <= 0:
        raise ValueError("risk_aversion must be positive")

    shadow = -hedge_delta(greeks, spot_model)  # futures position that offsets the book
    var = risk.effective_variance(1.0)  # annualised variance incl. jumps
    # Expected-return tilt, as a fraction of the Greek-based hedge.  Positive
    # drift -> slightly more futures than pure delta -> positive net delta.
    tilt_fraction = risk.futures_drift / (risk.risk_aversion * var)
    tilt = shadow * tilt_fraction
    target = shadow + tilt

    return HedgePlan(target, shadow, tilt, 0.0, target)


def hedge_band(
    plan: HedgePlan,
    current_futures: float,
    band: float = 0.0,
    min_trade: float = 0.0,
) -> HedgePlan:
    """Apply a no-trade band and minimum trade size to a hedge plan."""
    raw = plan.target_futures - current_futures
    if abs(raw) <= band:
        trade = 0.0
    elif abs(raw) < min_trade:
        trade = 0.0
    else:
        trade = raw

    target = current_futures + trade
    return HedgePlan(
        target_futures=target,
        shadow_component=plan.shadow_component,
        tilt_component=plan.tilt_component,
        current_futures=current_futures,
        trade=trade,
    )
