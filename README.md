# mdreplay

`mdreplay` 把录制的 Binance Futures 行情按原始本地到达时序回放到当前 gconf SHM ABI，供
tickfeat 等消费者进行可复现的离线回放。

```text
CSV / JSONL
    │ 解析为定点 Record
    ▼
按 local_ns 全局稳定归并 → pacing / per-replay 窗口 → 按 unit 路由
    │
    ├── 1 档 book  ──▶ BookTickBoard<27>
    ├── 5/10/15/20 档 book ──▶ DepthLevelRing（capacity=32768）
    └── trade ──▶ TradeRing（8192）或 CanonicalTradeRing（32768）
```

当前 ABI 由子模块 `gconf/` 固定。所有行情 payload 的 `symbol_lid`
使用 `gconf::sym::bnFu` 的 27 币 LID。

## 时间与字段契约

输入文件名为 `*.<kind>.<format>`，例如 `SOL.book.csv`、`SOL.trade.json`。

| kind | 必填字段 | 可选字段 |
|---|---|---|
| BBO | `ts,symbol,update_id,bid_px,bid_qty,ask_px,ask_qty` | `local_ns` |
| 多档 book | BBO 字段加连续的 `bid_px_1..N-1,bid_qty_*,ask_px_*,ask_qty_*` | `local_ns` |
| trade | `ts,symbol,side,px,qty` | `trade_id,local_ns` |

- `ts` 是交易所时间，单位 ns；原样写入 SHM 的 `exch_ns`。
- `local_ns` 是原始本地接收/SHM 时间，单位 ns；用于跨路归并、时间窗和 pacing。
  省略时退化为 `ts`，严格 replay 应始终提供。
- DepthLevelRing 原样保存 `local_ns`；BookTickBoard/TradeRing 保存饱和后的
  `local_ns-ts` 到 `shm_T_ns_frac` / `shm_t_ns_frac`。
- `symbol` 接受 `SOLUSDT` 或 `SOL`，仅支持 gconf 的 Binance Futures 27 币 LID。
- trade `side` 写入 `is_buy_maker`，固定为 `0/1`；`trade_id` 写入 TradePayload `update_id`。
- 价格和数量是十进制字符串语义，按输入精度编码为 `uint32 + scale`，不经过浮点。
- book 仅接受 `1/5/10/15/20` 档。缺档、跳档或 25 档输入直接拒绝，不截断、不补齐。
- 同一输入源必须按 `local_ns` 非降序；相同时间按源序稳定归并。

CSV 首行是表头，按列名解析。JSONL 每行一个对象，价量必须是字符串；`update_id`、
`trade_id` 可为整数或十进制字符串。坏行按原因计数；未知 symbol、非法 side、非法数值和
scale 溢出不会静默混入 SHM。

## SHM 输出语义

- `BookTickBoard<27>`：每 LID 单槽 BBO；按 `update_id` latest-wins。
- `DepthLevelRing`：32768 条广播环；多档输入的每个版本均按原顺序发布，不按 `update_id`
  去重或清洗。`depth` 标记有效档数，未用尾档为零；完整保存 `exch_ns`、`local_ns` 和
  `update_id`。
- `TradeRing`：8192 条广播环；写入 `symbol_lid`、`is_buy_maker`、定点价量、交易所时间、
  延迟 fraction 和交易 `update_id`。
- `CanonicalTradeRing`：32768 条广播环；仅由显式 `output.type="canonical_trade"` 选择。
  mdreplay 不清洗、不等待、不排序，只验证正价量、非零且按 LID 递增的 trade ID 与非递减
  交易所时间，随后原样发布。输入必须已经过与生产 market preprocessor 相同的预处理。
- create 模式通过 gconf `SegSpec` 一致的 kind、entry size、capacity、schema hash 建段；attach
  模式校验 ABI。Schema 不兼容时拒绝启动。
- replay 段是被动制品，不提供 owner heartbeat；段头时间和 creator pid 归零，以保持
  `realtime=0` 下逐字节可复现。

广播环不会自行背压。普通回放超过消费者吞吐时可能覆盖旧 entry。严格快速回放应启用
`[flow_control]` sidecar：mdreplay 每个 local-time 秒批次发布后，等待消费者确认已经处理到本批
公布的 depth/trade head，再继续覆盖下一批。

## 配置契约

所有部署可变量均来自 TOML 或 CLI；SHM 档数、bridge/写入语义和 ABI 常量不是配置。

| 名称 | 类型 / 默认值 | 范围 | 来源 | 为什么是配置 |
|---|---|---|---|---|
| `realtime` | float / `1.0` | `0..1` | TOML、`--realtime` | 回放吞吐随测试环境变化 |
| `init_ts` | ns 或 UTC datetime / 自动 | 有效 epoch | TOML、`--init_ts` | 多进程实验可能需要公共时钟锚点 |
| `replays[].input.format` | string / `csv` | `csv/json/auto` | TOML | 输入制品格式随实验变化 |
| `replays[].input.dir` | path / 无 | 可读目录 | TOML | 输入位置随实验变化 |
| `replays[].input.kind` | string / `book` | `book/trade` | TOML | 每路行情角色不同 |
| `replays[].output.path` | string / 无 | 唯一 POSIX SHM 名 | TOML | 隔离实验必须换段名 |
| `replays[].output.create` | bool / `true` | bool | TOML | 新建或 attach 取决于编排方式 |
| `replays[].output.type` | string / `auto` | `auto/reconstructed_depth/canonical_trade` | TOML | 重建Top25、canonical trade与普通行情使用不同ABI |
| `replays[].start/end` | UTC datetime / 无界 | `start<=end` | TOML | 目标回放窗口随实验变化 |
| `flow_control.path` | string / 无 | POSIX SHM 名 | TOML | 严格实验必须使用隔离 sidecar |
| `flow_control.settle_delay_ms` | int / `100` | `0..5000` | TOML | local-time 批次需覆盖封桶等待 |
| `flow_control.consumer_timeout_ms` | int / `30000` | `1..600000` | TOML | 消费者故障发现时间随测试环境变化 |
| `log.level` | string / `info` | spdlog level | TOML、`--log-level` | 日志详细度是运维选择 |
| `log.progress_sec` | int / `5` | 非负 | TOML、`--progress-sec` | 进度频率随运行时长变化 |

`start/end/init_ts` 均作用于 replay 时间，即优先使用 `local_ns`，缺失时使用 `ts`。

```toml
realtime = 0.1

[[replays]]
input  = { format = "csv", dir = "/data/depth", kind = "book" }
output = { path = "/shm_replay_bn_swap_depth", create = true, type = "reconstructed_depth" }
start  = "2026-08-12 15:47:12"
end    = "2026-08-12 22:00:05"

[[replays]]
input  = { format = "csv", dir = "/data/trade", kind = "trade" }
output = { path = "/shm_replay_bn_swap_trade", create = true, type = "canonical_trade" }

[flow_control]
path = "/shm_replay_tickfeat_flow"
settle_delay_ms = 100
consumer_timeout_ms = 30000

[log]
level = "info"
progress_sec = 5
```

一个进程中的所有 `[[replays]]` 共用一条 replay 时钟，各自写独立 SHM。输出段名重复、
输入类型非法或窗口反转都会在启动期失败。

`output.type="auto"` 根据输入档数选择输出：1档使用`BookTickBoard`，2–20档使用
`DepthLevelRing`，25档使用`ReconstructedDepthLevelRing`。显式
`output.type="reconstructed_depth"`接受10、20或25档book：25档输入完整发布；
当前TFRAW03的10档输入写入同一25档容量ABI并保留`depth=10`，另兼容
`depth=20`，不会伪造未提供的更深档位。

`output.type="canonical_trade"`只接受trade输入并创建`CanonicalTradeRing<32768>`。它不会
把旧原始TradeRing数据自动变成canonical数据；乱序、重复/缺失ID、时间回退或非正价量均拒绝。

`[flow_control]` 整个 section 可选；缺失时行为与普通回放相同。启用时固定要求恰好一个
一个 depth ring 输出和一个 trade ring 输出，且两者均 `create=true`。容量从实际输出 ABI
读取，因此 strict replay 同时支持8192原始TradeRing与32768 CanonicalTradeRing。mdreplay 按 `local_ns`
秒边界发布至 `T + settle_delay_ms`，然后写入 sidecar：

```text
session_nonce, published_generation,
depth_head, trade_head, batch_publish_through_local_ns,
ack_generation, producer_heartbeat_ns, consumer_heartbeat_ns, fatal_code
```

`batch_publish_through_local_ns` 是本 generation 已发布到的精确 local-time 批次边界
（包含 `settle_delay_ms`），仅用于诊断。它不是交易所因子时间，也不是消费者 ACK 的时间戳门槛。
消费者不得等待所有 FactorBoard LID 到达该时间后才 ACK；低频 LID 可能没有新事件。严格 ACK
条件是：

1. acquire 读取新的 `published_generation`，再读取同批 `depth_head/trade_head`；
2. 两个上游 ring 均 drain 到公布 head，且 `lapped=0`；
3. 所有 owner 已消费并处理这批内部路由 frontier；
4. 本批形成的 ready factor rows 已公平计算，内部 ready backlog 为0；
5. raw/route/worker 无 fatal 后，使用相同 `session_nonce` 发布 `ack_generation`。

超时、session 不一致、lapped 或任一侧 fatal 必须设置 `fatal_code` 并失败退出，不能靠容差继续。

## 构建与验证

```bash
git submodule update --init --recursive
xmake f -m release -y
xmake build mdreplay
xmake build test
xmake run test

# Linux 跨进程 ABI E2E
bash test/booktick_e2e.sh
bash test/depth_e2e.sh
bash test/depth20_e2e.sh
bash test/flow_control_e2e.sh
bash test/trade_e2e.sh
bash test/multi_e2e.sh
bash test/multi_venue_e2e.sh
bash test/repro_e2e.sh

./build/linux/x86_64/release/mdreplay --config config.toml
```

E2E 独立 mmap gconf 段，验证 DepthLevelRing ABI、20 档尾边界、TradeRing 8192、exchange/local
时间字段、LID、side、交易 ID、归并顺序与段头 schema。

## 运行约束

- 每个源只保留一行，峰值内存不随文件长度增长；文件句柄数随文件数线性增长。
- `SIGINT/SIGTERM` 在记录边界停止并输出汇总。
- 单档 BookTickBoard 仍按 `claim_if_newer` 拒绝非递增 update ID；多档 DepthLevelRing 不清洗，
  每条输入均发布。
- `realtime=0` 不做墙钟等待；普通模式不保证消费者跟上，启用 flow control 后由批次 ACK 限制生产者。
