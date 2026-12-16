"""生成 Binance 主网 4 档费率实盘仿真中文累计收益率高清图（横轴自仿真起点至今，标注夏普 Sharpe、卡玛 Calmar、最大回撤 MaxDD）。"""

from __future__ import annotations

import datetime
import json
import math
import re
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


def load_account_equity_usd() -> float:
    """读取 config/binance.live.example.toml 中的基准本金 account_equity_usd（默认 $10,000）。"""
    cfg_path = ROOT / "config" / "binance.live.example.toml"
    if cfg_path.exists():
        text = cfg_path.read_text(encoding="utf-8")
        m = re.search(r"^\s*account_equity_usd\s*=\s*([0-9]+(?:\.[0-9]+)?)", text, flags=re.MULTILINE)
        if m:
            val = float(m.group(1))
            if val > 0.0:
                return val
    return 10_000.0


def load_tier_series(tid: str) -> tuple[list[dict], float]:
    """加载某费率档位 JSONL 并按单调段自动清洗孤立旧退出行、跨重启无缝拼接连续累计曲线。

    Returns:
        (stitched_series, file_mtime_epoch)
    """
    p = ROOT / "logs" / f"binance_live_sim_{tid}.jsonl"
    if not p.exists():
        return [], 0.0

    mtime = p.stat().st_mtime
    raw_rows: list[dict] = []
    for raw in p.read_text(encoding="utf-8").splitlines():
        raw = raw.strip()
        if not raw:
            continue
        try:
            raw_rows.append(json.loads(raw))
        except Exception:
            continue

    if not raw_rows:
        return [], mtime

    # 切分为单调递增的运行段（若发生重启，elapsed_s 会回落或 pid 变化）
    segments: list[list[dict]] = []
    cur: list[dict] = []
    for row in raw_rows:
        el = float(row.get("elapsed_s", 0.0))
        pid = int(row.get("pid", 0) or 0)
        if cur:
            prev_el = float(cur[-1].get("elapsed_s", 0.0))
            prev_pid = int(cur[-1].get("pid", 0) or 0)
            pid_changed = (pid > 0 and prev_pid > 0 and pid != prev_pid)
            if el + 1.0 < prev_el or pid_changed:
                segments.append(cur)
                cur = [row]
                continue
        cur.append(row)
    if cur:
        segments.append(cur)

    # 丢弃因旧进程退出瞬间交错落盘产生的 1 行孤立残影（保留存在多行数据的真实运行段）
    if any(len(seg) > 1 for seg in segments):
        segments = [seg for seg in segments if len(seg) > 1]

    # 跨真实重启段无缝累加全部累计指标，保证累计收益率与统计计数不断裂
    stitched: list[dict] = []
    cum_el_offset = 0.0
    cum_mtm_offset = 0.0
    cum_fee_offset = 0.0
    cum_counters = {
        "fills": 0, "q_passive": 0, "q_sweep": 0, "q_race": 0,
        "batches": 0, "coalesced": 0, "cancel_on_move": 0, "pred_cancel": 0,
        "events": 0, "opt_events": 0, "ref_events": 0,
    }

    for seg in segments:
        if not seg:
            continue
        for row in seg:
            r = dict(row)
            r["_cum_elapsed_s"] = cum_el_offset + float(row.get("elapsed_s", 0.0))
            r["_cum_mtm_usd"] = cum_mtm_offset + float(row.get("mtm_usd", 0.0))
            r["_cum_fees_usd"] = cum_fee_offset + float(row.get("fees_usd", 0.0))
            for ck, offset in cum_counters.items():
                r[f"_cum_{ck}"] = offset + int(row.get(ck, 0) or 0)
            stitched.append(r)
        last_s = seg[-1]
        cum_el_offset += float(last_s.get("elapsed_s", 0.0))
        cum_mtm_offset += float(last_s.get("mtm_usd", 0.0))
        cum_fee_offset += float(last_s.get("fees_usd", 0.0))
        for ck in list(cum_counters.keys()):
            cum_counters[ck] += int(last_s.get(ck, 0) or 0)

    return stitched, mtime


def compute_live_metrics(
    series: list[dict],
    file_mtime: float = 0.0,
    capital_usd: float | None = None,
    force_annualized: bool | None = None,
) -> dict:
    """基于连续累计 JSONL 序列计算从仿真起点至今的累计收益率(%)、最大回撤(%)、夏普(Sharpe)与卡玛(Calmar)。"""
    cap = capital_usd if (capital_usd and capital_usd > 0.0) else load_account_equity_usd()
    now_epoch = datetime.datetime.now().timestamp()
    age_s = max(0.0, now_epoch - file_mtime) if file_mtime > 0.0 else 999999.0
    if not series:
        return {
            "capital_usd": cap, "ret_pct": 0.0, "mtm": 0.0, "fees": 0.0, "fills": 0,
            "q_passive": 0, "q_sweep": 0, "q_race": 0, "batches": 0, "coalesced": 0,
            "com": 0, "pred_cancel": 0, "svi_rmse": 0.0, "ref_events": 0, "leverage": 0.0,
            "delta": 0.0, "fut": 0.0, "elapsed_s": 0.0, "btc": 0.0, "events": 0, "opt_events": 0,
            "p50_ns": 0, "p99_ns": 0, "pid": 0, "halted": False, "kill_reason": "",
            "age_s": age_s, "stale": True,
            "max_dd": 0.0, "max_dd_pct": 0.0, "sharpe": 0.0, "calmar": 0.0,
            "annualized": bool(force_annualized) if force_annualized is not None else False,
            "start_dt": None, "end_dt": None, "times_dt": [], "times_m": [],
            "mtms": [], "ret_pcts": [], "dd_series": [], "dd_pcts": [],
        }

    first = series[0]
    last = series[-1]
    total_elapsed_s = max(1.0, float(last.get("_cum_elapsed_s", last.get("elapsed_s", 0.0))))
    last_ts_row = float(last.get("ts_epoch_s", 0.0) or 0.0)
    # 若旧版 JSONL 曾以科学计数法截断 ts_epoch_s（1e4s 粗精度），以文件 mtime 为准防误报停更
    ts_looks_truncated = (last_ts_row > 0.0 and file_mtime > 0.0 and abs(file_mtime - last_ts_row) > 120.0 and (last_ts_row % 1000.0 == 0.0))
    end_ts = (file_mtime if ts_looks_truncated else last_ts_row) or file_mtime or now_epoch
    age_s = max(0.0, now_epoch - end_ts)

    first_ts_row = float(first.get("ts_epoch_s", 0.0) or 0.0)
    if first_ts_row > 0.0:
        start_ts = first_ts_row - float(first.get("elapsed_s", 0.0))
    else:
        start_ts = end_ts - total_elapsed_s
    start_dt = datetime.datetime.fromtimestamp(start_ts)
    end_dt = datetime.datetime.fromtimestamp(end_ts)

    times_dt: list[datetime.datetime] = [start_dt]
    times_m: list[float] = [0.0]
    mtms: list[float] = [0.0]
    ret_pcts: list[float] = [0.0]
    dd_series: list[float] = [0.0]
    dd_pcts: list[float] = [0.0]

    peak_eq = cap
    max_dd_usd = 0.0
    max_dd_pct = 0.0

    for d in series:
        t_s = float(d.get("_cum_elapsed_s", d.get("elapsed_s", 0.0)))
        m = float(d.get("_cum_mtm_usd", d.get("mtm_usd", 0.0)))
        row_ts = float(d.get("ts_epoch_s", 0.0) or 0.0)
        pt_ts = row_ts if row_ts > 0.0 else (start_ts + t_s)
        eq = cap + m
        if eq > peak_eq:
            peak_eq = eq
        dd_usd = eq - peak_eq  # <= 0
        dd_pct = (dd_usd / peak_eq) * 100.0 if peak_eq > 0.0 else 0.0
        if -dd_usd > max_dd_usd:
            max_dd_usd = -dd_usd
        if -dd_pct > max_dd_pct:
            max_dd_pct = -dd_pct

        times_dt.append(datetime.datetime.fromtimestamp(pt_ts))
        times_m.append(t_s / 60.0)
        mtms.append(m)
        ret_pcts.append((m / cap) * 100.0)
        dd_series.append(dd_usd)
        dd_pcts.append(dd_pct)

    mtm_now = float(last.get("_cum_mtm_usd", last.get("mtm_usd", 0.0)))
    ret_pct_now = (mtm_now / cap) * 100.0

    # 运行 < 24 小时采用「区间」口径（杜绝 1 小时收益乘 8760x 导致年化卡玛破万失真）；>= 24 小时切换「年化」口径
    annualized = (total_elapsed_s >= 86400.0) if force_annualized is None else bool(force_annualized)
    bucket_s = 3600.0 if total_elapsed_s >= 86400.0 else (300.0 if total_elapsed_s >= 7200.0 else (60.0 if total_elapsed_s >= 300.0 else 15.0))
    raw_buckets: dict[int, float] = {0: 0.0}
    for d in series:
        t_s = float(d.get("_cum_elapsed_s", d.get("elapsed_s", 0.0)))
        m = float(d.get("_cum_mtm_usd", d.get("mtm_usd", 0.0)))
        b = int(t_s // bucket_s) + 1
        raw_buckets[b] = m

    max_b = max(raw_buckets.keys())
    # 若末尾桶不足半个周期且已有足够完整桶，剔除残缺尾桶防波动失真
    if max_b >= 3 and (total_elapsed_s % bucket_s) < 0.5 * bucket_s:
        max_b -= 1

    # 构造等间隔固定网格，按固定初始本金 cap 计算单桶收益率（杜绝深亏时分母趋近 0 放大夏普）
    grid_vals: list[float] = []
    cur_m = 0.0
    for b in range(0, max_b + 1):
        if b in raw_buckets:
            cur_m = raw_buckets[b]
        grid_vals.append(cur_m)

    rets = [(grid_vals[i] - grid_vals[i - 1]) / cap for i in range(1, len(grid_vals))]
    sharpe = 0.0
    if len(rets) >= 2:
        mean_r = sum(rets) / len(rets)
        var_r = sum((r - mean_r) ** 2 for r in rets) / max(1, len(rets) - 1)
        sd_r = math.sqrt(var_r)
        if sd_r > 1e-12:
            scale = math.sqrt((365.0 * 86400.0) / bucket_s) if annualized else math.sqrt(float(len(rets)))
            sharpe = (mean_r / sd_r) * scale

    if annualized:
        ann_ret_pct = ret_pct_now * (365.0 * 86400.0 / total_elapsed_s)
        calmar = (ann_ret_pct / max_dd_pct) if max_dd_pct > 1e-6 else 0.0
    else:
        calmar = (ret_pct_now / max_dd_pct) if max_dd_pct > 1e-6 else 0.0

    return {
        "capital_usd": cap,
        "ret_pct": ret_pct_now,
        "mtm": mtm_now,
        "fees": float(last.get("_cum_fees_usd", last.get("fees_usd", 0.0))),
        "fills": int(last.get("_cum_fills", last.get("fills", 0))),
        "q_passive": int(last.get("_cum_q_passive", last.get("q_passive", 0))),
        "q_sweep": int(last.get("_cum_q_sweep", last.get("q_sweep", 0))),
        "q_race": int(last.get("_cum_q_race", last.get("q_race", 0))),
        "batches": int(last.get("_cum_batches", last.get("batches", 0))),
        "coalesced": int(last.get("_cum_coalesced", last.get("coalesced", 0))),
        "com": int(last.get("_cum_cancel_on_move", last.get("cancel_on_move", 0))),
        "pred_cancel": int(last.get("_cum_pred_cancel", last.get("pred_cancel", 0))),
        "svi_rmse": float(last.get("svi_rmse", 0.0)),
        "ref_events": int(last.get("_cum_ref_events", last.get("ref_events", 0))),
        "leverage": float(last.get("leverage", 0.0)),
        "delta": float(last.get("port_delta", 0.0)),
        "fut": float(last.get("futures_pos", 0.0)),
        "elapsed_s": total_elapsed_s,
        "btc": float(last.get("btc_mid", 0.0)),
        "events": int(last.get("_cum_events", last.get("events", 0))),
        "opt_events": int(last.get("_cum_opt_events", last.get("opt_events", 0))),
        "p50_ns": int(last.get("p50_ns", 0)),
        "p99_ns": int(last.get("p99_ns", 0)),
        "pid": int(last.get("pid", 0) or 0),
        "halted": bool(last.get("halted", False)),
        "kill_reason": str(last.get("kill_reason", "") or ""),
        "age_s": age_s,
        "stale": age_s > 90.0,
        "max_dd": max_dd_usd,
        "max_dd_pct": max_dd_pct,
        "sharpe": sharpe,
        "calmar": calmar,
        "annualized": annualized,
        "start_dt": start_dt,
        "end_dt": end_dt,
        "times_dt": times_dt,
        "times_m": times_m,
        "mtms": mtms,
        "ret_pcts": ret_pcts,
        "dd_series": dd_series,
        "dd_pcts": dd_pcts,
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


def _fmt_duration_zh(seconds: float) -> str:
    if seconds >= 86400.0:
        return f"{seconds / 86400.0:.2f} 天"
    if seconds >= 3600.0:
        return f"{seconds / 3600.0:.2f} 小时"
    return f"{seconds / 60.0:.1f} 分钟"


def render_live_pnl_png(out_png: Path) -> dict[str, dict]:
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.dates as mdates
    import matplotlib.pyplot as plt
    from matplotlib.font_manager import FontProperties
    from matplotlib.ticker import FuncFormatter

    plt.rcParams["text.parse_math"] = False  # 禁止把多个 $ 解析为 LaTeX 数学模式（避免中文变方块）

    font_path = _find_zh_font()
    fp_title = FontProperties(fname=font_path, size=15, weight="bold") if font_path else FontProperties(size=15, weight="bold")
    fp_sub = FontProperties(fname=font_path, size=10.2) if font_path else FontProperties(size=10.2)
    fp_sec = FontProperties(fname=font_path, size=11.3, weight="bold") if font_path else FontProperties(size=11.3, weight="bold")
    fp_sm = FontProperties(fname=font_path, size=9.2) if font_path else FontProperties(size=9.2)
    fp_tbl = FontProperties(fname=font_path, size=9.2) if font_path else FontProperties(size=9.2)

    cap = load_account_equity_usd()
    loaded: dict[str, tuple[list[dict], float]] = {}
    max_el_raw = 0.0
    for tid, _, _, _, _ in TIERS:
        ser, mtime = load_tier_series(tid)
        loaded[tid] = (ser, mtime)
        if ser:
            max_el_raw = max(max_el_raw, float(ser[-1].get("_cum_elapsed_s", ser[-1].get("elapsed_s", 0.0))))

    global_annualized = (max_el_raw >= 86400.0)
    metrics_map: dict[str, dict] = {}
    btc_t: list[datetime.datetime] = []
    btc_p: list[float] = []
    best_btc_tier: tuple[int, float, list[dict], float] | None = None
    global_start: datetime.datetime | None = None
    global_end: datetime.datetime | None = None

    for tid, _, _, _, _ in TIERS:
        ser, mtime = loaded[tid]
        m = compute_live_metrics(ser, mtime, cap, force_annualized=global_annualized)
        metrics_map[tid] = m
        if m["start_dt"] is not None:
            if global_start is None or m["start_dt"] < global_start:
                global_start = m["start_dt"]
        if m["end_dt"] is not None:
            if global_end is None or m["end_dt"] > global_end:
                global_end = m["end_dt"]
        if ser and m["start_dt"] is not None:
            cand = (len(ser), mtime, ser, m["start_dt"].timestamp())
            if best_btc_tier is None or (cand[1] > best_btc_tier[1] + 60.0) or (
                abs(cand[1] - best_btc_tier[1]) <= 60.0 and cand[0] > best_btc_tier[0]
            ):
                best_btc_tier = cand

    if best_btc_tier is not None:
        _, _, bser, s_ts = best_btc_tier
        for d in bser:
            px = float(d.get("btc_mid", 0.0))
            if px > 0.0:
                t_s = float(d.get("_cum_elapsed_s", d.get("elapsed_s", 0.0)))
                pt_ts = float(d.get("ts_epoch_s", 0.0) or 0.0) or (s_ts + t_s)
                btc_t.append(datetime.datetime.fromtimestamp(pt_ts))
                btc_p.append(px)

    fig = plt.figure(figsize=(14.0, 9.6), dpi=135, facecolor="#0d1117")
    gs = fig.add_gridspec(4, 1, height_ratios=[3.3, 1.65, 1.35, 1.6], hspace=0.38,
                          left=0.075, right=0.915, top=0.865, bottom=0.04)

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
    start_str = global_start.strftime("%Y-%m-%d %H:%M") if global_start else now_str
    host = socket.gethostname()
    mm_m = metrics_map["mm"]
    scope_zh = "年化" if global_annualized else "区间"
    max_elapsed_s = max((m["elapsed_s"] for m in metrics_map.values()), default=0.0)
    dur_zh = _fmt_duration_zh(max_elapsed_s)
    stale_cnt = sum(1 for m in metrics_map.values() if m.get("stale"))
    halted_cnt = sum(1 for m in metrics_map.values() if m.get("halted"))
    warn_str = ""
    if stale_cnt > 0 or halted_cnt > 0:
        warn_str = f"  |  [告警] 停更 {stale_cnt}/4  熔断 {halted_cnt}/4"

    fig.text(0.075, 0.955, "Binance 主网期权做市 4 档费率实盘仿真 — 全程累计收益率走势（C++20 引擎）",
             color="#f0f6fc", fontproperties=fp_title)
    fig.text(
        0.075, 0.922,
        f"主机：{host} | 起点：{start_str} | 累计：{dur_zh}({scope_zh}) | 本金：${cap:,.0f} | "
        f"MM：{mm_m['ret_pct']:+.2f}% (${mm_m['mtm']:+.2f}) 夏普={mm_m['sharpe']:+.2f} 回撤=-{mm_m['max_dd_pct']:.2f}%{warn_str}",
        color="#ffa198" if warn_str else "#8b949e", fontproperties=fp_sub,
    )

    # ---- 面板 1：从仿真起点至今累计收益率走势（%） ----
    ax1.axhline(0.0, color="#484f58", linewidth=1.0, linestyle=":")
    if global_start is not None:
        ax1.axvline(global_start, color="#30363d", linewidth=1.1, linestyle="--")

    all_rets: list[float] = [0.0]
    end_labels: list[tuple[float, datetime.datetime, str, str]] = []
    for tid, label, col, ls, lw in TIERS:
        m = metrics_map[tid]
        if len(m["times_dt"]) >= 2:
            all_rets.extend(m["ret_pcts"])
            leg = (
                f"{label}  |  累计 {m['ret_pct']:+.2f}% (${m['mtm']:+.2f})  "
                f"夏普 {m['sharpe']:+.2f}  卡玛 {m['calmar']:+.1f}  最大回撤 -{m['max_dd_pct']:.2f}%"
            )
            ax1.plot(m["times_dt"], m["ret_pcts"], color=col, linestyle=ls, linewidth=lw, label=leg)
            if tid == "mm":
                ax1.fill_between(m["times_dt"], 0.0, m["ret_pcts"], color=col, alpha=0.07)
            end_labels.append((m["ret_pcts"][-1], m["times_dt"][-1], f"{tid.upper()} {m['ret_pct']:+.2f}%", col))

    ret_span = max(all_rets) - min(all_rets)
    pct_fmt = (lambda y, _: f"{y:+.3f}%") if ret_span < 0.12 else (lambda y, _: f"{y:+.2f}%")
    ax1.yaxis.set_major_formatter(FuncFormatter(pct_fmt))

    # 右端末值标签防重叠排布
    if end_labels:
        end_labels.sort(key=lambda x: x[0])
        min_gap = max(ret_span * 0.085, 0.015)
        placed_y: list[float] = []
        for y_val, x_dt, txt, col in end_labels:
            y_pos = y_val
            if placed_y and y_pos - placed_y[-1] < min_gap:
                y_pos = placed_y[-1] + min_gap
            placed_y.append(y_pos)
            ax1.scatter([x_dt], [y_val], color=col, s=22, zorder=5)
            ax1.annotate(
                txt, xy=(x_dt, y_val), xytext=(6, 0), textcoords="offset points",
                xycoords="data", va="center", ha="left", color=col, fontproperties=fp_sm,
                clip_on=False,
            ) if abs(y_pos - y_val) < 1e-9 else ax1.annotate(
                txt, xy=(x_dt, y_val), xytext=(x_dt + datetime.timedelta(seconds=max(10.0, max_elapsed_s * 0.015)), y_pos),
                va="center", ha="left", color=col, fontproperties=fp_sm,
                arrowprops=dict(arrowstyle="-", color=col, lw=0.6, alpha=0.6),
                clip_on=False,
            )

    ax1.set_title(
        f"一、从仿真起点（{start_str}）至今累计收益率走势（%，基准本金 ${cap:,.0f}）— 标注夏普 / 卡玛 / 最大回撤",
        color="#c9d1d9", loc="left", pad=8, fontproperties=fp_sec,
    )
    ax1.set_ylabel("累计收益率 (%)", color="#8b949e", fontproperties=fp_sm)
    leg_obj = ax1.legend(loc="upper left", frameon=True, facecolor="#0d1117", edgecolor="#30363d",
                         prop=fp_sm, framealpha=0.88)
    for txt in leg_obj.get_texts():
        txt.set_color("#e6edf3")

    # ---- 面板 2：水下最大回撤走势（%） ----
    ax2.axhline(0.0, color="#484f58", linewidth=0.9, linestyle=":")
    worst_pt = None
    all_dds: list[float] = [0.0]
    for tid, label, col, ls, lw in TIERS:
        m = metrics_map[tid]
        if len(m["times_dt"]) >= 2:
            all_dds.extend(m["dd_pcts"])
            ax2.plot(m["times_dt"], m["dd_pcts"], color=col, linestyle=ls, linewidth=max(1.4, lw - 0.3))
            if tid == "vip0":
                ax2.fill_between(m["times_dt"], m["dd_pcts"], 0.0, color=col, alpha=0.10)
            min_dd = min(m["dd_pcts"])
            idx_min = m["dd_pcts"].index(min_dd)
            if worst_pt is None or min_dd < worst_pt[1]:
                worst_pt = (m["times_dt"][idx_min], min_dd, m["dd_series"][idx_min], tid)

    dd_span = abs(min(all_dds))
    dd_fmt = (lambda y, _: f"{y:.3f}%") if dd_span < 0.12 else (lambda y, _: f"{y:.2f}%")
    ax2.yaxis.set_major_formatter(FuncFormatter(dd_fmt))

    if worst_pt is not None and worst_pt[1] < 0.0 and global_start and global_end:
        ax2.scatter([worst_pt[0]], [worst_pt[1]], color="#f85149", s=34, zorder=5)
        span_s = max(1.0, (global_end - global_start).total_seconds())
        right_half = ((worst_pt[0] - global_start).total_seconds() > 0.55 * span_s)
        ax2.annotate(
            f"最大回撤 MaxDD: {worst_pt[1]:.2f}% (${-worst_pt[2]:.2f}, {worst_pt[3].upper()})",
            xy=(worst_pt[0], worst_pt[1]),
            xytext=(-12, 10) if right_half else (12, 10),
            textcoords="offset points",
            ha="right" if right_half else "left",
            color="#ffa198", fontproperties=fp_sm,
            bbox=dict(boxstyle="round,pad=0.25", fc="#161b22", ec="#f85149", lw=0.8),
        )
    ax2.set_title("二、全程水下回撤走势（Max Drawdown, %）", color="#c9d1d9", loc="left", pad=6, fontproperties=fp_sec)
    ax2.set_ylabel("回撤 (%)", color="#8b949e", fontproperties=fp_sm)

    # ---- 面板 3：标的 BTCUSDT 实时价格 ----
    if len(btc_t) >= 2:
        ax3.plot(btc_t, btc_p, color="#79c0ff", linewidth=1.8)
        ax3.fill_between(btc_t, min(btc_p), btc_p, color="#58a6ff", alpha=0.08)
    ax3.set_title("三、标的 BTCUSDT 永续实时价格（USD）", color="#c9d1d9", loc="left", pad=6, fontproperties=fp_sec)
    ax3.set_ylabel("BTC (USD)", color="#8b949e", fontproperties=fp_sm)
    ax3.set_xlabel(f"仿真时间轴（自起点 {start_str} 至今，累计 {dur_zh}）", color="#8b949e", fontproperties=fp_sm)

    # 统一横轴从仿真第一刻起连续展示真实时间刻度
    if global_start and global_end and global_end > global_start:
        pad_s = max(10.0, (global_end - global_start).total_seconds() * 0.02)
        ax1.set_xlim(global_start, global_end + datetime.timedelta(seconds=pad_s))
        fmt_str = "%m-%d %H:%M" if max_elapsed_s >= 86400.0 else "%H:%M"
        ax3.xaxis.set_major_formatter(mdates.DateFormatter(fmt_str))
        ax3.xaxis.set_major_locator(mdates.AutoDateLocator(minticks=5, maxticks=9))
        for ax in (ax1, ax2):
            plt.setp(ax.get_xticklabels(), visible=False)

    # ---- 面板 4：中文风险收益汇总表 ----
    ax_tbl.set_facecolor("#161b22")
    ax_tbl.axis("off")
    col_labels = [
        "账号费率档位", "累计收益率", "仿真 MTM", "净费/返佣",
        f"{scope_zh}夏普 Sharpe", f"{scope_zh}卡玛 Calmar", "最大回撤 MaxDD", "热路径 p50",
    ]
    cell_rows = []
    row_colors = []
    for tid, label, col, _, _ in TIERS:
        m = metrics_map[tid]
        fee_s = f"返佣+${-m['fees']:.2f}" if m["fees"] < 0 else f"-${m['fees']:.2f}"
        cell_rows.append([
            label,
            f"{m['ret_pct']:+.2f}%",
            f"${m['mtm']:+.2f}",
            fee_s,
            f"{m['sharpe']:+.2f}",
            f"{m['calmar']:+.1f}",
            f"-{m['max_dd_pct']:.2f}% (${m['max_dd']:.2f})",
            f"{m['p50_ns']} ns",
        ])
        row_colors.append(col)

    tbl = ax_tbl.table(
        cellText=cell_rows,
        colLabels=col_labels,
        loc="center",
        cellLoc="center",
        colWidths=[0.24, 0.10, 0.10, 0.10, 0.11, 0.11, 0.15, 0.09],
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
            cell.get_text().set_color(row_colors[r - 1] if c in (0, 1) else "#e6edf3")

    out_png.parent.mkdir(parents=True, exist_ok=True)
    fig.savefig(out_png, facecolor=fig.get_facecolor(), dpi=135)
    plt.close(fig)
    return metrics_map


if __name__ == "__main__":
    out = ROOT / "logs" / "binance_live_sim_pnl_zh.png"
    render_live_pnl_png(out)
    print(f"Rendered {out} ({out.stat().st_size} bytes)")
