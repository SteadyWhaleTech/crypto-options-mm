"""Bitget V2 USDT-M 永续合约（mix）REST/WS 对冲腿适配器。

Bitget 无类似 Binance eapi / Deribit 的欧式期权全链盘口 API，在多所架构中作为
**永续对冲腿**（实现 `HedgeVenue`），通过 `CompositeVenue(BinanceVenue, BitgetFuturesVenue)`
与 Binance `eapi` 期权腿无缝组合。

端点：
- REST：`https://api.bitget.com`（模拟盘/测试网在 Header 加 `paptrading: 1`）
- 公共 WS：生产 `wss://ws.bitget.com/v2/ws/public`，模拟盘 `wss://wspap.bitget.com/v2/ws/public`

签名规范：`Base64(HMAC-SHA256(timestamp_ms + METHOD + request_path + body, secret))`。
所有签名、报文构造与解析均为纯函数，可离线单测。
"""

from __future__ import annotations

import base64
import hashlib
import hmac
import json
import threading
import time
from typing import Any

from .http_pool import KeepAliveHttpPool, shared_pool
from .quantize import format_price, format_qty
from .venue import BBO, HedgeVenue
from .ws_client import WsClient

BITGET_REST = "https://api.bitget.com"
BITGET_MAINNET_WS = "wss://ws.bitget.com/v2/ws/public"
BITGET_DEMO_WS = "wss://wspap.bitget.com/v2/ws/public"


# ---------- 纯函数：签名、报文构造与解析 ----------

def sign_bitget(
    timestamp_ms: str,
    method: str,
    request_path: str,
    body: str,
    api_secret: str,
) -> str:
    """生成 Bitget V2 REST/WS 的 Base64 HMAC-SHA256 签名。"""
    prehash = f"{timestamp_ms}{method.upper()}{request_path}{body}"
    digest = hmac.new(
        api_secret.encode("utf-8"), prehash.encode("utf-8"), hashlib.sha256
    ).digest()
    return base64.b64encode(digest).decode("ascii")


def build_bitget_headers(
    api_key: str,
    api_secret: str,
    passphrase: str,
    method: str,
    request_path: str,
    body: str = "",
    demo: bool = True,
    timestamp_ms: str | None = None,
) -> dict[str, str]:
    """构造 Bitget V2 私有请求头（模拟盘自动带 `paptrading: 1`）。"""
    ts = str(int(time.time() * 1000)) if timestamp_ms is None else str(timestamp_ms)
    hdrs = {
        "ACCESS-KEY": api_key,
        "ACCESS-SIGN": sign_bitget(ts, method, request_path, body, api_secret),
        "ACCESS-TIMESTAMP": ts,
        "ACCESS-PASSPHRASE": passphrase,
        "Content-Type": "application/json",
        "locale": "en-US",
    }
    if demo:
        hdrs["paptrading"] = "1"
    return hdrs


def build_bitget_order_body(
    symbol: str,
    side: str,
    qty: float,
    price: float | None = None,
    tick: float = 0.1,
    step: float = 0.001,
    product_type: str = "USDT-FUTURES",
    margin_coin: str = "USDT",
    margin_mode: str = "crossed",
    reduce_only: bool = False,
) -> dict[str, Any]:
    """组装 `POST /api/v2/mix/order/place-order` 报文。"""
    body: dict[str, Any] = {
        "symbol": symbol.upper(),
        "productType": product_type,
        "marginMode": margin_mode,
        "marginCoin": margin_coin,
        "size": format_qty(qty, step),
        "side": side.lower(),
    }
    if price is not None and price > 0:
        body["orderType"] = "limit"
        body["price"] = format_price(price, tick, side)
        body["force"] = "ioc"
    else:
        body["orderType"] = "market"
    if reduce_only:
        body["reduceOnly"] = "yes"
    return body


def parse_bitget_ticker_ws(raw: str | dict[str, Any]) -> tuple[str, BBO] | None:
    """解析 Bitget V2 public WS `ticker` 频道推送。"""
    if isinstance(raw, str):
        if raw == "pong":
            return None
        msg = json.loads(raw)
    else:
        msg = raw
    if not isinstance(msg, dict):
        return None
    arg = msg.get("arg", {})
    rows = msg.get("data")
    if not isinstance(rows, list) or not rows:
        return None
    row = rows[0]
    sym = str(row.get("instId") or arg.get("instId") or "")
    bid_s = row.get("bidPr")
    ask_s = row.get("askPr")
    if not sym or bid_s is None or ask_s is None:
        return None
    bid, ask = float(bid_s), float(ask_s)
    if bid <= 0.0 or ask < bid:
        return None
    ts_ms = int(row.get("ts") or 0)
    ts_ns = ts_ms * 1_000_000 if ts_ms > 0 else time.time_ns()
    return sym, BBO(bid=bid, ask=ask, ts_ns=ts_ns)


def parse_bitget_positions(resp: dict[str, Any], symbol: str) -> float:
    """解析 `/api/v2/mix/position/all-position` 响应为净永续仓位（多正空负，兼容双向与单向 net 模式）。"""
    target = symbol.upper()
    total = 0.0
    for row in resp.get("data") or []:
        if str(row.get("symbol", "")).upper() != target:
            continue
        sz = float(row.get("total", 0.0))
        hold_side = str(row.get("holdSide", "long")).lower()
        if hold_side == "short":
            total -= abs(sz)
        elif hold_side == "long":
            total += abs(sz)
        else:
            # 单向持仓模式（net）：total 本身带符号（或参考 posSide）
            total += sz
    return total


def parse_bitget_equity(resp: dict[str, Any], margin_coin: str = "USDT") -> float:
    """解析 `/api/v2/mix/account/accounts` 响应为指定保证金币种权益。"""
    coin = margin_coin.upper()
    total = 0.0
    for row in resp.get("data") or []:
        if str(row.get("marginCoin", "")).upper() == coin:
            total += float(row.get("accountEquity", row.get("usdtEquity", 0.0)))
    return total


# ---------- REST/WS 适配器实现 ----------

class BitgetFuturesVenue(HedgeVenue):
    """Bitget V2 USDT-M 永续对冲腿适配器（实现 `HedgeVenue`）。"""

    def __init__(
        self,
        api_key: str = "",
        api_secret: str = "",
        passphrase: str = "",
        symbol: str = "BTCUSDT",
        product_type: str = "USDT-FUTURES",
        margin_coin: str = "USDT",
        demo: bool = True,
        dry_run: bool = True,
        perp_tick: float = 0.1,
        perp_step: float = 0.001,
        pool: KeepAliveHttpPool | None = None,
    ):
        self.api_key = api_key
        self.api_secret = api_secret
        self.passphrase = passphrase
        self.symbol = symbol.upper()
        self.product_type = product_type
        self.margin_coin = margin_coin.upper()
        self.demo = demo
        self.dry_run = dry_run
        self.perp_tick = perp_tick
        self.perp_step = perp_step
        self.pool = pool or shared_pool()

        self.rest_base = BITGET_REST
        self.ws_url = BITGET_DEMO_WS if demo else BITGET_MAINNET_WS
        self._lock = threading.Lock()
        self._bbo: BBO = BBO(0.0, 0.0)
        self._ws: WsClient | None = None
        self._dry_seq = 0

    def _require_creds(self) -> None:
        if not (self.api_key and self.api_secret and self.passphrase):
            raise RuntimeError("Bitget api_key/api_secret/passphrase required for private endpoints")

    def _snapshot_rest_bbo(self) -> None:
        try:
            path = f"/api/v2/mix/market/ticker?productType={self.product_type}&symbol={self.symbol}"
            resp = self.pool.get_json(f"{self.rest_base}{path}")
            rows = resp.get("data") or []
            if rows:
                row = rows[0]
                bid, ask = float(row.get("bidPr", 0.0)), float(row.get("askPr", 0.0))
                if bid > 0 and ask >= bid:
                    with self._lock:
                        self._bbo = BBO(bid=bid, ask=ask, ts_ns=time.time_ns())
        except Exception:
            pass

    def _on_ws_msg(self, text: str) -> None:
        parsed = parse_bitget_ticker_ws(text)
        if parsed is not None:
            _, bbo = parsed
            with self._lock:
                self._bbo = bbo

    def connect(self) -> None:
        self._snapshot_rest_bbo()

        def _sub(ws: WsClient) -> None:
            ws.send_text(json.dumps({
                "op": "subscribe",
                "args": [{
                    "instType": self.product_type,
                    "channel": "ticker",
                    "instId": self.symbol,
                }],
            }))

        # Bitget 公共 WS 使用文本 "ping" 心跳（25s 间隔）
        self._ws = WsClient(
            self.ws_url,
            on_message=self._on_ws_msg,
            on_open=_sub,
            heartbeat_secs=25.0,
            heartbeat_text="ping",
        )
        self._ws.start()

    def close(self) -> None:
        if self._ws:
            self._ws.stop()

    def underlying_bbo(self) -> BBO:
        with self._lock:
            return self._bbo

    @staticmethod
    def _check_resp(resp: Any, context: str) -> dict[str, Any]:
        if not isinstance(resp, dict):
            raise RuntimeError(f"Bitget {context} non-dict response: {resp!r}")
        code = str(resp.get("code", ""))
        if code != "00000":
            raise RuntimeError(f"Bitget {context} failed: code={code} msg={resp.get('msg', '')}")
        return resp

    def hedge_futures(self, side: str, qty: float, price: float | None = None) -> str:
        if self.dry_run:
            self._dry_seq += 1
            return f"bitget-perp-dry-{self._dry_seq}"
        self._require_creds()
        path = "/api/v2/mix/order/place-order"
        payload = build_bitget_order_body(
            self.symbol, side, qty, price=None,
            tick=self.perp_tick, step=self.perp_step,
            product_type=self.product_type, margin_coin=self.margin_coin,
        )
        body_str = json.dumps(payload, separators=(",", ":"))
        hdrs = build_bitget_headers(
            self.api_key, self.api_secret, self.passphrase,
            "POST", path, body_str, demo=self.demo,
        )
        resp = self._check_resp(
            self.pool._request(
                "POST", f"{self.rest_base}{path}", headers=hdrs, body=body_str.encode("utf-8"), retries=1
            ),
            "place-order",
        )
        data = resp.get("data") or {}
        return str(data.get("orderId", ""))

    def futures_position(self) -> float:
        if self.dry_run or not self.api_key:
            return 0.0
        self._require_creds()
        path = f"/api/v2/mix/position/all-position?productType={self.product_type}&marginCoin={self.margin_coin}"
        hdrs = build_bitget_headers(
            self.api_key, self.api_secret, self.passphrase,
            "GET", path, "", demo=self.demo,
        )
        resp = self._check_resp(
            self.pool.get_json(f"{self.rest_base}{path}", headers=hdrs), "all-position"
        )
        return parse_bitget_positions(resp, self.symbol)

    def hedge_equity(self) -> float:
        if self.dry_run or not self.api_key:
            return 0.0
        self._require_creds()
        path = f"/api/v2/mix/account/accounts?productType={self.product_type}"
        hdrs = build_bitget_headers(
            self.api_key, self.api_secret, self.passphrase,
            "GET", path, "", demo=self.demo,
        )
        resp = self._check_resp(
            self.pool.get_json(f"{self.rest_base}{path}", headers=hdrs), "accounts"
        )
        return parse_bitget_equity(resp, self.margin_coin)
