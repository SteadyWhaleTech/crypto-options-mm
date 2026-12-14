"""生成 Binance 主网 4 档费率实盘仿真中文 PnL 高清图（标注夏普 Sharpe、卡玛 Calmar、最大回撤 MaxDD）。"""

from __future__ import annotations

import datetime
import json
import math
import socket
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
PYDEPS = ROOT / ".pydeps"
if PYDEPS.exists() and str(PYDEPS) not in sys.path:
    sys.path.insert(0, str(PYDEPS))

TIERS = [
    ("mm",   "做市商 MM (-1.0返佣/1.2bps)", "#3fb950", "-",  2.4),
    ("vip8", "VIP7-9 机构 (0.0/2.0bps)",    "#58a6ff", "-",  2.0),
    ("vip4", "VIP3-5 / PM (+1.5/3.5bps)",   "#d29922", "-",  1.9),
    ("vip0", "VIP0 普通户 (+3.0/5.5bps)",   "#f85149", "--", 1.8),
]


def load_tier_series(tid: str) -> list[dict]:
    p = ROOT / "logs" / f"binance_live_sim_{tid}.jsonl"
    if not p.exists():
        return []
    out: list[dict] = []
    for raw in p.read_text(encoding="utf-8").splitlines():
        raw = raw.strip()
        if not raw:
            continue
        try:
            out.append(json.loads(raw))
        except Exception:
            continue
    return out


def compute_live_metrics(series: list[dict]) -> dict:
    """基于实时 JSONL 序列计算最大回撤（MaxDD）、年化夏普（Sharpe）与卡玛比率（Calmar）。"""
    if not series:
        return {
            "mtm": 0.0, "fees": 0.0, "fills": 0, "com": 0, "delta": 0.0,
            "fut": 0.0, "elapsed_s": 0.0, "btc": 0.0, "p50_ns": 0, "p99_ns": 0,
            "max_dd": 0.0, "sharpe": 0.0, "calmar": 0.0, "dd_series": [], "times_m": [], "mtms": [],
        }

    times_m = [0.0]
    mtms = [0.0]
    dd_series = [0.0]
    peak = 0.0
    max_dd = 0.0

    for d in series:
        t_s = float(d.get("elapsed_s", 0.0))
        m = float(d.get("mtm_usd", 0.0))
        times_m.append(t_s / 60.0)
        mtms.append(m)
        if m > peak:
            peak = m
        dd = m - peak
        dd_series.append(dd)
        if -dd > max_dd:
            max_dd = -dd

    last = series[-1]
    elapsed_s = max(1.0, float(last.get("elapsed_s", 0.0)))
    mtm_now = float(last.get("mtm_usd", 0.0))

    # 运行 < 1 小时展示「区间」夏普与卡玛（避免短窗口 80,000x 强行年化失真）；>= 1 小时自动切换「年化」口径
    annualized = (elapsed_s >= 3600.0)
    bucket_s = 60.0 if elapsed_s >= 300.0 else 15.0
    buckets: dict[int, float] = {0: 0.0}
    for d in series:
        b = int(float(d.get("elapsed_s", 0.0)) // bucket_s) + 1
        buckets[b] = float(d.get("mtm_usd", 0.0))
    keys = sorted(buckets.keys())
    rets = [buckets[keys[i]] - buckets[keys[i - 1]] for i in range(1, len(keys))]
    sharpe = 0.0
    if len(rets) >= 2:
        mean_r = sum(rets) / len(rets)
        var_r = sum((r - mean_r) ** 2 for r in rets) / max(1, len(rets) - 1)
        sd_r = math.sqrt(var_r)
        if sd_r > 1e-9:
            scale = math.sqrt((365.0 * 86400.0) / bucket_s) if annualized else math.sqrt(float(len(rets)))
            sharpe = (mean_r / sd_r) * scale

    if annualized:
        ann_pnl = mtm_now * (365.0 * 86400.0 / elapsed_s)
        calmar = (ann_pnl / max_dd) if max_dd > 1e-6 else 0.0
    else:
        calmar = (mtm_now / max_dd) if max_dd > 1e-6 else 0.0

    return {
        "mtm": mtm_now,
        "fees": float(last.get("fees_usd", 0.0)),
        "fills": int(last.get("fills", 0)),
        "com": int(last.get("cancel_on_move", 0)),
        "delta": float(last.get("port_delta", 0.0)),
        "fut": float(last.get("futures_pos", 0.0)),
        "elapsed_s": elapsed_s,
        "btc": float(last.get("btc_mid", 0.0)),
        "events": int(last.get("events", 0)),
        "opt_events": int(last.get("opt_events", 0)),
        "p50_ns": int(last.get("p50_ns", 0)),
        "p99_ns": int(last.get("p99_ns", 0)),
        "max_dd": max_dd,
        "sharpe": sharpe,
        "calmar": calmar,
        "annualized": annualized,
        "dd_series": dd_series,
        "times_m": times_m,
        "mtms": mtms,
    }


def _find_zh_font() -> str | None:
    candidates = [
        ROOT / "assets" / "fonts" / "zh_font.ttc",
        ROOT / "assets" / "fonts" / "zh_font.ttf",
        ROOT / "assets" / "fonts" / "zh_font.otf",
        ROOT / "assets" / "fonts" / "zh_fontttc",
        Path("/System/Library/Fonts/STHeiti Medium.ttc"),
        Path("/System/Library/Fonts/Hiragino Sans GB.ttc"),
    ]
    for c in candidates:
        if c.exists():
            return str(c)
    return None


def render_live_pnl_png(out_png: Path) -> dict[str, dict]:
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt
    from matplotlib.font_manager import FontProperties

    plt.rcParams["text.parse_math"] = False  # 禁止把多个 $ 解析为 LaTeX 数学模式（避免中文变方块）

    font_path = _find_zh_font()
    fp = FontProperties(fname=font_path) if font_path else FontProperties()
    fp_title = FontProperties(fname=font_path, size=15, weight="bold") if font_path else FontProperties(size=15, weight="bold")
    fp_sub = FontProperties(fname=font_path, size=10.5) if font_path else FontProperties(size=10.5)
    fp_sec = FontProperties(fname=font_path, size=11.5, weight="bold") if font_path else FontProperties(size=11.5, weight="bold")
    fp_sm = FontProperties(fname=font_path, size=9.5) if font_path else FontProperties(size=9.5)
    fp_tbl = FontProperties(fname=font_path, size=9.5) if font_path else FontProperties(size=9.5)

    metrics_map: dict[str, dict] = {}
    btc_t: list[float] = []
    btc_p: list[float] = []
    for tid, _, _, _, _ in TIERS:
        ser = load_tier_series(tid)
        metrics_map[tid] = compute_live_metrics(ser)
        if not btc_t and ser:
            btc_t = [float(d["elapsed_s"]) / 60.0 for d in ser if float(d.get("btc_mid", 0.0)) > 0]
            btc_p = [float(d["btc_mid"]) for d in ser if float(d.get("btc_mid", 0.0)) > 0]

    fig = plt.figure(figsize=(13.5, 9.4), dpi=135, facecolor="#0d1117")
    gs = fig.add_gridspec(4, 1, height_ratios=[3.2, 1.7, 1.4, 1.55], hspace=0.36,
                          left=0.075, right=0.95, top=0.865, bottom=0.04)

    ax1 = fig.add_subplot(gs[0])
    ax2 = fig.add_subplot(gs[1], sharex=ax1)
    ax3 = fig.add_subplot(gs[2], sharex=ax1)
    ax_tbl = fig.add_subplot(gs[3])

    for ax in (ax1, ax2, ax3):
        ax.set_facecolor("#161b22")
        ax.grid(True, color="#21262d", linewidth=0.8)
        for sp in ax.spines.values():
            sp.set_color("#30363d")
        ax.tick_params(colors="#8b949e", labelsize=9)

    now_str = datetime.datetime.now().strftime("%Y-%m-%d %H:%M:%S")
    host = socket.gethostname()
    mm_m = metrics_map["mm"]
    scope_zh = "年化" if mm_m.get("annualized") else "区间"
    max_elapsed_m = max((m["elapsed_s"] for m in metrics_map.values()), default=0.0) / 60.0
    fig.text(0.075, 0.955, "Binance 主网期权做市 4 档费率实盘仿真 PnL 监控（C++20 引擎）",
             color="#f0f6fc", fontproperties=fp_title)
    fig.text(
        0.075, 0.922,
        f"主机：{host}  |  播报时间：{now_str}  |  累计运行：{max_elapsed_m:.1f} 分钟（{scope_zh}口径）  |  "
        f"MM 档：夏普 Sharpe={mm_m['sharpe']:+.2f}  卡玛 Calmar={mm_m['calmar']:+.2f}  最大回撤 MaxDD=${mm_m['max_dd']:.2f}",
        color="#8b949e", fontproperties=fp_sub,
    )

    # ---- 面板 1：实时累计 PnL 曲线 ----
    ax1.axhline(0.0, color="#484f58", linewidth=1.0, linestyle=":")
    for tid, label, col, ls, lw in TIERS:
        m = metrics_map[tid]
        if len(m["times_m"]) >= 2:
            leg = f"{label}  |  MTM ${m['mtm']:+.2f}  夏普 {m['sharpe']:+.2f}  卡玛 {m['calmar']:+.2f}  回撤 ${m['max_dd']:.2f}"
            ax1.plot(m["times_m"], m["mtms"], color=col, linestyle=ls, linewidth=lw, label=leg)
    ax1.set_title("一、实时累计仿真净收益 PnL（USD）— 标注夏普（Sharpe）/ 卡玛（Calmar）/ 最大回撤（MaxDD）",
                  color="#c9d1d9", loc="left", pad=8, fontproperties=fp_sec)
    ax1.set_ylabel("净收益 (USD)", color="#8b949e", fontproperties=fp_sm)
    leg_obj = ax1.legend(loc="lower left", frameon=True, facecolor="#0d1117", edgecolor="#30363d",
                         prop=fp_sm, framealpha=0.88)
    for txt in leg_obj.get_texts():
        txt.set_color("#e6edf3")

    # ---- 面板 2：水下回撤曲线（Max Drawdown） ----
    ax2.axhline(0.0, color="#484f58", linewidth=0.9, linestyle=":")
    worst_pt = None
    for tid, label, col, ls, lw in TIERS:
        m = metrics_map[tid]
        if len(m["times_m"]) >= 2:
            ax2.plot(m["times_m"], m["dd_series"], color=col, linestyle=ls, linewidth=max(1.4, lw - 0.3))
            if tid == "vip0":
                ax2.fill_between(m["times_m"], m["dd_series"], 0.0, color=col, alpha=0.10)
            min_dd = min(m["dd_series"])
            idx_min = m["dd_series"].index(min_dd)
            if worst_pt is None or min_dd < worst_pt[1]:
                worst_pt = (m["times_m"][idx_min], min_dd, tid)
    if worst_pt is not None and worst_pt[1] < 0.0:
        ax2.scatter([worst_pt[0]], [worst_pt[1]], color="#f85149", s=34, zorder=5)
        ax2.annotate(
            f"最大回撤 MaxDD: ${-worst_pt[1]:.2f} ({worst_pt[2].upper()})",
            xy=(worst_pt[0], worst_pt[1]),
            xytext=(10, 8), textcoords="offset points",
            color="#ffa198", fontproperties=fp_sm,
            bbox=dict(boxstyle="round,pad=0.25", fc="#161b22", ec="#f85149", lw=0.8),
        )
    ax2.set_title("二、实时水下回撤曲线（Max Drawdown, USD）", color="#c9d1d9", loc="left", pad=6, fontproperties=fp_sec)
    ax2.set_ylabel("回撤 (USD)", color="#8b949e", fontproperties=fp_sm)

    # ---- 面板 3：标的 BTCUSDT 实时价格 ----
    if len(btc_t) >= 2:
        ax3.plot(btc_t, btc_p, color="#79c0ff", linewidth=1.8)
        ax3.fill_between(btc_t, min(btc_p), btc_p, color="#58a6ff", alpha=0.08)
    ax3.set_title("三、标的 BTCUSDT 永续实时价格（USD）", color="#c9d1d9", loc="left", pad=6, fontproperties=fp_sec)
    ax3.set_ylabel("BTC (USD)", color="#8b949e", fontproperties=fp_sm)
    ax3.set_xlabel("仿真运行时长（分钟）", color="#8b949e", fontproperties=fp_sm)

    # ---- 面板 4：中文风险收益汇总表 ----
    ax_tbl.set_facecolor("#161b22")
    ax_tbl.axis("off")
    col_labels = ["账号费率档位", "仿真 MTM", "净费/返佣", f"{scope_zh}夏普 Sharpe", f"{scope_zh}卡玛 Calmar", "最大回撤 MaxDD", "成交 / 全撤", "热路径 p50"]
    cell_rows = []
    row_colors = []
    for tid, label, col, _, _ in TIERS:
        m = metrics_map[tid]
        fee_s = f"返佣+${-m['fees']:.2f}" if m["fees"] < 0 else f"-${m['fees']:.2f}"
        cell_rows.append([
            label,
            f"${m['mtm']:+.2f}",
            fee_s,
            f"{m['sharpe']:+.2f}",
            f"{m['calmar']:+.2f}",
            f"${m['max_dd']:.2f}",
            f"{m['fills']} / {m['com']}",
            f"{m['p50_ns']} ns",
        ])
        row_colors.append(col)

    tbl = ax_tbl.table(
        cellText=cell_rows,
        colLabels=col_labels,
        loc="center",
        cellLoc="center",
        colWidths=[0.25, 0.11, 0.11, 0.12, 0.11, 0.12, 0.09, 0.09],
    )
    tbl.auto_set_font_size(False)
    tbl.scale(1.0, 1.55)
    for (r, c), cell in tbl.get_celld().items():
        cell.set_edgecolor("#30363d")
        cell.set_linewidth(0.8)
        if r == 0:
            cell.set_facecolor("#21262d")
            cell.get_text().set_color("#8b949e")
            cell.get_text().set_fontproperties(fp_tbl)
            cell.get_text().set_weight("bold")
        else:
            cell.set_facecolor("#161b22")
            cell.get_text().set_fontproperties(fp_tbl)
            cell.get_text().set_color(row_colors[r - 1] if c == 0 else "#e6edf3")

    out_png.parent.mkdir(parents=True, exist_ok=True)
    fig.savefig(out_png, facecolor=fig.get_facecolor(), dpi=135)
    plt.close(fig)
    return metrics_map


if __name__ == "__main__":
    out = ROOT / "logs" / "binance_live_sim_pnl_zh.png"
    render_live_pnl_png(out)
    print(f"Rendered {out} ({out.stat().st_size} bytes)")
