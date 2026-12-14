#!/usr/bin/env python3
"""加密货币期权对冲研究仓库的命令行工具。"""

from __future__ import annotations

import argparse
import math

from crypto_options_mm.regress import fit_hedge_regression
from crypto_options_mm.sim import SimConfig, compare


def report(steps: int, stress: bool) -> None:
    # 合成面板数据，复现论文的回归结构。
    n = 2000
    delta = [math.sin(i / 17) for i in range(n)]
    vega = [math.cos(i / 23) for i in range(n)]
    gamma = [math.sin(i / 11) for i in range(n)]
    vomma = [math.cos(i / 31) for i in range(n)]
    vanna = [math.sin(i / 41) for i in range(n)]
    shock = [1 if 800 <= i < 1100 else 0 for i in range(n)]
    futures = [
        -0.955 * d + 0.12 * v + 0.05 * g + 0.01 * vo + 0.02 * va
        + (0.16 * d if s else 0.0)
        for d, v, g, vo, va, s in zip(delta, vega, gamma, vomma, vanna, shock)
    ]

    simple = fit_hedge_regression(futures, delta)
    full = fit_hedge_regression(futures, delta, vega, gamma, vomma, vanna)
    stressed = fit_hedge_regression(futures, delta, vega, gamma, vomma, vanna,
                                    shock=shock)

    print("=== 复现的对冲回归（合成面板） ===")
    print(f"仅 Delta       : slope={simple.coef[1]:+.3f}  adj R2={simple.adj_r2:.3f}")
    print(f"+ 高阶希腊字母 : slope={full.coef[1]:+.3f}  adj R2={full.adj_r2:.3f}")
    # 列布局：截距、5 个希腊字母斜率、冲击主效应、5 个交互项。
    print(f"+ 冲击倾斜     : shock x delta={stressed.coef[7]:+.3f}  adj R2={stressed.adj_r2:.3f}")
    print("论文基准：压力下斜率 -0.955 -> -0.795；adj R2 0.917 -> 0.943")

    cfg = SimConfig(steps=steps, stress=stress)
    print(f"\n=== 仿真（{'压力' if stress else '正常'}情景，{steps} 步） ===")
    print(f"{'策略':<12} {'P&L':>12} {'P&L 标准差':>10} {'平均|对冲误差|':>20}")
    for r in compare(cfg):
        print(f"{r.policy:<12} {r.total_pnl:>12.2f} {r.pnl_std:>10.2f} "
              f"{r.mean_abs_hedge_error:>20.5f}")


def main() -> None:
    p = argparse.ArgumentParser(description=__doc__)
    sub = p.add_subparsers(dest="cmd", required=True)
    rp = sub.add_parser("report", help="打印回归结果与仿真对比")
    rp.add_argument("--steps", type=int, default=2000)
    rp.add_argument("--stress", action="store_true")
    args = p.parse_args()
    if args.cmd == "report":
        report(args.steps, args.stress)


if __name__ == "__main__":
    main()
