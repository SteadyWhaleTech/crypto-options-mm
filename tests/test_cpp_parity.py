import json
import subprocess
import unittest
from pathlib import Path

from crypto_options_mm.hedge import RiskModel, hedge_target
from crypto_options_mm.pricing import black76_greeks
from crypto_options_mm.shadow import SpotVolModel, shadow_delta
from live.book import implied_vol

ROOT = Path(__file__).resolve().parent.parent
CPP_TEST_BIN = ROOT / "cpp" / "build" / "options_core_test"


@unittest.skipUnless(CPP_TEST_BIN.exists(), "C++ binary not built yet")
class TestCppPythonParity(unittest.TestCase):
    def test_black76_iv_shadow_and_hedge_match_python(self):
        out = subprocess.check_output([str(CPP_TEST_BIN), "--parity-dump"], text=True)
        cpp = json.loads(out)

        f, k, tau, sigma = 100_000.0, 105_000.0, 30.0 / 365.0, 0.65
        g = black76_greeks(f, k, tau, sigma, 0.0, "call")
        iv = implied_vol(g.price, f, k, tau, 0.0, "call")
        sm = SpotVolModel(forward=f, spot_vol_beta=-2e-6)
        rm = RiskModel(risk_aversion=1.0, futures_sigma=0.6, futures_drift=0.1)
        hp = hedge_target(g, sm, rm)

        self.assertAlmostEqual(cpp["price"], g.price, places=8)
        self.assertAlmostEqual(cpp["delta"], g.delta, places=10)
        self.assertAlmostEqual(cpp["gamma"], g.gamma, places=12)
        self.assertAlmostEqual(cpp["vega"], g.vega, places=7)
        self.assertAlmostEqual(cpp["vanna"], g.vanna, places=10)
        self.assertAlmostEqual(cpp["vomma"], g.vomma, places=6)
        self.assertAlmostEqual(cpp["iv"], iv, places=8)
        self.assertAlmostEqual(cpp["shadow_delta"], shadow_delta(g, sm), places=10)
        self.assertAlmostEqual(cpp["target_futures"], hp.target_futures, places=10)


if __name__ == "__main__":
    unittest.main()
