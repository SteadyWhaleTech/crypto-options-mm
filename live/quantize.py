"""价格 / 数量的 Decimal 精确量化与固定小数格式化。

移植自 crypto-midfreq/midfreq/hf15m_venues.py（同逻辑，去除五所特有分支）。
期权价格在 Deribit 以 BTC 计，数量以合约张数计；任何二进制浮点漂移都会导致
交易所拒单，因此 tick/step 一律用 Decimal 取整，输出永不使用科学计数法。
"""

from __future__ import annotations

from decimal import Decimal, InvalidOperation, ROUND_CEILING, ROUND_DOWN, ROUND_FLOOR
import math


def _to_decimal(val: float) -> Decimal:
    return Decimal(str(val))


def quantize_decimal_step(val: float, step: float, rounding: str) -> Decimal:
    """把 `val` 量化为 `step` 的整数倍（Decimal，无二进制浮点漂移）。"""
    if not (math.isfinite(val) and math.isfinite(step)) or step <= 0.0:
        return Decimal("0")
    try:
        dv = _to_decimal(val)
        ds = _to_decimal(step)
        if ds <= 0:
            return Decimal("0")
        steps = (dv / ds).to_integral_value(rounding=rounding)
        return steps * ds
    except (InvalidOperation, ZeroDivisionError):
        return Decimal("0")


def format_fixed_decimal(d: Decimal) -> str:
    """格式化为定点字符串，禁止 1e-05 这类科学计数法。"""
    s = format(d, "f")
    if "." in s:
        s = s.rstrip("0").rstrip(".")
    return "0" if s in ("", "-0") else s


def round_step_down(qty: float, step: float) -> float:
    """数量向下取整到 step 的整数倍（被动挂单不超量；非正数或非有限值返回 0）。"""
    if step <= 0.0 or not math.isfinite(qty) or qty <= 0.0:
        return 0.0
    return float(quantize_decimal_step(qty, step, ROUND_DOWN))


def round_tick(price: float, tick: float, side: str) -> float:
    """被动取整：BUY 向下贴 tick，SELL 向上贴 tick（保证 post-only 不穿价；非法价格返回 0）。"""
    if not math.isfinite(price) or price <= 0.0:
        return 0.0
    if tick <= 0.0:
        return price
    rounding = ROUND_FLOOR if side.upper() == "BUY" else ROUND_CEILING
    return float(quantize_decimal_step(price, tick, rounding))


def format_qty(qty: float, step: float) -> str:
    """按 step 向下取整并输出定点数量字符串。"""
    if not math.isfinite(qty) or qty <= 0.0:
        return "0"
    return format_fixed_decimal(quantize_decimal_step(qty, step, ROUND_DOWN))


def format_price(price: float, tick: float, side: str) -> str:
    """按 side 被动贴 tick 并输出定点价格字符串。"""
    if not math.isfinite(price) or price <= 0.0:
        return "0"
    rounding = ROUND_FLOOR if side.upper() == "BUY" else ROUND_CEILING
    return format_fixed_decimal(quantize_decimal_step(price, tick, rounding))
