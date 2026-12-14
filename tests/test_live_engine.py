import tempfile
import unittest
from pathlib import Path

from live.engine import EngineSettings, InstrumentSpec, MmEngine
from live.journal import Journal
from live.risk import RiskLimits
from live.venue import BBO, PaperVenue


SPEC = InstrumentSpec(
    instrument="BTC-30JAN26-100000-C",
    strike=100_000.0, kind="call", tau=30 / 365, iv_fallback=0.6,
    lot=0.1, tick=0.0001, step=0.1,
)


def _make_engine(log_dir: str) -> MmEngine:
    venue = PaperVenue(equity_usd=10_000.0)
    venue.set_underlying(99_990.0, 100_010.0)
    journal = Journal(log_dir, run_name="test_paper")
    return MmEngine(
        venue=venue, specs={SPEC.instrument: SPEC},
        settings=EngineSettings(hedge_band=0.05, base_half_spread=0.0005),
        limits=RiskLimits(max_position=100.0, max_notional=100_000.0,
                          max_order_qty=10.0, max_open_orders=8),
        journal=journal,
    )


class TestEnginePaperLoop(unittest.TestCase):
    def test_steps_run_without_error_and_persist(self):
        with tempfile.TemporaryDirectory() as d:
            eng = _make_engine(d)
            f = 100_000.0
            for i in range(30):
                f *= 1 + (0.001 if i % 2 == 0 else -0.001)
                eng.venue.set_underlying(f * 0.9999, f * 1.0001)
                bbo = BBO(max(0.0, 2500.0 - i), 2500.0 + i, ts_ns=1_000_000_000 + i)
                eng.step({SPEC.instrument: bbo}, BBO(f * 0.9999, f * 1.0001,
                                                     ts_ns=1_000_000_000 + i))
            self.assertTrue(_finite(eng.futures_pos))
            state = eng.journal.restore_state()
            self.assertIsNotNone(state)
            self.assertIn("futures_pos", state)

    def test_halt_cancels_and_sets_flag(self):
        with tempfile.TemporaryDirectory() as d:
            eng = _make_engine(d)
            eng.risk.kill("test breaker")
            eng.step({SPEC.instrument: BBO(2500.0, 2510.0)},
                     BBO(99_990.0, 100_010.0))
            self.assertTrue(eng.halted)
            self.assertEqual(eng.halt_reason, "test breaker")

    def test_multi_contract_chain_aggregates_and_hedges_portfolio_delta(self):
        """整条链多合约同时挂双边报价，且永续对冲严格按聚合后的组合 Delta 执行。"""
        from crypto_options_mm.pricing import black76_greeks

        f = 100_000.0
        tau = 30 / 365
        specs = {
            "BTC-260130-100000-C": InstrumentSpec(
                instrument="BTC-260130-100000-C",
                strike=100_000.0, kind="call", tau=tau, iv_fallback=0.60,
                lot=0.1, tick=5.0, step=0.01,
            ),
            "BTC-260130-100000-P": InstrumentSpec(
                instrument="BTC-260130-100000-P",
                strike=100_000.0, kind="put", tau=tau, iv_fallback=0.60,
                lot=0.1, tick=5.0, step=0.01,
            ),
        }
        with tempfile.TemporaryDirectory() as d:
            venue = PaperVenue(equity_usd=50_000.0)
            venue.set_underlying(99_990.0, 100_010.0)
            eng = MmEngine(
                venue=venue, specs=specs,
                settings=EngineSettings(
                    settlement="linear", hedge_band=0.01,
                    base_half_spread=10.0, spot_vol_beta=0.0,
                ),
                limits=RiskLimits(
                    max_position=100.0, max_notional=1_000_000.0,
                    max_order_qty=10.0, max_open_orders=8,
                    max_orders_per_sec=20, max_price_deviation_bps=500.0,
                ),
                journal=Journal(d, run_name="chain_test"),
            )
            bbos = {}
            for name, sp in specs.items():
                g = black76_greeks(f, sp.strike, sp.tau, sp.iv_fallback, 0.0, sp.kind)
                bbos[name] = BBO(g.price - 10.0, g.price + 10.0, ts_ns=1_000_000_000)

            # 空仓时：4 笔活动单（2 合约 × 双边），且永续目标为 0
            eng.step(bbos, BBO(99_990.0, 100_010.0, ts_ns=1_000_000_000))
            self.assertEqual(eng.oms.open_count(), 4)
            self.assertAlmostEqual(eng.futures_pos, 0.0, places=6)

            # 注入合成远期仓位（+1 Call, -1 Put → 净 Delta ≈ +1.0）
            venue._positions["BTC-260130-100000-C"] = 1.0
            venue._positions["BTC-260130-100000-P"] = -1.0
            eng.step(bbos, BBO(99_990.0, 100_010.0, ts_ns=2_000_000_000))
            self.assertAlmostEqual(eng.portfolio.total.delta, 1.0, places=4)
            self.assertAlmostEqual(eng.futures_pos, -1.0, places=4)
            state = eng.journal.restore_state()
            self.assertIn("portfolio_greeks", state)
            self.assertAlmostEqual(state["portfolio_greeks"]["delta"], 1.0, places=4)


def _finite(x: float) -> bool:
    import math
    return math.isfinite(x)


if __name__ == "__main__":
    unittest.main()
