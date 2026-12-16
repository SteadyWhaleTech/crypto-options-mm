"""读取 Binance 全 4 档费率实盘仿真 JSONL，打印中文实时对比看板。"""

from __future__ import annotations

import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from scripts.plot_live_sim_zh import compute_live_metrics, load_tier_series

TIERS = [
    ("vip0", "VIP 0 普通户 (+3.0/5.5bps)"),
    ("vip4", "VIP 3-5 / PM (+1.5/3.5bps)"),
    ("vip8", "VIP 7-9 机构 (0.0/2.0bps)"),
    ("mm",   "做市商 MM (-1.0返佣/1.2bps)"),
]


def main() -> None:
    print(f"{'费率档位':<28} | {'状态':<8} | {'时长':>7} | {'BTC现价':>9} | {'行情(期权/OKX)':>18} | {'成交(排/扫/竞)':>16} | {'批(省)':>10} | {'SVI_RMSE':>8} | {'净费/返佣':>9} | {'仿真MTM':>9} | {'p50/p99(ns)':>13}")
    print("-" * 176)
    for tid, label in TIERS:
        ser, mtime = load_tier_series(tid)
        if not ser:
            print(f"{label:<28} | 未启动/等待首帧")
            continue
        m = compute_live_metrics(ser, mtime)
        if m["stale"]:
            st = f"停更{int(m['age_s'])}s"
        elif m["halted"]:
            st = "已熔断"
        else:
            st = "运行中"
        ev = f"{m['events']}({m['opt_events']}/{m['ref_events']})"
        fills_s = f"{m['fills']}({m['q_passive']}/{m['q_sweep']}/{m['q_race']})"
        bat = f"{m['batches']}({m['coalesced']})"
        lat = f"{m['p50_ns']}/{m['p99_ns']}"
        print(
            f"{label:<28} | {st:<8} | {m['elapsed_s']:6.1f}s | {m['btc']:9.2f} | {ev:>18} | "
            f"{fills_s:>16} | {bat:>10} | {m['svi_rmse']:8.4f} | "
            f"${m['fees']:+8.2f} | ${m['mtm']:+8.2f} | {lat:>13}"
        )


if __name__ == "__main__":
    main()
