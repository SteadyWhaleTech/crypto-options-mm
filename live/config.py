"""配置加载与 fail-closed 启动门控。

密钥只从环境变量读，不写进配置文件（沿用两个旧仓库的约定）。
`--live` 必须同时满足：配置 `general.confirm_live = "I_UNDERSTAND"`、
环境变量密钥齐全、命令行显式 `--live`；任一缺失则拒绝下单。
"""

from __future__ import annotations

import os
try:
    import tomllib  # Python 3.11+
except ModuleNotFoundError:  # pragma: no cover
    import tomli as tomllib  # type: ignore[no-redef]
from dataclasses import dataclass, field
from pathlib import Path


@dataclass
class Config:
    path: Path
    mode: str                       # paper | live
    confirm_live: str
    venue: str
    raw: dict = field(default_factory=dict)

    def section(self, name: str) -> dict:
        return self.raw.get(name, {})

    def env(self, *names: str) -> str | None:
        for n in names:
            v = os.environ.get(n)
            if v:
                return v
        return None

    def require_live_ready(self) -> None:
        """live 启动前的硬性检查；不满足直接抛错，绝不静默降级为纸面。"""
        if self.mode != "live":
            return
        confirm = self.confirm_live or os.environ.get("CONFIRM_LIVE", "")
        if confirm != "I_UNDERSTAND":
            raise RuntimeError(
                "live 模式要求 general.confirm_live = 'I_UNDERSTAND' 或环境变量 CONFIRM_LIVE=I_UNDERSTAND"
            )
        required = self.section("credentials").get("env", [])
        missing = [n for n in required if not os.environ.get(n)]
        if missing:
            raise RuntimeError(f"live 模式缺少环境变量密钥: {missing}")


def load_config(path: str | Path) -> Config:
    p = Path(path)
    with p.open("rb") as f:
        raw = tomllib.load(f)
    general = raw.get("general", {})
    return Config(
        path=p,
        mode=general.get("mode", "paper"),
        confirm_live=general.get("confirm_live", ""),
        venue=general.get("venue", "deribit"),
        raw=raw,
    )


def build_settings(cfg: Config):
    """把 [venue]/[quoter]/[shadow]/[hedge] 段映射为 EngineSettings。"""
    from .engine import EngineSettings

    v = cfg.section("venue")
    q, s, h = cfg.section("quoter"), cfg.section("shadow"), cfg.section("hedge")
    default_settlement = "inverse" if cfg.venue.lower() == "deribit" else "linear"
    settlement = str(v.get("settlement", default_settlement))
    return EngineSettings(
        settlement=settlement,  # type: ignore[arg-type]
        base_half_spread=float(q.get("base_half_spread", 5.0)),
        gamma_risk=float(q.get("gamma_risk", 0.0)),
        vega_risk=float(q.get("vega_risk", 0.0)),
        inventory_skew=float(q.get("inventory_skew", 0.0)),
        max_inventory=float(q.get("max_inventory", 100.0)),
        max_size=float(q.get("max_size", 1.0)),
        spot_vol_beta=float(s.get("spot_vol_beta", -2e-6)),
        spot_drift=float(s.get("spot_drift", 0.0)),
        vol_drift=float(s.get("vol_drift", 0.0)),
        risk_aversion=float(h.get("risk_aversion", 1.0)),
        futures_drift=float(h.get("futures_drift", 0.0)),
        futures_sigma=float(h.get("futures_sigma", 0.6)),
        jump_intensity=float(h.get("jump_intensity", 0.0)),
        jump_mean=float(h.get("jump_mean", 0.0)),
        jump_sigma=float(h.get("jump_sigma", 0.0)),
        basis_sigma=float(h.get("basis_sigma", 0.0)),
        hedge_band=float(h.get("hedge_band", 0.05)),
        r=float(h.get("r", 0.0)),
        fee_bps=float(h.get("fee_bps", 1.0)),
    )


def build_risk_limits(cfg: Config):
    """把 [risk] 段映射为 RiskLimits（fail-closed 默认值，缺失字段绝不静默放宽到无穷大）。"""
    from .risk import RiskLimits

    r = cfg.section("risk")
    return RiskLimits(
        max_position=float(r.get("max_position", 100.0)),
        max_order_qty=float(r.get("max_order_qty", 10.0)),
        max_notional=float(r.get("max_notional", 100_000.0)),
        max_orders_per_sec=int(r.get("max_orders_per_sec", 5)),
        max_price_deviation_bps=float(r.get("max_price_deviation_bps", 50.0)),
        stale_book_ms=int(r.get("stale_book_ms", 2000)),
        max_loss=float(r.get("max_loss", 50.0)),
        max_open_orders=int(r.get("max_open_orders", 8)),
        rolling_loss_window_secs=int(r.get("rolling_loss_window_secs", 900)),
        rolling_max_loss=float(r.get("rolling_max_loss", 0.0)),
        markout_window_fills=int(r.get("markout_window_fills", 20)),
        markout_min_fills=int(r.get("markout_min_fills", 10)),
        markout_horizon_secs=int(r.get("markout_horizon_secs", 30)),
        markout_cooldown_bps=float(r.get("markout_cooldown_bps", -0.8)),
        markout_cooldown_secs=int(r.get("markout_cooldown_secs", 900)),
        markout_max_trips=int(r.get("markout_max_trips", 2)),
    )


def build_specs(cfg: Config) -> dict:
    """把 [chain].instruments 映射为 InstrumentSpec 表。"""
    from .engine import InstrumentSpec

    out: dict[str, InstrumentSpec] = {}
    for row in cfg.section("chain").get("instruments", []):
        spec = InstrumentSpec(
            instrument=str(row["instrument"]),
            strike=float(row["strike"]),
            kind=str(row.get("kind", "call")),
            tau=float(row["tau"]),
            iv_fallback=float(row.get("iv_fallback", 0.6)),
            lot=float(row.get("lot", 0.1)),
            tick=float(row.get("tick", 0.0001)),
            step=float(row.get("step", 0.1)),
            contract_size=float(row.get("contract_size", 1.0)),
        )
        out[spec.instrument] = spec
    return out


def build_venue(cfg: Config, specs: dict, dry_run: bool = True):
    """按 [general].venue 构造真实适配器（binance / binance+bitget）。"""
    from .binance import BinanceVenue
    from .bitget import BitgetFuturesVenue
    from .venue import CompositeVenue

    v = cfg.section("venue")
    underlying = str(v.get("underlying", "BTCUSDT"))
    testnet = bool(v.get("testnet", True))
    venue_name = cfg.venue.lower()

    bn_key = cfg.env("BINANCE_API_KEY") or ""
    bn_sec = cfg.env("BINANCE_API_SECRET") or ""

    if venue_name == "binance":
        return BinanceVenue(
            api_key=bn_key,
            api_secret=bn_sec,
            underlying=underlying,
            specs=specs,
            testnet=testnet,
            dry_run=dry_run,
        )
    if venue_name == "binance+bitget":
        opt_venue = BinanceVenue(
            api_key=bn_key,
            api_secret=bn_sec,
            underlying=underlying,
            specs=specs,
            testnet=testnet,
            dry_run=dry_run,
        )
        bg_venue = BitgetFuturesVenue(
            api_key=cfg.env("BITGET_API_KEY") or "",
            api_secret=cfg.env("BITGET_API_SECRET") or "",
            passphrase=cfg.env("BITGET_API_PASSPHRASE") or "",
            symbol=str(v.get("hedge_symbol", underlying)),
            product_type=str(v.get("bitget_product_type", "USDT-FUTURES")),
            margin_coin=str(v.get("currency", "USDT")),
            demo=bool(v.get("bitget_demo", testnet)),
            dry_run=dry_run,
        )
        return CompositeVenue(option_venue=opt_venue, hedge_venue=bg_venue)
    raise ValueError(f"unsupported live venue: {cfg.venue!r} (expected 'binance' or 'binance+bitget')")
