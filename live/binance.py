"""Binance 期权（eapi，USDT 线性结算）+ USDT-M 永续（fapi）REST/WS 适配器。

端点：
- Options (eapi) 生产：REST `https://eapi.binance.com`，WS `wss://nbstream.binance.com/eoptions/stream`
- Options (eapi) 测试网：REST `https://testnet.binancefuture.com`，WS `wss://testnet.binancefuture.com/eoptions/stream`
- Futures (fapi) 生产：REST `https://fapi.binance.com`，WS `wss://fstream.binance.com/ws`
- Futures (fapi) 测试网：REST `https://testnet.binancefuture.com`，WS `wss://stream.binancefuture.com/ws`

签名与报文组装均为纯函数，可在无网络环境下完整单测。
`dry_run=True` 时只接真实 WS/REST 行情，所有下单/撤单在本地模拟（testnet 纸流模式）。
"""

from __future__ import annotations

import hashlib
import hmac
import json
import threading
import time
import urllib.parse
from typing import Any, Iterable

from .engine import InstrumentSpec
from .http_pool import KeepAliveHttpPool, shared_pool
from .quantize import format_price, format_qty
from .venue import BBO, HedgeVenue, VenueAdapter
from .ws_client import WsClient

EAPI_MAINNET_REST = "https://eapi.binance.com"
EAPI_TESTNET_REST = "https://testnet.binancefuture.com"
EAPI_MAINNET_WS = "wss://fstream.binance.com/public/stream"
EAPI_TESTNET_WS = "wss://testnet.binancefuture.com/public/stream"

FAPI_MAINNET_REST = "https://fapi.binance.com"
FAPI_TESTNET_REST = "https://testnet.binancefuture.com"
FAPI_MAINNET_WS = "wss://fstream.binance.com/ws"
FAPI_TESTNET_WS = "wss://stream.binancefuture.com/ws"


# ---------- 纯函数：签名、报文构造与解析 ----------

def sign_binance_query(
    params: dict[str, Any],
    api_secret: str,
    timestamp_ms: int | None = None,
    recv_window: int = 5000,
) -> str:
    """按 Binance 规范构造含 timestamp/recvWindow/signature 的查询串。"""
    q = {k: v for k, v in params.items() if v is not None and v != ""}
    q["recvWindow"] = recv_window
    q["timestamp"] = int(time.time() * 1000) if timestamp_ms is None else int(timestamp_ms)
    query_str = urllib.parse.urlencode(q)
    sig = hmac.new(
        api_secret.encode("utf-8"), query_str.encode("utf-8"), hashlib.sha256
    ).hexdigest()
    return f"{query_str}&signature={sig}"


def build_eapi_order_params(
    symbol: str,
    side: str,
    qty: float,
    price: float,
    tick: float = 5.0,
    step: float = 0.01,
    post_only: bool = True,
    client_order_id: str = "",
) -> dict[str, Any]:
    """组装 `POST /eapi/v1/order` 参数（post-only limit）。"""
    params: dict[str, Any] = {
        "symbol": symbol,
        "side": side.upper(),
        "type": "LIMIT",
        "quantity": format_qty(qty, step),
        "price": format_price(price, tick, side),
        "timeInForce": "GTC",
        "postOnly": "true" if post_only else "false",
    }
    if client_order_id:
        params["clientOrderId"] = client_order_id
    return params


def build_fapi_order_params(
    symbol: str,
    side: str,
    qty: float,
    price: float | None = None,
    tick: float = 0.1,
    step: float = 0.001,
    reduce_only: bool = False,
) -> dict[str, Any]:
    """组装 `POST /fapi/v1/order` 永续对冲下单参数（默认 MARKET，传 price 则 LIMIT IOC）。"""
    params: dict[str, Any] = {
        "symbol": symbol.upper(),
        "side": side.upper(),
        "quantity": format_qty(qty, step),
    }
    if price is not None and price > 0:
        params["type"] = "LIMIT"
        params["price"] = format_price(price, tick, side)
        params["timeInForce"] = "IOC"
    else:
        params["type"] = "MARKET"
    if reduce_only:
        params["reduceOnly"] = "true"
    return params


def parse_eapi_exchange_info(
    payload: dict[str, Any],
    underlying: str = "BTCUSDT",
    now_ms: int | None = None,
    default_lot: float = 0.1,
    iv_fallback: float = 0.6,
) -> dict[str, InstrumentSpec]:
    """从 `/eapi/v1/exchangeInfo` 解析指定标的的期权链规格。"""
    now = int(time.time() * 1000) if now_ms is None else now_ms
    out: dict[str, InstrumentSpec] = {}
    for row in payload.get("optionSymbols", []):
        if underlying and row.get("underlying") != underlying:
            continue
        sym = str(row.get("symbol", ""))
        if not sym:
            continue
        expiry_ms = int(row.get("expiryDate", 0))
        tau = max(1e-6, (expiry_ms - now) / (365.0 * 24.0 * 3600.0 * 1000.0)) if expiry_ms > 0 else 30 / 365
        kind = "call" if str(row.get("side", "CALL")).upper() == "CALL" else "put"
        tick = 5.0
        step = 0.01
        for flt in row.get("filters", []):
            ftype = flt.get("filterType")
            if ftype == "PRICE_FILTER" and flt.get("tickSize"):
                tick = float(flt["tickSize"])
            elif ftype == "LOT_SIZE" and flt.get("stepSize"):
                step = float(flt["stepSize"])
        out[sym] = InstrumentSpec(
            instrument=sym,
            strike=float(row.get("strikePrice", 0.0)),
            kind=kind,
            tau=tau,
            iv_fallback=iv_fallback,
            lot=max(default_lot, step),
            tick=tick,
            step=step,
            contract_size=float(row.get("unit", 1.0)),
        )
    return out


def parse_book_ticker_ws(raw: str | dict[str, Any]) -> tuple[str, BBO] | None:
    """解析 Binance eoptions/fstream `bookTicker` 推送（兼容 combined stream 包装）。"""
    msg = json.loads(raw) if isinstance(raw, str) else raw
    if not isinstance(msg, dict):
        return None
    data = msg.get("data", msg)
    if not isinstance(data, dict):
        return None
    sym = data.get("s")
    bid_s = data.get("b")
    ask_s = data.get("a")
    if not sym or bid_s is None or ask_s is None:
        return None
    bid, ask = float(bid_s), float(ask_s)
    if bid <= 0.0 or ask < bid:
        return None
    ts_ms = int(data.get("E") or data.get("T") or 0)
    ts_ns = ts_ms * 1_000_000 if ts_ms > 0 else time.time_ns()
    return str(sym), BBO(bid=bid, ask=ask, ts_ns=ts_ns)


def parse_eapi_positions(rows: Iterable[dict[str, Any]]) -> dict[str, float]:
    """解析 `/eapi/v1/position` 响应为 `{symbol: signed_qty}`。"""
    out: dict[str, float] = {}
    for row in rows:
        sym = str(row.get("symbol", ""))
        qty = float(row.get("quantity", 0.0))
        if not sym or qty == 0.0:
            continue
        side = str(row.get("side", "LONG")).upper()
        out[sym] = qty if side == "LONG" else -abs(qty)
    return out


def parse_fapi_position(rows: Iterable[dict[str, Any]], symbol: str) -> float:
    """解析 `/fapi/v2/positionRisk` 响应为指定标的的净永续仓位。"""
    target = symbol.upper()
    total = 0.0
    for row in rows:
        if str(row.get("symbol", "")).upper() == target:
            total += float(row.get("positionAmt", 0.0))
    return total


# ---------- REST/WS 适配器实现 ----------

class BinanceVenue(VenueAdapter, HedgeVenue):
    """Binance `eapi` 期权 + `fapi` USDT-M 永续一体化适配器。

    - `dry_run=True`：只连接真实 WS/REST 行情，所有下单/撤单/对冲在本地纸面记录，
      不发送私有写请求（适合 testnet 纸流联调）。
    - `dry_run=False`：向 testnet 或 mainnet 发送真实签名下单/撤单与持仓对账请求。
    """

    def __init__(
        self,
        api_key: str = "",
        api_secret: str = "",
        underlying: str = "BTCUSDT",
        symbols: list[str] | None = None,
        specs: dict[str, InstrumentSpec] | None = None,
        testnet: bool = True,
        dry_run: bool = True,
        perp_tick: float = 0.1,
        perp_step: float = 0.001,
        pool: KeepAliveHttpPool | None = None,
    ):
        self.api_key = api_key
        self.api_secret = api_secret
        self.underlying = underlying.upper()
        self.specs = dict(specs or {})
        self.symbols = list(symbols) if symbols is not None else list(self.specs.keys())
        self.testnet = testnet
        self.dry_run = dry_run
        self.perp_tick = perp_tick
        self.perp_step = perp_step
        self.pool = pool or shared_pool()

        self.eapi_rest = EAPI_TESTNET_REST if testnet else EAPI_MAINNET_REST
        self.eapi_ws_url = EAPI_TESTNET_WS if testnet else EAPI_MAINNET_WS
        self.fapi_rest = FAPI_TESTNET_REST if testnet else FAPI_MAINNET_REST
        self.fapi_ws_url = FAPI_TESTNET_WS if testnet else FAPI_MAINNET_WS

        self._lock = threading.Lock()
        self._opt_bbos: dict[str, BBO] = {}
        self._perp_bbo: BBO = BBO(0.0, 0.0)
        self._order_symbol: dict[str, str] = {}
        self._dry_seq = 0
        self._eapi_ws: WsClient | None = None
        self._fapi_ws: WsClient | None = None

    def _auth_headers(self) -> dict[str, str]:
        if not self.api_key or not self.api_secret:
            raise RuntimeError("Binance API key/secret required for private endpoints")
        return {"X-MBX-APIKEY": self.api_key}

    # ---- 连接与行情流 ----

    def fetch_exchange_info(self) -> dict[str, InstrumentSpec]:
        resp = self.pool.get_json(f"{self.eapi_rest}/eapi/v1/exchangeInfo")
        return parse_eapi_exchange_info(resp, underlying=self.underlying)

    def _snapshot_rest_bbos(self) -> None:
        # 永续 BBO 快照
        try:
            tk = self.pool.get_json(
                f"{self.fapi_rest}/fapi/v1/ticker/bookTicker?symbol={self.underlying}"
            )
            bid, ask = float(tk.get("bidPrice", 0.0)), float(tk.get("askPrice", 0.0))
            if bid > 0 and ask >= bid:
                with self._lock:
                    self._perp_bbo = BBO(bid=bid, ask=ask, ts_ns=time.time_ns())
        except Exception:
            pass
        # 期权 BBO 快照
        for sym in self.symbols:
            try:
                tk = self.pool.get_json(
                    f"{self.eapi_rest}/eapi/v1/ticker?symbol={urllib.parse.quote(sym)}"
                )
                row = tk[0] if isinstance(tk, list) and tk else (tk if isinstance(tk, dict) else {})
                bid = float(row.get("bidPrice", 0.0))
                ask = float(row.get("askPrice", 0.0))
                if bid > 0 and ask >= bid:
                    with self._lock:
                        self._opt_bbos[sym] = BBO(bid=bid, ask=ask, ts_ns=time.time_ns())
            except Exception:
                pass

    def _on_eapi_msg(self, text: str) -> None:
        parsed = parse_book_ticker_ws(text)
        if parsed is not None:
            sym, bbo = parsed
            with self._lock:
                self._opt_bbos[sym] = bbo

    def _on_fapi_msg(self, text: str) -> None:
        parsed = parse_book_ticker_ws(text)
        if parsed is not None:
            _, bbo = parsed
            with self._lock:
                self._perp_bbo = bbo

    def connect(self) -> None:
        self._snapshot_rest_bbos()
        if self.symbols:
            opt_params = [f"{s.lower()}@bookTicker" for s in self.symbols]

            def _sub_opt(ws: WsClient) -> None:
                ws.send_text(json.dumps({"method": "SUBSCRIBE", "params": opt_params, "id": 1}))

            self._eapi_ws = WsClient(self.eapi_ws_url, on_message=self._on_eapi_msg, on_open=_sub_opt)
            self._eapi_ws.start()

        perp_stream = f"{self.underlying.lower()}@bookTicker"

        def _sub_perp(ws: WsClient) -> None:
            ws.send_text(json.dumps({"method": "SUBSCRIBE", "params": [perp_stream], "id": 2}))

        self._fapi_ws = WsClient(self.fapi_ws_url, on_message=self._on_fapi_msg, on_open=_sub_perp)
        self._fapi_ws.start()

    def close(self) -> None:
        if self._eapi_ws:
            self._eapi_ws.stop()
        if self._fapi_ws:
            self._fapi_ws.stop()

    # ---- 行情读取 ----

    def option_bbo(self) -> dict[str, BBO]:
        with self._lock:
            return dict(self._opt_bbos)

    def underlying_bbo(self) -> BBO:
        with self._lock:
            return self._perp_bbo

    # ---- 期权下单与撤单（eapi） ----

    def place_post_only(self, instrument: str, side: str, qty: float, price: float) -> str:
        if self.dry_run:
            self._dry_seq += 1
            oid = f"binance-dry-{self._dry_seq}"
            self._order_symbol[oid] = instrument
            return oid
        spec = self.specs.get(instrument)
        tick = spec.tick if spec else 5.0
        step = spec.step if spec else 0.01
        params = build_eapi_order_params(instrument, side, qty, price, tick=tick, step=step)
        qs = sign_binance_query(params, self.api_secret)
        resp = self.pool.post_empty(
            f"{self.eapi_rest}/eapi/v1/order?{qs}", headers=self._auth_headers(), retries=1
        )
        oid = str(resp.get("orderId", ""))
        if oid:
            self._order_symbol[oid] = instrument
        return oid

    def cancel(self, exch_id: str) -> bool:
        if self.dry_run:
            self._order_symbol.pop(exch_id, None)
            return True
        sym = self._order_symbol.get(exch_id)
        if not sym:
            return False
        qs = sign_binance_query({"symbol": sym, "orderId": exch_id}, self.api_secret)
        self.pool.delete_json(f"{self.eapi_rest}/eapi/v1/order?{qs}", headers=self._auth_headers())
        self._order_symbol.pop(exch_id, None)
        return True

    def cancel_all(self) -> int:
        if self.dry_run:
            n = len(self._order_symbol)
            self._order_symbol.clear()
            return n
        qs = sign_binance_query({"underlying": self.underlying}, self.api_secret)
        self.pool.delete_json(
            f"{self.eapi_rest}/eapi/v1/allOpenOrdersByUnderlying?{qs}",
            headers=self._auth_headers(),
        )
        n = len(self._order_symbol)
        self._order_symbol.clear()
        return n

    # ---- 持仓与权益对账（eapi + fapi） ----

    def positions(self) -> dict[str, float]:
        if self.dry_run or not self.api_key:
            return {}
        qs = sign_binance_query({}, self.api_secret)
        resp = self.pool.get_json(f"{self.eapi_rest}/eapi/v1/position?{qs}", headers=self._auth_headers())
        return parse_eapi_positions(resp if isinstance(resp, list) else [])

    def option_equity(self) -> float:
        """仅返回 Binance eapi 期权账户 USDT 权益（供 CompositeVenue 避免双计 fapi 权益）。"""
        if self.dry_run or not self.api_key:
            return 0.0
        qs = sign_binance_query({}, self.api_secret)
        eapi_acc = self.pool.get_json(f"{self.eapi_rest}/eapi/v1/account?{qs}", headers=self._auth_headers())
        opt_eq = 0.0
        for asset in eapi_acc.get("asset", []):
            if asset.get("asset") == "USDT":
                opt_eq += float(asset.get("equity", 0.0))
        return opt_eq

    def equity(self) -> float:
        if self.dry_run or not self.api_key:
            return 0.0
        return self.option_equity() + self.hedge_equity()

    # ---- 永续对冲腿（fapi，实现 HedgeVenue） ----

    def hedge_futures(self, side: str, qty: float, price: float | None = None) -> str:
        if self.dry_run:
            self._dry_seq += 1
            return f"binance-perp-dry-{self._dry_seq}"
        params = build_fapi_order_params(
            self.underlying, side, qty, price=None, tick=self.perp_tick, step=self.perp_step
        )
        qs = sign_binance_query(params, self.api_secret)
        resp = self.pool.post_empty(
            f"{self.fapi_rest}/fapi/v1/order?{qs}", headers=self._auth_headers(), retries=1
        )
        return str(resp.get("orderId", ""))

    def futures_position(self) -> float:
        if self.dry_run or not self.api_key:
            return 0.0
        qs = sign_binance_query({"symbol": self.underlying}, self.api_secret)
        resp = self.pool.get_json(f"{self.fapi_rest}/fapi/v2/positionRisk?{qs}", headers=self._auth_headers())
        return parse_fapi_position(resp if isinstance(resp, list) else [], self.underlying)

    def hedge_equity(self) -> float:
        if self.dry_run or not self.api_key:
            return 0.0
        qs = sign_binance_query({}, self.api_secret)
        resp = self.pool.get_json(f"{self.fapi_rest}/fapi/v2/account?{qs}", headers=self._auth_headers())
        return float(resp.get("totalMarginBalance", 0.0))
