"""Shadow delta / delta-slippage framework.

Idea (paper, Section on higher-order Greeks): a pure Black-Scholes delta hedge
ignores that implied vol moves with spot.  Write the vol dynamics as

    dsigma = beta * dF + eps,    E[eps] = mu_eps * dt

with ``beta = dsigma/dF`` (decimal vol per unit of forward).  Substituting into
the second-order P&L expansion of the option

    dV = Delta dF + 0.5 Gamma dF^2 + Vega dsigma
         + Vanna dF dsigma + 0.5 Vomma dsigma^2 + Theta dt

and collecting the terms linear in dF gives the *shadow* (effective) delta:

    Delta_shadow = Delta + Vega * beta

and correspondingly adjusted convexity / cross terms:

    Gamma_shadow = Gamma + 2 Vanna beta + Vomma beta^2
    Vanna_shadow = Vanna + Vomma beta

A market maker who hedges only the Black-Scholes delta therefore leaves a
systematic slippage exposure whenever beta != 0.  The paper's empirical finding
is that designated option market makers do adjust their futures positions for
gamma and vol-related exposures (adjusted R^2 rises from 0.917 to 0.943 when
Vega/Gamma/Vomma/Vanna are added to the Delta-only regression).

This module implements the structural version of that adjustment.  It is a
stylized approximation for risk management, not a pricing model.
"""

from __future__ import annotations

from dataclasses import dataclass

from .pricing import Greeks


@dataclass(frozen=True)
class SpotVolModel:
    """Local spot/vol co-movement assumptions over the hedge horizon.

    spot_drift   annualised expected return of the forward (decimal)
    vol_drift    annualised expected change in implied vol (decimal vol/yr)
    spot_vol_beta  d(sigma)/dF: decimal vol per 1 unit forward price
    forward      current forward price (needed to scale spot drift)
    dt           hedge horizon in years
    jump_intensity  Poisson jump arrivals per year
    jump_mean_frac  mean jump size as a fraction of forward (signed)
    """

    spot_drift: float = 0.0
    vol_drift: float = 0.0
    spot_vol_beta: float = 0.0
    forward: float = 1.0
    dt: float = 1.0 / (365.0 * 24.0 * 60.0)
    jump_intensity: float = 0.0
    jump_mean_frac: float = 0.0

    def expected_df(self) -> float:
        """E[dF] over the horizon, including the drift and jump compensator."""
        return (
            self.spot_drift + self.jump_intensity * self.jump_mean_frac
        ) * self.forward * self.dt

    def expected_residual_vol(self) -> float:
        """E[eps] where dsigma = beta dF + eps."""
        implied_from_spot = self.spot_vol_beta * self.spot_drift * self.forward
        return (self.vol_drift - implied_from_spot) * self.dt


def shadow_delta(greeks: Greeks, model: SpotVolModel) -> float:
    """Delta + Vega * beta: the linear forward exposure after vol co-movement."""
    return greeks.delta + greeks.vega * model.spot_vol_beta


def slippage_correction(greeks: Greeks, model: SpotVolModel) -> float:
    """The Delta-only hedge error: shadow_delta - delta."""
    return shadow_delta(greeks, model) - greeks.delta


def shadow_gamma(greeks: Greeks, model: SpotVolModel) -> float:
    """Gamma + 2 Vanna beta + Vomma beta^2."""
    b = model.spot_vol_beta
    return greeks.gamma + 2.0 * greeks.vanna * b + greeks.vomma * b * b


def shadow_vanna(greeks: Greeks, model: SpotVolModel) -> float:
    """Vanna + Vomma beta: exposure to the orthogonal vol shock."""
    return greeks.vanna + greeks.vomma * model.spot_vol_beta


def hedge_delta(greeks: Greeks, model: SpotVolModel) -> float:
    """Futures delta target before the expected-return tilt.

    Combines the shadow delta with the expected drift-induced slippage:
        Delta_hedge = Delta_shadow + Gamma_shadow E[dF] + Vanna_shadow E[eps]
    """
    return (
        shadow_delta(greeks, model)
        + shadow_gamma(greeks, model) * model.expected_df()
        + shadow_vanna(greeks, model) * model.expected_residual_vol()
    )
