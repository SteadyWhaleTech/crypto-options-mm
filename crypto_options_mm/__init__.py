"""Crypto options market making with Greeks-aware cross-market hedging.

Implementation of the hedging framework in Dekker, Dimitrov & Labout (2026),
"Cross-Market Hedging in High Frequency: Lessons from the Greeks", adapted to
crypto options on futures (Black-76, e.g. Deribit-style linear contracts).

Paper: https://ssrn.com/abstract=7807302
Source article: https://mp.weixin.qq.com/s/uyFY5StB8tXIjPMuCFQEaw

This is research code, not trading advice. No external dependencies.
"""

from .pricing import Greeks, black76_greeks, spot_to_forward
from .shadow import SpotVolModel, shadow_delta, slippage_correction
from .hedge import HedgePlan, RiskModel, hedge_target, hedge_band
from .regress import RegressionResult, ols, fit_hedge_regression
from .marketmaker import Quote, QuoteEngine

__all__ = [
    "Greeks",
    "black76_greeks",
    "spot_to_forward",
    "SpotVolModel",
    "shadow_delta",
    "slippage_correction",
    "HedgePlan",
    "RiskModel",
    "hedge_target",
    "hedge_band",
    "RegressionResult",
    "ols",
    "fit_hedge_regression",
    "Quote",
    "QuoteEngine",
]

__version__ = "0.1.0"
