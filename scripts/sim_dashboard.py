"""读取 Binance 全 4 档费率实盘仿真 JSONL，打印中文实时对比看板。"""

from __future__ import annotations

import json
from pathlib import Path

TIERS = [
    ("vip0", "VIP 0 普通户 (+3.0/5.5bps)"),
    ("vip4", "VIP 3-5 / PM (+1.5/3.5bps)"),
    ("vip8", "VIP 7-9 机构 (0.0/2.0bps)"),
    ("mm",   "做市商 MM (-1.0返佣/1.2bps)"),
]


def main() -> None:
    print(f"{'费率档位':<28} | {'时长':>6} | {'BTC现价':>9} | {'行情(期权)':>12} | {'成交':>4} | {'跳动全撤':>6} | {'组合Delta':>9} | {'永续仓位':>8} | {'净费/返佣':>9} | {'仿真MTM':>9} | {'p50/p99(ns)':>13}")
    print("-" * 145)
    for tid, label in TIERS:
        p = Path(f"logs/binance_live_sim_{tid}.jsonl")
        if not p.exists():
            print(f"{label:<28} | 未启动")
            continue
        lines = [ln for ln in p.read_text(encoding="utf-8").splitlines() if ln.strip()]
        if not lines:
            print(f"{label:<28} | 等待首帧...")
            continue
        d = json.loads(lines[-1])
        ev = f"{d['events']}({d['opt_events']})"
        lat = f"{d['p50_ns']}/{d['p99_ns']}"
        print(
            f"{label:<28} | {d['elapsed_s']:5.1f}s | {d['btc_mid']:9.2f} | {ev:>12} | "
            f"{d['fills']:4d} | {d['cancel_on_move']:6d} | {d['port_delta']:+9.4f} | "
            f"{d['futures_pos']:+8.4f} | ${d['fees_usd']:+8.2f} | ${d['mtm_usd']:+8.2f} | {lat:>13}"
        )


if __name__ == "__main__":
    main()
