#!/usr/bin/env bash
# 启动 Binance 主网全 4 档费率（vip0/vip4/vip8/mm）C++20 实盘仿真：
#   - 全 NUMA 内存本地化（numactl --cpunodebind/--membind + 内核 SYS_set_mempolicy/SYS_mbind）
#   - 独占热路径绑核（--pin-cpu）+ 同 NUMA 节点独立异步执行核（--exec-cpu）+ mlockall 锁页防抖动
#   - 仅以 --dry-run 运行，绝不发实盘下单请求，绝不打印密钥
set -euo pipefail

DURATION="${1:-0}"
RESET_LOGS="${RESET_SIM_LOGS:-0}"
if [[ "${2:-}" == "--reset" ]]; then
  RESET_LOGS=1
fi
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
PID_TMP="logs/binance_all_tiers_sim.pids.$$"
CLEANED_UP=0

# 单例保护：一次性读入内存数组再停止旧实例，避免旧 wrapper cleanup 删除 PID 文件触发 set -e
if [[ -f logs/binance_all_tiers_sim.pids ]]; then
  echo "[sim] 检测到旧实例 PID 文件，先停止旧仿真进程..."
  OLD_PIDS=()
  while IFS=: read -r _k old_pid; do
    if [[ -n "${old_pid:-}" && "$old_pid" =~ ^[0-9]+$ && "$old_pid" != "$$" ]]; then
      OLD_PIDS+=("$old_pid")
    fi
  done < logs/binance_all_tiers_sim.pids
  for old_pid in "${OLD_PIDS[@]:-}"; do
    [[ -n "$old_pid" ]] && kill -TERM "$old_pid" 2>/dev/null || true
  done
  for _w in 1 2 3 4 5 6; do
    still_up=0
    for old_pid in "${OLD_PIDS[@]:-}"; do
      if [[ -n "$old_pid" ]] && kill -0 "$old_pid" 2>/dev/null; then
        still_up=1
      fi
    done
    [[ "$still_up" -eq 0 ]] && break
    sleep 0.5
  done
  for old_pid in "${OLD_PIDS[@]:-}"; do
    if [[ -n "$old_pid" ]] && kill -0 "$old_pid" 2>/dev/null; then
      kill -KILL "$old_pid" 2>/dev/null || true
    fi
  done
  rm -f logs/binance_all_tiers_sim.pids
fi

cleanup() {
  if [[ "$CLEANED_UP" -eq 1 ]]; then
    return
  fi
  CLEANED_UP=1
  echo ""
  echo "[sim] 正在优雅停止全部 4 档实盘仿真进程..."
  for pid in "${PIDS[@]:-}"; do
    [[ -n "$pid" ]] && kill -TERM "$pid" 2>/dev/null || true
  done
  wait || true
  rm -f "$PID_TMP"
  # 仅当 PID 文件仍属于本 master 实例时才清理，防止旧 wrapper 退出时误删新实例 PID 文件
  if [[ -f logs/binance_all_tiers_sim.pids ]] && grep -qx "master:$$" logs/binance_all_tiers_sim.pids 2>/dev/null; then
    rm -f logs/binance_all_tiers_sim.pids
  fi
}
trap cleanup INT TERM EXIT

NCORES="$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 1)"
HAS_NUMACTL=0
if command -v numactl >/dev/null 2>&1; then
  HAS_NUMACTL=1
fi

cpu_numa_node() {
  local cpu="$1"
  local ndir
  for ndir in /sys/devices/system/cpu/cpu"${cpu}"/node*; do
    if [[ -d "$ndir" ]]; then
      basename "$ndir" | sed 's/node//'
      return
    fi
  done
  echo 0
}

pick_same_numa_sibling() {
  local base_cpu="$1"
  local target_node="$2"
  local offset cand
  for (( offset=1; offset<NCORES; offset++ )); do
    cand=$(( (base_cpu + offset) % NCORES ))
    if [[ "$(cpu_numa_node "$cand")" == "$target_node" ]]; then
      echo "$cand"
      return
    fi
  done
  echo "$base_cpu"
}

echo "master:$$" > "$PID_TMP"
idx=0
STRIDE=1
if [[ "$NCORES" -ge 8 ]]; then
  STRIDE=2
fi
for tier in "${TIERS[@]}"; do
  jsonl="logs/binance_live_sim_${tier}.jsonl"
  stdout_log="logs/binance_live_sim_${tier}.out"
  # 默认保留历史累计轨迹以便跨重启连续画图；仅在 RESET_SIM_LOGS=1 或 --reset 时清空
  if [[ "$RESET_LOGS" -eq 1 ]]; then
    : > "$jsonl"
  fi
  AFF_ARGS=(--mlock)
  NUMA_PREFIX=()
  node=0
  hot_cpu=-1
  exec_cpu=-1
  if [[ "$NCORES" -ge 2 ]]; then
    hot_cpu=$(( (idx * STRIDE) % NCORES ))
    node="$(cpu_numa_node "$hot_cpu")"
    exec_cpu="$(pick_same_numa_sibling "$hot_cpu" "$node")"
    AFF_ARGS=(--pin-cpu "$hot_cpu" --exec-cpu "$exec_cpu" --numa-node "$node" --mlock)
    if [[ "$HAS_NUMACTL" -eq 1 ]]; then
      NUMA_PREFIX=(numactl --cpunodebind="$node" --membind="$node")
    fi
  fi
  "${NUMA_PREFIX[@]}" ./cpp/build/options_mm_live \
    --config config/binance.live.example.toml \
    --dry-run \
    --auto-chain \
    --fee-tier "$tier" \
    --steps 0 \
    --duration-secs "$DURATION" \
    --report-secs 5 \
    "${AFF_ARGS[@]}" \
    --sim-log "$jsonl" > "$stdout_log" 2>&1 &
  pid=$!
  PIDS+=("$pid")
  echo "${tier}:${pid}" >> "$PID_TMP"
  echo "[sim] 已启动档位=${tier}  PID=${pid}  hot_cpu=${hot_cpu} exec_cpu=${exec_cpu} numa=${node} numactl=${HAS_NUMACTL}  日志=${jsonl}"
  idx=$(( idx + 1 ))
done
mv -f "$PID_TMP" logs/binance_all_tiers_sim.pids

EXIT_CODE=0
for pid in "${PIDS[@]}"; do
  wait "$pid" || EXIT_CODE=$?
done
exit "$EXIT_CODE"
