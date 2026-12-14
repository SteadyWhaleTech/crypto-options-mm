import unittest
from pathlib import Path

from live.config import build_risk_limits, build_settings, build_specs, load_config

ROOT = Path(__file__).resolve().parent.parent
EXAMPLE = ROOT / "config" / "deribit.paper.example.toml"


class TestConfigFactory(unittest.TestCase):
    def test_example_toml_loads_and_builds(self):
        cfg = load_config(EXAMPLE)
        self.assertEqual(cfg.mode, "paper")
        settings = build_settings(cfg)
        self.assertAlmostEqual(settings.hedge_band, 0.05)
        limits = build_risk_limits(cfg)
        self.assertEqual(limits.max_open_orders, 8)
        specs = build_specs(cfg)
        self.assertIn("BTC-30JAN26-100000-C", specs)
        self.assertEqual(specs["BTC-30JAN26-100000-C"].kind, "call")

    def test_live_fail_closed_without_confirm(self):
        cfg = load_config(EXAMPLE)
        cfg.mode = "live"
        with self.assertRaises(RuntimeError):
            cfg.require_live_ready()

    def test_live_requires_env(self):
        cfg = load_config(EXAMPLE)
        cfg.mode = "live"
        cfg.confirm_live = "I_UNDERSTAND"
        # 未设置环境变量时仍应拒绝
        with self.assertRaises(RuntimeError):
            cfg.require_live_ready()

    def test_binance_example_toml_loads_linear_multi_contract_chain(self):
        binance_cfg = load_config(ROOT / "config" / "binance.paper.example.toml")
        self.assertEqual(binance_cfg.venue, "binance")
        settings = build_settings(binance_cfg)
        self.assertEqual(settings.settlement, "linear")
        specs = build_specs(binance_cfg)
        self.assertEqual(len(specs), 4)
        self.assertIn("BTC-260130-100000-C", specs)
        self.assertEqual(specs["BTC-260130-100000-C"].contract_size, 1.0)


if __name__ == "__main__":
    unittest.main()
