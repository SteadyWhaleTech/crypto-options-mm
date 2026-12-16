"""读取本仓 .env 中的 WEWORK_WEBHOOK_URL，推送 Binance 4 档费率实盘仿真 Markdown 摘要 + 中文 PnL 图片。"""

from __future__ import annotations

import base64
import datetime
import hashlib
import http.client
import json
import os
import socket
import ssl
import sys
import urllib.parse
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from scripts.plot_live_sim_zh import (
    TIERS,
    _fmt_duration_zh,
    compute_live_metrics,
    load_tier_series,
    render_live_pnl_png,
)


def load_dotenv(path: Path) -> None:
    if not path.exists():
        return
    for raw in path.read_text(encoding="utf-8").splitlines():
        line = raw.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        if line.startswith("export "):
            line = line[len("export "):].strip()
        k, v = line.split("=", 1)
        k = k.strip()
        v = v.strip().strip('"').strip("'")
        if k and k not in os.environ:
            os.environ[k] = v


def _pid_alive(pid: int) -> bool:
    """检查进程存活且既非僵尸（Z）也非 PID 复用成其他无关进程。"""
    if pid <= 0:
        return False
    try:
        os.kill(pid, 0)
    except OSError:
        return False
    proc_stat = Path(f"/proc/{pid}/stat")
    if proc_stat.exists():
        try:
            st = proc_stat.read_text(encoding="utf-8", errors="ignore")
            rp = st.rfind(")")
            if rp > 0:
                comm = st[st.find("(") + 1 : rp]
                state = st[rp + 2 : rp + 3]
                if state in ("Z", "X"):
                    return False
                if comm not in ("mm-hot", "options_mm_live", "numactl"):
                    cmdline = Path(f"/proc/{pid}/cmdline").read_text(encoding="utf-8", errors="ignore")
                    if "options_mm_live" not in cmdline:
                        return False
        except Exception:
            pass
    return True


def _load_pids() -> dict[str, int]:
    out: dict[str, int] = {}
    p = ROOT / "logs" / "binance_all_tiers_sim.pids"
    if not p.exists():
        return out
    for line in p.read_text(encoding="utf-8").splitlines():
        if ":" in line:
            k, v = line.strip().split(":", 1)
            if v.isdigit():
                out[k] = int(v)
    return out


def build_markdown(metrics_map: dict[str, dict]) -> str:
    now_str = datetime.datetime.now().strftime("%Y-%m-%d %H:%M:%S")
    host = socket.gethostname()
    pids = _load_pids()
    mm_m = metrics_map.get("mm", {})
    cap = mm_m.get("capital_usd", 10_000.0)
    starts = [m["start_dt"] for m in metrics_map.values() if m.get("start_dt") is not None]
    start_dt = min(starts) if starts else None
    start_str = start_dt.strftime("%Y-%m-%d %H:%M") if start_dt else now_str
    max_el = max((m.get("elapsed_s", 0.0) for m in metrics_map.values()), default=0.0)
    dur_zh = _fmt_duration_zh(max_el)
    scope_zh = "年化" if any(m.get("annualized") for m in metrics_map.values()) else "区间"

    lines = [
        "### Binance 主网期权做市 4 档费率实盘仿真播报（全程累计收益率）",
        f"> 主机：`{host}` | 仿真起点：`{start_str}` → 累计 `{dur_zh}` | 本金：`${cap:,.0f}`（每 15 分钟自动推送，附全程累计收益率中文图）",
        "",
    ]

    btc_ref = 0.0
    alive_cnt = 0
    healthy_cnt = 0
    halted_tiers: list[str] = []
    stale_tiers: list[str] = []
    for tid, label, _, _, _ in TIERS:
        m = metrics_map.get(tid) or {}
        pid = pids.get(tid) or int(m.get("pid", 0) or 0)
        alive = _pid_alive(pid) if pid else False
        age_s = float(m.get("age_s", 999999.0))
        is_stale = (not m) or (m.get("elapsed_s", 0.0) <= 0) or (age_s > 90.0)
        is_halted = bool(m.get("halted", False))
        if alive:
            alive_cnt += 1
        if not alive:
            status = "已停止"
            stale_tiers.append(tid)
        elif is_stale:
            status = f"卡死/停更 {int(age_s)}s"
            stale_tiers.append(tid)
        elif is_halted:
            kr = m.get("kill_reason") or "risk"
            status = f"已熔断:{kr}"
            halted_tiers.append(tid)
            healthy_cnt += 1
        else:
            status = "运行中"
            healthy_cnt += 1

        if not m or m.get("elapsed_s", 0.0) <= 0:
            lines.append(f"- **{label}** [{status}]：等待首帧快照")
            continue
        if m["btc"] > 0:
            btc_ref = m["btc"]
        mtm = m["mtm"]
        ret_pct = m.get("ret_pct", 0.0)
        fees = m["fees"]
        fee_txt = f"返佣+${-fees:.2f}" if fees < 0 else f"费用-${fees:.2f}"
        color = "info" if (mtm >= 0 and not is_stale and not is_halted) else "warning"
        q_txt = f"{m['fills']}(排{m.get('q_passive', 0)}/扫{m.get('q_sweep', 0)}/竞{m.get('q_race', 0)})"
        lines.append(
            f"- **{label}** [{status}] | 累计收益 <font color=\"{color}\">{ret_pct:+.2f}% (${mtm:+.2f})</font> | "
            f"成交 `{q_txt}` | {fee_txt} | "
            f"{scope_zh}夏普 `{m['sharpe']:+.2f}` | 卡玛 `{m['calmar']:+.1f}` | 最大回撤 `-{m.get('max_dd_pct', 0.0):.2f}% (${m['max_dd']:.2f})` | p50 `{m['p50_ns']}ns`"
        )

    svi_rmse = mm_m.get("svi_rmse", 0.0)
    ref_ev = mm_m.get("ref_events", 0)
    header_extra = (
        f"> 标的 `BTCUSDT`：`{btc_ref:.2f}` | SVI RMSE：`{svi_rmse:.4f}` | OKX领先流：`{ref_ev}` | 进程存活：`{alive_cnt}/4` | 心跳健康：`{healthy_cnt}/4`"
        if btc_ref else f"> 进程存活：`{alive_cnt}/4` | 心跳健康：`{healthy_cnt}/4`"
    )
    lines.insert(2, header_extra)
    if stale_tiers or halted_tiers:
        warn_parts = []
        if stale_tiers:
            warn_parts.append(f"停止/卡死: {','.join(stale_tiers)}")
        if halted_tiers:
            warn_parts.append(f"风控熔断: {','.join(halted_tiers)}")
        lines.insert(3, f"> <font color=\"warning\">[告警] 健康异常：{' | '.join(warn_parts)}</font>")
    return "\n".join(lines)


def _post_json(webhook_url: str, body_obj: dict) -> dict:
    payload = json.dumps(body_obj, ensure_ascii=False).encode("utf-8")
    parsed = urllib.parse.urlsplit(webhook_url)
    host = parsed.hostname or ""
    port = parsed.port or 443
    path = parsed.path + (f"?{parsed.query}" if parsed.query else "")
    ctx = ssl.create_default_context()

    last_err: Exception | None = None
    for use_proxy in (False, True):
        conn: http.client.HTTPSConnection | None = None
        try:
            proxy = (os.environ.get("HTTPS_PROXY") or os.environ.get("https_proxy")) if use_proxy else None
            if proxy:
                p_url = proxy.strip()
                if "://" not in p_url:
                    p_url = "http://" + p_url
                pp = urllib.parse.urlsplit(p_url)
                conn = http.client.HTTPSConnection(pp.hostname or "127.0.0.1", pp.port or 8080, timeout=15, context=ctx)
                conn.set_tunnel(host, port)
            else:
                conn = http.client.HTTPSConnection(host, port, timeout=15, context=ctx)
            conn.request("POST", path, body=payload, headers={"Content-Type": "application/json; charset=utf-8"})
            resp = conn.getresponse()
            body = resp.read().decode("utf-8", errors="replace")
            if resp.status >= 400:
                raise RuntimeError(f"HTTP {resp.status}: {body[:200]}")
            return json.loads(body)
        except Exception as e:
            last_err = e
            continue
        finally:
            if conn is not None:
                try:
                    conn.close()
                except Exception:
                    pass
    raise RuntimeError(f"WeWork webhook post failed: {last_err}")


def post_wework_markdown(webhook_url: str, markdown_content: str) -> dict:
    return _post_json(webhook_url, {
        "msgtype": "markdown",
        "markdown": {"content": markdown_content},
    })


def post_wework_image(webhook_url: str, png_path: Path) -> dict:
    raw = png_path.read_bytes()
    return _post_json(webhook_url, {
        "msgtype": "image",
        "image": {
            "base64": base64.b64encode(raw).decode("ascii"),
            "md5": hashlib.md5(raw).hexdigest(),
        },
    })


def main() -> int:
    load_dotenv(ROOT / ".env")
    url = os.environ.get("WEWORK_WEBHOOK_URL", "").strip()
    if not url:
        raise SystemExit("ERROR: WEWORK_WEBHOOK_URL not set in .env")

    png_path: Path | None = ROOT / "logs" / "binance_live_sim_pnl_zh.png"
    try:
        metrics_map = render_live_pnl_png(png_path)
    except Exception as e:
        print(f"WARN: PnL chart render failed ({e}), sending markdown only", file=sys.stderr)
        metrics_map = {}
        loaded = {tid: load_tier_series(tid) for tid, *_ in TIERS}
        max_el = max(
            (float(s[-1].get("_cum_elapsed_s", s[-1].get("elapsed_s", 0.0))) for s, _ in loaded.values() if s),
            default=0.0,
        )
        for tid, *_ in TIERS:
            ser, mtime = loaded[tid]
            metrics_map[tid] = compute_live_metrics(ser, mtime, force_annualized=(max_el >= 86400.0))
        png_path = None

    md = build_markdown(metrics_map)
    res_md = post_wework_markdown(url, md)
    print("WeWork markdown response:", res_md)
    ok = res_md.get("errcode") == 0

    if png_path is not None and png_path.is_file():
        res_img = post_wework_image(url, png_path)
        print("WeWork image response:", res_img, f"({png_path.stat().st_size} bytes)")
        ok = ok and (res_img.get("errcode") == 0)

    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
