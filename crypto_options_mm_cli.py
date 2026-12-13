#!/usr/bin/env python3
"""CLI for the crypto-options hedging research repo."""

from __future__ import annotations

import argparse
import math

from crypto_options_mm.regress import fit_hedge_regression
from crypto_options_mm.sim import SimConfig, compare


def report(steps: int, stress: bool) -> None:
    # Synthetic panel reproducing the paper's regression structure.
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

    print("=== Replicated hedge regressions (synthetic panel) ===")
    print(f"delta only     : slope={simple.coef[1]:+.3f}  adj R2={simple.adj_r2:.3f}")
    print(f"+ higher-order : slope={full.coef[1]:+.3f}  adj R2={full.adj_r2:.3f}")
    # Layout: intercept, 5 greek slopes, shock main effect, 5 interactions.
    print(f"+ shock tilt   : shock x delta={stressed.coef[7]:+.3f}  adj R2={stressed.adj_r2:.3f}")
    print("Paper benchmarks: slope -0.955 -> -0.795 in stress; adj R2 0.917 -> 0.943")

    cfg = SimConfig(steps=steps, stress=stress)
    print(f"\n=== Simulation ({'stress' if stress else 'normal'} regime, {steps} steps) ===")
    print(f"{'policy':<12} {'P&L':>12} {'P&L sd':>10} {'mean |hedge error|':>20}")
    for r in compare(cfg):
        print(f"{r.policy:<12} {r.total_pnl:>12.2f} {r.pnl_std:>10.2f} "
              f"{r.mean_abs_hedge_error:>20.5f}")


def main() -> None:
    p = argparse.ArgumentParser(description=__doc__)
    sub = p.add_subparsers(dest="cmd", required=True)
    rp = sub.add_parser("report", help="print regressions and simulation comparison")
    rp.add_argument("--steps", type=int, default=2000)
    rp.add_argument("--stress", action="store_true")
    args = p.parse_args()
    if args.cmd == "report":
        report(args.steps, args.stress)


if __name__ == "__main__":
    main()
