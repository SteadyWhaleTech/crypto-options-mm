"""基于希腊字母感知的加密货币期权做市与跨市场对冲。

本模块实现 Dekker, Dimitrov & Labout (2026) 论文
《Cross-Market Hedging in High Frequency: Lessons from the Greeks》中的对冲框架，
并适配到期货上的加密货币期权（Black-76，例如 Deribit 式线性合约）。

论文链接：https://ssrn.com/abstract=7807302
中文原文：https://mp.weixin.qq.com/s/uyFY5StB8tXIjPMuCFQEaw

这是研究代码，不构成交易建议。无任何外部依赖。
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
