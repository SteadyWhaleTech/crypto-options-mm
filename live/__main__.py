"""`python3 -m live` 入口：paper 模式跑合成链闭环；live 需显式开关与密钥。

用法：
    python3 -m live paper --steps 500 --config config/deribit.paper.example.toml
    python3 -m live paper --steps 500            # 用内置合成参数
"""

from __future__ import annotations

import argparse
import random
import signal
import time

from crypto_options_mm.pricing import black76_greeks

from .book import usd_to_venue_price
from .config import build_risk_limits, build_settings, build_specs, build_venue, load_config
from .engine import EngineSettings, InstrumentSpec, MmEngine
from .journal import Journal
from .risk import RiskLimits
from .venue import PaperVenue


def run_paper(steps: int, seed: int, logs_dir: str, config_path: str = "") -> None:
    rng = random.Random(seed)
    venue = PaperVenue(equity_usd=10_000.0)
    underlying0 = 100_000.0
    venue.set_underlying(underlying0 * 0.9999, underlying0 * 1.0001)

    if config_path:
        cfg = load_config(config_path)
        settings = build_settings(cfg)
        limits = build_risk_limits(cfg)
        specs = build_specs(cfg)
    else:
        # 内置合成参数（Binance eapi USDT 线性多合约链演示），关闭硬亏损 kill、放宽上限
        settings = EngineSettings(
            settlement="linear", hedge_band=0.05, base_half_spread=10.0,
        )
        limits = RiskLimits(
            max_loss=0.0, rolling_max_loss=0.0, markout_max_trips=0,
            max_position=1e9, max_order_qty=1e6, max_notional=1e12,
            max_open_orders=16,
        )
        specs = {
            "BTC-260130-95000-P": InstrumentSpec(
                instrument="BTC-260130-95000-P",
                strike=95_000.0, kind="put", tau=30 / 365, iv_fallback=0.62,
                lot=0.1, tick=5.0, step=0.01,
            ),
            "BTC-260130-100000-C": InstrumentSpec(
                instrument="BTC-260130-100000-C",
                strike=100_000.0, kind="call", tau=30 / 365, iv_fallback=0.60,
                lot=0.1, tick=5.0, step=0.01,
            ),
            "BTC-260130-100000-P": InstrumentSpec(
                instrument="BTC-260130-100000-P",
                strike=100_000.0, kind="put", tau=30 / 365, iv_fallback=0.60,
                lot=0.1, tick=5.0, step=0.01,
            ),
            "BTC-260130-105000-C": InstrumentSpec(
                instrument="BTC-260130-105000-C",
                strike=105_000.0, kind="call", tau=30 / 365, iv_fallback=0.58,
                lot=0.1, tick=5.0, step=0.01,
            ),
        }

    journal = Journal(logs_dir, run_name="paper_demo")
    engine = MmEngine(
        venue=venue, specs=specs,
        settings=settings, limits=limits, journal=journal,
    )

    f = underlying0
    for _ in range(steps):
        # 标的随机游走
        f *= 1 + rng.gauss(0, 0.0008)
        venue.set_underlying(f * 0.9999, f * 1.0001)
        # 期权 BBO 由 Black-76 公允价值（USD）± 半价差合成，并按结算口径换算为交易所报价货币
        for spec in specs.values():
            g = black76_greeks(f, spec.strike, spec.tau, spec.iv_fallback,
                               settings.r, spec.kind)
            half = settings.base_half_spread
            bid_v = usd_to_venue_price(max(0.0, g.price - half), f, settings.settlement)
            ask_v = usd_to_venue_price(g.price + half, f, settings.settlement)
            venue.set_option_bbo(spec.instrument, bid_v, ask_v)
        engine.step()

    pg = engine.portfolio.total
    print(f"steps={steps}  settlement={settings.settlement}  contracts={len(specs)}  "
          f"port_delta={pg.delta:+.4f}  port_vega={pg.vega:+.1f}  "
          f"futures_pos={engine.futures_pos:+.4f}  oms_cash={engine.oms.cash:+.2f}  "
          f"fills={engine.oms.fill_count}  "
          f"halted={engine.halted} {engine.halt_reason}")


def run_live(config_path: str, steps: int, interval_ms: int, logs_dir: str, dry_run: bool) -> None:
    cfg = load_config(config_path)
    if not dry_run:
        if cfg.mode != "live":
            raise RuntimeError("实盘下单要求配置 general.mode = 'live'（或加 --dry-run 跑测试网纸流）")
        cfg.require_live_ready()
    settings = build_settings(cfg)
    limits = build_risk_limits(cfg)
    specs = build_specs(cfg)
    venue = build_venue(cfg, specs, dry_run=dry_run)
    journal = Journal(logs_dir, run_name=f"{cfg.venue.replace('+', '_')}_{'dry' if dry_run else 'live'}")
    engine = MmEngine(venue=venue, specs=specs, settings=settings, limits=limits, journal=journal)

    stop_requested = False

    def _on_signal(_signum, _frame):
        nonlocal stop_requested
        stop_requested = True

    prev_int = signal.signal(signal.SIGINT, _on_signal)
    prev_term = signal.signal(signal.SIGTERM, _on_signal)

    venue.connect()
    executed_steps = 0
    anchored = False
    try:
        # 启动对账：实盘先撤残留旧挂单并拉取现有永续仓位作为基线
        if not dry_run:
            try:
                venue.cancel_all()
            except Exception:
                pass
            engine.futures_pos = venue.futures_position()
        while not stop_requested and (steps <= 0 or executed_steps < steps):
            u_bbo = venue.underlying_bbo()
            if u_bbo.bid > 0:
                if not anchored and not dry_run:
                    engine.anchor_startup_positions(venue.option_bbo(), u_bbo)
                    anchored = True
                engine.step(underlying=u_bbo)
                executed_steps += 1
            if stop_requested or (steps > 0 and executed_steps >= steps):
                break
            time.sleep(max(0.05, interval_ms / 1000.0))
    finally:
        # 无论正常退出、Ctrl-C、SIGTERM 还是异常崩溃，必撤全部在途期权挂单
        try:
            venue.cancel_all()
        except Exception:
            pass
        venue.close()
        signal.signal(signal.SIGINT, prev_int)
        signal.signal(signal.SIGTERM, prev_term)

    pg = engine.portfolio.total
    print(f"venue={cfg.venue}  dry_run={dry_run}  steps={executed_steps}  "
          f"port_delta={pg.delta:+.4f}  futures_pos={engine.futures_pos:+.4f}  "
          f"halted={engine.halted} {engine.halt_reason}")


def main() -> int:
    p = argparse.ArgumentParser(description="加密期权做市实盘层（paper / live）")
    sub = p.add_subparsers(dest="cmd", required=True)
    sp = sub.add_parser("paper", help="离线合成链纸面闭环")
    sp.add_argument("--steps", type=int, default=500)
    sp.add_argument("--seed", type=int, default=42)
    sp.add_argument("--logs", default="logs/live")
    sp.add_argument("--config", default="")

    sl = sub.add_parser("live", help="真实交易所 REST/WS 接入（默认 --dry-run 测试网纸流）")
    sl.add_argument("--config", required=True)
    sl.add_argument("--steps", type=int, default=0, help="运行拍数，0 表示持续运行")
    sl.add_argument("--interval-ms", type=int, default=1000)
    sl.add_argument("--logs", default="logs/live")
    sl.add_argument("--dry-run", action="store_true", help="只接真实行情，不发实盘私有写请求")
    args = p.parse_args()

    if args.cmd == "paper":
        run_paper(args.steps, args.seed, args.logs, args.config)
    elif args.cmd == "live":
        run_live(args.config, args.steps, args.interval_ms, args.logs, args.dry_run)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
