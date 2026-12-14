# 加密货币期权做市——基于希腊字母（Greeks）的跨市场对冲

这是一个零依赖的 Python 研究仓库，复现并实现了以下文献中的对冲思路：

> Dekker, Lennart, Daniel Dimitrov & Okke Labout (2026),
> ["Cross-Market Hedging in High Frequency: Lessons from the Greeks"](https://ssrn.com/abstract=7807302).
> 中文原文：https://mp.weixin.qq.com/s/uyFY5StB8tXIjPMuCFQEaw

该论文基于 EMIR 数据重构了指定期权做市商在分钟级别的欧元 STOXX 50 期权 + 期货组合。
本仓库在加密货币场景下复现了论文的核心结论：

1. **正常时期的紧密 Delta 对冲**：期权 Delta 与期货 Delta 的相关系数为 -0.958；仅凭期权 Delta 即可解释 90% 以上的期货持仓（调整后 R² = 0.917）。
2. **高阶希腊字母同样重要**：加入 Vega、Gamma、Vomma（二阶波动率敏感度）与 Vanna（Delta-Vega 交叉敏感度）后，调整后 R² 提升至 0.943——做市商对冲的是由现货/波动率联动带来的 *Delta 滑移*，而不仅仅是 Black-Scholes 意义上的 Delta。
3. **危机中的对冲缺口**：在 2025 年 4 月关税冲击期间，期货对冲斜率从 -0.955 下降到 -0.795；即使不存在流动性摩擦，做市商仍保留了正的净 Delta。一个包含高斯风险与跳跃风险的均值-方差模型，可以将其解释为由预期收益驱动的方向性倾斜（tilt）。

## 仓库结构

| 模块 | 用途 |
| --- | --- |
| `pricing.py` | Black-76 定价 + Delta/Gamma/Vega/Theta/Rho/Vanna/Vomma；仅用 `math` 库实现正态分布 CDF/PDF |
| `shadow.py` | 影子 Delta 框架：`Δ_shadow = Δ + Vega·β`，以及影子 Gamma/Vanna、经漂移修正的对冲 Delta |
| `hedge.py` | 含跳跃方差与预期收益倾斜的均值-方差期货对冲；含不交易区间（no-trade band） |
| `regress.py` | 零依赖 OLS；复现论文的水平值 / 一阶差分 / 冲击交互回归 |
| `marketmaker.py` | 双边报价引擎，含库存偏移（inventory skew）与希腊字母风险加价 |
| `sim.py` | 蒙特卡洛对比 `delta_only`、`shadow`、`mv_full` 三种策略在正常 / 压力情景下的表现 |

## 快速开始

```bash
python3 -m unittest discover -s tests -v     # 16 个测试
python3 -m crypto_options_mm_cli report       # 论文式回归 + 仿真汇总
```

```python
from crypto_options_mm.pricing import black76_greeks
from crypto_options_mm.shadow import SpotVolModel, shadow_delta
from crypto_options_mm.hedge import RiskModel, hedge_target

g = black76_greeks(forward=100_000, strike=100_000, tau=30/365, sigma=0.6)
m = SpotVolModel(spot_vol_beta=-2e-6, forward=100_000)   # 现货上涨时波动率下降
plan = hedge_target(g, m, RiskModel(futures_drift=0.3, jump_intensity=60,
                                    jump_sigma=0.006, futures_sigma=0.95))
print(plan.shadow_component, plan.tilt_component, plan.target_futures)
```

## 实盘层（`live/`，paper 先行）

研究层之上的实盘执行闭环，复用 `cex_marketmaking`（C++ 风控/OMS 口径）与
`crypto-midfreq`（Python 量化、HTTP 池、持久化模式）的资产，详见 `live/README.md`
与 `docs/live_reuse_map.md`。

```bash
python3 -m live paper --steps 500 --config config/deribit.paper.example.toml
```

当前为 Python MVP：合成链纸面闭环（报价 → 风控 → OMS → 成交 → 期货对冲 → 记账/恢复），
Deribit 真实 REST/WS 接入放在阶段二；`--live` 有 fail-closed 门控，未配密钥与确认前不会下单。

## 模型说明

- **符号约定**：账簿为卖出给客户的期权空头；`target_futures` 是用于对冲账簿的带符号期货持仓（正 = 做多）。
- **影子 Delta**：令 `dσ = β dF + ε`，对期权二阶 P&L 展开式中所有 dF 的线性项合并，即得 `Δ_shadow = Δ + Vega·β`。Vanna 与 Vomma 进一步修正剩余凸性与交叉波动率敞口（`shadow_gamma`、`shadow_vanna`）——这正是论文高阶希腊字母回归项的结构化对应物。
- **倾斜（Tilt）**：`tilt = shadow_hedge × μ_F / (λ σ_eff²)`，其中 `σ_eff²` 包含高斯部分、跳跃部分（`λ_J(μ_J²+σ_J²)`）与基差方差。正的漂移会留下正的净 Delta，与论文的危机发现一致。
- **加密货币适配**：在期货远期价格上使用 Black-76；Deribit 式反向（inverse）期权应先用 `inverse_to_linear` 换算为线性 USD 名义本金。资金费率 / 基差噪声通过 `basis_sigma` 输入。

## 局限性

这是研究框架，不是生产交易系统。报价引擎中没有逆向选择（adverse-selection）或队列位置模型；蒙特卡洛采用简化的跳跃-扩散动态，且只使用单个期权而非完整波动率曲面。实证回归需要真实的分钟级 EMIR 风格数据才能验证——测试仅使用合成数据验证机制正确性。**不构成投资建议。**

## 许可证

MIT
