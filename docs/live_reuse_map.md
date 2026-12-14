# 期权做市实盘：复用映射与落地路线

本文把 `cex_marketmaking`（`~/Downloads/CEX_MarketMaking`，C++ 热路径内核 + Rust MVP + Python 工具）
与 `crypto-midfreq`（`~/Desktop/稳鲸鱼/crypto-midfreq`，Python 中频研究 + C++ 执行件）
里可复用的 Python/C++ 资产，映射到本仓库 `live/` 实盘层。

> 假设：首选交易所 **Deribit**（BTC/ETH 期权 + 永续对冲腿）；第一阶段只跑 **paper / 干跑**，
> `--live` 必须同时满足配置 `confirm_live = "I_UNDERSTAND"`、环境变量密钥、显式命令行开关，
> 否则进程拒绝下单（fail-closed，沿用两个旧仓库的启动门控）。

## 一、复用总览

| 本仓库模块 | 来源 | 复用方式 |
| --- | --- | --- |
| `live/quantize.py` | `crypto-midfreq/midfreq/hf15m_venues.py`（Decimal tick/step 量化、固定小数格式化、post-only 价格取整） | 直接移植：`quantize_decimal_step` / `format_fixed_decimal` / `round_tick` / `round_step_down` |
| `live/http_pool.py` | `hf15m_venues.py` 的 `KeepAliveHttpPool`（线程局部 keep-alive HTTPS、418/429 退避、Binance 权重节流） | 直接移植为通用 GET/POST 池，Deribit REST 复用 |
| `live/oms.py` | `cex_marketmaking/cpp/include/mm/oms.hpp`（`PendingNew/Live/PendingCancel/Done` 状态机、每侧一笔报价、累计成交量去重、恢复挂单） | 按 FSM 用 Python 重写，保持同一状态流转与去重口径 |
| `live/risk.py` | `cex_marketmaking/cpp/include/mm/risk.hpp`（`RiskGate`：单笔量/持仓/名义/偏离 bps/每秒笔数、权益亏损 kill、15m 滚动峰值回撤、成交 markout 冷却） | 按阈值与窗口逻辑用 Python 重写，参数同构 |
| `live/journal.py` | `crypto-midfreq/.../hf15m_live_daemon.py` 的 `_log_jsonl` + `_persist_state`（`.tmp` + `os.replace` 原子落盘、崩溃恢复） | 移植 JSONL 追加 + 原子状态 JSON 持久化/恢复 |
| `live/venue.py`（ABC / PaperVenue） | `cex_marketmaking` 的 `session.hpp`（`IPublicFeed`/`IExecution` 边界，交易所只译事件/编码动作） | 沿用「引擎不认识交易所」的边界，抽象出 `VenueAdapter` |
| `live/deribit.py` | `hf15m_venues.py` 的 `build_post_only_order_payload` / `sign_hmac_sha256_hex` 模式；`cex_marketmaking` 的 `hmac.hpp`、`wire.hpp` | 移植签名与报文组装骨架；Deribit 用 bearer token（`/public/auth`），HMAC 作为高级签名预留 |
| `live/engine.py` 报价回路 | `cex_marketmaking/cpp/include/mm/quoter.hpp`（Avellaneda-Stoikov 保留价）+ 本仓 `marketmaker.py`（库存偏移 + 希腊字母加价） | 本仓研究层已有 `QuoteEngine`，直接接入；AS 保留价公式后续可补 |
| `live/engine.py` 对冲回路 | 本仓 `hedge.py`（均值-方差期货对冲 + 跳跃方差 + 倾斜 + 不交易区间）+ `shadow.py`（影子 Delta） | 直接调用，无需移植 |
| `live/paper.py` | `cex_marketmaking/cpp/include/mm/sim.hpp`（optimistic/probabilistic/conservative 三档队列模型）+ `hf15m_live_daemon.py` 纸面成交判定 | 先实现 probabilistic 简化版 |
| `live/engine.py` 风控门控 | `crypto-midfreq` 的日回撤熔断（`_run_venue_cycle` 里 `-3%` halt）、fee guard、beta 漂移连续 3 根熔断 | 作为 C++ `RiskGate` 之外的组合层补充 |
| `live/recorder.py`（后续） | `crypto-midfreq/midfreq/perp_recorder.py`（aiohttp WS 录制 bookTicker/trade → parquet 分区）；`cex_marketmaking/cex2cex/recorder/md_recorder.cpp`（C++ 长度前缀录盘） | 阶段二接 Deribit `book.*`/`ticker.*` 频道录制 |

## 二、C++ 热路径的复用路径（阶段二，不在本次 Python MVP 内）

`cex_marketmaking/cpp/` 的 `engine.hpp / book.hpp / signal.hpp / quoter.hpp / risk.hpp / oms.hpp /
sim.hpp / spsc.hpp / wire.hpp` 是无分配热路径内核，交易所边界只有 `session.hpp` 一个接口。
期权实盘要复用 C++ 内核时，新增一个 `DeribitSession`（类似 `BinancePerpSession`）：

1. 把 Deribit 公开流（`book.{instrument}`、`ticker.{instrument}`、`markprice.options.{index}`、
   `deribit_price_index.{index}`）译成内核的 `MarketEvent`；
2. 把 `Action` 编码成 `private/buy`、`private/sell` 的 post-only 报文（Deribit `time_in_force=good_til_cancelled` + `post_only=true`）；
3. 期权链不是单一标的，需要在引擎外层做 **链聚合希腊字母簿记**，逐合约报价、组合层 Delta 对冲；
4. 对冲腿（BTC 永续）可复用现有 `BinancePerpSession` 或新增 Deribit 永续会话。

本次 Python MVP 先把业务闭环（链行情 → Black-76 希腊字母 → 影子 Delta → 对冲目标 →
双边报价 → 风控 → OMS → 纸面成交 → 记账/状态恢复）跑通，C++ 内核替换只换执行层，不改策略口径。

## 三、明确不复用 / 不移植

- `crypto-midfreq` 的截面选股、ridge/LGBM 模型、15m 调仓舰队（`hf15m_live_daemon.py` 主循环）：
  属于中频 alpha，与做市价差无关，只借其风控/持久化模式。
- `cex_marketmaking` 的 Hawkes 信号、滚动 ridge 预测、toxicity 模型：默认关闭的增量，期权阶段二再评估。
- 现货 / Bitget / OKX / Bybit / Gate 的下单编码：期权只做 Deribit，其余仅保留 `hf15m_venues.py` 的量化工具。

## 四、阶段计划

1. **本次（Python MVP，paper）**：`live/` 全套模块 + 单测 + 示例配置，纸面闭环可跑。
2. **阶段二**：Deribit REST/WS 真实接入（auth、链订阅、报撤单、持仓对账），先 paper 实流，再小资金 live；
   接 `perp_recorder` 式录盘，回放对接本仓 `sim.py`。
3. **阶段三**：C++ 内核 `DeribitSession` 替换 Python 执行层，保留同一套风控/OMS 口径；
   接入 markout 质量冷却、滚动回撤熔断、dead-man 心跳与 WAL。
