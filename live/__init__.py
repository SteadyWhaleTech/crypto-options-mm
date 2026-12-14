"""期权做市实盘层（Python MVP，paper / 干跑先行）。

复用来源：
- crypto-midfreq/midfreq/hf15m_venues.py：Decimal 量化、keep-alive HTTP 池、post-only 报文模式。
- cex_marketmaking/cpp/include/mm/：oms.hpp 订单状态机、risk.hpp 硬风控。

策略口径（定价、影子 Delta、均值-方差对冲）仍由 crypto_options_mm 研究层提供。
"""

__version__ = "0.1.0"
