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
MAX_FRAME_BYTES = 16 * 1024 * 1024  # 16 MB 帧大小上限，防异常长度头 OOM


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


def _try_parse_frame(buf: bytearray) -> tuple[bool, int, bytes] | None:
    """若缓冲中已包含完整 RFC 6455 帧则解析并消费，否则返回 None 且保持缓冲不变。"""
    n = len(buf)
    if n < 2:
        return None
    b1, b2 = buf[0], buf[1]
    fin = bool(b1 & 0x80)
    opcode = b1 & 0x0F
    masked = bool(b2 & 0x80)
    length = b2 & 0x7F
    off = 2
    if length == 126:
        if n < 4:
            return None
        (length,) = struct.unpack("!H", buf[2:4])
        off = 4
    elif length == 127:
        if n < 10:
            return None
        (length,) = struct.unpack("!Q", buf[2:10])
        off = 10
    if length > MAX_FRAME_BYTES:
        raise ValueError(f"websocket frame too large: {length}")
    mask_len = 4 if masked else 0
    total = off + mask_len + length
    if n < total:
        return None
    mask = bytes(buf[off : off + mask_len]) if masked else b""
    payload = bytes(buf[off + mask_len : total])
    del buf[:total]
    if masked:
        payload = bytes(b ^ mask[i & 3] for i, b in enumerate(payload))
    return fin, opcode, payload


def read_frame(sock: socket.socket, rx_buf: bytearray | None = None) -> tuple[bool, int, bytes]:
    """读取单个 RFC 6455 帧，使用持久缓冲避免超时或握手附带首帧导致流错位。"""
    buf = rx_buf if rx_buf is not None else bytearray()
    while True:
        frame = _try_parse_frame(buf)
        if frame is not None:
            return frame
        chunk = sock.recv(65536)
        if not chunk:
            raise EOFError("websocket closed by peer")
        buf.extend(chunk)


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

    def _connect(self) -> tuple[socket.socket, bytearray]:
        parsed = urllib.parse.urlsplit(self.url)
        use_tls = parsed.scheme == "wss"
        host = parsed.hostname or ""
        default_port = 443 if use_tls else 80
        port = parsed.port or default_port
        host_hdr = host if port == default_port else f"{host}:{port}"
        path = parsed.path or "/"
        if parsed.query:
            path = f"{path}?{parsed.query}"

        raw_sock: socket.socket | None = None
        sock: socket.socket | None = None
        try:
            proxy = os.environ.get("HTTPS_PROXY") or os.environ.get("https_proxy")
            if proxy and use_tls:
                p_url = proxy.strip()
                if "://" not in p_url:
                    p_url = "http://" + p_url
                pp = urllib.parse.urlsplit(p_url)
                raw_sock = socket.create_connection(
                    (pp.hostname or "127.0.0.1", pp.port or 8080), timeout=self.timeout
                )
                auth_line = ""
                if pp.username is not None:
                    user = urllib.parse.unquote(pp.username)
                    pwd = urllib.parse.unquote(pp.password or "")
                    tok = base64.b64encode(f"{user}:{pwd}".encode("utf-8")).decode("ascii")
                    auth_line = f"Proxy-Authorization: Basic {tok}\r\n"
                connect_req = (
                    f"CONNECT {host}:{port} HTTP/1.1\r\n"
                    f"Host: {host}:{port}\r\n"
                    f"{auth_line}\r\n"
                )
                raw_sock.sendall(connect_req.encode("ascii"))
                pbuf = bytearray()
                while b"\r\n\r\n" not in pbuf:
                    chunk = raw_sock.recv(1024)
                    if not chunk:
                        raise EOFError("proxy closed during CONNECT")
                    pbuf.extend(chunk)
                    if len(pbuf) > 16384:
                        raise RuntimeError("proxy CONNECT response too large")
                first_line = pbuf.split(b"\r\n", 1)[0].decode("latin-1")
                if "200" not in first_line:
                    raise RuntimeError(f"proxy CONNECT rejected: {first_line}")
            else:
                raw_sock = socket.create_connection((host, port), timeout=self.timeout)
            sock = (
                self._ssl_ctx.wrap_socket(raw_sock, server_hostname=host) if use_tls else raw_sock
            )
            key = base64.b64encode(os.urandom(16)).decode("ascii")
            req = (
                f"GET {path} HTTP/1.1\r\n"
                f"Host: {host_hdr}\r\n"
                f"Upgrade: websocket\r\n"
                f"Connection: Upgrade\r\n"
                f"Sec-WebSocket-Key: {key}\r\n"
                f"Sec-WebSocket-Version: 13\r\n"
                f"User-Agent: options-mm/0.1\r\n\r\n"
            )
            sock.sendall(req.encode("ascii"))
            resp = bytearray()
            while b"\r\n\r\n" not in resp:
                chunk = sock.recv(4096)
                if not chunk:
                    raise EOFError("websocket handshake closed")
                resp.extend(chunk)
                if len(resp) > 65536:
                    raise RuntimeError("websocket handshake response too large")
            hdr_end = resp.index(b"\r\n\r\n")
            header_text = bytes(resp[:hdr_end]).decode("latin-1")
            leftover = bytearray(resp[hdr_end + 4 :])
            if "101" not in header_text.splitlines()[0]:
                raise RuntimeError(f"websocket upgrade rejected: {header_text.splitlines()[0]}")
            expected = base64.b64encode(
                hashlib.sha1((key + _GUID).encode("ascii")).digest()
            ).decode("ascii")
            if expected not in header_text:
                raise RuntimeError("websocket Sec-WebSocket-Accept mismatch")
            sock.settimeout(5.0)
            return sock, leftover
        except Exception:
            for s in (sock, raw_sock):
                if s is not None:
                    try:
                        s.close()
                    except Exception:
                        pass
            raise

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
        idle_limit = max(45.0, self.heartbeat_secs * 2.5 if self.heartbeat_secs > 0 else 45.0)
        while not self._stop.is_set():
            try:
                sock, rx_buf = self._connect()
                with self._send_lock:
                    self._sock = sock
                backoff = 0.5
                if self.on_open:
                    self.on_open(self)
                last_hb = time.monotonic()
                last_rx = last_hb
                fragments = bytearray()
                in_frag = False
                while not self._stop.is_set():
                    now = time.monotonic()
                    if now - last_rx > idle_limit:
                        # 静默超时主动断开重连，防止半开 TCP 僵尸连接
                        break
                    if self.heartbeat_secs > 0 and now - last_hb >= self.heartbeat_secs:
                        if self.heartbeat_text is not None:
                            self.send_text(self.heartbeat_text)
                        else:
                            self.send_ping()
                        last_hb = now
                    try:
                        fin, opcode, payload = read_frame(sock, rx_buf)
                    except socket.timeout:
                        continue
                    last_rx = time.monotonic()
                    if opcode == 0x8:  # close
                        break
                    if opcode == 0x9:  # ping
                        self.send_pong(payload)
                        continue
                    if opcode == 0xA:  # pong
                        continue
                    if opcode == 0x1:  # text start
                        fragments.clear()
                        fragments.extend(payload)
                        if fin:
                            in_frag = False
                            text = fragments.decode("utf-8", errors="replace")
                            fragments.clear()
                            self.on_message(text)
                        else:
                            in_frag = True
                    elif opcode == 0x0 and in_frag:  # continuation
                        if len(fragments) + len(payload) > MAX_FRAME_BYTES:
                            raise ValueError("fragmented websocket message too large")
                        fragments.extend(payload)
                        if fin:
                            in_frag = False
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
