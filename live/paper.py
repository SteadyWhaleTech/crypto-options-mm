"""纸面撮合（简化版 probabilistic 队列模型，对应 cex_marketmaking/cpp/include/mm/sim.hpp）。

post-only 报价挂出后，用刷新后的 BBO 判定是否被吃：
- BUY 挂单价 p：后续 ask <= p 时成交（我们被动买入）；
- SELL 挂单价 p：后续 bid >= p 时成交（我们被动卖出）。
成交价 = 挂单价（maker）。MVP 不建模队列位置与部分成交。
"""

from __future__ import annotations

from .venue import BBO


def passive_fill(side: str, quote_price: float, bbo: BBO) -> bool:
    """根据刷新后的 BBO 判断被动报价是否成交。"""
    if bbo.bid <= 0 or bbo.ask < bbo.bid:
        return False
    if side.upper() == "BUY":
        return bbo.ask <= quote_price
    return bbo.bid >= quote_price
