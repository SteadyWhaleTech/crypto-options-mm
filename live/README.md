# live/ 期权做市实盘层（Python MVP，paper 先行）

在 `crypto_options_mm` 研究层（Black-76 定价、影子 Delta、均值-方差对冲、报价引擎）
之上搭的实盘执行闭环，复用 `cex_marketmaking`（C++ 风控/OMS 口径）与
`crypto-midfreq`（Python 量化/HTTP 池/持久化模式）的资产。完整复用映射见
`docs/live_reuse_map.md`。

## 模块

| 文件 | 职责 | 复用来源 |
| --- | --- | --- |
| `book.py` | 链聚合希腊字母账簿（`GreeksBook`/`PortfolioGreeks`）、linear/inverse 币种统一、Newton-Raphson+二分 IV 反推 | 本仓研究层 |
| `engine.py` | 主回路：结算成交 → 整链反推 IV/聚合希腊字母 → 按 `(合约, 方向)` 挂撤报价 → 组合净希腊字母永续对冲 → 盯市风控 | 本仓研究层 + C++ 回路口径 |
| `oms.py` | PendingNew/Live/PendingCancel/Done 状态机、每 `(合约, 方向)` 一笔、累计量去重、USD 统一记账 | `cpp/include/mm/oms.hpp` |
| `ws_client.py` | 零外部依赖 RFC 6455 WebSocket 客户端（TLS `wss://`、掩码、心跳、后台线程自动重连） | 标准库自研 |
| `binance.py` | Binance `eapi`（USDT 线性期权）+ `fapi`（USDT-M 永续）REST/WS 适配器，支持 testnet 与 `--dry-run` 纸流 | `hf15m_venues.py` 报文模式 |
| `bitget.py` | Bitget V2 `mix`（USDT-M 永续）REST/WS 对冲腿适配器（支持 `paptrading: 1` 模拟盘与 `CompositeVenue` 跨所组合） | `hf15m_venues.py` 报文模式 |
| `risk.py` | 单笔量/持仓/名义/偏离 bps/每秒笔数、权益 kill、滚动回撤、markout 冷却 | `cpp/include/mm/risk.hpp` |
| `quantize.py` | Decimal tick/step 取整、定点格式化（杜绝科学计数法） | `midfreq/hf15m_venues.py` |
| `http_pool.py` | 线程局部 keep-alive HTTPS 池、418/429 退避 | `midfreq/hf15m_venues.py` |
| `journal.py` | JSONL 事件 + `.tmp`/`os.replace` 原子状态落盘与恢复 | `hf15m_live_daemon.py` |
| `venue.py` | `VenueAdapter` 边界 + `PaperVenue` 纸面账户 | `cpp/session.hpp` 边界思想 |
| `deribit.py` | Deribit 认证/下单报文骨架（网络接入阶段二补齐） | `hf15m_venues.py` 报文模式 |
| `paper.py` | 被动报价 BBO 交叉撮合（简化队列模型） | `cpp/include/mm/sim.hpp` |
| `config.py` | TOML 配置 + fail-closed live 门控 + 配置工厂 | 两仓通用约定 |

## 运行

```bash
# 内置合成链，纸面闭环
python3 -m live paper --steps 500

# Binance 4 合约纸面闭环（离线合成）
python3.11 -m live paper --steps 500 --config config/binance.paper.example.toml

# Binance testnet 纸流（真实 WS/REST 行情，不发私有写请求）
python3.11 -m live live --config config/binance.paper.example.toml --dry-run --steps 30

# 跨所组合（Binance eapi 期权 + Bitget V2 模拟盘永续对冲）纸流
python3.11 -m live live --config config/binance_bitget.paper.example.toml --dry-run --steps 30

# 测试
python3.11 -m unittest discover -s tests -v
```

事件日志与状态文件落在 `logs/live/`：`paper_demo.jsonl`（quote/fill/hedge/halt）
与 `paper_demo_state.json`（崩溃恢复用）。

## 门控（fail-closed）

`--live` 必须同时满足：配置 `general.confirm_live = "I_UNDERSTAND"`、
环境变量密钥齐全、显式 live 命令；任一缺失启动即抛错，绝不静默降级为纸面。
当前 `deribit.py` 的网络方法为 `NotImplementedError`，paper 模式不会触碰网络。

## MVP 的已知简化与进展

- ~~1. 期权价格币种混合~~：**已解决**（`live/book.py` 引入 `linear`/`inverse` 结算口径，内部定价/希腊字母/现金/权益统一为线性 USD）。
- ~~2. IV 二分求解~~：**已升级**为带区间保护的 Newton-Raphson（利用精确 Vega，二分保底，收敛精度 `1e-8`）；波动率曲面插值留待真实链行情接入。
- ~~3. 单合约管理~~：**已补全**多合约链管理，`Oms` 按 `(instrument, side)` 独立维护挂单与逐合约持仓。
- 4. 纸面撮合为 BBO 交叉判定，未建模队列位置、部分成交与排队优先级。
- ~~5. 对冲腿按首个合约近似~~：**已修正**，`hedge_leg` 直接将整条链聚合后的 `PortfolioGreeks.total` 喂给 `hedge_target` + `hedge_band`。
- 6. 无 WebSocket 行情、无 REST 报撤单、无持仓对账（下一阶段接 Binance `eapi` + `fapi`）。

## 阶段二清单（目标交易所：Binance eapi 期权 + fapi 永续，USDT 线性结算）

- `binance.py`：
  - 期权腿（`eapi.binance.com` / testnet）：`/eapi/v1/exchangeInfo` 拉链规格、`bookTicker`/`depth`/`markPrice` WS 订阅、`/eapi/v1/order`（`POST_ONLY`）与撤单、`/eapi/v1/position` & `/eapi/v1/account` 对账；
  - 永续对冲腿（`fapi.binance.com` / testnet）：`bookTicker` WS、`/fapi/v1/order` 对冲下单、`/fapi/v2/positionRisk` 对账。
- 接 WS 录盘，回放对接 `sim.py`。
- 阶段三：C++ 内核新增对应 Session 替换 Python 执行层，风控/OMS 口径不变。
