"""生成 2025-01-01 ~ 2026-12-14 样本内外（IS/OOS）回测矢量图 SVG，并可经 rsvg-convert 输出高清 PNG。"""

from __future__ import annotations

import csv
import json
import math
from pathlib import Path


def _nice_ticks(vmin: float, vmax: float, count: int = 5) -> list[float]:
    if vmax <= vmin:
        return [vmin]
    span = vmax - vmin
    raw_step = span / max(1, count - 1)
    mag = 10.0 ** math.floor(math.log10(raw_step))
    norm = raw_step / mag
    if norm <= 1.5:
        step = 1.0 * mag
    elif norm <= 3.0:
        step = 2.0 * mag
    elif norm <= 7.0:
        step = 5.0 * mag
    else:
        step = 10.0 * mag
    lo = math.floor(vmin / step) * step
    ticks: list[float] = []
    v = lo
    while v <= vmax + step * 0.5:
        if v >= vmin - step * 0.01 and v <= vmax + step * 0.01:
            ticks.append(v)
        v += step
    return ticks


def _fmt_usd(v: float) -> str:
    av = abs(v)
    sign = "-" if v < 0 else ""
    if av >= 1_000_000:
        return f"{sign}${av/1e6:.1f}M"
    if av >= 1_000:
        return f"{sign}${av/1e3:.0f}k"
    return f"{sign}${av:.0f}"


def generate_svg(daily_csv: Path, summary_json: Path, out_svg: Path) -> None:
    rows = []
    with daily_csv.open("r", encoding="utf-8") as f:
        for r in csv.DictReader(f):
            rows.append({
                "date": r["date"],
                "is_oos": int(r["is_oos"]),
                "btc": float(r["btc_close"]),
                "iv": float(r["iv_proxy"]) * 100.0,
                "eq_a": float(r["eq_a"]),
                "dd_a": float(r["dd_a"]),
                "eq_b": float(r["eq_b"]),
                "dd_b": float(r["dd_b"]),
                "eq_c": float(r["eq_c"]),
                "dd_c": float(r["dd_c"]),
            })
    summary = json.loads(summary_json.read_text(encoding="utf-8"))
    n = len(rows)
    oos_idx = next((i for i, r in enumerate(rows) if r["is_oos"] == 1), n // 2)

    W, H = 1400, 980
    ML, MR = 88, 44
    PW = W - ML - MR

    # 3 个主图面板 + 底部指标汇总表
    P1_Y, P1_H = 92, 285    # 累计 PnL
    P2_Y, P2_H = 415, 160   # 实时回撤
    P3_Y, P3_H = 610, 155   # BTC 现货 & IV
    TBL_Y = 800

    def x_at(i: int) -> float:
        return ML + PW * (i / max(1, n - 1))

    oos_x = x_at(oos_idx)

    parts: list[str] = []
    parts.append(f'<svg xmlns="http://www.w3.org/2000/svg" width="{W}" height="{H}" viewBox="0 0 {W} {H}">')
    parts.append("""<style>
      .bg { fill: #0d1117; }
      .panel { fill: #161b22; stroke: #30363d; stroke-width: 1; }
      .grid { stroke: #21262d; stroke-width: 1; }
      .axis { fill: #8b949e; font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", Helvetica, Arial, sans-serif; font-size: 11px; }
      .title { fill: #f0f6fc; font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", Helvetica, Arial, sans-serif; font-size: 20px; font-weight: 700; }
      .subtitle { fill: #8b949e; font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", Helvetica, Arial, sans-serif; font-size: 12px; }
      .ptitle { fill: #c9d1d9; font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", Helvetica, Arial, sans-serif; font-size: 13px; font-weight: 600; }
      .legend { fill: #c9d1d9; font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", Helvetica, Arial, sans-serif; font-size: 12px; }
      .tbl-h { fill: #8b949e; font-family: ui-monospace, SFMono-Regular, Menlo, monospace; font-size: 11px; font-weight: 600; }
      .tbl-v { fill: #e6edf3; font-family: ui-monospace, SFMono-Regular, Menlo, monospace; font-size: 11.5px; }
    </style>""")
    parts.append(f'<rect class="bg" x="0" y="0" width="{W}" height="{H}"/>')

    # Header
    cal = summary["calibrated"]
    parts.append(
        f'<text class="title" x="{ML}" y="38">Crypto Options Market Making — 2025 IS vs. 2026 OOS Backtest (C++20 Engine)</text>'
    )
    parts.append(
        f'<text class="subtitle" x="{ML}" y="60">'
        f'Real Binance fapi BTCUSDT 1h ({summary["start_date"]} → {summary["end_date"]}, {summary["bars_total"]:,} bars) | '
        f'IS Calibrated on 2025 Only: β={cal["beta_is"]:.2e}, spread={cal["base_half_spread_bps"]:.0f}bps, '
        f'gamma_risk={cal["gamma_risk"]:.0f}, CoM={cal["cancel_on_move_bps"]:.0f}bps (Frozen in 2026 OOS)</text>'
    )

    # Helper to draw panel background + OOS shading + vertical split line
    def draw_panel_frame(py: int, ph: int, title: str):
        parts.append(f'<rect class="panel" x="{ML}" y="{py}" width="{PW}" height="{ph}" rx="4"/>')
        parts.append(f'<rect x="{oos_x:.1f}" y="{py}" width="{ML + PW - oos_x:.1f}" height="{ph}" fill="#1f6feb" fill-opacity="0.07"/>')
        parts.append(f'<line x1="{oos_x:.1f}" y1="{py}" x2="{oos_x:.1f}" y2="{py + ph}" stroke="#58a6ff" stroke-width="1.4" stroke-dasharray="5,4"/>')
        parts.append(f'<text class="ptitle" x="{ML + 10}" y="{py + 20}">{title}</text>')

    def polyline(vals: list[float], py: int, ph: int, vmin: float, vmax: float, color: str, width: float = 2.0, dash: str = ""):
        span = max(1e-9, vmax - vmin)
        pts = []
        for i, v in enumerate(vals):
            x = x_at(i)
            y = py + ph - 14 - (ph - 48) * ((v - vmin) / span)
            pts.append(f"{x:.1f},{y:.1f}")
        d_attr = f' stroke-dasharray="{dash}"' if dash else ""
        parts.append(f'<polyline fill="none" stroke="{color}" stroke-width="{width}"{d_attr} points="{" ".join(pts)}"/>')

    # ---- Panel 1: Cumulative PnL ----
    draw_panel_frame(P1_Y, P1_H, "1. Cumulative PnL (USD) — In-Sample (2025) vs. Out-of-Sample (2026)")
    eq_vals = [r["eq_a"] for r in rows] + [r["eq_b"] for r in rows] + [r["eq_c"] for r in rows]
    eq_min = min(0.0, min(eq_vals)) * 1.05
    eq_max = max(eq_vals) * 1.08
    for tk in _nice_ticks(eq_min, eq_max, 6):
        y = P1_Y + P1_H - 14 - (P1_H - 48) * ((tk - eq_min) / max(1e-9, eq_max - eq_min))
        parts.append(f'<line class="grid" x1="{ML}" y1="{y:.1f}" x2="{ML + PW}" y2="{y:.1f}"/>')
        parts.append(f'<text class="axis" x="{ML - 8}" y="{y + 4:.1f}" text-anchor="end">{_fmt_usd(tk)}</text>')

    polyline([r["eq_a"] for r in rows], P1_Y, P1_H, eq_min, eq_max, "#8b949e", 1.8, "4,3")
    polyline([r["eq_b"] for r in rows], P1_Y, P1_H, eq_min, eq_max, "#d29922", 2.0)
    polyline([r["eq_c"] for r in rows], P1_Y, P1_H, eq_min, eq_max, "#3fb950", 2.4)

    # IS / OOS labels
    parts.append(f'<text class="axis" x="{oos_x - 14:.1f}" y="{P1_Y + 20}" text-anchor="end" fill="#8b949e">IN-SAMPLE (2025-01 → 2025-12)</text>')
    parts.append(f'<text class="axis" x="{oos_x + 14:.1f}" y="{P1_Y + 20}" text-anchor="start" fill="#58a6ff">OUT-OF-SAMPLE (2026-01 → 2026-12, Frozen Params)</text>')

    # Legend in Panel 1
    lx, ly = ML + 14, P1_Y + 48
    for col, lbl, dash in [
        ("#3fb950", "C) Shadow Delta + Greeks + C++ Cancel-on-Move", ""),
        ("#d29922", "B) Shadow Delta + Greeks-Aware Quoter", ""),
        ("#8b949e", "A) Plain Delta Baseline", "4,3"),
    ]:
        d_attr = f' stroke-dasharray="{dash}"' if dash else ""
        parts.append(f'<line x1="{lx}" y1="{ly}" x2="{lx + 24}" y2="{ly}" stroke="{col}" stroke-width="2.4"{d_attr}/>')
        parts.append(f'<text class="legend" x="{lx + 32}" y="{ly + 4}">{lbl}</text>')
        ly += 19

    # ---- Panel 2: Underwater Drawdown ----
    draw_panel_frame(P2_Y, P2_H, "2. Underwater Drawdown (USD)")
    dd_vals = [r["dd_a"] for r in rows] + [r["dd_b"] for r in rows] + [r["dd_c"] for r in rows]
    dd_min = min(dd_vals) * 1.12
    dd_max = 0.0
    for tk in _nice_ticks(dd_min, dd_max, 4):
        y = P2_Y + P2_H - 14 - (P2_H - 48) * ((tk - dd_min) / max(1e-9, dd_max - dd_min))
        parts.append(f'<line class="grid" x1="{ML}" y1="{y:.1f}" x2="{ML + PW}" y2="{y:.1f}"/>')
        parts.append(f'<text class="axis" x="{ML - 8}" y="{y + 4:.1f}" text-anchor="end">{_fmt_usd(tk)}</text>')

    polyline([r["dd_a"] for r in rows], P2_Y, P2_H, dd_min, dd_max, "#8b949e", 1.5, "4,3")
    polyline([r["dd_b"] for r in rows], P2_Y, P2_H, dd_min, dd_max, "#d29922", 1.6)
    polyline([r["dd_c"] for r in rows], P2_Y, P2_H, dd_min, dd_max, "#f85149", 2.0)

    # ---- Panel 3: BTCUSDT Spot & IV Regime ----
    draw_panel_frame(P3_Y, P3_H, "3. Underlying Regime: BTCUSDT Spot (Left, Blue) &amp; Causal IV Proxy % (Right, Purple)")
    btc_vals = [r["btc"] for r in rows]
    btc_min, btc_max = min(btc_vals) * 0.94, max(btc_vals) * 1.05
    for tk in _nice_ticks(btc_min, btc_max, 4):
        y = P3_Y + P3_H - 14 - (P3_H - 48) * ((tk - btc_min) / max(1e-9, btc_max - btc_min))
        parts.append(f'<line class="grid" x1="{ML}" y1="{y:.1f}" x2="{ML + PW}" y2="{y:.1f}"/>')
        parts.append(f'<text class="axis" x="{ML - 8}" y="{y + 4:.1f}" text-anchor="end">{_fmt_usd(tk)}</text>')
    polyline(btc_vals, P3_Y, P3_H, btc_min, btc_max, "#58a6ff", 2.0)

    iv_vals = [r["iv"] for r in rows]
    iv_min, iv_max = 20.0, max(100.0, max(iv_vals) * 1.1)
    polyline(iv_vals, P3_Y, P3_H, iv_min, iv_max, "#bc8cff", 1.4, "3,2")
    for tk in (30.0, 60.0, 90.0):
        if tk <= iv_max:
            y = P3_Y + P3_H - 14 - (P3_H - 48) * ((tk - iv_min) / max(1e-9, iv_max - iv_min))
            parts.append(f'<text class="axis" x="{ML + PW + 6}" y="{y + 4:.1f}" fill="#bc8cff">{tk:.0f}%</text>')

    # X-axis date ticks (quarterly)
    shown_months = set()
    for i, r in enumerate(rows):
        ym = r["date"][:7]
        if ym.endswith(("-01", "-04", "-07", "-10")) and ym not in shown_months:
            shown_months.add(ym)
            x = x_at(i)
            parts.append(f'<text class="axis" x="{x:.1f}" y="{P3_Y + P3_H + 16}" text-anchor="middle">{ym}</text>')

    # ---- Bottom Metrics Summary Table ----
    parts.append(f'<rect class="panel" x="{ML}" y="{TBL_Y}" width="{PW}" height="145" rx="4"/>')
    cols = [ML + 16, ML + 290, ML + 430, ML + 545, ML + 665, ML + 785, ML + 915, ML + 1030, ML + 1145]
    headers = [
        "Strategy", "IS PnL (2025)", "IS Sharpe", "IS MaxDD", "IS Fills",
        "OOS PnL (2026)", "OOS Sharpe", "OOS MaxDD", "OOS Fills",
    ]
    for cx, h in zip(cols, headers):
        parts.append(f'<text class="tbl-h" x="{cx}" y="{TBL_Y + 28}">{h}</text>')
    parts.append(f'<line x1="{ML + 12}" y1="{TBL_Y + 38}" x2="{ML + PW - 12}" y2="{TBL_Y + 38}" stroke="#30363d" stroke-width="1"/>')

    st = summary["strategies"]
    table_rows = [
        ("A) Plain Delta (Baseline)", "#8b949e", st["plain_delta"]),
        ("B) Shadow Delta + Greeks", "#d29922", st["shadow_greeks"]),
        ("C) Shadow + Greeks + CoM", "#3fb950", st["shadow_com"]),
    ]
    ry = TBL_Y + 62
    for label, col, data in table_rows:
        im, om = data["is"], data["oos"]
        vals = [
            label,
            f'{im["pnl"]:+,.0f}', f'{im["sharpe"]:+.2f}', f'{im["max_dd"]:,.0f}', f'{im["fills"]:,}',
            f'{om["pnl"]:+,.0f}', f'{om["sharpe"]:+.2f}', f'{om["max_dd"]:,.0f}', f'{om["fills"]:,}',
        ]
        for idx_c, (cx, val) in enumerate(zip(cols, vals)):
            fill_attr = f' fill="{col}" font-weight="600"' if idx_c == 0 else ""
            parts.append(f'<text class="tbl-v" x="{cx}" y="{ry}"{fill_attr}>{val}</text>')
        ry += 25

    parts.append(
        f'<text class="axis" x="{ML + 16}" y="{TBL_Y + 136}">'
        f'Note: 1h OHLC microstructure simulation on real Binance fapi BTCUSDT bars (weekly rolling 6-contract chain, 3bps perp hedge cost, 20% CoM race leakage). '
        f'C++20 hot-path replay p50 = {st["shadow_com"]["p50_ns"]} ns.</text>'
    )
    parts.append("</svg>")

    out_svg.parent.mkdir(parents=True, exist_ok=True)
    out_svg.write_text("\n".join(parts), encoding="utf-8")


if __name__ == "__main__":
    generate_svg(
        Path("logs/backtest_2025_2026_daily.csv"),
        Path("logs/backtest_2025_2026_summary.json"),
        Path("docs/backtest_2025_2026_is_oos.svg"),
    )
    print("Generated docs/backtest_2025_2026_is_oos.svg")
