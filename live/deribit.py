"""Deribit 适配器骨架（阶段二接真实网络，本次只提供认证/报文骨架与纯函数组装）。

接口文档：https://docs.deribit.com/
- 认证：POST /public/auth (client_credentials) 拿 bearer access_token，
  私有端点头 `Authorization: Bearer <token>`。
- 下单：POST /private/buy、/private/sell，limit + post_only=true。
- 撤单：/private/cancel、/private/cancel_all；对账：/private/get_order_state、
  /private/get_positions、/private/get_account_summary。

期权价格以 BTC 计，amount 为合约张数（1 张 = 1 BTC 名义）。
网络调用在阶段二补齐；本文件的报文组装与签名保持纯函数，可单测。
"""

from __future__ import annotations

import hashlib
import hmac
import time
from typing import Any

from .http_pool import KeepAliveHttpPool, shared_pool

TESTNET_REST = "https://test.deribit.com/api/v2"
MAINNET_REST = "https://www.deribit.com/api/v2"
TESTNET_WS = "wss://test.deribit.com/ws/api/v2"
MAINNET_WS = "wss://www.deribit.com/ws/api/v2"


def hmac_sha256_hex(secret: str, message: str) -> str:
    """HMAC-SHA256 十六进制摘要（预留高级签名，当前主链路用 bearer token）。"""
    return hmac.new(secret.encode("utf-8"), message.encode("utf-8"),
                    hashlib.sha256).hexdigest()


def build_limit_payload(
    instrument: str,
    side: str,
    amount: float,
    price: float,
    label: str = "options-mm",
    post_only: bool = True,
) -> dict[str, Any]:
    """组装 Deribit JSON-RPC 2.0 `/private/buy|sell` 的 post-only limit 参数（价格/数量由调用方贴 tick/step）。"""
    side_l = side.lower()
    if side_l not in ("buy", "sell"):
        raise ValueError(f"invalid Deribit side: {side!r} (expected 'buy' or 'sell')")
    return {
        "instrument_name": instrument,
        "side": side_l,
        "amount": amount,
        "price": price,
        "type": "limit",
        "post_only": post_only,
        "time_in_force": "good_til_cancelled",
        "label": label,
    }


def build_jsonrpc_request(method: str, params: dict[str, Any], req_id: int = 1) -> dict[str, Any]:
    """封装 Deribit v2 标准 JSON-RPC 2.0 请求信封。"""
    return {
        "jsonrpc": "2.0",
        "id": req_id,
        "method": method.lstrip("/"),
        "params": params,
    }


class DeribitAdapter:
    """Deribit REST 骨架。paper 模式不实例化；live 阶段补全网络方法。"""

    def __init__(self, currency: str = "BTC", testnet: bool = True,
                 pool: KeepAliveHttpPool | None = None):
        self.currency = currency
        self.base = TESTNET_REST if testnet else MAINNET_REST
        self.ws = TESTNET_WS if testnet else MAINNET_WS
        self.pool = pool or shared_pool()
        self._token: str | None = None
        self._token_expire: float = 0.0

    # ---- 认证（阶段二接网络） ----

    def authenticate(self, client_id: str, client_secret: str) -> None:
        """POST /public/auth 换取 bearer token。TODO: 阶段二实现。"""
        raise NotImplementedError("Deribit 网络接入在阶段二补齐")

    def _headers(self) -> dict[str, str]:
        if not self._token:
            raise RuntimeError("not authenticated; call authenticate() first")
        return {"Authorization": f"Bearer {self._token}"}

    # ---- 私有端点（骨架，阶段二实现） ----

    def buy(self, instrument: str, amount: float, price: float, label: str = "options-mm") -> dict:
        payload = build_limit_payload(instrument, "buy", amount, price, label)
        return self._post("/private/buy", payload)

    def sell(self, instrument: str, amount: float, price: float, label: str = "options-mm") -> dict:
        payload = build_limit_payload(instrument, "sell", amount, price, label)
        return self._post("/private/sell", payload)

    def cancel(self, order_id: str) -> dict:
        return self._post("/private/cancel", {"order_id": order_id})

    def cancel_all(self) -> dict:
        return self._post("/private/cancel_all", {})

    def get_positions(self, kind: str = "option") -> dict:
        return self._get("/private/get_positions",
                         {"currency": self.currency, "kind": kind})

    def get_account_summary(self) -> dict:
        return self._get("/private/get_account_summary",
                         {"currency": self.currency, "extended": "true"})

    # ---- 传输（阶段二实现） ----

    def _get(self, path: str, params: dict[str, Any]) -> dict:
        raise NotImplementedError("Deribit GET 网络接入在阶段二补齐")

    def _post(self, path: str, payload: dict[str, Any]) -> dict:
        raise NotImplementedError("Deribit POST 网络接入在阶段二补齐")

    @staticmethod
    def now_ms() -> int:
        return int(time.time() * 1000)
