"""拉取 Binance fapi BTCUSDT 1h 真实历史 K 线（2025-01-01 至今）并计算严格因果的波动率代理。"""

from __future__ import annotations

import csv
import datetime
import math
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from live.http_pool import shared_pool


def fetch_btcusdt_1h(out_csv: Path, start_iso: str = "2025-01-01T00:00:00Z") -> int:
    pool = shared_pool()
    start_dt = datetime.datetime.fromisoformat(start_iso.replace("Z", "+00:00"))
    cursor_ms = int(start_dt.timestamp() * 1000)
    now_ms = int(pool.get_json("https://fapi.binance.com/fapi/v1/time")["serverTime"])

    rows: list[list] = []
    while cursor_ms < now_ms:
        url = (
            "https://fapi.binance.com/fapi/v1/klines"
            f"?symbol=BTCUSDT&interval=1h&startTime={cursor_ms}&limit=1500"
        )
        batch = pool.get_json(url)
        if not batch:
            break
        rows.extend(batch)
        last_open = int(batch[-1][0])
        if last_open <= cursor_ms:
            break
        cursor_ms = last_open + 3_600_000
        if len(batch) < 1500:
            break

    # 去重并按时间排序
    dedup = {int(r[0]): r for r in rows}
    ordered = [dedup[k] for k in sorted(dedup.keys())]

    out_csv.parent.mkdir(parents=True, exist_ok=True)
    # 严格因果 EWMA 已实现波动率（半衰期 ~48h）+ 8% 隐含波动率风险溢价
    ewma_var = (0.55 ** 2) / (365.0 * 24.0)
    lam = 0.97
    prev_c: float | None = None

    with out_csv.open("w", newline="", encoding="utf-8") as f:
        w = csv.writer(f)
        w.writerow(["ts_ms", "date_utc", "open", "high", "low", "close", "volume", "rv_ann", "iv_proxy"])
        for r in ordered:
            ts = int(r[0])
            o, h, l, c, vol = float(r[1]), float(r[2]), float(r[3]), float(r[4]), float(r[5])
            if prev_c is not None and prev_c > 0 and c > 0:
                ret = math.log(c / prev_c)
                ewma_var = lam * ewma_var + (1.0 - lam) * (ret * ret)
            rv_ann = math.sqrt(max(1e-12, ewma_var * 365.0 * 24.0))
            iv_proxy = max(0.25, min(1.80, rv_ann * 1.08 + 0.03))
            dt_str = datetime.datetime.fromtimestamp(ts / 1000.0, datetime.timezone.utc).strftime(
                "%Y-%m-%d %H:%M:%S"
            )
            w.writerow([ts, dt_str, f"{o:.2f}", f"{h:.2f}", f"{l:.2f}", f"{c:.2f}",
                        f"{vol:.3f}", f"{rv_ann:.6f}", f"{iv_proxy:.6f}"])
            prev_c = c
    return len(ordered)


if __name__ == "__main__":
    out = ROOT / "data" / "btcusdt_1h_2025_2026.csv"
    n = fetch_btcusdt_1h(out)
    print(f"Fetched {n} hourly bars -> {out}")
