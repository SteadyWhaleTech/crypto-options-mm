import base64
import hashlib
import hmac
import json
import unittest
from pathlib import Path

from live.binance import (
    BinanceVenue,
    build_eapi_order_params,
    build_fapi_order_params,
    parse_book_ticker_ws,
    parse_eapi_exchange_info,
    parse_eapi_positions,
    parse_fapi_position,
    sign_binance_query,
)
from live.bitget import (
    BitgetFuturesVenue,
    build_bitget_headers,
    build_bitget_order_body,
    parse_bitget_equity,
    parse_bitget_positions,
    parse_bitget_ticker_ws,
    sign_bitget,
)
from live.config import build_specs, build_venue, load_config
from live.venue import BBO, CompositeVenue
from live.ws_client import encode_client_frame

ROOT = Path(__file__).resolve().parent.parent


class _MockHttpPool:
    """记录请求并返回预置响应的离线桩。"""

    def __init__(self, responses: list[object]):
        self.responses = list(responses)
        self.calls: list[tuple[str, str, dict | None, bytes | None]] = []

    def _next(self):
        return self.responses.pop(0) if self.responses else {}

    def get_json(self, url, headers=None, retries=4):
        self.calls.append(("GET", url, headers, None))
        return self._next()

    def post_empty(self, url, headers=None, retries=4):
        self.calls.append(("POST", url, headers, b""))
        return self._next()

    def delete_json(self, url, headers=None, retries=4):
        self.calls.append(("DELETE", url, headers, None))
        return self._next()

    def _request(self, method, url, headers=None, body=None, retries=4):
        self.calls.append((method, url, headers, body))
        return self._next()


class TestWsFrame(unittest.TestCase):
    def test_encode_client_frame_is_masked(self):
        payload = b'{"op":"ping"}'
        frame = encode_client_frame(payload, opcode=0x1)
        self.assertEqual(frame[0], 0x81)  # FIN + text
        self.assertEqual(frame[1] & 0x80, 0x80)  # client frames must be masked
        self.assertEqual(frame[1] & 0x7F, len(payload))
        mask = frame[2:6]
        unmasked = bytes(b ^ mask[i & 3] for i, b in enumerate(frame[6:]))
        self.assertEqual(unmasked, payload)


class TestBinanceProtocol(unittest.TestCase):
    def test_hmac_signature_matches_spec(self):
        qs = sign_binance_query(
            {"symbol": "BTC-260130-100000-C", "side": "BUY"},
            api_secret="sec123",
            timestamp_ms=1700000000000,
            recv_window=5000,
        )
        body, sig = qs.rsplit("&signature=", 1)
        expected = hmac.new(b"sec123", body.encode(), hashlib.sha256).hexdigest()
        self.assertEqual(sig, expected)
        self.assertIn("timestamp=1700000000000", body)

    def test_order_payloads_quantized_without_sci_notation(self):
        p = build_eapi_order_params("BTC-260130-100000-C", "BUY", 0.123, 2503.7, tick=5.0, step=0.01)
        self.assertEqual(p["price"], "2500")
        self.assertEqual(p["quantity"], "0.12")
        self.assertEqual(p["postOnly"], "true")

        fp = build_fapi_order_params("BTCUSDT", "SELL", 0.0549, step=0.001)
        self.assertEqual(fp["type"], "MARKET")
        self.assertEqual(fp["quantity"], "0.054")

    def test_parse_exchange_info_and_book_ticker_and_positions(self):
        now_ms = 1_700_000_000_000
        exp_ms = now_ms + 30 * 86400 * 1000
        info = {
            "optionSymbols": [
                {
                    "symbol": "BTC-260130-100000-C",
                    "underlying": "BTCUSDT",
                    "side": "CALL",
                    "strikePrice": "100000",
                    "expiryDate": exp_ms,
                    "unit": "1",
                    "filters": [
                        {"filterType": "PRICE_FILTER", "tickSize": "5"},
                        {"filterType": "LOT_SIZE", "stepSize": "0.01"},
                    ],
                },
                {"symbol": "ETH-260130-3000-C", "underlying": "ETHUSDT", "side": "CALL", "strikePrice": "3000"},
            ]
        }
        specs = parse_eapi_exchange_info(info, underlying="BTCUSDT", now_ms=now_ms)
        self.assertEqual(list(specs.keys()), ["BTC-260130-100000-C"])
        self.assertAlmostEqual(specs["BTC-260130-100000-C"].tau, 30 / 365, places=6)
        self.assertEqual(specs["BTC-260130-100000-C"].tick, 5.0)

        sym, bbo = parse_book_ticker_ws({
            "stream": "btc-260130-100000-c@bookTicker",
            "data": {"s": "BTC-260130-100000-C", "b": "2495.0", "a": "2505.0", "E": 1700000000123},
        })
        self.assertEqual(sym, "BTC-260130-100000-C")
        self.assertEqual(bbo.bid, 2495.0)
        self.assertEqual(bbo.ask, 2505.0)

        pos = parse_eapi_positions([
            {"symbol": "BTC-260130-100000-C", "side": "LONG", "quantity": "0.5"},
            {"symbol": "BTC-260130-100000-P", "side": "SHORT", "quantity": "0.3"},
        ])
        self.assertAlmostEqual(pos["BTC-260130-100000-C"], 0.5)
        self.assertAlmostEqual(pos["BTC-260130-100000-P"], -0.3)

        fpos = parse_fapi_position([{"symbol": "BTCUSDT", "positionAmt": "-0.45"}], "BTCUSDT")
        self.assertAlmostEqual(fpos, -0.45)

    def test_binance_venue_signed_rest_calls(self):
        pool = _MockHttpPool([
            {"orderId": 9001},
            {"status": "CANCELED"},
            {"orderId": 9002},
            [{"symbol": "BTCUSDT", "positionAmt": "-0.25"}],
        ])
        v = BinanceVenue(
            api_key="k", api_secret="s", underlying="BTCUSDT",
            testnet=True, dry_run=False, pool=pool,
        )
        oid = v.place_post_only("BTC-260130-100000-C", "BUY", 0.1, 2500.0)
        self.assertEqual(oid, "9001")
        self.assertTrue(v.cancel("9001"))
        hoid = v.hedge_futures("SELL", 0.25)
        self.assertEqual(hoid, "9002")
        self.assertAlmostEqual(v.futures_position(), -0.25)
        self.assertEqual(pool.calls[0][0], "POST")
        self.assertIn("/eapi/v1/order?", pool.calls[0][1])
        self.assertEqual(pool.calls[1][0], "DELETE")
        self.assertIn("/fapi/v1/order?", pool.calls[2][1])


class TestBitgetProtocol(unittest.TestCase):
    def test_bitget_base64_signature_and_demo_header(self):
        hdrs = build_bitget_headers(
            api_key="bg_k", api_secret="bg_s", passphrase="pw",
            method="POST", request_path="/api/v2/mix/order/place-order",
            body='{"a":1}', demo=True, timestamp_ms="1700000000000",
        )
        expected = base64.b64encode(
            hmac.new(b"bg_s", b'1700000000000POST/api/v2/mix/order/place-order{"a":1}', hashlib.sha256).digest()
        ).decode("ascii")
        self.assertEqual(hdrs["ACCESS-SIGN"], expected)
        self.assertEqual(hdrs["paptrading"], "1")
        self.assertEqual(hdrs["ACCESS-PASSPHRASE"], "pw")

    def test_bitget_order_ws_positions_equity(self):
        body = build_bitget_order_body("BTCUSDT", "SELL", 0.1234, step=0.001)
        self.assertEqual(body["orderType"], "market")
        self.assertEqual(body["side"], "sell")
        self.assertEqual(body["size"], "0.123")

        sym, bbo = parse_bitget_ticker_ws(json.dumps({
            "arg": {"instType": "USDT-FUTURES", "channel": "ticker", "instId": "BTCUSDT"},
            "data": [{"instId": "BTCUSDT", "bidPr": "99995.5", "askPr": "100000.5", "ts": "1700000000500"}],
        }))
        self.assertEqual(sym, "BTCUSDT")
        self.assertAlmostEqual(bbo.bid, 99995.5)
        self.assertAlmostEqual(bbo.ask, 100000.5)
        self.assertIsNone(parse_bitget_ticker_ws("pong"))

        pos = parse_bitget_positions({
            "data": [
                {"symbol": "BTCUSDT", "holdSide": "long", "total": "0.2"},
                {"symbol": "BTCUSDT", "holdSide": "short", "total": "0.7"},
            ]
        }, "BTCUSDT")
        self.assertAlmostEqual(pos, -0.5)

        eq = parse_bitget_equity({"data": [{"marginCoin": "USDT", "accountEquity": "12345.67"}]})
        self.assertAlmostEqual(eq, 12345.67)

    def test_bitget_venue_signed_rest_calls(self):
        pool = _MockHttpPool([
            {"code": "00000", "data": {"orderId": "bg-777"}},
            {"code": "00000", "data": [{"symbol": "BTCUSDT", "holdSide": "short", "total": "0.3"}]},
            {"code": "00000", "data": [{"marginCoin": "USDT", "accountEquity": "5000.0"}]},
        ])
        bg = BitgetFuturesVenue(
            api_key="k", api_secret="s", passphrase="p",
            symbol="BTCUSDT", demo=True, dry_run=False, pool=pool,
        )
        self.assertEqual(bg.hedge_futures("SELL", 0.3), "bg-777")
        self.assertAlmostEqual(bg.futures_position(), -0.3)
        self.assertAlmostEqual(bg.hedge_equity(), 5000.0)
        self.assertEqual(pool.calls[0][2]["paptrading"], "1")


class TestCompositeVenueAndConfig(unittest.TestCase):
    def test_binance_bitget_composite_config_and_routing(self):
        cfg = load_config(ROOT / "config" / "binance_bitget.paper.example.toml")
        specs = build_specs(cfg)
        venue = build_venue(cfg, specs, dry_run=True)
        self.assertIsInstance(venue, CompositeVenue)
        self.assertIsInstance(venue.option_venue, BinanceVenue)
        self.assertIsInstance(venue.hedge_venue, BitgetFuturesVenue)

        # 期权走 Binance，永续对冲走 Bitget
        opt_oid = venue.place_post_only("BTC-260130-100000-C", "BUY", 0.1, 2500.0)
        perp_oid = venue.hedge_futures("SELL", 0.1)
        self.assertTrue(opt_oid.startswith("binance-dry-"))
        self.assertTrue(perp_oid.startswith("bitget-perp-dry-"))

    def test_bitget_rejects_nonzero_code_and_composite_no_double_equity(self):
        err_pool = _MockHttpPool([{"code": "40019", "msg": "insufficient balance"}])
        bg = BitgetFuturesVenue(
            api_key="k", api_secret="s", passphrase="p",
            symbol="BTCUSDT", demo=True, dry_run=False, pool=err_pool,
        )
        with self.assertRaises(RuntimeError):
            bg.hedge_futures("SELL", 0.1)

        # CompositeVenue.equity() 只取 Binance 期权腿权益 + Bitget 对冲腿权益，不重复计 fapi
        bn_pool = _MockHttpPool([{"asset": [{"asset": "USDT", "equity": "3000.0"}]}])
        bg_pool = _MockHttpPool([{"code": "00000", "data": [{"marginCoin": "USDT", "accountEquity": "2000.0"}]}])
        comp = CompositeVenue(
            option_venue=BinanceVenue(api_key="k", api_secret="s", dry_run=False, pool=bn_pool),
            hedge_venue=BitgetFuturesVenue(
                api_key="k", api_secret="s", passphrase="p", dry_run=False, pool=bg_pool
            ),
        )
        self.assertAlmostEqual(comp.equity(), 5000.0)
        self.assertEqual(len(bn_pool.calls), 1)  # 未额外请求 fapi/v2/account

    def test_ws_read_frame_preserves_partial_bytes_across_timeout(self):
        import socket as _sock
        from live.ws_client import read_frame

        payload = b'{"e":"bookTicker","b":"250","a":"255"}'
        raw_frame = bytes([0x81, len(payload)]) + payload

        class _ChunkedSock:
            def __init__(self, chunks):
                self._chunks = list(chunks)

            def recv(self, _n):
                nxt = self._chunks.pop(0)
                if nxt is None:
                    raise _sock.timeout("timed out mid-frame")
                return nxt

        # 拆成两段并在中间注入 socket.timeout，验证持久缓冲不丢字节、不流错位
        s = _ChunkedSock([raw_frame[:5], None, raw_frame[5:]])
        buf = bytearray()
        with self.assertRaises(_sock.timeout):
            read_frame(s, buf)
        fin, opcode, got = read_frame(s, buf)
        self.assertTrue(fin)
        self.assertEqual(opcode, 0x1)
        self.assertEqual(got, payload)


if __name__ == "__main__":
    unittest.main()
