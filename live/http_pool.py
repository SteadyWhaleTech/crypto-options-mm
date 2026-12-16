"""线程局部 keep-alive HTTPS 连接池。

移植自 crypto-midfreq/midfreq/hf15m_venues.py 的 KeepAliveHttpPool，
补一个 POST（Deribit 下单 / auth 走 POST）。保留 418/429 退避与重连。
本层只做传输，不含任何交易所报文逻辑。
"""

from __future__ import annotations

import base64
import email.utils
import http.client
import json
import os
import ssl
import threading
import time
import urllib.parse
from typing import Any


class HttpClientError(RuntimeError):
    """4xx 非限频客户端错误（不可盲目重试）。"""


def _normalize_proxy_url(proxy: str) -> urllib.parse.SplitResult:
    p = proxy.strip()
    if "://" not in p:
        p = "http://" + p
    return urllib.parse.urlsplit(p)


def _proxy_auth_headers(pp: urllib.parse.SplitResult) -> dict[str, str]:
    if pp.username is None:
        return {}
    user = urllib.parse.unquote(pp.username)
    pwd = urllib.parse.unquote(pp.password or "")
    token = base64.b64encode(f"{user}:{pwd}".encode("utf-8")).decode("ascii")
    return {"Proxy-Authorization": f"Basic {token}"}


def _parse_retry_after(header_val: str | None, default: float = 10.0) -> float:
    if not header_val:
        return default
    raw = header_val.strip()
    try:
        return max(0.5, float(raw))
    except ValueError:
        pass
    try:
        dt = email.utils.parsedate_to_datetime(raw)
        return max(0.5, dt.timestamp() - time.time())
    except Exception:
        return default


class KeepAliveHttpPool:
    """线程局部持久 HTTP/HTTPS keep-alive 池，带重试与连接丢弃。"""

    def __init__(self, timeout: float = 12.0, user_agent: str = "options-mm/0.1"):
        self.timeout = timeout
        self.user_agent = user_agent
        self._tls = threading.local()
        self._ssl_ctx = ssl.create_default_context()

    def _get_conn(self, scheme: str, host: str, port: int) -> http.client.HTTPConnection:
        conns: dict[tuple[str, str, int], http.client.HTTPConnection] = getattr(
            self._tls, "conns", None
        )
        if conns is None:
            conns = {}
            self._tls.conns = conns
        key = (scheme, host, port)
        conn = conns.get(key)
        if conn is None:
            if scheme == "http":
                proxy = os.environ.get("HTTP_PROXY") or os.environ.get("http_proxy")
                if proxy:
                    pp = _normalize_proxy_url(proxy)
                    conn = http.client.HTTPConnection(
                        pp.hostname or "127.0.0.1", pp.port or 8080, timeout=self.timeout
                    )
                    conn.set_tunnel(host, port, headers=_proxy_auth_headers(pp) or None)
                else:
                    conn = http.client.HTTPConnection(host, port, timeout=self.timeout)
            else:
                proxy = os.environ.get("HTTPS_PROXY") or os.environ.get("https_proxy")
                if proxy:
                    pp = _normalize_proxy_url(proxy)
                    conn = http.client.HTTPSConnection(
                        pp.hostname or "127.0.0.1", pp.port or 8080,
                        timeout=self.timeout, context=self._ssl_ctx,
                    )
                    conn.set_tunnel(host, port, headers=_proxy_auth_headers(pp) or None)
                else:
                    conn = http.client.HTTPSConnection(
                        host, port, timeout=self.timeout, context=self._ssl_ctx
                    )
            conns[key] = conn
        return conn

    def _drop_conn(self, scheme: str, host: str, port: int) -> None:
        conns: dict[tuple[str, str, int], http.client.HTTPConnection] | None = getattr(
            self._tls, "conns", None
        )
        if conns is None:
            return
        conn = conns.pop((scheme, host, port), None)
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
        scheme = (parsed.scheme or "https").lower()
        host = parsed.hostname or ""
        port = parsed.port or (80 if scheme == "http" else 443)
        base_path = parsed.path or "/"
        path = base_path + (f"?{parsed.query}" if parsed.query else "")
        base_headers = {
            "User-Agent": self.user_agent,
            "Accept": "application/json",
            "Connection": "keep-alive",
        }
        if headers:
            base_headers.update(headers)
        attempts = max(1, int(retries))
        for attempt in range(attempts):
            try:
                conn = self._get_conn(scheme, host, port)
                conn.request(method, path, body=body, headers=base_headers)
                resp = conn.getresponse()
                raw = resp.read()
                status = resp.status
            except Exception:
                self._drop_conn(scheme, host, port)
                if attempt == attempts - 1:
                    raise
                time.sleep(0.35 * (attempt + 1))
                continue

            if status in (418, 429):
                retry_after = _parse_retry_after(resp.getheader("Retry-After"), default=10.0)
                self._drop_conn(scheme, host, port)
                if attempt == attempts - 1:
                    raise RuntimeError(f"HTTP {status} from {host}{path}")
                time.sleep(min(65.0, max(retry_after, 3.0 * (attempt + 1))))
                continue
            if 400 <= status < 500:
                self._drop_conn(scheme, host, port)
                # 4xx 客户端错误不可重试（防止重复报单或持续触发风控）
                raise HttpClientError(f"HTTP {status} from {host}{path}: {raw[:200]!r}")
            if status >= 500:
                self._drop_conn(scheme, host, port)
                if attempt == attempts - 1:
                    raise RuntimeError(f"HTTP {status} from {host}{path}: {raw[:200]!r}")
                time.sleep(0.35 * (attempt + 1))
                continue
            return json.loads(raw.decode("utf-8"))
        raise RuntimeError(f"unreachable: {url}")

    def get_json(self, url: str, headers: dict[str, str] | None = None, retries: int = 4) -> Any:
        return self._request("GET", url, headers=headers, retries=retries)

    def delete_json(self, url: str, headers: dict[str, str] | None = None, retries: int = 2) -> Any:
        return self._request("DELETE", url, headers=headers, retries=retries)

    def post_empty(self, url: str, headers: dict[str, str] | None = None, retries: int = 1) -> Any:
        # POST 默认 retries=1（非幂等下单绝不盲目重试导致重复挂单/双重对冲）
        return self._request("POST", url, headers=headers, body=b"", retries=retries)

    def post_json(
        self,
        url: str,
        payload: dict[str, Any],
        headers: dict[str, str] | None = None,
        retries: int = 1,
    ) -> Any:
        body = json.dumps(payload).encode("utf-8")
        hdrs = {"Content-Type": "application/json"}
        if headers:
            hdrs.update(headers)
        return self._request("POST", url, headers=hdrs, body=body, retries=retries)


_SHARED_POOL = KeepAliveHttpPool()


def shared_pool() -> KeepAliveHttpPool:
    return _SHARED_POOL
