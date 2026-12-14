import unittest

from live.quantize import (
    format_fixed_decimal,
    format_price,
    format_qty,
    round_step_down,
    round_tick,
)


class TestQuantize(unittest.TestCase):
    def test_buy_floors_sell_ceils_tick(self):
        self.assertEqual(round_tick(100.00004, 0.0001, "BUY"), 100.0)
        self.assertEqual(round_tick(100.00004, 0.0001, "SELL"), 100.0001)

    def test_step_down(self):
        self.assertEqual(round_step_down(1.234, 0.1), 1.2)
        self.assertEqual(round_step_down(0.04, 0.1), 0.0)

    def test_no_scientific_notation(self):
        s = format_price(0.00001234, 0.00001, "BUY")
        self.assertNotIn("e", s.lower())
        self.assertEqual(s, "0.00001")
        q = format_qty(1.234, 0.1)
        self.assertNotIn("e", q.lower())
        self.assertEqual(q, "1.2")

    def test_format_fixed_zero(self):
        self.assertEqual(format_fixed_decimal(__import__("decimal").Decimal("0")), "0")


if __name__ == "__main__":
    unittest.main()
