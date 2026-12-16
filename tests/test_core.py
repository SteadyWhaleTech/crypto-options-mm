import math
import unittest

from crypto_options_mm.pricing import black76_greeks, norm_cdf
from crypto_options_mm.shadow import SpotVolModel, shadow_delta, slippage_correction
from crypto_options_mm.hedge import RiskModel, hedge_target, hedge_band
from crypto_options_mm.regress import ols, fit_hedge_regression
from crypto_options_mm.marketmaker import QuoteEngine
from crypto_options_mm.sim import SimConfig, compare


class TestPricing(unittest.TestCase):
    def test_put_call_parity(self):
        c = black76_greeks(100_000, 95_000, 0.25, 0.6, 0.05, "call")
        p = black76_greeks(100_000, 95_000, 0.25, 0.6, 0.05, "put")
        d = math.exp(-0.05 * 0.25)
        self.assertAlmostEqual(c.price - p.price, (100_000 - 95_000) * d, places=4)

    def test_greeks_finite_difference(self):
        F, K, T, sig, r = 100_000.0, 100_000.0, 30 / 365, 0.6, 0.05
        g = black76_greeks(F, K, T, sig, r)
        hF, hv = 1.0, 1e-5
        num_delta = (black76_greeks(F + hF, K, T, sig, r).price
                     - black76_greeks(F - hF, K, T, sig, r).price) / (2 * hF)
        num_vega = (black76_greeks(F, K, T, sig + hv, r).price
                    - black76_greeks(F, K, T, sig - hv, r).price) / (2 * hv)
        self.assertAlmostEqual(g.delta, num_delta, delta=1e-6)
        self.assertAlmostEqual(g.vega, num_vega, delta=0.05)

    def test_vanna_vomma_finite_difference(self):
        F, K, T, sig, r = 100_000.0, 105_000.0, 0.1, 0.5, 0.0
        g = black76_greeks(F, K, T, sig, r)
        hF, hv = 1.0, 1e-5
        num_vanna = (
            black76_greeks(F, K, T, sig + hv, r).delta
            - black76_greeks(F, K, T, sig - hv, r).delta
        ) / (2 * hv)
        self.assertAlmostEqual(g.vanna, num_vanna, delta=1e-6)
        v_up = black76_greeks(F, K, T, sig + hv, r).vega
        v_dn = black76_greeks(F, K, T, sig - hv, r).vega
        self.assertAlmostEqual(g.vomma, (v_up - v_dn) / (2 * hv), delta=1e-2)

    def test_cdf(self):
        self.assertAlmostEqual(norm_cdf(0.0), 0.5, places=6)
        self.assertAlmostEqual(norm_cdf(1.96), 0.975, places=3)


class TestShadowDelta(unittest.TestCase):
    def setUp(self):
        self.g = black76_greeks(100_000, 100_000, 30 / 365, 0.6)

    def test_zero_beta_equals_plain_delta(self):
        m = SpotVolModel()
        self.assertAlmostEqual(shadow_delta(self.g, m), self.g.delta)
        self.assertAlmostEqual(slippage_correction(self.g, m), 0.0)

    def test_negative_beta_reduces_delta(self):
        m = SpotVolModel(spot_vol_beta=-2e-6)
        self.assertLess(shadow_delta(self.g, m), self.g.delta)
        self.assertAlmostEqual(slippage_correction(self.g, m),
                               self.g.vega * m.spot_vol_beta)


class TestHedge(unittest.TestCase):
    def setUp(self):
        self.g = black76_greeks(100_000, 100_000, 30 / 365, 0.6)
        self.m = SpotVolModel(spot_vol_beta=-1e-6)

    def test_zero_drift_is_pure_greek_hedge(self):
        plan = hedge_target(self.g, self.m, RiskModel())
        self.assertAlmostEqual(plan.tilt_component, 0.0)
        self.assertAlmostEqual(plan.target_futures, plan.shadow_component)

    def test_jump_risk_reduces_tilt(self):
        calm = hedge_target(self.g, self.m, RiskModel(futures_drift=0.3))
        storm = hedge_target(self.g, self.m, RiskModel(
            futures_drift=0.3, jump_intensity=100.0, jump_sigma=0.02, futures_sigma=0.95))
        self.assertLess(abs(storm.tilt_component), abs(calm.tilt_component))

    def test_band(self):
        plan = hedge_target(self.g, self.m, RiskModel())
        banded = hedge_band(plan, plan.target_futures + 0.001, band=0.01)
        self.assertAlmostEqual(banded.trade, 0.0)


class TestRegression(unittest.TestCase):
    def test_ols_recovers_coefficients(self):
        X = [[1.0], [2.0], [3.0], [4.0], [5.0]]
        y = [2 * x[0] + 3 + 0.0 for x in X]
        r = ols(y, X)
        self.assertAlmostEqual(r.coef[0], 3.0, places=8)
        self.assertAlmostEqual(r.coef[1], 2.0, places=8)
        self.assertAlmostEqual(r.r2, 1.0, places=8)

    def test_hedge_regression_delta_slope_negative(self):
        n = 200
        option = [math.sin(i / 7) for i in range(n)]
        futures = [-0.95 * x + 0.01 * math.cos(i) for i, x in enumerate(option)]
        r = fit_hedge_regression(futures, option)
        self.assertLess(r.coef[1], -0.8)
        self.assertGreater(r.r2, 0.9)

    def test_higher_order_improves_fit(self):
        n = 500
        rng = 12345
        delta, vega, gamma, vomma, vanna = [], [], [], [], []
        futures = []
        for i in range(n):
            rng = (rng * 1103515245 + 12345) % (2**31)
            x = math.sin(i / 11)
            delta.append(x)
            vega.append(math.cos(i / 13))
            gamma.append(math.sin(i / 5))
            vomma.append(math.cos(i / 17))
            vanna.append(math.sin(i / 23))
            futures.append(-0.9 * x + 0.2 * math.cos(i / 13) + 0.05 * math.sin(i / 5)
                           + 0.001 * math.cos(i / 17))
        simple = fit_hedge_regression(futures, delta)
        full = fit_hedge_regression(futures, delta, vega, gamma, vomma, vanna)
        self.assertGreater(full.adj_r2, simple.adj_r2)
        self.assertEqual(len(full.coef), 6)


class TestQuote(unittest.TestCase):
    def test_inventory_skew(self):
        g = black76_greeks(100_000, 100_000, 0.1, 0.6)
        eng = QuoteEngine(base_half_spread=2.0, inventory_skew=0.5)
        flat = eng.quote(g, 0.0, SpotVolModel())
        long = eng.quote(g, 10.0, SpotVolModel())
        self.assertAlmostEqual(flat.skew, 0.0)
        self.assertAlmostEqual(long.skew, -5.0)
        self.assertLess(long.bid, flat.bid)
        self.assertLess(long.ask, flat.ask)

    def test_inventory_cap(self):
        g = black76_greeks(100_000, 100_000, 0.1, 0.6)
        eng = QuoteEngine(max_inventory=5.0)
        ql = eng.quote(g, 5.0, SpotVolModel())
        self.assertEqual(ql.bid_size, 0.0)
        self.assertGreater(ql.ask_size, 0.0)
        qs = eng.quote(g, -5.0, SpotVolModel())
        self.assertEqual(qs.ask_size, 0.0)
        self.assertGreater(qs.bid_size, 0.0)

    def test_hedge_tilt_sign_and_zero_variance(self):
        g = black76_greeks(100_000, 100_000, 30 / 365, 0.6)
        m = SpotVolModel(spot_vol_beta=0.0, forward=100_000.0)
        plan = hedge_target(g, m, RiskModel(futures_drift=0.3, futures_sigma=0.6))
        self.assertLess(plan.shadow_component, 0.0)
        self.assertGreater(plan.tilt_component, 0.0)
        self.assertGreater(plan.net_delta_after, 0.0)
        plan0 = hedge_target(g, m, RiskModel(futures_drift=0.3, futures_sigma=0.0))
        self.assertTrue(math.isfinite(plan0.target_futures))
        self.assertEqual(plan0.tilt_component, 0.0)

    def test_expected_residual_vol_includes_jumps(self):
        m = SpotVolModel(
            spot_drift=0.0,
            vol_drift=0.1,
            spot_vol_beta=-2e-6,
            forward=100_000.0,
            dt=1.0,
            jump_intensity=10.0,
            jump_mean_frac=-0.01,
        )
        self.assertAlmostEqual(
            m.expected_residual_vol(),
            0.1 - (-2e-6) * m.expected_df(),
            places=12,
        )

    def test_regression_first_diff_shock_and_scaling(self):
        n = 120
        opt_delta = [0.5 * math.sin(i / 6.0) for i in range(n)]
        shock = [1.0 if i >= 60 else 0.0 for i in range(n)]
        # Regime 0 slope = -1.0, Regime 1 slope = -0.8 on first differences
        fut_delta = [0.0]
        for i in range(1, n):
            slope = -0.8 if shock[i] > 0.5 else -1.0
            fut_delta.append(fut_delta[-1] + slope * (opt_delta[i] - opt_delta[i - 1]))
        r = fit_hedge_regression(fut_delta, opt_delta, shock=shock, first_difference=True)
        self.assertAlmostEqual(r.coef[1], -1.0, places=6)
        self.assertAlmostEqual(r.coef[3], 0.2, places=6)

        # Ill-scaled regressors (1e-5 vs 1e4) must solve without false singularity
        X = [[1e-5 * math.sin(i), 1e4 * math.cos(i)] for i in range(1, 50)]
        y = [3.0 + 1e5 * row[0] - 2e-4 * row[1] for row in X]
        rs = ols(y, X)
        self.assertAlmostEqual(rs.coef[1], 1e5, places=3)
        self.assertAlmostEqual(rs.coef[2], -2e-4, places=7)


class TestSimulation(unittest.TestCase):
    def test_reproducible(self):
        cfg = SimConfig(steps=100)
        a = compare(cfg)
        b = compare(cfg)
        for ra, rb in zip(a, b):
            self.assertAlmostEqual(ra.total_pnl, rb.total_pnl)

    def test_shadow_reduces_hedge_error_under_stress(self):
        cfg = SimConfig(steps=600, stress=True)
        results = {r.policy: r for r in compare(cfg)}
        self.assertLess(results["shadow"].mean_abs_hedge_error,
                        results["delta_only"].mean_abs_hedge_error)
        # delta_only 净 Delta 应接近 0（非 2*delta）
        mean_abs_nd = sum(abs(x) for x in results["delta_only"].net_delta) / len(results["delta_only"].net_delta)
        self.assertLess(mean_abs_nd, 0.05)


if __name__ == "__main__":
    unittest.main()
