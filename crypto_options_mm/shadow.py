"""影子 Delta（Shadow Delta）/ Delta 滑移框架。

核心思想（论文“高阶希腊字母”一节）：单纯的 Black-Scholes Delta 对冲忽略了
隐含波动率会随现货联动。将波动率动态写为

    dsigma = beta * dF + eps,    E[eps] = mu_eps * dt

其中 ``beta = dsigma/dF``（每单位远期价格对应的小数波动率变化）。将其代入期权的
二阶 P&L 展开式

    dV = Delta dF + 0.5 Gamma dF^2 + Vega dsigma
         + Vanna dF dsigma + 0.5 Vomma dsigma^2 + Theta dt

并合并所有 dF 的线性项，即得到 *影子*（有效）Delta：

    Delta_shadow = Delta + Vega * beta

以及相应修正后的凸性 / 交叉项：

    Gamma_shadow = Gamma + 2 Vanna beta + Vomma beta^2
    Vanna_shadow = Vanna + Vomma beta

因此，当 beta != 0 时，只对冲 Black-Scholes Delta 的做市商会留下系统性的滑移敞口。
论文的实证发现是：指定期权做市商会针对 Gamma 与波动率相关敞口调整期货持仓
（在仅含 Delta 的回归中加入 Vega/Gamma/Vomma/Vanna 后，调整后 R² 从 0.917 升至 0.943）。

本模块实现该修正的结构化版本。它是用于风险管理的风格化近似，而非定价模型。
"""

from __future__ import annotations

from dataclasses import dataclass

from .pricing import Greeks


@dataclass(frozen=True)
class SpotVolModel:
    """对冲期内局部的现货 / 波动率联动假设。

    spot_drift      远期的年化预期收益率（小数）
    vol_drift       隐含波动率的年化预期变化（小数波动率 / 年）
    spot_vol_beta   d(sigma)/dF：每 1 单位远期价格对应的小数波动率变化
    forward         当前远期价格（用于缩放现货漂移）
    dt              对冲期限，单位为年
    jump_intensity  每年泊松跳跃到达次数
    jump_mean_frac  平均跳跃幅度，占远期的比例（带符号）
    """

    spot_drift: float = 0.0
    vol_drift: float = 0.0
    spot_vol_beta: float = 0.0
    forward: float = 1.0
    dt: float = 1.0 / (365.0 * 24.0 * 60.0)
    jump_intensity: float = 0.0
    jump_mean_frac: float = 0.0

    def expected_df(self) -> float:
        """期限内的 E[dF]，包含漂移与跳跃补偿项。"""
        return (
            self.spot_drift + self.jump_intensity * self.jump_mean_frac
        ) * self.forward * self.dt

    def expected_residual_vol(self) -> float:
        """dsigma = beta dF + eps 中的 E[eps]。"""
        implied_from_spot = self.spot_vol_beta * self.spot_drift * self.forward
        return (self.vol_drift - implied_from_spot) * self.dt


def shadow_delta(greeks: Greeks, model: SpotVolModel) -> float:
    """Delta + Vega * beta：计入波动率联动后的线性远期敞口。"""
    return greeks.delta + greeks.vega * model.spot_vol_beta


def slippage_correction(greeks: Greeks, model: SpotVolModel) -> float:
    """仅按 Delta 对冲的误差：shadow_delta - delta。"""
    return shadow_delta(greeks, model) - greeks.delta


def shadow_gamma(greeks: Greeks, model: SpotVolModel) -> float:
    """Gamma + 2 Vanna beta + Vomma beta^2。"""
    b = model.spot_vol_beta
    return greeks.gamma + 2.0 * greeks.vanna * b + greeks.vomma * b * b


def shadow_vanna(greeks: Greeks, model: SpotVolModel) -> float:
    """Vanna + Vomma beta：对正交波动率冲击的敞口。"""
    return greeks.vanna + greeks.vomma * model.spot_vol_beta


def hedge_delta(greeks: Greeks, model: SpotVolModel) -> float:
    """加入预期收益倾斜之前的期货 Delta 目标。

    将影子 Delta 与预期漂移引起的滑移结合：
        Delta_hedge = Delta_shadow + Gamma_shadow E[dF] + Vanna_shadow E[eps]
    """
    return (
        shadow_delta(greeks, model)
        + shadow_gamma(greeks, model) * model.expected_df()
        + shadow_vanna(greeks, model) * model.expected_residual_vol()
    )
