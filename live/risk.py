"""报单前硬风控与停机条件（移植自 cex_marketmaking/cpp/include/mm/risk.hpp）。

报价层绕不过这些检查：单笔量、持仓、名义、偏离中间价 bps、每秒笔数、
盘口时效、权益亏损、滚动峰值回撤、成交 markout 质量冷却。
时间统一用纳秒（time.time_ns()），与 C++ 内核口径一致。
"""

from __future__ import annotations

from collections import deque
import math
from dataclasses import dataclass, field
from typing import Callable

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
    # 滚动峰值权益（1 分钟桶，自动清理过期桶防长期内存增长）
    _roll_buckets: dict[int, float] = field(default_factory=dict)
    # 待成熟 markout: (mature_ns, instrument, side, fill_px, spot_mid, unit_delta)
    _pending_mo: deque[tuple[int, str, Side, float, float, float]] = field(
        default_factory=lambda: deque(maxlen=512)
    )
    _realized_mo: deque[float] = field(default_factory=lambda: deque(maxlen=512))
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
            # 清理窗口外过期桶，防止长期运行内存泄漏
            stale_keys = [b for b in self._roll_buckets if b < min_bucket]
            for b in stale_keys:
                del self._roll_buckets[b]
            window_peak = equity
            for b, peak in self._roll_buckets.items():
                if min_bucket <= b <= bucket_sec and peak > window_peak:
                    window_peak = peak
            if window_peak - equity >= abs(L.rolling_max_loss):
                if not self.killed:
                    self.kill("rolling loss breached")
                return True
        return False

    # ---- 成交 markout 质量冷却（对应 C++ on_fill_markout_contract / on_options_markout） ----

    def on_fill_markout(self, side: Side, fill_px: float, now_ns: int) -> None:
        self.on_fill_markout_contract("", side, fill_px, 0.0, 0.0, now_ns)

    def on_fill_markout_contract(
        self,
        instrument: str,
        side: Side,
        opt_fill_px_usd: float,
        spot_mid: float,
        unit_delta: float,
        now_ns: int,
    ) -> None:
        """按合约记录成交用于 Delta 对冲后真实期权 markout 评估，杜绝权利金与现货价跨量纲误杀。"""
        L = self.limits
        if (
            L.markout_max_trips == 0
            or L.markout_min_fills == 0
            or not (opt_fill_px_usd > 0.0)
            or not math.isfinite(opt_fill_px_usd)
        ):
            return
        self._pending_mo.append((
            now_ns + L.markout_horizon_secs * 1_000_000_000,
            instrument,
            side,
            opt_fill_px_usd,
            spot_mid,
            unit_delta,
        ))

    def _mature_markouts(
        self,
        now_ns: int,
        calc_bps: Callable[[str, Side, float, float, float], float | None],
    ) -> bool:
        L = self.limits
        if L.markout_max_trips == 0 or L.markout_min_fills == 0:
            return False
        # 冷却结束后自动恢复正常挂单比例
        if self._cooldown_until_ns > 0 and now_ns >= self._cooldown_until_ns:
            self._size_scale = 1.0
        matured = False
        remain: deque[tuple[int, str, Side, float, float, float]] = deque(maxlen=512)
        for mature_ns, inst, side, px, spot_mid, unit_delta in self._pending_mo:
            if mature_ns <= now_ns:
                mo_bps = calc_bps(inst, side, px, spot_mid, unit_delta)
                if mo_bps is not None and math.isfinite(mo_bps):
                    self._realized_mo.append(mo_bps)
                    self._mo_count += 1
                    matured = True
            else:
                remain.append((mature_ns, inst, side, px, spot_mid, unit_delta))
        self._pending_mo = remain
        if not matured or self.in_cooldown(now_ns):
            return False
        n = min(L.markout_window_fills, self._mo_count, len(self._realized_mo))
        if n < L.markout_min_fills:
            return False
        window = list(self._realized_mo)[-n:]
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

    def on_mid_markout(self, mid: float, now_ns: int) -> bool:
        """兼容单标的入口：仅结算 instrument == '' 的挂起样本。"""
        if not (mid > 0.0) or not math.isfinite(mid):
            return False

        def _calc(inst: str, side: Side, px: float, _spot: float, _delta: float) -> float | None:
            if inst != "":
                return None
            return side.sign * ((mid - px) / px) * 10_000.0

        return self._mature_markouts(now_ns, _calc)

    def on_options_markout(
        self,
        cur_spot_mid: float,
        now_ns: int,
        lookup_opt_mark: Callable[[str], float | None],
    ) -> bool:
        """多合约期权真实 markout 结算：扣除已对冲 Delta 腿变动后再相对期权成交价计算 bps。"""
        def _calc(inst: str, side: Side, px: float, fill_spot: float, unit_delta: float) -> float | None:
            if not inst:
                return None
            cur_opt = lookup_opt_mark(inst)
            if cur_opt is None or not (cur_opt > 0.0) or not math.isfinite(cur_opt):
                return None
            d_opt = cur_opt - px
            d_hedge = (
                unit_delta * (cur_spot_mid - fill_spot)
                if (fill_spot > 0.0 and cur_spot_mid > 0.0)
                else 0.0
            )
            denom = max(px, 1.0)
            return side.sign * ((d_opt - d_hedge) / denom) * 10_000.0

        return self._mature_markouts(now_ns, _calc)

    def in_cooldown(self, now_ns: int) -> bool:
        return self._cooldown_until_ns > now_ns

    def size_scale(self, now_ns: int = 0) -> float:
        if now_ns > 0 and self._cooldown_until_ns > 0 and now_ns >= self._cooldown_until_ns:
            self._size_scale = 1.0
            return 1.0
        if now_ns > 0 and self.in_cooldown(now_ns):
            return 0.5
        return self._size_scale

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
