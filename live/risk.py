"""报单前硬风控与停机条件（移植自 cex_marketmaking/cpp/include/mm/risk.hpp）。

报价层绕不过这些检查：单笔量、持仓、名义、偏离中间价 bps、每秒笔数、
盘口时效、权益亏损、滚动峰值回撤、成交 markout 质量冷却。
时间统一用纳秒（time.time_ns()），与 C++ 内核口径一致。
"""

from __future__ import annotations

import math
from dataclasses import dataclass, field

from .oms import Side


@dataclass
class RiskLimits:
    max_position: float = 1_000_000.0      # 期权净张数绝对值上限
    max_order_qty: float = 100_000.0       # 单笔张数上限
    max_notional: float = 10_000.0        # 单笔/持仓名义 USD 上限
    max_orders_per_sec: int = 5
    max_price_deviation_bps: float = 50.0   # 报价偏离中间价上限
    stale_book_ms: int = 2000
    max_loss: float = 50.0                  # 权益硬亏损（USD），0 关闭
    max_open_orders: int = 8
    # Layer 1：滚动窗口峰值权益回撤熔断（0 关闭）
    rolling_loss_window_secs: int = 900
    rolling_max_loss: float = 0.0
    # Layer 2：成交 markout 自动冷却 / 二次停机（0 关闭）
    markout_window_fills: int = 20
    markout_min_fills: int = 10
    markout_horizon_secs: int = 30
    markout_cooldown_bps: float = -0.8
    markout_cooldown_secs: int = 900
    markout_max_trips: int = 2


@dataclass
class RiskGate:
    limits: RiskLimits = field(default_factory=RiskLimits)
    killed: bool = False
    kill_reason: str = ""
    # 每秒笔数滑窗
    _recent: list[int] = field(default_factory=list)
    # 滚动峰值权益（1 分钟桶，64 桶）
    _roll_buckets: dict[int, float] = field(default_factory=dict)
    # 待成熟 markout
    _pending_mo: list[tuple[int, Side, float]] = field(default_factory=list)
    _realized_mo: list[float] = field(default_factory=list)
    _mo_count: int = 0
    _markout_trips: int = 0
    _cooldown_until_ns: int = 0
    _size_scale: float = 1.0
    last_markout_mean_bps: float = 0.0

    def kill(self, reason: str) -> None:
        if not self.killed:
            self.killed = True
            self.kill_reason = reason

    def book_stale(self, book_recv_ns: int, now_ns: int) -> bool:
        if book_recv_ns <= 0:
            return True
        return (now_ns - book_recv_ns) // 1_000_000 > self.limits.stale_book_ms

    def on_equity(self, equity: float, now_ns: int = 0) -> bool:
        """更新权益并检查硬亏损与滚动回撤，返回 true 表示已停机。"""
        if not math.isfinite(equity) or (
            self.limits.max_loss > 0 and equity <= -abs(self.limits.max_loss)
        ):
            if not self.killed:
                self.kill("non-finite equity" if not math.isfinite(equity) else "session loss breached")
            return True
        L = self.limits
        if L.rolling_max_loss > 0 and L.rolling_loss_window_secs > 0 and now_ns > 0:
            bucket_sec = now_ns // 60_000_000_000
            prev = self._roll_buckets.get(bucket_sec)
            self._roll_buckets[bucket_sec] = equity if prev is None else max(prev, equity)
            min_bucket = bucket_sec - (L.rolling_loss_window_secs + 59) // 60
            window_peak = equity
            for b, peak in self._roll_buckets.items():
                if min_bucket <= b <= bucket_sec and peak > window_peak:
                    window_peak = peak
            if window_peak - equity >= abs(L.rolling_max_loss):
                if not self.killed:
                    self.kill("rolling loss breached")
                return True
        return False

    # ---- 成交 markout 质量冷却（对应 C++ on_fill_markout / on_mid_markout） ----

    def on_fill_markout(self, side: Side, fill_px: float, now_ns: int) -> None:
        L = self.limits
        if L.markout_max_trips == 0 or L.markout_min_fills == 0 or fill_px <= 0:
            return
        self._pending_mo.append((now_ns + L.markout_horizon_secs * 1_000_000_000, side, fill_px))

    def on_mid_markout(self, mid: float, now_ns: int) -> bool:
        """用当前中间价结算到期 markout，返回 true 表示刚触发冷却或停机。"""
        L = self.limits
        if L.markout_max_trips == 0 or L.markout_min_fills == 0 or mid <= 0:
            return False
        matured = False
        remain: list[tuple[int, Side, float]] = []
        for mature_ns, side, px in self._pending_mo:
            if mature_ns <= now_ns:
                mo_bps = side.sign * ((mid - px) / px) * 10_000.0
                if math.isfinite(mo_bps):
                    self._realized_mo.append(mo_bps)
                    self._mo_count += 1
                    matured = True
            else:
                remain.append((mature_ns, side, px))
        self._pending_mo = remain
        if not matured or self.in_cooldown(now_ns):
            return False
        n = min(L.markout_window_fills, self._mo_count, len(self._realized_mo))
        if n < L.markout_min_fills:
            return False
        window = self._realized_mo[-n:]
        self.last_markout_mean_bps = sum(window) / n
        if self.last_markout_mean_bps < L.markout_cooldown_bps:
            self._markout_trips += 1
            self._mo_count = 0
            self._realized_mo.clear()
            if self._markout_trips >= L.markout_max_trips:
                self.kill("markout quality breaker tripped max times")
                return True
            self._cooldown_until_ns = now_ns + L.markout_cooldown_secs * 1_000_000_000
            self._size_scale = 0.5
            return True
        return False

    def in_cooldown(self, now_ns: int) -> bool:
        return self._cooldown_until_ns > now_ns

    def size_scale(self) -> float:
        return 0.5 if self.in_cooldown(0) else self._size_scale

    # ---- 报单前检查 ----

    def check_place(self, side: Side, price: float, qty: float, position: float,
                    mid: float, open_orders: int, now_ns: int) -> str:
        """返回空串表示允许；否则返回拒绝原因（不消耗费率预算的失败除外）。"""
        if self.killed:
            return self.kill_reason or "killed"
        if qty <= 0 or qty > self.limits.max_order_qty:
            return "order qty outside limit"
        if open_orders >= self.limits.max_open_orders:
            return "open order cap"
        next_pos = position + side.sign * qty
        if abs(next_pos) > self.limits.max_position:
            return "position cap"
        if not (mid > 0) or not math.isfinite(mid):
            return "price deviation cap"
        notional = abs(next_pos) * mid
        if not math.isfinite(notional) or notional > self.limits.max_notional:
            return "notional cap"
        dev_bps = abs(price - mid) / mid * 10_000.0
        if not math.isfinite(dev_bps) or dev_bps > self.limits.max_price_deviation_bps:
            return "price deviation cap"
        self._prune(now_ns)
        if len(self._recent) >= self.limits.max_orders_per_sec:
            return "order rate cap"
        self._recent.append(now_ns)
        return ""

    def _prune(self, now_ns: int) -> None:
        cutoff = now_ns - 1_000_000_000
        self._recent = [t for t in self._recent if t >= cutoff]
