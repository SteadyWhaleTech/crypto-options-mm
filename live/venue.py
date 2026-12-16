"""交易所边界抽象（沿用 cex_marketmaking session.hpp 的「引擎不认识交易所」原则）。

引擎只依赖 `VenueAdapter` 接口：拿期权链 BBO、拿标的 BBO、挂 post-only、撤单、
查持仓与权益。真实 Deribit 实现在 `deribit.py`；`PaperVenue` 用于纸面闭环。
"""

from __future__ import annotations

from abc import ABC, abstractmethod
from dataclasses import dataclass, field
import time


@dataclass
class BBO:
    bid: float
    ask: float
    ts_ns: int = 0

    @property
    def mid(self) -> float:
        return 0.5 * (self.bid + self.ask)

    @property
    def spread(self) -> float:
        return self.ask - self.bid

    def valid(self, max_stale_ms: int = 30_000, max_spread_bps: float = 500.0,
              now_ns: int | None = None) -> bool:
        import math
        if not (math.isfinite(self.bid) and math.isfinite(self.ask)):
            return False
        if self.bid <= 0 or self.ask < self.bid:
            return False
        m = self.mid
        if m > 0 and self.spread / m * 10_000.0 > max_spread_bps:
            return False
        if self.ts_ns > 0 and now_ns is not None:
            if abs(now_ns - self.ts_ns) // 1_000_000 > max_stale_ms:
                return False
        return True


class VenueAdapter(ABC):
    """交易所适配器接口。所有金额/数量口径由实现方在内部对齐交易所规则。"""

    @abstractmethod
    def connect(self) -> None: ...

    @abstractmethod
    def option_bbo(self) -> dict[str, BBO]: ...

    @abstractmethod
    def underlying_bbo(self) -> BBO: ...

    @abstractmethod
    def place_post_only(self, instrument: str, side: str, qty: float, price: float) -> str:
        """返回交易所订单 ID（paper 为本地 ID）。"""

    @abstractmethod
    def cancel(self, exch_id: str) -> bool: ...

    @abstractmethod
    def cancel_all(self) -> int: ...

    @abstractmethod
    def positions(self) -> dict[str, float]: ...

    @abstractmethod
    def equity(self) -> float: ...

    def hedge_futures(self, side: str, qty: float, price: float | None = None) -> str:
        """执行永续/期货对冲腿下单，返回订单 ID（纸面交易所可返回空串由引擎记账）。"""
        return ""

    def futures_position(self) -> float:
        """返回当前永续/期货净仓位（标的单位，正=多头）。"""
        return 0.0

    def reconcile(self) -> dict:
        """从交易所拉取持仓与权益快照用于对账。"""
        return {
            "positions": self.positions(),
            "futures_position": self.futures_position(),
            "equity": self.equity(),
        }

    def close(self) -> None:
        """释放后台 WS 线程与连接资源。"""
        return None


class HedgeVenue(ABC):
    """独立永续/期货对冲腿接口（支持跨所组合，如 Binance 期权 + Bitget 永续）。"""

    @abstractmethod
    def connect(self) -> None: ...

    @abstractmethod
    def underlying_bbo(self) -> BBO: ...

    @abstractmethod
    def hedge_futures(self, side: str, qty: float, price: float | None = None) -> str: ...

    @abstractmethod
    def futures_position(self) -> float: ...

    @abstractmethod
    def hedge_equity(self) -> float: ...

    def close(self) -> None:
        return None


@dataclass
class CompositeVenue(VenueAdapter):
    """跨所组合适配器：期权腿走 `option_venue`（如 Binance eapi），永续对冲腿走 `hedge_venue`（如 Bitget）。"""

    option_venue: VenueAdapter
    hedge_venue: HedgeVenue

    def connect(self) -> None:
        self.option_venue.connect()
        self.hedge_venue.connect()

    def option_bbo(self) -> dict[str, BBO]:
        return self.option_venue.option_bbo()

    def underlying_bbo(self) -> BBO:
        bbo = self.hedge_venue.underlying_bbo()
        if bbo.bid > 0 and bbo.ask >= bbo.bid:
            return bbo
        return self.option_venue.underlying_bbo()

    def place_post_only(self, instrument: str, side: str, qty: float, price: float) -> str:
        return self.option_venue.place_post_only(instrument, side, qty, price)

    def cancel(self, exch_id: str) -> bool:
        return self.option_venue.cancel(exch_id)

    def cancel_all(self) -> int:
        return self.option_venue.cancel_all()

    def positions(self) -> dict[str, float]:
        return self.option_venue.positions()

    def equity(self) -> float:
        # 优先取期权腿独立权益，避免 BinanceVenue.equity() 重复计入未使用的 fapi 权益
        opt_eq = (
            self.option_venue.option_equity()
            if hasattr(self.option_venue, "option_equity")
            else self.option_venue.equity()
        )
        return opt_eq + self.hedge_venue.hedge_equity()

    def hedge_futures(self, side: str, qty: float, price: float | None = None) -> str:
        return self.hedge_venue.hedge_futures(side, qty, price)

    def futures_position(self) -> float:
        return self.hedge_venue.futures_position()

    def close(self) -> None:
        self.option_venue.close()
        self.hedge_venue.close()


@dataclass
class PaperVenue(VenueAdapter):
    """纸面交易所：持有 BBO 表、持仓与现金，成交由引擎的纸面撮合判定后入账。

    期权价格以 BTC 计；这里用 USD 记账时假设传入价格已是 USD 名义（简化）。
    """

    equity_usd: float = 10_000.0
    option_bbos: dict[str, BBO] = field(default_factory=dict)
    underlying: BBO = field(default_factory=lambda: BBO(0.0, 0.0))
    _positions: dict[str, float] = field(default_factory=dict)
    _cash: float = 0.0
    _orders: dict[str, dict] = field(default_factory=dict)
    _seq: int = 0

    def connect(self) -> None:
        return None

    def set_option_bbo(self, instrument: str, bid: float, ask: float) -> None:
        self.option_bbos[instrument] = BBO(bid, ask, time.time_ns())

    def set_underlying(self, bid: float, ask: float) -> None:
        self.underlying = BBO(bid, ask, time.time_ns())

    def option_bbo(self) -> dict[str, BBO]:
        return dict(self.option_bbos)

    def underlying_bbo(self) -> BBO:
        return self.underlying

    def place_post_only(self, instrument: str, side: str, qty: float, price: float) -> str:
        self._seq += 1
        exch_id = f"paper-{self._seq}"
        self._orders[exch_id] = {
            "instrument": instrument, "side": side, "qty": qty,
            "price": price, "open": True,
        }
        return exch_id

    def cancel(self, exch_id: str) -> bool:
        o = self._orders.get(exch_id)
        if o and o["open"]:
            o["open"] = False
            return True
        return False

    def cancel_all(self) -> int:
        n = 0
        for o in self._orders.values():
            if o["open"]:
                o["open"] = False
                n += 1
        return n

    def settle_fill(self, exch_id: str, side: str, price: float, qty: float,
                    price_usd: float | None = None,
                    contract_size: float = 1.0) -> None:
        """纸面撮合判定成交后调用：更新持仓与线性 USD 现金。"""
        o = self._orders.get(exch_id)
        if o is not None:
            o["open"] = False
        signed = 1.0 if side.upper() == "BUY" else -1.0
        inst = o["instrument"] if o else "?"
        self._positions[inst] = self._positions.get(inst, 0.0) + signed * qty
        px_usd = price if price_usd is None else price_usd
        self._cash -= signed * qty * contract_size * px_usd

    def positions(self) -> dict[str, float]:
        return dict(self._positions)

    def equity(self) -> float:
        # 简化：权益 = 初始资金 + 现金 + 持仓按最新 BBO 估值，由引擎覆盖重算
        return self.equity_usd + self._cash
