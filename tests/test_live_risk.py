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


if __name__ == "__main__":
    unittest.main()
