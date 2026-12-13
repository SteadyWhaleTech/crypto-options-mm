# Crypto Options Market Making — Greeks-Based Cross-Market Hedging

A dependency-free Python research repo implementing the hedging ideas in:

> Dekker, Lennart, Daniel Dimitrov & Okke Labout (2026),
> ["Cross-Market Hedging in High Frequency: Lessons from the Greeks"](https://ssrn.com/abstract=7807302).
> Source article (Chinese): https://mp.weixin.qq.com/s/uyFY5StB8tXIjPMuCFQEaw

The paper reconstructs minute-level Euro STOXX 50 options + futures portfolios of
designated option market makers from EMIR data. Key findings reproduced here in
a crypto setting:

1. **Tight delta hedging in normal times**: option delta vs futures delta
   correlation -0.958; option delta alone explains >90% of futures positions
   (adj. R² = 0.917).
2. **Higher-order Greeks matter**: adding Vega, Gamma, Vomma and Vanna lifts
   adj. R² to 0.943 — market makers hedge *delta slippage* from spot/vol
   co-movement, not just Black-Scholes delta.
3. **Crisis hedge gap**: during the April 2025 tariff shock the futures hedge
   slope fell from -0.955 to -0.795; market makers retained positive net delta
   even without liquidity frictions. A mean-variance model with Gaussian +
   jump risk rationalises this as an expected-return-driven directional tilt.

## What's in the repo

| Module | Purpose |
| --- | --- |
| `pricing.py` | Black-76 price + Delta/Gamma/Vega/Theta/Rho/Vanna/Vomma, normal CDF/PDF from `math` only |
| `shadow.py` | Shadow delta framework: `Δ_shadow = Δ + Vega·β`, shadow gamma/vanna, drift-adjusted hedge delta |
| `hedge.py` | Mean-variance futures hedge with jump variance and expected-return tilt; no-trade band |
| `regress.py` | Dependency-free OLS; replicates the paper's level / first-difference / shock-interaction regressions |
| `marketmaker.py` | Two-sided quotes with inventory skew and Greeks risk loading |
| `sim.py` | Monte Carlo comparison of `delta_only`, `shadow`, `mv_full` under normal / stress regimes |

## Quickstart

```bash
python3 -m unittest discover -s tests -v     # 16 tests
python3 -m crypto_options_mm_cli report       # paper-style regression + simulation summary
```

```python
from crypto_options_mm.pricing import black76_greeks
from crypto_options_mm.shadow import SpotVolModel, shadow_delta
from crypto_options_mm.hedge import RiskModel, hedge_target

g = black76_greeks(forward=100_000, strike=100_000, tau=30/365, sigma=0.6)
m = SpotVolModel(spot_vol_beta=-2e-6, forward=100_000)   # vol falls when spot rallies
plan = hedge_target(g, m, RiskModel(futures_drift=0.3, jump_intensity=60,
                                    jump_sigma=0.006, futures_sigma=0.95))
print(plan.shadow_component, plan.tilt_component, plan.target_futures)
```

## Model notes

- **Sign convention**: books are short options sold to clients; `target_futures` is
  the signed futures position (positive = long) that hedges the book.
- **Shadow delta**: with `dσ = β dF + ε`, collecting the dF-linear terms of the
  second-order P&L expansion gives `Δ_shadow = Δ + Vega·β`. Vanna and Vomma
  adjust the residual convexity and cross-vol exposure (`shadow_gamma`,
  `shadow_vanna`) — this is the structural counterpart of the paper's
  higher-order Greek regression terms.
- **Tilt**: `tilt = shadow_hedge × μ_F / (λ σ_eff²)`, where `σ_eff²` includes
  Gaussian, jump (`λ_J(μ_J²+σ_J²)`) and basis variance. Positive drift leaves a
  positive net delta, matching the paper's crisis finding.
- **Crypto adaptation**: Black-76 on the futures forward; Deribit inverse
  options should be converted to linear USD notional first (`inverse_to_linear`).
  Funding/basis noise enters through `basis_sigma`.

## Limitations

Research harness, not a production trading system. No adverse-selection or
queue-position model in the quoting engine; the Monte Carlo uses simplified
jump-diffusion dynamics and a single option rather than a full surface. The
empirical regressions need real minute-level EMIR-style data to be validated —
the tests use synthetic data to verify the mechanics only. **Not investment advice.**

## License

MIT
