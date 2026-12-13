"""Black-76 greeks for European options on crypto futures.

Only the standard normal CDF/PDF from ``math`` are used; no scipy dependency.
Volatility is a decimal (0.6 == 60%), time is in years, rates are continuous.

Crypto-specific notes
---------------------
* Deribit BTC/ETH options are inverse (settled in coin). For those, convert to
  a linear USD notional with ``inverse_to_linear`` before aggregating greeks,
  or pass the USD-denominated forward directly.
* ``r`` should be the USD funding/short-rate proxy over the option tenor; for
  short-dated crypto options setting r=0 is usually a fine first approximation.
"""

from __future__ import annotations

from dataclasses import dataclass
from math import erf, exp, log, sqrt, pi
from typing import Literal


def norm_cdf(x: float) -> float:
    """Standard normal CDF (Abramowitz-Stegun 7.1.26, |eps| < 7.5e-8)."""
    t = 1.0 / (1.0 + 0.2316419 * abs(x))
    poly = t * (
        0.319381530
        + t * (-0.356563782 + t * (1.781477937 + t * (-1.821255978 + t * 1.330274429)))
    )
    cdf = 1.0 - norm_pdf(x) * poly
    return cdf if x >= 0 else 1.0 - cdf


def norm_pdf(x: float) -> float:
    return exp(-0.5 * x * x) / sqrt(2.0 * pi)


@dataclass(frozen=True)
class Greeks:
    """Black-76 sensitivities, per 1 unit of option (linear USD notional)."""

    price: float
    delta: float   # dV/dF (forward units)
    gamma: float   # d2V/dF2
    vega: float    # dV/dsigma, sigma as decimal (NOT per vol point)
    theta: float   # dV/dt, per year
    rho: float     # dV/dr
    vanna: float   # d2V/dF dsigma
    vomma: float   # d2V/dsigma2 (a.k.a. volga)


def spot_to_forward(spot: float, r: float, carry: float, tau: float) -> float:
    """F = S * exp((r - carry) * tau). ``carry`` is the continuous dividend /
    staking / funding yield of the underlying."""
    return spot * exp((r - carry) * tau)


def inverse_to_linear(price_inverse: float, spot: float, multiplier: float = 1.0) -> float:
    """Convert a coin-denominated (inverse) option price to USD notional.

    Inverse payoff is in coin: ``multiplier * USD_payoff / spot``.
    """
    return price_inverse * spot * multiplier


def black76_greeks(
    forward: float,
    strike: float,
    tau: float,
    sigma: float,
    r: float = 0.0,
    kind: Literal["call", "put"] = "call",
) -> Greeks:
    """Black-76 price and first/second order greeks.

    Vanna and vomma are the cross-sensitivities used by the paper's
    "delta slippage" adjustment (higher-order Greeks in the futures regression).
    """
    if forward <= 0 or strike <= 0:
        raise ValueError("forward and strike must be positive")
    if tau < 0 or sigma < 0:
        raise ValueError("tau and sigma must be non-negative")
    if kind not in ("call", "put"):
        raise ValueError("kind must be 'call' or 'put'")

    disc = exp(-r * tau)

    if tau == 0 or sigma == 0:
        intrinsic_call = max(forward - strike, 0.0)
        intrinsic_put = max(strike - forward, 0.0)
        intrinsic = intrinsic_call if kind == "call" else intrinsic_put
        itm_call, itm_put = forward > strike, forward < strike
        return Greeks(
            price=disc * intrinsic,
            delta=(disc if itm_call else 0.0) if kind == "call"
                  else (-disc if itm_put else 0.0),
            gamma=0.0,
            vega=0.0,
            theta=r * disc * intrinsic,
            rho=-tau * disc * intrinsic,
            vanna=0.0,
            vomma=0.0,
        )

    vol_time = sigma * sqrt(tau)
    d1 = (log(forward / strike) + 0.5 * sigma * sigma * tau) / vol_time
    d2 = d1 - vol_time
    pdf1 = norm_pdf(d1)
    n1, n2 = norm_cdf(d1), norm_cdf(d2)

    intrinsic = forward * n1 - strike * n2  # call forward-value
    price = disc * intrinsic if kind == "call" else disc * (strike - forward + intrinsic)
    delta = disc * n1 if kind == "call" else disc * (n1 - 1.0)
    gamma = disc * pdf1 / (forward * vol_time)
    vega = disc * forward * pdf1 * sqrt(tau)
    theta = disc * (
        -forward * pdf1 * sigma / (2.0 * sqrt(tau))
        + r * (intrinsic if kind == "call" else strike - forward + intrinsic)
    )
    rho = -tau * price
    vanna = -disc * pdf1 * d2 / sigma
    vomma = vega * d1 * d2 / sigma

    return Greeks(price, delta, gamma, vega, theta, rho, vanna, vomma)
