"""按参考研报版式（浅色 2x2 卡片）渲染 Options Enhanced Program 真实费率回测图。

左上：回报趋势（四档费率折线 + MM−VIP0 累计超额填充）
右上：业绩分析（主策略 MM 档指标表）
左下：回撤走势（MM / VIP0 回撤 + 最大回撤区间高亮）
右下：回撤分析（主策略 MM 档回撤指标表）

数据来自 logs/backtest_enhanced_daily.csv 与 logs/backtest_enhanced_summary.json（真实 Enhanced Program 费率）。
生成 SVG 后可用 rsvg-convert 输出高清 PNG。
"""

from __future__ import annotations

import csv
import datetime
import json
import math
import statistics
from collections import defaultdict
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DAILY = ROOT / "logs" / "backtest_enhanced_daily.csv"
SUMMARY = ROOT / "logs" / "backtest_enhanced_summary.json"
OUT_SVG = ROOT / "docs" / "backtest_enhanced_report_style_zh.svg"

C = 100_000.0
COLS = {"mm": "eq_t2", "v8": "eq_t1", "v4": "eq_old", "v0": "eq_reg"}
FEE = {
    "mm": ("增强 Tier 2（主策略）", "Maker −1.5bps", "#d64545"),
    "v8": ("增强 Tier 1", "Maker −1.2bps", "#2f9e8f"),
    "v4": ("旧假设对照", "Maker −1.0bps", "#d48806"),
    "v0": ("零售/普通户", "Maker +2.4bps", "#3a6ea5"),
}


def load():
    rows = list(csv.DictReader(DAILY.open(encoding="utf-8")))
    summary = json.loads(SUMMARY.read_text(encoding="utf-8"))
    return rows, summary


def series(rows, k):
    return [float(r[COLS[k]]) for r in rows]


def pct_returns(eq):
    return [eq[0] / C] + [(eq[i] - eq[i - 1]) / C for i in range(1, len(eq))]


def metrics(rows, k, summary):
    eq = series(rows, k)
    n = len(eq)
    years = (n - 1) / 365.25
    r = pct_returns(eq)
    mu = sum(r) / n
    sd = statistics.pstdev(r)
    vol = sd * math.sqrt(365)
    sharpe = mu / sd * math.sqrt(365) if sd else 0.0
    cagr = (1 + eq[-1] / C) ** (1 / years) - 1

    pk = eq[0]
    pi = 0
    mdd = 0.0
    ti = 0
    ddp = []
    for i, v in enumerate(eq):
        pk = max(pk, v)
        if v == pk:
            pi = i
        d = v - pk
        ddp.append(d / (C + pk) * 100)
        if d < mdd:
            mdd = d
            ti = i
    mdd_pct = mdd / (C + max(eq)) * 100

    under, longest = 0, 0
    for v in eq:
        if v >= max(eq[: eq.index(v) + 1] or [v]) and v == max(eq[: eq.index(v) + 1]):
            under = 0
        else:
            under += 1
            longest = max(longest, under)
    # simpler longest-underwater pass
    pk2, under, longest = eq[0], 0, 0
    for v in eq:
        if v >= pk2:
            pk2 = v
            under = 0
        else:
            under += 1
            longest = max(longest, under)

    w, mo = defaultdict(float), defaultdict(float)
    for i in range(n):
        y, m, d = map(int, rows[i]["date"].split("-"))
        w[datetime.date(y, m, d).isocalendar()[:2]] += r[i]
        mo[(y, m)] += r[i]
    idx25 = max(i for i, x in enumerate(rows) if x["date"] < "2026-01-01")

    oos_sharpe = next(
        t["oos"]["sharpe"] for t in summary["tiers"] if t["id"] == {"mm": "t2", "v8": "t1", "v4": "old", "v0": "reg"}[k]
    )
    return {
        "total": eq[-1],
        "total_pct": eq[-1] / C * 100,
        "cagr": cagr * 100,
        "vol": vol * 100,
        "sharpe": sharpe,
        "calmar": cagr * 100 / abs(mdd_pct),
        "mdd": mdd,
        "mdd_pct": mdd_pct,
        "avg_dd": sum(x for x in ddp if x < 0) / max(1, sum(1 for x in ddp if x < 0)),
        "peak": rows[pi]["date"],
        "trough": rows[ti]["date"],
        "longest_uw": longest,
        "day": sum(1 for x in r if x > 0) / n * 100,
        "week": sum(1 for v in w.values() if v > 0) / len(w) * 100,
        "month": sum(1 for v in mo.values() if v > 0) / len(mo) * 100,
        "y25": eq[idx25] / C * 100,
        "y26": (eq[-1] - eq[idx25]) / C * 100,
        "worstd": min(r) * 100,
        "worstm": min(mo.values()) * 100,
        "oos_sharpe": oos_sharpe,
        "n": n,
    }


def build():
    rows, summary = load()
    m = {k: metrics(rows, k, summary) for k in COLS}
    eq = {k: series(rows, k) for k in COLS}
    n = len(rows)
    dates = [r["date"] for r in rows]

    rm = pct_returns(eq["mm"])
    rb = pct_returns(eq["v0"])
    mu, mb = sum(rm) / n, sum(rb) / n
    cov = sum((rm[i] - mu) * (rb[i] - mb) for i in range(n)) / n
    var = sum((rb[i] - mb) ** 2 for i in range(n)) / n
    beta = cov / var
    alpha = (mu - beta * mb) * 365 * 100
    exc = [rm[i] - rb[i] for i in range(n)]
    emu = sum(exc) / n
    esd = statistics.pstdev(exc)
    ir = emu / esd * math.sqrt(365)
    excess_pp = m["mm"]["total_pct"] - m["v0"]["total_pct"]

    W, H = 2475, 1749
    p = []
    A = p.append
    A(f'<svg xmlns="http://www.w3.org/2000/svg" width="{W}" height="{H}" viewBox="0 0 {W} {H}">')
    A("""<style>
      .bg{fill:#ffffff}.card{fill:#ffffff;stroke:#e5e7eb;stroke-width:1.5}
      .t1{fill:#1f2937;font-family:'Hiragino Sans GB','Heiti SC','PingFang SC',sans-serif;font-size:27px;font-weight:600}
      .t2{fill:#6b7280;font-family:'Hiragino Sans GB','Heiti SC',sans-serif;font-size:18px}
      .ax{fill:#9ca3af;font-family:'Hiragino Sans GB','Heiti SC',sans-serif;font-size:17px}
      .lg{fill:#4b5563;font-family:'Hiragino Sans GB','Heiti SC',sans-serif;font-size:17px}
      .ft{fill:#9ca3af;font-family:'Hiragino Sans GB','Heiti SC',sans-serif;font-size:15px}
      .ml{font-family:'Hiragino Sans GB','Heiti SC',sans-serif;font-size:19px;fill:#374151}
      .mv{font-family:'Hiragino Sans GB','Heiti SC',sans-serif;font-size:19px;fill:#111827;text-anchor:end}
      .anno{font-family:'Hiragino Sans GB','Heiti SC',sans-serif;font-size:15px;fill:#d64545}
      .grid{stroke:#eef0f2;stroke-width:1.2}.div{stroke:#cbd5e1;stroke-width:1.2;stroke-dasharray:6,5}
      .sep{stroke:#f0f1f3;stroke-width:1}
    </style>""")
    A(f'<rect class="bg" x="0" y="0" width="{W}" height="{H}"/>')

    for x, y, w, h in [(28, 18, 1702, 1017), (1763, 18, 684, 1017), (28, 1055, 1702, 676), (1763, 1055, 684, 676)]:
        A(f'<rect class="card" x="{x}" y="{y}" width="{w}" height="{h}" rx="8"/>')

    # ---------- 回报趋势 ----------
    A('<text class="t1" x="60" y="62">回报趋势</text>')
    A('<text class="t2" x="1698" y="62" text-anchor="end">Options Enhanced Program 真实费率 · 同一策略四档 · 2025-01 至 2026-12</text>')
    X0, X1, YT, YB = 120, 1690, 110, 830
    VMAX = 300.0

    def xat(i):
        return X0 + (X1 - X0) * i / (n - 1)

    def yat(v):
        return YB - (YB - YT) * v / VMAX

    for t in range(0, 301, 50):
        y = yat(t)
        A(f'<line class="grid" x1="{X0}" y1="{y:.1f}" x2="{X1}" y2="{y:.1f}"/>')
        A(f'<text class="ax" x="{X0-12}" y="{y+6:.1f}" text-anchor="end">{t}%</text>')

    seen = set()
    for i, d in enumerate(dates):
        ym = d[:7]
        if ym in ("2025-01", "2025-04", "2025-07", "2025-10", "2026-01", "2026-04", "2026-07", "2026-10", "2026-12") and ym not in seen:
            seen.add(ym)
            A(f'<text class="ax" x="{xat(i):.1f}" y="858" text-anchor="middle">{ym}</text>')

    oos_i = next(i for i, d in enumerate(dates) if d >= "2026-01-01")
    A(f'<line class="div" x1="{xat(oos_i):.1f}" y1="{YT}" x2="{xat(oos_i):.1f}" y2="{YB}"/>')
    A(f'<text class="ax" x="{xat(oos_i)+8:.1f}" y="{YT+16}" font-size="14">OOS</text>')

    exc_pts = [max(0.0, (eq["mm"][i] - eq["v0"][i]) / 1000) for i in range(n)]
    area = " ".join(f"{xat(i):.1f},{yat(exc_pts[i]):.1f}" for i in range(n))
    A(f'<polygon points="{X0},{yat(0):.1f} {area} {X1},{yat(0):.1f}" fill="#cbd2d9" fill-opacity="0.38"/>')

    for k, dash, width in [("v0", "", 3.0), ("v4", "5,4", 2.2), ("v8", "8,5", 2.4), ("mm", "", 3.6)]:
        pts = " ".join(f"{xat(i):.1f},{yat(eq[k][i]/1000):.1f}" for i in range(n))
        da = f' stroke-dasharray="{dash}"' if dash else ""
        A(f'<polyline points="{pts}" fill="none" stroke="{FEE[k][2]}" stroke-width="{width}"{da} stroke-linejoin="round"/>')

    leg1 = [("mm", ""), ("v0", ""), ("v8", "8,5")]
    leg2 = [("v4", "5,4")]
    lx = 80
    for k, dash in leg1:
        da = f' stroke-dasharray="{dash}"' if dash else ""
        A(f'<line x1="{lx}" y1="886" x2="{lx+34}" y2="886" stroke="{FEE[k][2]}" stroke-width="3.4"{da}/>')
        A(f'<text class="lg" x="{lx+42}" y="892">{FEE[k][0]}（{FEE[k][1]}）</text>')
        lx += 42 + len(FEE[k][0]) * 18 + len(FEE[k][1]) * 10 + 40
    lx = 80
    for k, dash in leg2:
        da = f' stroke-dasharray="{dash}"' if dash else ""
        A(f'<line x1="{lx}" y1="922" x2="{lx+34}" y2="922" stroke="{FEE[k][2]}" stroke-width="3.4"{da}/>')
        A(f'<text class="lg" x="{lx+42}" y="928">{FEE[k][0]}（{FEE[k][1]}）</text>')
        lx += 42 + len(FEE[k][0]) * 18 + len(FEE[k][1]) * 10 + 40
    A(f'<rect x="{lx}" y="914" width="26" height="16" fill="#cbd2d9" fill-opacity="0.5"/>')
    A(f'<text class="lg" x="{lx+34}" y="928">累计超额（Tier2 − 零售）</text>')

    A(
        '<text class="ft" x="60" y="985">历史模拟 / 真实 Binance fapi BTCUSDT 1h 数据 17,106 根 / 2025 样本内标定、2026 参数冻结样本外 / '
        f'期权 Maker 按标的指数计费、封顶 10% 权利金（返佣封顶 5%）/ 四档累计净收益：Tier2 ${m["mm"]["total"]/1000:.0f}k · '
        f'Tier1 ${m["v8"]["total"]/1000:.0f}k · 旧假设 ${m["v4"]["total"]/1000:.0f}k · 零售 ${m["v0"]["total"]/1000:.0f}k</text>'
    )

    # ---------- 业绩分析 ----------
    A('<text class="t1" x="1790" y="62">业绩分析</text>')
    perf = [
        ("累计净收益", f'{m["mm"]["total_pct"]:.2f}%', ""),
        ("基准累计收益（零售户）", f'{m["v0"]["total_pct"]:.2f}%', ""),
        ("累计超额（百分点）", f'+{excess_pp:.2f}', ""),
        ("复合年化收益", f'{m["mm"]["cagr"]:.2f}%', "r"),
        ("年化波动率", f'{m["mm"]["vol"]:.2f}%', ""),
        ("年化回归 Alpha", f'+{alpha:.2f}%', ""),
        ("Beta（对零售户）", f'{beta:.3f}', ""),
        ("夏普比率", f'{m["mm"]["sharpe"]:.3f}', "r"),
        ("信息比率", f'{ir:.3f}', ""),
        ("卡玛比率", f'{m["mm"]["calmar"]:.2f}', ""),
        ("日胜率", f'{m["mm"]["day"]:.2f}%', ""),
        ("周胜率", f'{m["mm"]["week"]:.2f}%', ""),
        ("月胜率", f'{m["mm"]["month"]:.2f}%', ""),
        ("2025 年收益", f'{m["mm"]["y25"]:.2f}%', ""),
        ("2026 年收益", f'{m["mm"]["y26"]:.2f}%', ""),
        ("年化成交笔数", f'{(4681+4355)/((n-1)/365.25):,.0f}', ""),
        ("最大回撤", f'{m["mm"]["mdd_pct"]:.2f}%', "b"),
    ]
    ry = 108
    for lab, val, hi in perf:
        if hi:
            fill = "#fef2f2" if hi == "r" else "#f0f5fa"
            A(f'<rect x="1786" y="{ry-24}" width="638" height="42" fill="{fill}" rx="3"/>')
        A(f'<text class="ml" x="1790" y="{ry}">{lab}</text>')
        A(f'<text class="mv" x="2426" y="{ry}">{val}</text>')
        A(f'<line class="sep" x1="1790" y1="{ry+13}" x2="2426" y2="{ry+13}"/>')
        ry += 52

    # ---------- 回撤走势 ----------
    A('<text class="t1" x="60" y="1098">回撤走势</text>')
    A('<text class="t2" x="1698" y="1098" text-anchor="end">红色为最大回撤下行期 · 黄色为修复期</text>')
    YT2, YB2 = 1145, 1555
    DMIN = -1.5

    def dyat(v):
        return YB2 - (YB2 - YT2) * v / DMIN

    ddp = {}
    for k in ("mm", "v0"):
        e = eq[k]
        pk, out = e[0], []
        for v in e:
            pk = max(pk, v)
            out.append((v - pk) / (C + pk) * 100)
        ddp[k] = out
    for t in (0, -0.3, -0.6, -0.9, -1.2, -1.5):
        y = dyat(t)
        A(f'<line class="grid" x1="{X0}" y1="{y:.1f}" x2="{X1}" y2="{y:.1f}"/>')
        A(f'<text class="ax" x="{X0-12}" y="{y+6:.1f}" text-anchor="end">{t}%</text>')

    def idx(date):
        return dates.index(date)

    # recovered episode 2026-02-02 -> 02-06 -> 02-13
    a, b, c = idx("2026-02-02"), idx("2026-02-06"), idx("2026-02-13")
    A(f'<rect x="{xat(a):.1f}" y="{YT2}" width="{xat(b)-xat(a):.1f}" height="{YB2-YT2}" fill="#fbdede" fill-opacity="0.85"/>')
    A(f'<rect x="{xat(b):.1f}" y="{YT2}" width="{xat(c)-xat(b):.1f}" height="{YB2-YT2}" fill="#fff3c4" fill-opacity="0.9"/>')
    A(f'<text class="ax" x="{xat(b):.1f}" y="{YT2+18}" text-anchor="middle" fill="#b45309" font-size="14">修复 7 天</text>')
    # global max drawdown (unrecovered, at end)
    a2, b2 = idx(m["mm"]["peak"]), idx(m["mm"]["trough"])
    A(f'<rect x="{xat(a2):.1f}" y="{YT2}" width="{xat(b2)-xat(a2):.1f}" height="{YB2-YT2}" fill="#fbdede" fill-opacity="0.9"/>')

    for k, dash, width in [("v0", "7,5", 2.6), ("mm", "", 3.2)]:
        pts = " ".join(f"{xat(i):.1f},{dyat(ddp[k][i]):.1f}" for i in range(n))
        da = f' stroke-dasharray="{dash}"' if dash else ""
        A(f'<polyline points="{pts}" fill="none" stroke="{FEE[k][2]}" stroke-width="{width}"{da} stroke-linejoin="round"/>')

    ann_x = min(xat(b2) + 14, X1 - 430)
    A(f'<rect x="{ann_x:.1f}" y="{YT2+70}" width="410" height="34" fill="#ffffff" stroke="#d64545" stroke-width="1.2" rx="4"/>')
    A(f'<text class="anno" x="{ann_x+12:.1f}" y="{YT2+93}">最大回撤 {m["mm"]["mdd_pct"]:.2f}% · {m["mm"]["trough"]}（未修复）</text>')

    seen = set()
    for i, d in enumerate(dates):
        ym = d[:7]
        if ym in ("2025-01", "2025-04", "2025-07", "2025-10", "2026-01", "2026-04", "2026-07", "2026-10", "2026-12") and ym not in seen:
            seen.add(ym)
            A(f'<text class="ax" x="{xat(i):.1f}" y="1582" text-anchor="middle">{ym}</text>')
    A(f'<line x1="80" y1="1622" x2="114" y2="1622" stroke="{FEE["v0"][2]}" stroke-width="3" stroke-dasharray="7,5"/>')
    A(f'<text class="lg" x="122" y="1628">零售户回撤</text>')
    A(f'<line x1="300" y1="1622" x2="334" y2="1622" stroke="{FEE["mm"][2]}" stroke-width="3.4"/>')
    A(f'<text class="lg" x="342" y="1628">Tier2 回撤</text>')
    A('<text class="ft" x="60" y="1698">按 $100k 名义本金计算 · 回撤 = 净值相对历史峰值的回落 · 粉色为下行期、黄色为修复完成期</text>')

    # ---------- 回撤分析 ----------
    A('<text class="t1" x="1790" y="1098">回撤分析</text>')
    rec = next((i for i in range(idx(m["mm"]["trough"]), n) if eq["mm"][i] >= eq["mm"][idx(m["mm"]["peak"])]), None)
    dd_rows = [
        ("最大回撤", f'{m["mm"]["mdd_pct"]:.2f}%', "b"),
        ("基准最大回撤（零售户）", f'{m["v0"]["mdd_pct"]:.2f}%', ""),
        ("峰值日", m["mm"]["peak"], ""),
        ("谷底日", m["mm"]["trough"], ""),
        ("谷底至修复", "未修复" if rec is None else f"{rec - idx(m['mm']['trough'])} 天", ""),
        ("最长水下时间", f'{m["mm"]["longest_uw"]} 天', ""),
        ("平均动态回撤", f'{m["mm"]["avg_dd"]:.2f}%', ""),
        ("最差单日", f'{m["mm"]["worstd"]:.2f}%', ""),
        ("最差单月", f'{m["mm"]["worstm"]:.2f}%', ""),
        ("2026 年夏普", f'{m["mm"]["oos_sharpe"]:.3f}', "r"),
    ]
    ry = 1145
    for lab, val, hi in dd_rows:
        if hi:
            fill = "#fef2f2" if hi == "r" else "#f0f5fa"
            A(f'<rect x="1786" y="{ry-24}" width="638" height="42" fill="{fill}" rx="3"/>')
        A(f'<text class="ml" x="1790" y="{ry}">{lab}</text>')
        A(f'<text class="mv" x="2426" y="{ry}">{val}</text>')
        A(f'<line class="sep" x1="1790" y1="{ry+13}" x2="2426" y2="{ry+13}"/>')
        ry += 55

    A("</svg>")
    OUT_SVG.write_text("\n".join(p), encoding="utf-8")
    print(f"Wrote {OUT_SVG}")
    print(f"MM: total={m['mm']['total_pct']:.2f}% sharpe={m['mm']['sharpe']:.3f} mdd={m['mm']['mdd_pct']:.2f}% alpha={alpha:.2f}% beta={beta:.3f} IR={ir:.3f}")


if __name__ == "__main__":
    build()
