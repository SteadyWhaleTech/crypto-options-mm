"""生成全中文 2025–2026 多费率级别（VIP0 / VIP3-5 / VIP7-9 / MM返佣）样本内外回测高清图。"""

from __future__ import annotations

import csv
import json
import math
from pathlib import Path


def _nice_ticks(vmin: float, vmax: float, count: int = 5) -> list[float]:
    if vmax <= vmin:
        return [vmin]
    span = vmax - vmin
    raw = span / max(1, count - 1)
    mag = 10.0 ** math.floor(math.log10(raw))
    norm = raw / mag
    step = (1.0 if norm <= 1.5 else 2.0 if norm <= 3.0 else 5.0 if norm <= 7.0 else 10.0) * mag
    lo = math.floor(vmin / step) * step
    ticks = []
    v = lo
    while v <= vmax + step * 0.5:
        if vmin - step * 0.01 <= v <= vmax + step * 0.01:
            ticks.append(v)
        v += step
    return ticks


def _fmt_usd(v: float) -> str:
    sign = "-" if v < 0 else ""
    av = abs(v)
    if av >= 1_000:
        return f"{sign}${av/1e3:.0f}k"
    return f"{sign}${av:.0f}"


def generate_chinese_svg(daily_csv: Path, summary_json: Path, out_svg: Path) -> None:
    rows = []
    with daily_csv.open("r", encoding="utf-8") as f:
        for r in csv.DictReader(f):
            rows.append({
                "date": r["date"],
                "is_oos": int(r["is_oos"]),
                "btc": float(r["btc_close"]),
                "eq_vip0": float(r["eq_vip0"]),
                "dd_vip0": float(r["dd_vip0"]),
                "eq_vip4": float(r["eq_vip4"]),
                "dd_vip4": float(r["dd_vip4"]),
                "eq_vip8": float(r["eq_vip8"]),
                "dd_vip8": float(r["dd_vip8"]),
                "eq_mm": float(r["eq_mm"]),
                "dd_mm": float(r["dd_mm"]),
            })
    summary = json.loads(summary_json.read_text(encoding="utf-8"))
    tiers = summary["tiers"]
    n = len(rows)
    oos_idx = next((i for i, r in enumerate(rows) if r["is_oos"] == 1), n // 2)

    W, H = 1440, 1040
    ML, MR = 92, 44
    PW = W - ML - MR

    P1_Y, P1_H = 92, 300    # 面板1：4档费率累计净收益曲线
    P2_Y, P2_H = 428, 165   # 面板2：4档费率实时回撤曲线
    P3_Y, P3_H = 626, 175   # 面板3：两年总费用摩擦 vs 净收益对比柱状图
    TBL_Y = 830             # 底部中文指标汇总表

    def x_at(i: int) -> float:
        return ML + PW * (i / max(1, n - 1))

    oos_x = x_at(oos_idx)

    colors = {
        "mm": "#3fb950",     # 绿：做市商返佣
        "vip8": "#58a6ff",   # 蓝：机构 0 挂单费
        "vip4": "#d29922",   # 黄：VIP 3-5 / OKX PM
        "vip0": "#f85149",   # 红：VIP 0 普通户
    }

    parts: list[str] = []
    parts.append(f'<svg xmlns="http://www.w3.org/2000/svg" width="{W}" height="{H}" viewBox="0 0 {W} {H}">')
    parts.append("""<style>
      .bg { fill: #0d1117; }
      .panel { fill: #161b22; stroke: #30363d; stroke-width: 1; }
      .grid { stroke: #21262d; stroke-width: 1; }
      .axis { fill: #8b949e; font-family: "Hiragino Sans GB", "Heiti SC", sans-serif; font-size: 11px; }
      .title { fill: #f0f6fc; font-family: "Hiragino Sans GB", "Heiti SC", sans-serif; font-size: 20px; font-weight: 700; }
      .subtitle { fill: #8b949e; font-family: "Hiragino Sans GB", "Heiti SC", sans-serif; font-size: 12px; }
      .ptitle { fill: #c9d1d9; font-family: "Hiragino Sans GB", "Heiti SC", sans-serif; font-size: 13px; font-weight: 600; }
      .legend { fill: #e6edf3; font-family: "Hiragino Sans GB", "Heiti SC", sans-serif; font-size: 12px; }
      .tbl-h { fill: #8b949e; font-family: "Hiragino Sans GB", "Heiti SC", sans-serif; font-size: 11.5px; font-weight: 600; }
      .tbl-v { fill: #e6edf3; font-family: "Hiragino Sans GB", "Heiti SC", ui-monospace, monospace; font-size: 11.5px; }
    </style>""")
    parts.append(f'<rect class="bg" x="0" y="0" width="{W}" height="{H}"/>')

    parts.append(
        f'<text class="title" x="{ML}" y="38">加密期权做市多费率级别回测 — 2025 样本内 vs. 2026 样本外（C++20 引擎）</text>'
    )
    parts.append(
        f'<text class="subtitle" x="{ML}" y="62">'
        f'真实 Binance fapi BTCUSDT 1h 历史数据（{summary["start_date"]} 至 {summary["end_date"]}，共 {summary["bars_total"]:,} 根）| '
        f'按真实交易所规则：期权按标的指数计费且封顶 10% 权利金，冻结 2025 标定参数（β={summary["beta_is"]:.2e}，Shadow Delta + Greeks + Cancel-on-Move）</text>'
    )

    def draw_ts_frame(py: int, ph: int, title: str):
        parts.append(f'<rect class="panel" x="{ML}" y="{py}" width="{PW}" height="{ph}" rx="4"/>')
        parts.append(f'<rect x="{oos_x:.1f}" y="{py}" width="{ML + PW - oos_x:.1f}" height="{ph}" fill="#1f6feb" fill-opacity="0.07"/>')
        parts.append(f'<line x1="{oos_x:.1f}" y1="{py}" x2="{oos_x:.1f}" y2="{py + ph}" stroke="#58a6ff" stroke-width="1.4" stroke-dasharray="5,4"/>')
        parts.append(f'<text class="ptitle" x="{ML + 12}" y="{py + 22}">{title}</text>')

    def polyline(vals: list[float], py: int, ph: int, vmin: float, vmax: float, color: str, width: float = 2.0, dash: str = ""):
        span = max(1e-9, vmax - vmin)
        pts = [f"{x_at(i):.1f},{py + ph - 16 - (ph - 52) * ((v - vmin) / span):.1f}" for i, v in enumerate(vals)]
        d_attr = f' stroke-dasharray="{dash}"' if dash else ""
        parts.append(f'<polyline fill="none" stroke="{color}" stroke-width="{width}"{d_attr} points="{" ".join(pts)}"/>')

    # ---- 面板 1：累计净收益曲线 ----
    draw_ts_frame(P1_Y, P1_H, "一、不同账号费率级别累计净收益（USD）— 2025 样本内 vs. 2026 样本外")
    all_eq = [r[k] for r in rows for k in ("eq_vip0", "eq_vip4", "eq_vip8", "eq_mm")]
    eq_min, eq_max = min(0.0, min(all_eq)) * 1.05, max(all_eq) * 1.08
    for tk in _nice_ticks(eq_min, eq_max, 6):
        y = P1_Y + P1_H - 16 - (P1_H - 52) * ((tk - eq_min) / max(1e-9, eq_max - eq_min))
        parts.append(f'<line class="grid" x1="{ML}" y1="{y:.1f}" x2="{ML + PW}" y2="{y:.1f}"/>')
        parts.append(f'<text class="axis" x="{ML - 8}" y="{y + 4:.1f}" text-anchor="end">{_fmt_usd(tk)}</text>')

    polyline([r["eq_vip0"] for r in rows], P1_Y, P1_H, eq_min, eq_max, colors["vip0"], 1.9, "4,3")
    polyline([r["eq_vip4"] for r in rows], P1_Y, P1_H, eq_min, eq_max, colors["vip4"], 2.0)
    polyline([r["eq_vip8"] for r in rows], P1_Y, P1_H, eq_min, eq_max, colors["vip8"], 2.1)
    polyline([r["eq_mm"] for r in rows], P1_Y, P1_H, eq_min, eq_max, colors["mm"], 2.5)

    parts.append(f'<text class="axis" x="{oos_x - 14:.1f}" y="{P1_Y + 22}" text-anchor="end" fill="#8b949e">样本内 IS（2025 全年标定）</text>')
    parts.append(f'<text class="axis" x="{oos_x + 14:.1f}" y="{P1_Y + 22}" text-anchor="start" fill="#58a6ff">样本外 OOS（2026 参数冻结验证）</text>')

    lx, ly = ML + 14, P1_Y + 48
    for tid, lbl, dash in [
        ("mm", "做市商 MM 计划（期权 -1.0bps 返佣 / 永续 1.2bps）", ""),
        ("vip8", "机构户 VIP 7–9（期权 0bps / 永续 2.0bps）", ""),
        ("vip4", "中阶户 VIP 3–5 / OKX 组合保证金（+1.5bps / 3.5bps）", ""),
        ("vip0", "普通户 VIP 0（期权 +3.0bps 封顶10%权利金 / 永续 5.5bps）", "4,3"),
    ]:
        d_attr = f' stroke-dasharray="{dash}"' if dash else ""
        parts.append(f'<line x1="{lx}" y1="{ly}" x2="{lx + 24}" y2="{ly}" stroke="{colors[tid]}" stroke-width="2.4"{d_attr}/>')
        parts.append(f'<text class="legend" x="{lx + 32}" y="{ly + 4}">{lbl}</text>')
        ly += 20

    # ---- 面板 2：实时回撤曲线 ----
    draw_ts_frame(P2_Y, P2_H, "二、不同费率级别实时回撤（USD）")
    all_dd = [r[k] for r in rows for k in ("dd_vip0", "dd_vip4", "dd_vip8", "dd_mm")]
    dd_min, dd_max = min(all_dd) * 1.15, 0.0
    for tk in _nice_ticks(dd_min, dd_max, 4):
        y = P2_Y + P2_H - 16 - (P2_H - 52) * ((tk - dd_min) / max(1e-9, dd_max - dd_min))
        parts.append(f'<line class="grid" x1="{ML}" y1="{y:.1f}" x2="{ML + PW}" y2="{y:.1f}"/>')
        parts.append(f'<text class="axis" x="{ML - 8}" y="{y + 4:.1f}" text-anchor="end">{_fmt_usd(tk)}</text>')

    polyline([r["dd_vip0"] for r in rows], P2_Y, P2_H, dd_min, dd_max, colors["vip0"], 1.8, "4,3")
    polyline([r["dd_vip4"] for r in rows], P2_Y, P2_H, dd_min, dd_max, colors["vip4"], 1.6)
    polyline([r["dd_vip8"] for r in rows], P2_Y, P2_H, dd_min, dd_max, colors["vip8"], 1.6)
    polyline([r["dd_mm"] for r in rows], P2_Y, P2_H, dd_min, dd_max, colors["mm"], 2.0)

    # X 轴季度日期刻度（放在面板2下方）
    shown = set()
    for i, r in enumerate(rows):
        ym = r["date"][:7]
        if ym.endswith(("-01", "-04", "-07", "-10")) and ym not in shown:
            shown.add(ym)
            parts.append(f'<text class="axis" x="{x_at(i):.1f}" y="{P2_Y + P2_H + 16}" text-anchor="middle">{ym}</text>')

    # ---- 面板 3：两年累计毛利 / 手续费 / 净收益横向柱状分解 ----
    parts.append(f'<rect class="panel" x="{ML}" y="{P3_Y}" width="{PW}" height="{P3_H}" rx="4"/>')
    parts.append(f'<text class="ptitle" x="{ML + 12}" y="{P3_Y + 22}">三、两年累计（2025+2026）净收益 vs. 期权手续费/返佣 &amp; 永续对冲成本分解（USD）</text>')

    bar_x0 = ML + 310
    bar_max_w = 500
    max_bar_val = max(
        1.0,
        max(
            (
                abs(t["is"]["net_pnl"] + t["oos"]["net_pnl"])
                + max(0.0, t["is"]["opt_fees"] + t["oos"]["opt_fees"] + t["is"]["fut_fees"] + t["oos"]["fut_fees"])
            )
            for t in tiers
        )
        * 1.05,
    )
    by = P3_Y + 46
    for t in tiers:
        tid = t["id"]
        tot_net = t["is"]["net_pnl"] + t["oos"]["net_pnl"]
        tot_opt = t["is"]["opt_fees"] + t["oos"]["opt_fees"]
        tot_fut = t["is"]["fut_fees"] + t["oos"]["fut_fees"]
        tot_fee = tot_opt + tot_fut
        net_sign = "+" if tot_net >= 0 else "-"
        w_net = max(4.0, bar_max_w * (max(0.0, tot_net) / max_bar_val))
        parts.append(f'<text class="legend" x="{ML + 14}" y="{by + 14}" fill="{colors[tid]}">{t["name_zh"]}</text>')
        parts.append(f'<rect x="{bar_x0}" y="{by}" width="{w_net:.1f}" height="18" rx="3" fill="{colors[tid]}" fill-opacity="0.88"/>')
        if tot_fee > 0:
            w_fee = bar_max_w * (tot_fee / max_bar_val)
            parts.append(f'<rect x="{bar_x0 + w_net + 2:.1f}" y="{by}" width="{w_fee:.1f}" height="18" rx="3" fill="#f85149" fill-opacity="0.35" stroke="#f85149" stroke-width="1"/>')
            fee_txt = f"净收益 {net_sign}${abs(tot_net):,.0f}（总费耗 -${tot_fee:,.0f}：期权${tot_opt:,.0f} + 永续${tot_fut:,.0f}）"
            tx = bar_x0 + w_net + w_fee + 12
        else:
            fee_txt = f"净收益 {net_sign}${abs(tot_net):,.0f}（净返佣 +${-tot_fee:,.0f}：期权返佣${-tot_opt:,.0f} - 永续${tot_fut:,.0f}）"
            tx = bar_x0 + w_net + 12
        parts.append(f'<text class="axis" x="{tx:.1f}" y="{by + 13}" fill="#c9d1d9">{fee_txt}</text>')
        by += 30

    # ---- 底部中文指标汇总表 ----
    parts.append(f'<rect class="panel" x="{ML}" y="{TBL_Y}" width="{PW}" height="182" rx="4"/>')
    cols = [ML + 14, ML + 315, ML + 435, ML + 550, ML + 650, ML + 755, ML + 875, ML + 990, ML + 1090, ML + 1195]
    headers = [
        "账号费率级别", "IS 净收益", "IS 期权费/返佣", "IS 永续费", "IS 夏普", "IS 最大回撤",
        "OOS 净收益", "OOS 期权费", "OOS 永续费", "OOS 夏普 / 回撤",
    ]
    for cx, h in zip(cols, headers):
        parts.append(f'<text class="tbl-h" x="{cx}" y="{TBL_Y + 28}">{h}</text>')
    parts.append(f'<line x1="{ML + 12}" y1="{TBL_Y + 38}" x2="{ML + PW - 12}" y2="{TBL_Y + 38}" stroke="#30363d" stroke-width="1"/>')

    ry = TBL_Y + 64
    for t in tiers:
        im, om = t["is"], t["oos"]
        tid = t["id"]
        vals = [
            t["name_zh"],
            f'{"+" if im["net_pnl"] >= 0 else "-"}${abs(im["net_pnl"]):,.0f}',
            f'{"返佣+$" if im["opt_fees"] < 0 else "-$"}{abs(im["opt_fees"]):,.0f}',
            f'-${im["fut_fees"]:,.0f}',
            f'{im["sharpe"]:+.2f}',
            f'${im["max_dd"]:,.0f}',
            f'{"+" if om["net_pnl"] >= 0 else "-"}${abs(om["net_pnl"]):,.0f}',
            f'{"+$" if om["opt_fees"] < 0 else "-$"}{abs(om["opt_fees"]):,.0f}',
            f'-${om["fut_fees"]:,.0f}',
            f'{om["sharpe"]:+.2f} / ${om["max_dd"]:,.0f}',
        ]
        for idx_c, (cx, val) in enumerate(zip(cols, vals)):
            fill_attr = f' fill="{colors[tid]}" font-weight="600"' if idx_c == 0 else ""
            parts.append(f'<text class="tbl-v" x="{cx}" y="{ry}"{fill_attr}>{val}</text>')
        ry += 25

    tier_by_id = {t["id"]: t for t in tiers}
    t_vip0 = tier_by_id.get("vip0", tiers[0])
    t_mm = tier_by_id.get("mm", tiers[-1])
    vip0_fee = t_vip0["is"]["opt_fees"] + t_vip0["oos"]["opt_fees"] + t_vip0["is"]["fut_fees"] + t_vip0["oos"]["fut_fees"]
    mm_fee = t_mm["is"]["opt_fees"] + t_mm["oos"]["opt_fees"] + t_mm["is"]["fut_fees"] + t_mm["oos"]["fut_fees"]
    vip0_net = t_vip0["is"]["net_pnl"] + t_vip0["oos"]["net_pnl"]
    mm_net = t_mm["is"]["net_pnl"] + t_mm["oos"]["net_pnl"]
    lift_pct = ((mm_net - vip0_net) / abs(vip0_net) * 100.0) if abs(vip0_net) > 1e-6 else 0.0
    mm_fee_desc = f"净赚返佣 +${-mm_fee:,.0f}" if mm_fee < 0 else f"净费用 -${mm_fee:,.0f}"
    parts.append(
        f'<text class="axis" x="{ML + 14}" y="{TBL_Y + 170}">'
        f'说明：4 档费率采用相同 2025 样本内标定策略（每拍 C++20 热路径 p50={tiers[0]["p50_ns"]} ns），VIP 0 两年总费用摩擦 ${vip0_fee:,.0f}，而 MM 返佣档{mm_fee_desc}（净收益相对 VIP 0 变化 {lift_pct:+.1f}%）。</text>'
    )
    parts.append("</svg>")

    out_svg.parent.mkdir(parents=True, exist_ok=True)
    out_svg.write_text("\n".join(parts), encoding="utf-8")


if __name__ == "__main__":
    generate_chinese_svg(
        Path("logs/backtest_fee_tiers_daily.csv"),
        Path("logs/backtest_fee_tiers_summary.json"),
        Path("docs/backtest_fee_tiers_2025_2026_zh.svg"),
    )
    print("Generated docs/backtest_fee_tiers_2025_2026_zh.svg")
