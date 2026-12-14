import unittest

from live.oms import Oms, OrderState, Side


class TestOms(unittest.TestCase):
    def setUp(self):
        self.oms = Oms(fee_bps=1.0)

    def test_one_quote_per_side(self):
        cid_b = self.oms.alloc_id()
        self.assertTrue(self.oms.insert_pending(Side.BUY, 100.0, 1.0, cid_b, "ex-b"))
        # 同侧第二笔被拒
        cid_b2 = self.oms.alloc_id()
        self.assertFalse(self.oms.insert_pending(Side.BUY, 100.0, 1.0, cid_b2))
        cid_a = self.oms.alloc_id()
        self.assertTrue(self.oms.insert_pending(Side.SELL, 102.0, 1.0, cid_a, "ex-a"))
        self.assertEqual(self.oms.open_count(), 2)

    def test_cumulative_fill_dedup(self):
        cid = self.oms.alloc_id()
        self.oms.insert_pending(Side.BUY, 100.0, 1.0, cid, "ex-1")
        self.oms.mark_live(cid)
        # 第一次推送 0.4 累计
        d1 = self.oms.apply_fill(cid, 100.0, 0.4)
        self.assertEqual(d1, 0.4)
        # 重复推送同一累计量，不重复入账
        d2 = self.oms.apply_fill(cid, 100.0, 0.4)
        self.assertEqual(d2, 0.0)
        # 再推到满量 1.0，只补 0.6
        d3 = self.oms.apply_fill(cid, 100.0, 1.0)
        self.assertEqual(d3, 0.6)
        self.assertEqual(self.oms.position, 1.0)
        order = self.oms._find(cid)
        self.assertEqual(order.state, OrderState.DONE)

    def test_cash_sign_on_sell(self):
        cid = self.oms.alloc_id()
        self.oms.insert_pending(Side.SELL, 100.0, 1.0, cid, "ex-s")
        self.oms.mark_live(cid)
        self.oms.apply_fill(cid, 100.0, 1.0)
        self.assertEqual(self.oms.position, -1.0)
        self.assertGreater(self.oms.cash, 0.0)

    def test_restore_live_baseline_does_not_move_position(self):
        self.assertTrue(self.oms.restore_live(7, Side.BUY, 100.0, 1.0, filled=0.3, exch_id="r"))
        self.assertEqual(self.oms.position, 0.0)  # 历史 filled 不动仓位
        self.assertEqual(self.oms.open_count(), 1)

    def test_cancel_all(self):
        for side in (Side.BUY, Side.SELL):
            cid = self.oms.alloc_id()
            self.oms.insert_pending(side, 100.0, 1.0, cid)
        cancelled = self.oms.cancel_all()
        self.assertEqual(len(cancelled), 2)
        for o in self.oms.orders:
            self.assertEqual(o.state, OrderState.PENDING_CANCEL)

    def test_multi_instrument_independent_working_orders_and_usd_cash(self):
        c1 = self.oms.alloc_id()
        c2 = self.oms.alloc_id()
        self.assertTrue(self.oms.insert_pending(Side.BUY, 0.025, 1.0, c1, "e1", instrument="OPT-A"))
        self.assertTrue(self.oms.insert_pending(Side.BUY, 0.030, 1.0, c2, "e2", instrument="OPT-B"))
        self.assertEqual(self.oms.working(Side.BUY, "OPT-A").client_id, c1)
        self.assertEqual(self.oms.working(Side.BUY, "OPT-B").client_id, c2)
        self.assertEqual(self.oms.open_count(), 2)
        # 按 USD 换算价入账（反向期权 0.025 BTC * 100000 = 2500 USD）
        self.oms.mark_live(c1)
        self.oms.apply_fill(c1, 0.025, 1.0, price_usd=2500.0, contract_size=1.0)
        self.assertAlmostEqual(self.oms.cash, -2500.0, places=6)
        self.assertAlmostEqual(self.oms.positions["OPT-A"], 1.0, places=6)


if __name__ == "__main__":
    unittest.main()
