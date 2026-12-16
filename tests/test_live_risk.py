import unittest

from live.oms import Side
from live.risk import RiskGate, RiskLimits


class TestRiskGate(unittest.TestCase):
    def setUp(self):
        self.gate = RiskGate(RiskLimits(
            max_position=10.0, max_order_qty=2.0, max_notional=5000.0,
            max_orders_per_sec=3, max_price_deviation_bps=50.0,
            max_loss=50.0, max_open_orders=4,
        ))

    def test_allowed(self):
        reason = self.gate.check_place(Side.BUY, 100.0, 1.0, 0.0, 100.0, 0, now_ns=1_000_000_000)
        self.assertEqual(reason, "")

    def test_order_qty_cap(self):
        reason = self.gate.check_place(Side.BUY, 100.0, 5.0, 0.0, 100.0, 0, now_ns=1_000_000_000)
        self.assertEqual(reason, "order qty outside limit")

    def test_position_cap(self):
        reason = self.gate.check_place(Side.BUY, 100.0, 1.0, 9.5, 100.0, 0, now_ns=1_000_000_000)
        self.assertEqual(reason, "position cap")

    def test_price_deviation_cap(self):
        reason = self.gate.check_place(Side.BUY, 110.0, 1.0, 0.0, 100.0, 0, now_ns=1_000_000_000)
        self.assertEqual(reason, "price deviation cap")

    def test_rate_cap(self):
        t = 1_000_000_000
        for _ in range(3):
            self.gate.check_place(Side.BUY, 100.0, 0.1, 0.0, 100.0, 0, now_ns=t)
        reason = self.gate.check_place(Side.BUY, 100.0, 0.1, 0.0, 100.0, 0, now_ns=t)
        self.assertEqual(reason, "order rate cap")

    def test_equity_loss_kill(self):
        self.assertTrue(self.gate.on_equity(-60.0, now_ns=0))
        self.assertTrue(self.gate.killed)
        self.assertIn("loss", self.gate.kill_reason)

    def test_open_order_cap(self):
        reason = self.gate.check_place(Side.BUY, 100.0, 0.1, 0.0, 100.0, 4, now_ns=1_000_000_000)
        self.assertEqual(reason, "open order cap")

    def test_markout_cooldown_trip(self):
        gate = RiskGate(RiskLimits(
            markout_window_fills=10, markout_min_fills=5, markout_horizon_secs=0,
            markout_cooldown_bps=-0.8, markout_cooldown_secs=900, markout_max_trips=2,
        ))
        t0 = 1_000_000_000
        # 10 笔亏损成交（买在 100，中间价跌到 99 → -100bps）
        for i in range(10):
            gate.on_fill_markout(Side.BUY, 100.0, t0 + i)
        tripped = gate.on_mid_markout(99.0, t0 + 1_000_000_000)
        self.assertTrue(tripped)
        self.assertTrue(gate.in_cooldown(t0 + 2_000_000_000))
        self.assertAlmostEqual(gate.size_scale(t0 + 2_000_000_000), 0.5)
        # 冷却结束后自动恢复 1.0
        self.assertAlmostEqual(gate.size_scale(t0 + 1_000_000_000_000), 1.0)

    def test_options_markout_does_not_compare_option_vs_spot(self):
        gate = RiskGate(RiskLimits(
            markout_window_fills=10, markout_min_fills=2, markout_horizon_secs=1,
            markout_cooldown_bps=-20.0, markout_cooldown_secs=60, markout_max_trips=2,
        ))
        t0 = 1_000_000_000
        # $250 期权成交，BTC 现货 $46,400，delta=0.5；1.5s 后 BTC 涨 $10，期权涨到 $255（完全对冲）
        gate.on_fill_markout_contract("BTC-C", Side.BUY, 250.0, 46_400.0, 0.5, t0)
        gate.on_fill_markout_contract("BTC-C", Side.BUY, 250.0, 46_400.0, 0.5, t0 + 100)
        tripped = gate.on_options_markout(46_410.0, t0 + 2_000_000_000, lambda _s: 255.0)
        self.assertFalse(tripped)
        self.assertFalse(gate.killed)
        self.assertAlmostEqual(gate.last_markout_mean_bps, 0.0, places=4)


if __name__ == "__main__":
    unittest.main()
