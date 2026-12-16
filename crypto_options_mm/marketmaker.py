"""带库存偏移与希腊字母风险加价的双边期权报价。

报价引擎先用 Black-76 定价，然后按库存偏移（inventory skew）移动中间价，
并按账簿的影子 Gamma 与 Vega/Vomma 敞口成正比地加宽价差。独立的期货对冲计划
（见 ``hedge.py``）将方向账簿维持在目标区间内。

此处刻意保持简单：这是用于验证对冲思路的研究框架，
不是具备逆向选择 / 队列位置模型的生产报价引擎。
"""

from __future__ import annotations

from dataclasses import dataclass
from math import sqrt

from .pricing import Greeks
from .shadow import SpotVolModel, shadow_gamma


@dataclass(frozen=True)
class Quote:
    bid: float
    ask: float
    mid: float
    bid_size: float
    ask_size: float
    skew: float
    half_spread: float


@dataclass(frozen=True)
class QuoteEngine:
    """库存感知报价的配置。

    base_half_spread  最小半价差（价格单位）
    gamma_risk        每单位影子 Gamma 的价差加价（USD 价格单位）
    vega_risk         每单位 Vega 的价差加价
    inventory_skew    每单位库存对应的中间价偏移（每合约价格）
    max_inventory     绝对库存上限，超出后只做单边报价
    max_size          每边最大挂单量
    """

    base_half_spread: float = 1.0
    gamma_risk: float = 0.0
    vega_risk: float = 0.0
    inventory_skew: float = 0.0
    max_inventory: float = 100.0
    max_size: float = 10.0

    def quote(
        self,
        greeks: Greeks,
        inventory: float,
        model: SpotVolModel,
    ) -> Quote:
        fair = greeks.price
        g_eff = shadow_gamma(greeks, model)
        half = (
            self.base_half_spread
            + self.gamma_risk * abs(g_eff)
            + self.vega_risk * abs(greeks.vega)
        )
        if half <= 0:
            raise ValueError("half-spread must be positive")

        skew = -self.inventory_skew * inventory
        mid = fair + skew
        bid = mid - half
        ask = mid + half

        # 达到 max_inventory 上限：多头上限停买保留卖，空头上限停卖保留买。
        bid_size = self.max_size
        ask_size = self.max_size
        if inventory >= self.max_inventory:
            bid_size = 0.0
        elif inventory <= -self.max_inventory:
            ask_size = 0.0

        return Quote(bid, ask, mid, bid_size, ask_size, skew, half)

    def quote_from_size(
        self,
        bid: float,
        ask: float,
        mid: float,
        bid_size: float,
        ask_size: float,
        skew: float,
        half_spread: float,
    ) -> Quote:
        """便捷构造器，用于使用外部已算好的报价。"""
        return Quote(bid, ask, mid, bid_size, ask_size, skew, half_spread)
