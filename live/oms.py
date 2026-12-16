"""订单状态机 OMS（移植自 cex_marketmaking/cpp/include/mm/oms.hpp）。

状态流转：PendingNew → Live → PendingCancel → Done。
每侧（买/卖）同一时刻只允许一笔活动报价。
成交按「累计成交量」入账：私有流推送与 REST 对账分别到达时，
只补算新增部分，避免双计（对应 C++ 的 cumulative-qty dedup）。
"""

from __future__ import annotations

from collections import deque
from dataclasses import dataclass, field
from enum import Enum
from typing import Optional


class OrderState(str, Enum):
    PENDING_NEW = "PendingNew"
    LIVE = "Live"
    PENDING_CANCEL = "PendingCancel"
    DONE = "Done"


class Side(str, Enum):
    BUY = "BUY"
    SELL = "SELL"

    @property
    def sign(self) -> int:
        return 1 if self is Side.BUY else -1


@dataclass
class Order:
    client_id: int
    side: Side
    price: float
    qty: float
    filled: float = 0.0
    state: OrderState = OrderState.PENDING_NEW
    exch_id: str = ""
    fee: float = 0.0
    instrument: str = ""


@dataclass
class Oms:
    """固定容量订单表。支持多合约链：每个 (instrument, side) 同一时刻至多一笔活动报价。

    期权账簿约定：positions[inst] 为逐合约净张数（正=多头期权），position 为总净张数；
    cash / fees / turnover 一律以线性 USD 计。
    """

    fee_bps: float = 0.0
    max_open: int = 8
    position: float = 0.0
    positions: dict[str, float] = field(default_factory=dict)
    cash: float = 0.0
    fees: float = 0.0
    turnover: float = 0.0
    fill_count: int = 0
    _next_id: int = 1
    _active: dict[int, Order] = field(default_factory=dict)
    _done: deque[Order] = field(default_factory=lambda: deque(maxlen=256))
    _working: dict[tuple[str, Side], int] = field(default_factory=dict)

    @property
    def orders(self) -> list[Order]:
        return list(self._active.values()) + list(self._done)

    def alloc_id(self) -> int:
        cid = self._next_id
        self._next_id += 1
        return cid

    def _find(self, client_id: int) -> Optional[Order]:
        o = self._active.get(client_id)
        if o is not None:
            return o
        for done_o in reversed(self._done):
            if done_o.client_id == client_id:
                return done_o
        return None

    def working(self, side: Side, instrument: str = "") -> Optional[Order]:
        cid = self._working.get((instrument, side))
        if cid is None:
            return None
        o = self._active.get(cid)
        if o is None or o.state is OrderState.DONE:
            return None
        return o

    def open_count(self) -> int:
        return len(self._active)

    def insert_pending(self, side: Side, price: float, qty: float, client_id: int,
                       exch_id: str = "", instrument: str = "") -> bool:
        if self.working(side, instrument) is not None:
            return False
        if self.open_count() >= self.max_open:
            return False
        if client_id >= self._next_id:
            self._next_id = client_id + 1
        o = Order(client_id=client_id, side=side, price=price,
                  qty=qty, exch_id=exch_id, instrument=instrument)
        self._active[client_id] = o
        self._working[(instrument, side)] = client_id
        return True

    def mark_live(self, client_id: int) -> bool:
        o = self._active.get(client_id)
        if o and o.state is OrderState.PENDING_NEW:
            o.state = OrderState.LIVE
            return True
        return False

    def mark_pending_cancel(self, client_id: int) -> bool:
        o = self._active.get(client_id)
        if o and o.state in (OrderState.PENDING_NEW, OrderState.LIVE):
            o.state = OrderState.PENDING_CANCEL
            return True
        return False

    def _archive_done(self, o: Order) -> None:
        o.state = OrderState.DONE
        self._clear_side_ref(o)
        self._active.pop(o.client_id, None)
        self._done.append(o)

    def mark_done(self, client_id: int) -> bool:
        o = self._active.get(client_id)
        if o:
            self._archive_done(o)
            return True
        return False

    def _clear_side_ref(self, o: Order) -> None:
        key = (o.instrument, o.side)
        if self._working.get(key) == o.client_id:
            del self._working[key]

    def apply_fill(self, client_id: int, price: float, cum_qty: float,
                    fee: float | None = None, price_usd: float | None = None,
                    contract_size: float = 1.0) -> float:
        """按累计成交量入账，返回本次新增成交数量（去重后）。

        cum_qty 为交易所口径的累计成交量；重复推送只补差额。
        cash / turnover / fees 统一按线性 USD 计（默认 price_usd = price）。
        """
        o = self._active.get(client_id)
        if o is None:
            return 0.0
        delta = max(0.0, cum_qty - o.filled)
        if delta <= 0.0:
            return 0.0
        o.filled = cum_qty
        if o.state in (OrderState.PENDING_NEW, OrderState.LIVE):
            o.state = OrderState.LIVE
        signed = o.side.sign
        self.position += signed * delta
        if o.instrument:
            self.positions[o.instrument] = self.positions.get(o.instrument, 0.0) + signed * delta
        px_usd = price if price_usd is None else price_usd
        notional_usd = delta * contract_size * px_usd
        self.cash -= signed * notional_usd
        self.turnover += notional_usd
        fill_fee = fee if fee is not None else notional_usd * self.fee_bps / 10_000.0
        o.fee += fill_fee
        self.fees += fill_fee
        self.fill_count += 1
        if o.filled >= o.qty - 1e-12:
            self._archive_done(o)
        return delta

    def for_each_open(self):
        for o in list(self._active.values()):
            if o.state is not OrderState.DONE:
                yield o

    def restore_live(self, client_id: int, side: Side, price: float, qty: float,
                     filled: float = 0.0, exch_id: str = "",
                     instrument: str = "") -> bool:
        """从交易所快照恢复挂单；历史 filled 作为基线，不再移动仓位。"""
        if qty <= 0 or filled >= qty - 1e-12:
            return False
        if client_id >= self._next_id:
            self._next_id = client_id + 1
        existing = self._active.get(client_id)
        if existing is not None:
            if filled > existing.filled:
                existing.filled = filled
            if exch_id:
                existing.exch_id = exch_id
            return True
        if self.open_count() >= self.max_open:
            return False
        o = Order(client_id=client_id, side=side, price=price, qty=qty,
                  filled=filled, state=OrderState.LIVE, exch_id=exch_id,
                  instrument=instrument)
        self._active[client_id] = o
        key = (instrument, side)
        if key not in self._working:
            self._working[key] = client_id
        return True

    def cancel_all(self) -> list[int]:
        """把所有活动单标记为待撤，返回 client_id 列表。"""
        out: list[int] = []
        for o in self.for_each_open():
            o.state = OrderState.PENDING_CANCEL
            out.append(o.client_id)
        return out
