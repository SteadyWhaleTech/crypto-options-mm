#!/usr/bin/env bash
# 复用 ~/Desktop/稳鲸鱼/crypto-midfreq/.env 启动 Binance 主网全 4 档费率（vip0/vip4/vip8/mm）C++20 实盘仿真。
# 说明：
#   - 仅以 --dry-run 运行（接入真实主网 fapi + eapi 双 WS 行情，本地模拟撮合与费率记账，绝不发实盘下单请求）
#   - 密钥只从外部 .env 注入当前进程环境，绝不打印或写入本仓
# 用法：
#   ./scripts/run_binance_all_tiers_sim.sh            # 持续运行 4 档仿真（Ctrl+C 全部停止）
#   ./scripts/run_binance_all_tiers_sim.sh 3600       # 4 档同步仿真 3600 秒
set -euo pipefail

DURATION="${1:-0}"
REPO_DIR="$(cd "$(dirname "$0")/.." && pwd)"
ENV_FILE="${CRYPTO_MIDFREQ_ENV:-$REPO_DIR/.env}"
if [[ ! -f "$ENV_FILE" && -f "$HOME/Desktop/稳鲸鱼/crypto-midfreq/.env" ]]; then
  ENV_FILE="$HOME/Desktop/稳鲸鱼/crypto-midfreq/.env"
fi
cd "$REPO_DIR"
mkdir -p logs

if [[ -f "$ENV_FILE" ]]; then
  set -a
  # shellcheck disable=SC1090
  source "$ENV_FILE"
  set +a
  echo "[env] 已加载环境变量源（不输出密钥内容）: $ENV_FILE"
else
  echo "[env] 未找到 $ENV_FILE，继续使用当前环境变量跑公开行情仿真"
fi

TIERS=(vip0 vip4 vip8 mm)
PIDS=()

cleanup() {
  echo ""
  echo "[sim] 正在优雅停止全部 4 档实盘仿真进程..."
  for pid in "${PIDS[@]:-}"; do
    kill -TERM "$pid" 2>/dev/null || true
  done
  wait || true
  rm -f logs/binance_all_tiers_sim.pids
}
trap cleanup INT TERM EXIT

: > logs/binance_all_tiers_sim.pids
for tier in "${TIERS[@]}"; do
  jsonl="logs/binance_live_sim_${tier}.jsonl"
  stdout_log="logs/binance_live_sim_${tier}.out"
  : > "$jsonl"
  ./cpp/build/options_mm_live \
    --config config/binance.live.example.toml \
    --dry-run \
    --auto-chain \
    --fee-tier "$tier" \
    --steps 0 \
    --duration-secs "$DURATION" \
    --report-secs 5 \
    --sim-log "$jsonl" > "$stdout_log" 2>&1 &
  pid=$!
  PIDS+=("$pid")
  echo "${tier}:${pid}" >> logs/binance_all_tiers_sim.pids
  echo "[sim] 已启动档位=${tier}  PID=${pid}  日志=${jsonl}"
done

wait
