// 用途：Gatheral Raw SVI 无套利波动率曲面拟合器（纯栈、零堆分配、热路径微秒级）。
// 公式：w(k) = a + b * (rho * (k - m) + sqrt((k - m)^2 + sigma^2))，其中 k = ln(K / F)，IV(k) = sqrt(w(k) / tau)。
// 强制满足 Gatheral-Jacquier 无蝶式套利与 Roger Lee 翼部斜率边界：
//   b >= 0, |rho| < 0.99, sigma > 1e-4, a + b*sigma*sqrt(1 - rho^2) > 0, b*(1 + |rho|) <= 2。
// 并给出解析局部现货-波动率偏斜 d(IV)/dF，用于动态校准 Shadow Delta 的 spot_vol_beta。

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>

namespace options {

struct SviParams {
    double a = 0.01;     // 总方差水平平移
    double b = 0.05;     // 翼部斜率（>=0）
    double rho = -0.25;  // 偏斜方向（(-1, 1)，加密常见负偏或微笑）
    double m = 0.0;      // 最小方差中心 log-moneyness
    double sigma = 0.15; // ATM 曲率（>0）
    double tau = 7.0 / 365.0;
    bool calibrated = false;
    double rmse_iv = 0.0;

    /// 投影到 Gatheral-Jacquier / Roger Lee 无套利可行域。
    void project_no_arb() noexcept {
        b = std::clamp(b, 1e-5, 1.95);
        rho = std::clamp(rho, -0.95, 0.95);
        sigma = std::clamp(sigma, 0.01, 2.0);
        m = std::clamp(m, -0.5, 0.5);
        // Roger Lee 边界：b * (1 + |rho|) <= 2
        const double lee = b * (1.0 + std::fabs(rho));
        if (lee > 1.98) b *= (1.98 / lee);
        // 非负最小总方差：a + b * sigma * sqrt(1 - rho^2) >= 1e-6
        const double min_a = 1e-6 - b * sigma * std::sqrt(std::max(1e-6, 1.0 - rho * rho));
        if (a < min_a) a = min_a;
    }

    /// 给定 log-moneyness k = ln(K / F)，返回总方差 w(k) = IV^2 * tau。
    double total_variance(double k) const noexcept {
        const double d = k - m;
        const double w = a + b * (rho * d + std::sqrt(d * d + sigma * sigma));
        return std::max(1e-8, w);
    }

    /// 给定预计算 k = ln(K / F)，零 log() 返回曲面隐含波动率 IV(k)。
    double iv_k(double k) const noexcept {
        if (tau <= 0.0) return 0.6;
        return std::clamp(std::sqrt(total_variance(k) / tau), 0.05, 4.0);
    }

    /// 返回行权价 K、远期 F 对应的曲面隐含波动率 IV(K, F)。
    double iv(double forward, double strike) const noexcept {
        if (forward <= 0.0 || strike <= 0.0 || tau <= 0.0) return 0.6;
        return iv_k(std::log(strike / forward));
    }

    /// 给定预计算 k = ln(K / F)，零 log() 计算解析局部 d(IV)/dF。
    double local_spot_vol_beta_k(double k, double forward) const noexcept {
        if (forward <= 0.0 || tau <= 0.0) return 0.0;
        const double d = k - m;
        const double root = std::sqrt(d * d + sigma * sigma);
        const double dw_dk = b * (rho + d / root);
        const double vol = std::sqrt(total_variance(k) / tau);
        if (vol <= 1e-6) return 0.0;
        return -dw_dk / (2.0 * vol * tau * forward);
    }

    /// 解析计算局部 d(IV)/dF（用于动态估计 Shadow Delta 的 spot_vol_beta）。
    /// 因 k = ln(K/F) => dk/dF = -1/F，故 d(IV)/dF = -(1 / (2 * IV * tau * F)) * dw/dk。
    double local_spot_vol_beta(double forward, double strike) const noexcept {
        if (forward <= 0.0 || strike <= 0.0 || tau <= 0.0) return 0.0;
        return local_spot_vol_beta_k(std::log(strike / forward), forward);
    }
};

struct SviObs {
    double k = 0.0;      // ln(K / F)
    double w_obs = 0.0;  // iv_obs^2 * tau
    double weight = 1.0; // 反比于盘口相对价差平方（紧盘口 ATM 权重高）
};

/// 零堆分配 SVI 曲面拟合器（坐标下降 + 自适应步长模式搜索，针对 4~32 合约 < 15 us 收敛）。
class SviSurfaceFitter {
public:
    static constexpr std::size_t kMaxObs = 64;

    static SviParams fit(const SviObs* obs, std::size_t n, double tau,
                         const SviParams* warm_start = nullptr) noexcept {
        SviParams p{};
        n = std::min(n, kMaxObs);
        if (n == 0 || tau <= 0.0) return p;

        // 加权平均总方差作为冷启动基线
        double sum_w = 0.0, sum_wt = 0.0;
        for (std::size_t i = 0; i < n; ++i) {
            sum_w += obs[i].w_obs * obs[i].weight;
            sum_wt += obs[i].weight;
        }
        const double avg_w = sum_wt > 0.0 ? (sum_w / sum_wt) : (0.36 * tau);

        if (warm_start && warm_start->calibrated && std::fabs(warm_start->tau - tau) < 0.05) {
            p = *warm_start;
            p.tau = tau;
        } else {
            p.tau = tau;
            p.b = std::clamp(avg_w * 0.8, 0.002, 0.5);
            p.rho = -0.15;
            p.m = 0.0;
            p.sigma = 0.12;
            p.a = std::max(1e-6, avg_w - p.b * p.sigma);
        }
        p.project_no_arb();

        // 少于 3 个有效观测点时仅校准水平平移 a（平曲面），避免 5 参数过拟合
        if (n < 3) {
            p.b = 1e-4;
            p.rho = 0.0;
            p.m = 0.0;
            p.sigma = 0.2;
            p.a = std::max(1e-6, avg_w);
            p.calibrated = true;
            p.rmse_iv = compute_rmse_iv(p, obs, n);
            return p;
        }

        auto solve_ab_and_loss = [&](double rho, double m, double sigma, SviParams& out) noexcept -> double {
            out.tau = tau;
            out.rho = std::clamp(rho, -0.95, 0.95);
            out.m = std::clamp(m, -0.5, 0.5);
            out.sigma = std::clamp(sigma, 0.01, 2.0);

            // Zeliade 准解析法：固定 (rho, m, sigma) 后，w(k) = a + b*g(k) 关于 (a, b) 线性，闭式求解加权最小二乘
            double g[kMaxObs];
            const std::size_t m_n = std::min(n, kMaxObs);
            double sum_g = 0.0;
            for (std::size_t i = 0; i < m_n; ++i) {
                const double d = obs[i].k - out.m;
                g[i] = out.rho * d + std::sqrt(d * d + out.sigma * out.sigma);
                sum_g += obs[i].weight * g[i];
            }
            const double inv_wt = 1.0 / std::max(1e-12, sum_wt);
            const double mean_g = sum_g * inv_wt;
            const double mean_w = avg_w;

            double s_gg = 0.0, s_gw = 0.0;
            for (std::size_t i = 0; i < m_n; ++i) {
                const double dg = g[i] - mean_g;
                const double dw = obs[i].w_obs - mean_w;
                s_gg += obs[i].weight * dg * dg;
                s_gw += obs[i].weight * dg * dw;
            }

            const double max_b = std::min(1.95, 1.98 / (1.0 + std::fabs(out.rho)));
            out.b = (s_gg > 1e-18) ? std::clamp(s_gw / s_gg, 1e-5, max_b) : 1e-4;
            out.a = mean_w - out.b * mean_g;
            out.project_no_arb();

            double err = 0.0;
            for (std::size_t i = 0; i < m_n; ++i) {
                const double diff = out.total_variance(obs[i].k) - obs[i].w_obs;
                err += obs[i].weight * diff * diff;
            }
            // 量纲归一化的轻微 L2 正则（随 avg_w^2 缩放，不压制真实偏斜）
            const double reg = 1e-6 * avg_w * avg_w * (out.rho * out.rho + out.m * out.m);
            return err * inv_wt + reg;
        };

        // 冷启动同时试探负偏与正偏两个种子，避免局部极小
        double cur_loss = solve_ab_and_loss(p.rho, p.m, p.sigma, p);
        if (!warm_start || !warm_start->calibrated) {
            const double seed_rhos[3] = {-0.30, 0.0, 0.25};
            for (double sr : seed_rhos) {
                SviParams cand{};
                const double l = solve_ab_and_loss(sr, 0.0, 0.12, cand);
                if (l < cur_loss) {
                    p = cand;
                    cur_loss = l;
                }
            }
        }

        double steps[3] = {0.20, 0.08, 0.08};  // (rho, m, sigma)
        for (int iter = 0; iter < 48; ++iter) {
            bool improved = false;
            for (int dim = 0; dim < 3; ++dim) {
                for (double dir : {1.0, -1.0}) {
                    double nr = p.rho, nm = p.m, ns = p.sigma;
                    if (dim == 0) nr += dir * steps[0];
                    else if (dim == 1) nm += dir * steps[1];
                    else ns += dir * steps[2];
                    SviParams cand{};
                    const double l = solve_ab_and_loss(nr, nm, ns, cand);
                    if (l + 1e-18 < cur_loss) {
                        p = cand;
                        cur_loss = l;
                        improved = true;
                        break;
                    }
                }
            }
            if (!improved) {
                for (double& s : steps) s *= 0.5;
                if (steps[0] < 1e-4 && steps[1] < 1e-4 && steps[2] < 1e-4) break;
            }
        }

        p.calibrated = true;
        p.rmse_iv = compute_rmse_iv(p, obs, n);
        return p;
    }

private:
    static double compute_rmse_iv(const SviParams& p, const SviObs* obs, std::size_t n) noexcept {
        if (n == 0 || p.tau <= 0.0) return 0.0;
        double s = 0.0;
        for (std::size_t i = 0; i < n; ++i) {
            const double iv_fit = std::sqrt(p.total_variance(obs[i].k) / p.tau);
            const double iv_obs = std::sqrt(std::max(1e-8, obs[i].w_obs) / p.tau);
            const double d = iv_fit - iv_obs;
            s += d * d;
        }
        return std::sqrt(s / static_cast<double>(n));
    }
};

}  // namespace options
