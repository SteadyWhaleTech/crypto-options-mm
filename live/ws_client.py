"""零外部依赖的最小 RFC 6455 WebSocket 客户端（纯 Python 标准库）。

支持 `wss://` / `ws://`、客户端掩码帧发送、分片重组、Ping/Pong 心跳与后台线程自动重连。
用于 Binance `eoptions`/`fstream` 与 Bitget `v2/ws/public` 行情流订阅。
"""

from __future__ import annotations

import base64
import hashlib
import os
import socket
import ssl
import struct
import threading
import time
import urllib.parse
from typing import Callable

_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"


def encode_client_frame(payload: bytes, opcode: int = 0x1) -> bytes:
    """编码 RFC 6455 客户端帧（必须加 4 字节随机掩码）。"""
    mask = os.urandom(4)
    length = len(payload)
    header = bytearray([0x80 | (opcode & 0x0F)])
    if length < 126:
        header.append(0x80 | length)
    elif length < 65536:
        header.append(0x80 | 126)
        header.extend(struct.pack("!H", length))
    else:
        header.append(0x80 | 127)
        header.extend(struct.pack("!Q", length))
    header.extend(mask)
    masked = bytes(b ^ mask[i & 3] for i, b in enumerate(payload))
    return bytes(header) + masked


def _recv_exact(sock: socket.socket, n: int) -> bytes:
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise EOFError("websocket closed by peer")
        buf.extend(chunk)
    return bytes(buf)


def read_frame(sock: socket.socket) -> tuple[bool, int, bytes]:
    """读取单个 RFC 6455 帧，返回 (fin, opcode, payload)。"""
    b1, b2 = _recv_exact(sock, 2)
    fin = bool(b1 & 0x80)
    opcode = b1 & 0x0F
    masked = bool(b2 & 0x80)
    length = b2 & 0x7F
    if length == 126:
        (length,) = struct.unpack("!H", _recv_exact(sock, 2))
    elif length == 127:
        (length,) = struct.unpack("!Q", _recv_exact(sock, 8))
    mask = _recv_exact(sock, 4) if masked else b""
    payload = _recv_exact(sock, length)
    if masked:
        payload = bytes(b ^ mask[i & 3] for i, b in enumerate(payload))
    return fin, opcode, payload


class WsClient:
    """后台线程维护的自动重连 WebSocket 客户端。"""

    def __init__(
        self,
        url: str,
        on_message: Callable[[str], None],
        on_open: Callable[["WsClient"], None] | None = None,
        heartbeat_secs: float = 20.0,
        heartbeat_text: str | None = None,
        timeout: float = 15.0,
    ):
        self.url = url
        self.on_message = on_message
        self.on_open = on_open
        self.heartbeat_secs = heartbeat_secs
        self.heartbeat_text = heartbeat_text
        self.timeout = timeout
        self._stop = threading.Event()
        self._send_lock = threading.Lock()
        self._sock: socket.socket | None = None
        self._thread: threading.Thread | None = None
        self._ssl_ctx = ssl.create_default_context()

    def start(self) -> None:
        if self._thread is not None and self._thread.is_alive():
            return
        self._stop.clear()
        self._thread = threading.Thread(target=self._run, daemon=True)
        self._thread.start()

    def stop(self) -> None:
        self._stop.set()
        self._close_sock()
        if self._thread is not None:
            self._thread.join(timeout=2.0)

    def send_text(self, text: str) -> None:
        frame = encode_client_frame(text.encode("utf-8"), opcode=0x1)
        with self._send_lock:
            if self._sock is not None:
                self._sock.sendall(frame)

    def send_pong(self, payload: bytes = b"") -> None:
        frame = encode_client_frame(payload, opcode=0xA)
        with self._send_lock:
            if self._sock is not None:
                self._sock.sendall(frame)

    def send_ping(self, payload: bytes = b"") -> None:
        frame = encode_client_frame(payload, opcode=0x9)
        with self._send_lock:
            if self._sock is not None:
                self._sock.sendall(frame)

    def _connect(self) -> socket.socket:
        parsed = urllib.parse.urlsplit(self.url)
        use_tls = parsed.scheme == "wss"
        host = parsed.hostname or ""
        port = parsed.port or (443 if use_tls else 80)
        path = parsed.path or "/"
        if parsed.query:
            path = f"{path}?{parsed.query}"

        proxy = os.environ.get("HTTPS_PROXY") or os.environ.get("https_proxy")
        if proxy and use_tls:
            pp = urllib.parse.urlsplit(proxy)
            raw_sock = socket.create_connection((pp.hostname or "127.0.0.1", pp.port or 8080), timeout=self.timeout)
            connect_req = f"CONNECT {host}:{port} HTTP/1.1\r\nHost: {host}:{port}\r\n\r\n"
            raw_sock.sendall(connect_req.encode("ascii"))
            pbuf = bytearray()
            while b"\r\n\r\n" not in pbuf:
                chunk = raw_sock.recv(1024)
                if not chunk:
                    raise EOFError("proxy closed during CONNECT")
                pbuf.extend(chunk)
            first_line = pbuf.split(b"\r\n", 1)[0].decode("latin-1")
            if "200" not in first_line:
                raise RuntimeError(f"proxy CONNECT rejected: {first_line}")
        else:
            raw_sock = socket.create_connection((host, port), timeout=self.timeout)
        sock: socket.socket = (
            self._ssl_ctx.wrap_socket(raw_sock, server_hostname=host) if use_tls else raw_sock
        )
        key = base64.b64encode(os.urandom(16)).decode("ascii")
        req = (
            f"GET {path} HTTP/1.1\r\n"
            f"Host: {host}\r\n"
            f"Upgrade: websocket\r\n"
            f"Connection: Upgrade\r\n"
            f"Sec-WebSocket-Key: {key}\r\n"
            f"Sec-WebSocket-Version: 13\r\n"
            f"User-Agent: options-mm/0.1\r\n\r\n"
        )
        sock.sendall(req.encode("ascii"))
        resp = bytearray()
        while b"\r\n\r\n" not in resp:
            chunk = sock.recv(1024)
            if not chunk:
                raise EOFError("websocket handshake closed")
            resp.extend(chunk)
        header_text = resp.split(b"\r\n\r\n", 1)[0].decode("latin-1")
        if "101" not in header_text.splitlines()[0]:
            raise RuntimeError(f"websocket upgrade rejected: {header_text.splitlines()[0]}")
        expected = base64.b64encode(hashlib.sha1((key + _GUID).encode("ascii")).digest()).decode("ascii")
        if expected not in header_text:
            raise RuntimeError("websocket Sec-WebSocket-Accept mismatch")
        sock.settimeout(5.0)
        return sock

    def _close_sock(self) -> None:
        with self._send_lock:
            s = self._sock
            self._sock = None
        if s is not None:
            try:
                s.close()
            except Exception:
                pass

    def _run(self) -> None:
        backoff = 0.5
        while not self._stop.is_set():
            try:
                sock = self._connect()
                with self._send_lock:
                    self._sock = sock
                backoff = 0.5
                if self.on_open:
                    self.on_open(self)
                last_hb = time.monotonic()
                fragments = bytearray()
                while not self._stop.is_set():
                    now = time.monotonic()
                    if self.heartbeat_secs > 0 and now - last_hb >= self.heartbeat_secs:
                        if self.heartbeat_text is not None:
                            self.send_text(self.heartbeat_text)
                        else:
                            self.send_ping()
                        last_hb = now
                    try:
                        fin, opcode, payload = read_frame(sock)
                    except socket.timeout:
                        continue
                    if opcode == 0x8:  # close
                        break
                    if opcode == 0x9:  # ping
                        self.send_pong(payload)
                        continue
                    if opcode == 0xA:  # pong
                        continue
                    if opcode in (0x1, 0x0):
                        fragments.extend(payload)
                        if fin:
                            text = fragments.decode("utf-8", errors="replace")
                            fragments.clear()
                            self.on_message(text)
            except Exception:
                pass
            finally:
                self._close_sock()
            if not self._stop.is_set():
                self._stop.wait(backoff)
                backoff = min(15.0, backoff * 2.0)
