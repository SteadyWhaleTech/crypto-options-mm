import math
import unittest

from crypto_options_mm.pricing import black76_greeks
from crypto_options_mm.shadow import SpotVolModel

from live.book import (
    GreeksBook,
    implied_vol,
    usd_to_venue_price,
    venue_price_to_usd,
)


class TestCurrencyConversion(unittest.TestCase):
    def test_linear_identity(self):
        self.assertEqual(venue_price_to_usd(2500.0, 100_000.0, "linear"), 2500.0)
        self.assertEqual(usd_to_venue_price(2500.0, 100_000.0, "linear"), 2500.0)

    def test_inverse_roundtrip(self):
        spot = 100_000.0
        px_btc = 0.025
        px_usd = venue_price_to_usd(px_btc, spot, "inverse")
        self.assertAlmostEqual(px_usd, 2500.0, places=8)
        back = usd_to_venue_price(px_usd, spot, "inverse")
        self.assertAlmostEqual(back, px_btc, places=12)

    def test_invalid_settlement_raises(self):
        with self.assertRaises(ValueError):
            venue_price_to_usd(100.0, 100_000.0, "quanto")  # type: ignore[arg-type]


class TestImpliedVol(unittest.TestCase):
    def test_recovers_sigma_across_moneyness_and_kind(self):
        f = 100_000.0
        tau = 30 / 365
        for kind in ("call", "put"):
            for strike in (85_000.0, 100_000.0, 115_000.0):
                for true_sigma in (0.25, 0.60, 1.35):
                    g = black76_greeks(f, strike, tau, true_sigma, r=0.0, kind=kind)
                    iv = implied_vol(g.price, f, strike, tau, r=0.0, kind=kind)
                    self.assertAlmostEqual(iv, true_sigma, places=6)

    def test_boundary_inputs(self):
        self.assertEqual(implied_vol(0.0, 100_000.0, 100_000.0, 0.1, 0.0, "call"), 0.01)
        self.assertEqual(implied_vol(1000.0, 100_000.0, 100_000.0, 0.0, 0.0, "call"), 0.01)


class TestGreeksBook(unittest.TestCase):
    def test_synthetic_forward_put_call_parity(self):
        """做多 1 张 ATM Call + 做空 1 张 ATM Put = 合成远期：Delta ≈ 1, Gamma ≈ 0, Vega ≈ 0。"""
        f = 100_000.0
        tau = 30 / 365
        sigma = 0.60
        book = GreeksBook(settlement="linear")
        c_px = black76_greeks(f, 100_000.0, tau, sigma, 0.0, "call").price
        p_px = black76_greeks(f, 100_000.0, tau, sigma, 0.0, "put").price
        book.update_contract("C", 100_000.0, "call", tau, f, mid_venue=c_px)
        book.update_contract("P", 100_000.0, "put", tau, f, mid_venue=p_px)

        port = book.aggregate({"C": 1.0, "P": -1.0})
        self.assertAlmostEqual(port.total.delta, 1.0, places=5)
        self.assertAlmostEqual(port.total.gamma, 0.0, places=9)
        self.assertAlmostEqual(port.total.vega, 0.0, places=4)
        self.assertAlmostEqual(port.total.vanna, 0.0, places=6)
        self.assertAlmostEqual(port.gross_contracts, 2.0)
        self.assertAlmostEqual(port.net_contracts, 0.0)

    def test_linear_vs_inverse_economic_equivalence(self):
        """同一经济期权，Binance linear (USD) 与 Deribit inverse (BTC) 聚合结果应完全一致。"""
        f = 100_000.0
        tau = 30 / 365
        sigma = 0.65
        usd_px = black76_greeks(f, 105_000.0, tau, sigma, 0.0, "call").price
        btc_px = usd_px / f

        book_lin = GreeksBook(settlement="linear")
        book_inv = GreeksBook(settlement="inverse")
        book_lin.update_contract("OPT", 105_000.0, "call", tau, f, mid_venue=usd_px, contract_size=0.5)
        book_inv.update_contract("OPT", 105_000.0, "call", tau, f, mid_venue=btc_px, contract_size=0.5)

        p_lin = book_lin.aggregate({"OPT": 2.0})
        p_inv = book_inv.aggregate({"OPT": 2.0})
        self.assertAlmostEqual(p_lin.total.delta, p_inv.total.delta, places=8)
        self.assertAlmostEqual(p_lin.total.gamma, p_inv.total.gamma, places=10)
        self.assertAlmostEqual(p_lin.total.vega, p_inv.total.vega, places=6)
        self.assertAlmostEqual(p_lin.option_mv_usd, p_inv.option_mv_usd, places=6)

        summary = p_lin.shadow_summary(SpotVolModel(spot_vol_beta=-2e-6, forward=f))
        self.assertLess(summary["shadow_delta"], summary["delta"])
        self.assertTrue(math.isfinite(summary["shadow_gamma"]))


if __name__ == "__main__":
    unittest.main()
