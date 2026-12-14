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

from scripts.plot_live_sim_zh import TIERS, compute_live_metrics, load_tier_series, render_live_pnl_png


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
    try:
        os.kill(pid, 0)
        return True
    except OSError:
        return False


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
    lines = [
        "### Binance 主网期权做市 4 档费率实盘仿真播报",
        f"> 主机：`{host}` | 时间：`{now_str}`（每 15 分钟自动推送，附实时 PnL 中文图）",
        "",
    ]

    btc_ref = 0.0
    alive_cnt = 0
    for tid, label, _, _, _ in TIERS:
        pid = pids.get(tid)
        alive = _pid_alive(pid) if pid else False
        if alive:
            alive_cnt += 1
        status = "运行中" if alive else "已停止"
        m = metrics_map.get(tid)
        if not m or m["elapsed_s"] <= 0:
            lines.append(f"- **{label}** [{status}]：等待首帧快照")
            continue
        if m["btc"] > 0:
            btc_ref = m["btc"]
        elapsed_m = m["elapsed_s"] / 60.0
        mtm = m["mtm"]
        fees = m["fees"]
        fee_txt = f"返佣+${-fees:.2f}" if fees < 0 else f"费用-${fees:.2f}"
        color = "info" if mtm >= 0 else "warning"
        lines.append(
            f"- **{label}** [{status}] | `{elapsed_m:.1f}m` | 成交 `{m['fills']}` | {fee_txt} | "
            f"MTM <font color=\"{color}\">${mtm:+.2f}</font> | "
            f"夏普 `{m['sharpe']:+.2f}` | 卡玛 `{m['calmar']:+.2f}` | 最大回撤 `${m['max_dd']:.2f}` | p50 `{m['p50_ns']}ns`"
        )

    header_extra = f"> 标的 `BTCUSDT`：`{btc_ref:.2f}` | 存活进程：`{alive_cnt}/4`" if btc_ref else f"> 存活进程：`{alive_cnt}/4`"
    lines.insert(2, header_extra)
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
        try:
            proxy = (os.environ.get("HTTPS_PROXY") or os.environ.get("https_proxy")) if use_proxy else None
            if proxy:
                pp = urllib.parse.urlsplit(proxy)
                conn = http.client.HTTPSConnection(pp.hostname or "127.0.0.1", pp.port or 8080, timeout=15, context=ctx)
                conn.set_tunnel(host, port)
            else:
                conn = http.client.HTTPSConnection(host, port, timeout=15, context=ctx)
            conn.request("POST", path, body=payload, headers={"Content-Type": "application/json; charset=utf-8"})
            resp = conn.getresponse()
            body = resp.read().decode("utf-8", errors="replace")
            conn.close()
            if resp.status >= 400:
                raise RuntimeError(f"HTTP {resp.status}: {body[:200]}")
            return json.loads(body)
        except Exception as e:
            last_err = e
            continue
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

    png_path = ROOT / "logs" / "binance_live_sim_pnl_zh.png"
    try:
        metrics_map = render_live_pnl_png(png_path)
    except Exception as e:
        print(f"WARN: PnL chart render failed ({e}), sending markdown only", file=sys.stderr)
        metrics_map = {tid: compute_live_metrics(load_tier_series(tid)) for tid, *_ in TIERS}
        png_path = Path()

    md = build_markdown(metrics_map)
    res_md = post_wework_markdown(url, md)
    print("WeWork markdown response:", res_md)
    ok = res_md.get("errcode") == 0

    if png_path and png_path.exists():
        res_img = post_wework_image(url, png_path)
        print("WeWork image response:", res_img, f"({png_path.stat().st_size} bytes)")
        ok = ok and (res_img.get("errcode") == 0)

    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
