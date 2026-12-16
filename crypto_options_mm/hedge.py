"""含高斯风险 + 跳跃风险与库存倾斜的均值-方差期货对冲。

论文的风格化模型：期货对冲被拆分为 (i) 针对期权非线性敞口的风险最小化调整，
与 (ii) 由预期收益驱动的方向性倾斜。作者发现，在 2025 年 4 月关税冲击期间，
期货对冲斜率从 -0.955 移动到 -0.795：做市商刻意保留正的净 Delta，
而不是机械地把 Delta 对冲到零。

模型
-----
设 x 为期货持仓（标的单位），G 为待对冲的期权账簿 Delta。单步 P&L：

    dP = (G - x) dF + 0.5 Vomma dsigma^2 + Vanna dF dsigma - cost(x)

dF 的方差拆分为扩散部分 sigma_F^2 dt、复合泊松跳跃部分
lambda (mu_J^2 + sigma_J^2) dt，外加基差噪声。

最小化 Var[dP]/(2 * risk_aversion) - E[dP] 可得

    x* = G_shadow + mu_F / (risk_aversion * sigma_eff^2)

其中 sigma_eff^2 同时包含高斯与跳跃二阶矩，第二项即为方向性倾斜。
预期期货收益越高（或风险厌恶越低）→ 保留的 Delta 越多。
"""

from __future__ import annotations

from dataclasses import dataclass

from .pricing import Greeks
from .shadow import SpotVolModel, hedge_delta


@dataclass(frozen=True)
class RiskModel:
    """均值-方差对冲的风险参数。

    risk_aversion      lambda（>0）；越大 → 越接近纯风险最小化
    futures_sigma      期货的年化扩散波动率（小数）
    jump_intensity     每年泊松跳跃到达次数
    jump_mean          平均跳跃幅度，占远期的比例（带符号）
    jump_sigma         跳跃幅度的标准差，占远期的比例
    basis_sigma        额外的年化基差 / 资金噪声（小数）
    futures_drift      年化预期期货收益（小数），即驱动方向性倾斜的
                       预期收益信号
    """

    risk_aversion: float = 1.0
    futures_sigma: float = 0.6
    jump_intensity: float = 0.0
    jump_mean: float = 0.0
    jump_sigma: float = 0.0
    basis_sigma: float = 0.0
    futures_drift: float = 0.0

    def effective_variance(self, dt: float) -> float:
        if dt <= 0:
            raise ValueError("dt must be positive")
        jump_var = self.jump_intensity * (self.jump_mean**2 + self.jump_sigma**2)
        return (self.futures_sigma**2 + jump_var + self.basis_sigma**2) * dt


@dataclass(frozen=True)
class HedgePlan:
    """对冲计算结果（所有量均以标的单位计）。"""

    target_futures: float     # 目标期货持仓（带符号）
    shadow_component: float   # 风险最小化的希腊字母基础分量
    tilt_component: float     # 预期收益倾斜：保留下来的残余净 Delta
    current_futures: float
    trade: float              # target - current，经区间 / 截断处理后

    @property
    def net_delta_after(self) -> float:
        """建立期货持仓后剩余的期权 Delta。"""
        return -self.shadow_component + self.target_futures


def hedge_target(
    greeks: Greeks,
    spot_model: SpotVolModel,
    risk: RiskModel,
) -> HedgePlan:
    """单个期权（或聚合后的希腊字母账簿）的最优期货持仓。

    符号约定：``greeks.delta`` 为正表示期权方向敞口做多；用负的期货持仓对冲它。
    ``target_futures`` 是应持有的带符号期货持仓，而非本次交易动作。
    """
    if risk.risk_aversion <= 0:
        raise ValueError("risk_aversion must be positive")

    shadow = -hedge_delta(greeks, spot_model)  # 抵消账簿的期货持仓
    var = risk.effective_variance(1.0)  # 含跳跃的年化方差
    # 预期收益倾斜，按希腊字母基础对冲规模计。正漂移 → 向上倾斜期货目标仓位，
    # 留下正的净 Delta（与 shadow 正负号解耦），与 C++ shadow_hedge.hpp 保持一致。
    tilt_fraction = (risk.futures_drift / (risk.risk_aversion * var)) if var > 0.0 else 0.0
    tilt = abs(shadow) * tilt_fraction
    target = shadow + tilt

    return HedgePlan(target, shadow, tilt, 0.0, target)


def hedge_band(
    plan: HedgePlan,
    current_futures: float,
    band: float = 0.0,
    min_trade: float = 0.0,
) -> HedgePlan:
    """对对冲计划应用不交易区间（no-trade band）与最小交易规模。"""
    raw = plan.target_futures - current_futures
    if abs(raw) <= band:
        trade = 0.0
    elif abs(raw) < min_trade:
        trade = 0.0
    else:
        trade = raw

    target = current_futures + trade
    return HedgePlan(
        target_futures=target,
        shadow_component=plan.shadow_component,
        tilt_component=plan.tilt_component,
        current_futures=current_futures,
        trade=trade,
    )
