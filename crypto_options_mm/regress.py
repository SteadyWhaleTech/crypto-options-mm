"""复现论文的水平值与一阶差分期货对冲回归。

论文设定（图 12 注释）：

  (1)  delta_FUTR = b0 + bS delta_OPTN + eps
  (2)  delta_FUTR = b0 + bS delta_OPTN + bV V + bG Gamma + bOm Vomma
                    + bLa Vanna + eps
  (3)  delta_FUTR = b0 + bG' G + 1{Shock} (g0 + g'G G) + eps

采用零依赖 OLS 实现（正规方程 + 部分主元高斯消元）。若生产环境自变量很多，
应替换为 statsmodels / numpy.linalg.lstsq。
"""

from __future__ import annotations

from dataclasses import dataclass
from typing import Sequence

Row = Sequence[float]


@dataclass(frozen=True)
class RegressionResult:
    coef: tuple[float, ...]
    r2: float
    adj_r2: float
    n: int
    k: int

    def predict(self, x: Row) -> float:
        if len(x) + 1 != len(self.coef):
            raise ValueError("regressor count does not match fitted model")
        return self.coef[0] + sum(c * xi for c, xi in zip(self.coef[1:], x))


def ols(y: Sequence[float], X: Sequence[Row]) -> RegressionResult:
    """普通最小二乘，自动在 X 前添加截距项。"""
    n = len(y)
    if n == 0 or len(X) != n:
        raise ValueError("y and X must have the same non-zero length")
    k_all = len(X[0]) + 1
    if any(len(row) != k_all - 1 for row in X):
        raise ValueError("X rows must have equal length")

    # 构造 X'X 与 X'y，截距位于第 0 列。
    xtx = [[0.0] * k_all for _ in range(k_all)]
    xty = [0.0] * k_all
    for yi, row in zip(y, X):
        x = [1.0, *row]
        for i in range(k_all):
            xty[i] += x[i] * yi
            for j in range(k_all):
                xtx[i][j] += x[i] * x[j]

    coef = _solve(xtx, xty)

    y_mean = sum(y) / n
    ss_tot = sum((yi - y_mean) ** 2 for yi in y)
    ss_res = 0.0
    for yi, row in zip(y, X):
        pred = coef[0] + sum(c * xi for c, xi in zip(coef[1:], row))
        ss_res += (yi - pred) ** 2
    r2 = 1.0 - ss_res / ss_tot if ss_tot > 0 else 0.0
    k = k_all - 1
    adj_r2 = 1.0 - (1.0 - r2) * (n - 1) / (n - k - 1) if n > k + 1 else 0.0
    return RegressionResult(tuple(coef), r2, adj_r2, n, k)


def _solve(a: list[list[float]], b: list[float]) -> list[float]:
    """部分主元高斯消元。"""
    n = len(b)
    m = [row[:] + [bi] for row, bi in zip(a, b)]
    for col in range(n):
        piv = max(range(col, n), key=lambda r: abs(m[r][col]))
        if abs(m[piv][col]) < 1e-12:
            raise ValueError("singular design matrix")
        m[col], m[piv] = m[piv], m[col]
        d = m[col][col]
        for j in range(col, n + 1):
            m[col][j] /= d
        for r in range(n):
            if r == col:
                continue
            f = m[r][col]
            if f:
                for j in range(col, n + 1):
                    m[r][j] -= f * m[col][j]
    return [m[i][n] for i in range(n)]


def fit_hedge_regression(
    futures_delta: Sequence[float],
    option_delta: Sequence[float],
    vega: Sequence[float] | None = None,
    gamma: Sequence[float] | None = None,
    vomma: Sequence[float] | None = None,
    vanna: Sequence[float] | None = None,
    shock: Sequence[float] | None = None,
    first_difference: bool = False,
) -> RegressionResult:
    """拟合论文中的某一种对冲回归。

    ``shock`` 为 0/1 指示变量；提供时，会加入冲击指示变量与每个希腊字母
    自变量的交互项（即设定 3）。
    """
    series = [futures_delta, option_delta]
    if any(s is not None for s in (vega, gamma, vomma, vanna)):
        extras = [vega, gamma, vomma, vanna]
        if any(s is None for s in extras):
            raise ValueError("provide all higher-order Greek series or none")
        series.extend(extras)  # type: ignore[arg-type]
    if shock is not None:
        series.append(shock)

    if any(len(s) != len(futures_delta) for s in series):
        raise ValueError("all series must have equal length")

    if first_difference:
        series = [[s[i] - s[i - 1] for i in range(1, len(s))] for s in series]

    y = list(series[0])
    X = [list(s) for s in zip(*series[1:])]
    if shock is not None:
        shock_col = len(series) - 2  # X 中冲击变量的列索引（y 之后）
        greek_cols = [i for i in range(shock_col)]
        for row in X:
            s = row[shock_col]
            row.extend(s * row[i] for i in greek_cols)
    return ols(y, X)
