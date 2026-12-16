#!/usr/bin/env bash
# 24/7 常驻录盘器：NUMA 内存本地化 + 独立绑核 + mlockall 锁页，无损录制 Binance fapi + eapi ATM 8合约链 + OKX BTC-USDT-SWAP 逐笔 48B Tick WAL
set -euo pipefail
REPO_DIR="$(cd "$(dirname "$0")/.." && pwd)"
cd "$REPO_DIR"
mkdir -p data/ticks logs

# 单例保护：先停止已有旧录盘器，防止重复写盘和争抢 CPU 核
PID_FILE="logs/tick_recorder.pid"
if [[ -f "$PID_FILE" ]]; then
  OLD_PID="$(cat "$PID_FILE" 2>/dev/null || true)"
  if [[ -n "$OLD_PID" && "$OLD_PID" =~ ^[0-9]+$ && "$OLD_PID" != "$$" ]] && kill -0 "$OLD_PID" 2>/dev/null; then
    kill -TERM "$OLD_PID" 2>/dev/null || true
    for _w in 1 2 3 4 5 6; do
      kill -0 "$OLD_PID" 2>/dev/null || break
      sleep 0.5
    done
    kill -0 "$OLD_PID" 2>/dev/null && kill -KILL "$OLD_PID" 2>/dev/null || true
  fi
fi
echo "$$" > "$PID_FILE"

STAMP="$(date -u +%Y%m%d_%H%M%S)"
OUT="data/ticks/binance_okx_${STAMP}.twal"
ln -sfn "binance_okx_${STAMP}.twal" data/ticks/latest.twal

NCORES="$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 1)"
REC_CPU=$(( NCORES > 1 ? NCORES - 1 : 0 ))
NUMA_NODE=0
for ndir in /sys/devices/system/cpu/cpu"${REC_CPU}"/node*; do
  if [[ -d "$ndir" ]]; then
    NUMA_NODE="$(basename "$ndir" | sed 's/node//')"
    break
  fi
done

if command -v numactl >/dev/null 2>&1; then
  exec numactl --cpunodebind="$NUMA_NODE" --membind="$NUMA_NODE" \
    ./cpp/build/options_mm_recorder --out "$OUT" --max-contracts 8 \
    --pin-cpu "$REC_CPU" --numa-node "$NUMA_NODE" --duration-secs "${1:-0}"
else
  exec ./cpp/build/options_mm_recorder --out "$OUT" --max-contracts 8 \
    --pin-cpu "$REC_CPU" --numa-node "$NUMA_NODE" --duration-secs "${1:-0}"
fi
