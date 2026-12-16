#!/usr/bin/env bash
# 一键启动 Binance 主网 C++20 低延迟实盘仿真（真实 fapi + eapi 双 WS 行情，本地模拟撮合与费率记账）
# 用法：
#   ./scripts/run_binance_live_sim.sh                   # 默认 VIP8 费率、持续运行、每 5s 输出看板
#   ./scripts/run_binance_live_sim.sh mm 3600           # MM 返佣档、运行 1 小时
#   ./scripts/run_binance_live_sim.sh vip0 60           # VIP0 普通户档、运行 60 秒
set -euo pipefail

REPO_DIR="$(cd "$(dirname "$0")/.." && pwd)"
cd "$REPO_DIR"
if [[ -f "$REPO_DIR/.env" ]]; then
  set -a
  # shellcheck disable=SC1091
  source "$REPO_DIR/.env"
  set +a
fi

FEE_TIER="${1:-vip8}"
DURATION="${2:-0}"
LOG_FILE="logs/binance_live_sim_${FEE_TIER}.jsonl"
mkdir -p logs

exec ./cpp/build/options_mm_live \
  --config config/binance.live.example.toml \
  --dry-run \
  --auto-chain \
  --fee-tier "${FEE_TIER}" \
  --steps 0 \
  --duration-secs "${DURATION}" \
  --report-secs 5 \
  --mlock \
  --sim-log "${LOG_FILE}"
