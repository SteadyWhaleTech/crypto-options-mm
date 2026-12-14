"""线程局部 keep-alive HTTPS 连接池。

移植自 crypto-midfreq/midfreq/hf15m_venues.py 的 KeepAliveHttpPool，
补一个 POST（Deribit 下单 / auth 走 POST）。保留 418/429 退避与重连。
本层只做传输，不含任何交易所报文逻辑。
"""

from __future__ import annotations

import http.client
import json
import os
import ssl
import threading
import time
import urllib.parse
from typing import Any


class KeepAliveHttpPool:
    """线程局部持久 HTTPS keep-alive 池，带重试与连接丢弃。"""

    def __init__(self, timeout: float = 12.0, user_agent: str = "options-mm/0.1"):
        self.timeout = timeout
        self.user_agent = user_agent
        self._tls = threading.local()
        self._ssl_ctx = ssl.create_default_context()

    def _get_conn(self, host: str, port: int) -> http.client.HTTPSConnection:
        conns: dict[tuple[str, int], http.client.HTTPSConnection] = getattr(
            self._tls, "conns", None
        )
        if conns is None:
            conns = {}
            self._tls.conns = conns
        key = (host, port)
        conn = conns.get(key)
        if conn is None:
            proxy = os.environ.get("HTTPS_PROXY") or os.environ.get("https_proxy")
            if proxy:
                pp = urllib.parse.urlsplit(proxy)
                conn = http.client.HTTPSConnection(
                    pp.hostname or "127.0.0.1", pp.port or 8080,
                    timeout=self.timeout, context=self._ssl_ctx,
                )
                conn.set_tunnel(host, port)
            else:
                conn = http.client.HTTPSConnection(host, port, timeout=self.timeout, context=self._ssl_ctx)
            conns[key] = conn
        return conn

    def _drop_conn(self, host: str, port: int) -> None:
        conns: dict[tuple[str, int], http.client.HTTPSConnection] | None = getattr(
            self._tls, "conns", None
        )
        if conns is None:
            return
        conn = conns.pop((host, port), None)
        if conn is not None:
            try:
                conn.close()
            except Exception:
                pass

    def _request(
        self,
        method: str,
        url: str,
        headers: dict[str, str] | None = None,
        body: bytes | None = None,
        retries: int = 4,
    ) -> Any:
        parsed = urllib.parse.urlsplit(url)
        host = parsed.hostname or ""
        port = parsed.port or 443
        path = parsed.path + (f"?{parsed.query}" if parsed.query else "")
        base_headers = {
            "User-Agent": self.user_agent,
            "Accept": "application/json",
            "Connection": "keep-alive",
        }
        if headers:
            base_headers.update(headers)
        for attempt in range(retries):
            try:
                conn = self._get_conn(host, port)
                conn.request(method, path, body=body, headers=base_headers)
                resp = conn.getresponse()
                raw = resp.read()
                status = resp.status
                if status in (418, 429):
                    retry_after = float(resp.getheader("Retry-After", "10") or 10)
                    self._drop_conn(host, port)
                    if attempt == retries - 1:
                        raise RuntimeError(f"HTTP {status} from {host}{path}")
                    time.sleep(min(65.0, max(retry_after, 3.0 * (attempt + 1))))
                    continue
                if status >= 400:
                    self._drop_conn(host, port)
                    raise RuntimeError(f"HTTP {status} from {host}{path}: {raw[:200]!r}")
                return json.loads(raw.decode("utf-8"))
            except Exception:
                self._drop_conn(host, port)
                if attempt == retries - 1:
                    raise
                time.sleep(0.35 * (attempt + 1))
        raise RuntimeError(f"unreachable: {url}")

    def get_json(self, url: str, headers: dict[str, str] | None = None, retries: int = 4) -> Any:
        return self._request("GET", url, headers=headers, retries=retries)

    def delete_json(self, url: str, headers: dict[str, str] | None = None, retries: int = 4) -> Any:
        return self._request("DELETE", url, headers=headers, retries=retries)

    def post_empty(self, url: str, headers: dict[str, str] | None = None, retries: int = 4) -> Any:
        return self._request("POST", url, headers=headers, body=b"", retries=retries)

    def post_json(
        self,
        url: str,
        payload: dict[str, Any],
        headers: dict[str, str] | None = None,
        retries: int = 4,
    ) -> Any:
        body = json.dumps(payload).encode("utf-8")
        hdrs = {"Content-Type": "application/json"}
        if headers:
            hdrs.update(headers)
        return self._request("POST", url, headers=hdrs, body=body, retries=retries)


_SHARED_POOL = KeepAliveHttpPool()


def shared_pool() -> KeepAliveHttpPool:
    return _SHARED_POOL
