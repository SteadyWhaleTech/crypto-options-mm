"""加密货币期货欧式期权的 Black-76 希腊字母。

仅使用 ``math`` 库中的标准正态 CDF/PDF，不依赖 scipy。
波动率为小数形式（0.6 即 60%），时间以年为单位，利率为连续复利。

加密货币特别说明
---------------------
* Deribit 的 BTC/ETH 期权是反向（inverse，以币结算）合约。聚合希腊字母前，
  应先用 ``inverse_to_linear`` 换算为线性 USD 名义本金，或直接传入以 USD 计价的远期价格。
* ``r`` 应为期权期限内的 USD 资金费率 / 短端利率代理；对于短期限加密期权，
  取 r=0 通常是一个不错的一阶近似。
"""

from __future__ import annotations

from dataclasses import dataclass
from math import erf, exp, log, sqrt, pi
from typing import Literal


def norm_cdf(x: float) -> float:
    """标准正态分布 CDF（Abramowitz-Stegun 7.1.26 近似，|误差| < 7.5e-8）。"""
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
    """Black-76 敏感度，按 1 单位期权（线性 USD 名义本金）计。"""

    price: float
    delta: float   # dV/dF（远期价格单位）
    gamma: float   # d2V/dF2
    vega: float    # dV/dsigma，sigma 为小数形式（非按波动率百分点）
    theta: float   # dV/dt，按年计
    rho: float     # dV/dr
    vanna: float   # d2V/dF·dsigma
    vomma: float   # d2V/dsigma2（亦称 volga）


def spot_to_forward(spot: float, r: float, carry: float, tau: float) -> float:
    """F = S * exp((r - carry) * tau)。``carry`` 为标的的连续股息 / 质押收益 / 资金费率。"""
    return spot * exp((r - carry) * tau)


def inverse_to_linear(price_inverse: float, spot: float, multiplier: float = 1.0) -> float:
    """将以币计价的（反向）期权价格换算为 USD 名义本金。

    反向期权的 payoff 以币计：``multiplier * USD_payoff / spot``。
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
    """Black-76 价格与一阶 / 二阶希腊字母。

    Vanna 与 Vomma 是论文“Delta 滑移”修正中使用的交叉敏感度
    （期货回归中的高阶希腊字母项）。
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

    intrinsic = forward * n1 - strike * n2  # 看涨期权的远期内在价值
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
