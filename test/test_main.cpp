// test_main.cpp — 阶段 2 纯逻辑单元测试:scale / clock / merge。
// 极简断言式(无框架,同 cpp 工程 test_core 风格);任一失败返回非零。

#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <gconf/shm/v2/booktick_board.h>
#include <gconf/shm/v2/canonical_trade_ring.h>
#include <gconf/shm/v2/trade_board.h>

#include "core/clock.hpp"
#include "core/config.hpp"
#include "core/signal.hpp"
#include "core/fixed.hpp"
#include "core/merge.hpp"
#include "core/record.hpp"
#include "core/replay_flow_control.hpp"
#include "input/csv.hpp"
#include "input/discover.hpp"
#include "input/json.hpp"
#include "input/source.hpp"
#include "output/shm.hpp"

static int g_fail = 0;
#define CHECK(cond)                                                              \
  do {                                                                           \
    if (!(cond)) {                                                               \
      std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);                \
      ++g_fail;                                                                  \
    }                                                                            \
  } while (0)

// ── 测试用源:从预置 ts 序列产出 Record ──────────────────────────────────────
namespace {
struct VectorSource : mdreplay::Source {
  std::vector<mdreplay::Record> rows;
  std::size_t                   i = 0;
  const mdreplay::Record*       peek() override { return i < rows.size() ? &rows[i] : nullptr; }
  void                          advance() override { ++i; }
};

std::unique_ptr<mdreplay::Source> make_src(std::vector<std::int64_t> ts, std::uint16_t gid) {
  auto s = std::make_unique<VectorSource>();
  for (const auto t : ts) {
    mdreplay::Record r;
    r.ts_ns = t;
    r.gid   = gid;
    s->rows.push_back(r);
  }
  return s;
}

// 流式源:skip 在消费(advance)期才归账,断言总数前先消费到耗尽。
void drain(mdreplay::Source& s) { while (s.peek()) s.advance(); }
}  // namespace

static void test_fixed() {
  using namespace mdreplay;
  std::uint32_t out[4];
  // 价对:公共 scale = 组内最大小数位
  {
    const std::string_view in[] = {"68.8", "68.85"};
    const auto sc = encode_group(in, out);
    CHECK(sc.has_value() && *sc == 2);
    CHECK(out[0] == 6880 && out[1] == 6885);  // 68.8→6880@s2, 68.85→6885
  }
  // 去尾零不计入精度
  {
    const std::string_view in[] = {"68.8400"};
    const auto sc = encode_group(in, out);
    CHECK(sc.has_value() && *sc == 2 && out[0] == 6884);
  }
  // 整数 → scale 0
  {
    const std::string_view in[] = {"69"};
    const auto sc = encode_group(in, out);
    CHECK(sc.has_value() && *sc == 0 && out[0] == 69);
  }
  // 小价高精度
  {
    const std::string_view in[] = {"0.00012345"};
    const auto sc = encode_group(in, out);
    CHECK(sc.has_value() && *sc == 8 && out[0] == 12345);
  }
  // 溢出自动降 scale:68000.12345678 在 s8 为 6.8e12>u32 → 降到 s4(6.8e8<u32)
  {
    const std::string_view in[] = {"68000.12345678"};
    const auto sc = encode_group(in, out);
    CHECK(sc.has_value() && *sc == 4 && out[0] == 680001234);
  }
  CHECK(!encode_group(std::array<std::string_view, 1>{"6a.5"}, out).has_value());  // 非法
  CHECK(!encode_group(std::array<std::string_view, 1>{"-1.0"}, out).has_value());  // 负
  // 超长整数部分:不得 uint64 回绕静默产错值,须判 ScaleOverflow(不 fits)
  CHECK(!encode_group(std::array<std::string_view, 1>{"99999999999999999999999"}, out).has_value());
  CHECK(decimals_of("1.230") == 2);
  CHECK(decimals_of("5") == 0);
  CHECK(decimals_of("0.001") == 3);
}

static void test_clock() {
  using namespace mdreplay;
  Clock c0(0.0);
  CHECK(c0.offset_ns(123) == 0);  // realtime 0 + 未锚定 → 0

  std::atomic<bool> never{false};
  Clock c(1.0);
  CHECK(!c.started());
  c.pace_to(1000, never);  // realtime=1 首拍:墙钟原点=now、ts0=首事件,偏移 0 立即返回
  CHECK(c.started());
  CHECK(c.offset_ns(1000) == 0);     // ts0 本身偏移 0
  CHECK(c.offset_ns(2000) == 1000);  // 绝对量:(2000-1000)×1.0
  CHECK(c.offset_ns(5000) == 4000);  // 不累积漂移,仍按绝对差

  Clock h(0.5);
  h.pace_to(0, never);
  CHECK(h.offset_ns(1000) == 500);  // 0.5× 延迟 → 2× 实时
}

// 优雅退出:信号→标志 + pacing 可被 stop 立即打断(否则长间隔下 Ctrl-C 要等满间隔)。
static void test_signal() {
  using namespace mdreplay;
  using namespace std::chrono;

  g_stop_requested.store(false);
  install_signal_handlers();
  std::raise(SIGINT);   // 已装处理器 → 置标志而非终止进程
  CHECK(stop_requested());
  g_stop_requested.store(false);
  std::raise(SIGTERM);
  CHECK(stop_requested());

  // stop=true 时,pace_to 对"很久以后"的事件应立即返回(不睡满)。
  std::atomic<bool> stop{true};
  Clock             c(1.0);
  c.pace_to(0, stop);                       // 锚定
  const auto t0 = steady_clock::now();
  c.pace_to(10'000'000'000, stop);          // 10s 后的事件,但 stop=true → 立即返回
  CHECK(steady_clock::now() - t0 < milliseconds(200));

  g_stop_requested.store(false);            // 复位,免污染后续测试
}

// 单 unit 便捷:全部源归 unit 0,一个窗口。
static std::vector<std::size_t> all_unit0(std::size_t n) { return std::vector<std::size_t>(n, 0); }
static std::vector<std::pair<std::int64_t, std::int64_t>> one_window(std::int64_t s, std::int64_t e) {
  return {{s, e}};
}

static void test_merge() {
  using namespace mdreplay;
  // 两源交错 → 全局有序
  {
    std::vector<std::unique_ptr<Source>> s;
    s.push_back(make_src({100, 103, 105}, 1));
    s.push_back(make_src({101, 102, 106}, 2));
    Merger m(std::move(s), all_unit0(2), one_window(kNoStart, kNoEnd));
    std::vector<std::int64_t> out;
    while (auto r = m.next()) out.push_back(r->rec.ts_ns);
    CHECK((out == std::vector<std::int64_t>{100, 101, 102, 103, 105, 106}));
  }
  // local_ns 存在时按原始到达顺序归并，交易所时间只作为 SHM payload。
  {
    auto left = std::make_unique<VectorSource>();
    Record first;
    first.ts_ns = 200;
    first.local_ns = 1'000;
    left->rows.push_back(first);
    auto right = std::make_unique<VectorSource>();
    Record second;
    second.ts_ns = 100;
    second.local_ns = 2'000;
    right->rows.push_back(second);
    std::vector<std::unique_ptr<Source>> sources;
    sources.push_back(std::move(left));
    sources.push_back(std::move(right));
    Merger merger(
        std::move(sources), all_unit0(2), one_window(kNoStart, kNoEnd)
    );
    std::vector<std::int64_t> exchange_times;
    while (auto row = merger.next()) {
      exchange_times.push_back(row->rec.ts_ns);
    }
    CHECK((exchange_times == std::vector<std::int64_t>{200, 100}));
  }
  // 同 ts → 源序 tiebreak(src0 先于 src1)
  {
    std::vector<std::unique_ptr<Source>> s;
    s.push_back(make_src({100, 200}, 10));  // src0
    s.push_back(make_src({100, 200}, 20));  // src1
    Merger m(std::move(s), all_unit0(2), one_window(kNoStart, kNoEnd));
    std::vector<std::uint16_t> gids;
    while (auto r = m.next()) gids.push_back(r->rec.gid);
    CHECK((gids == std::vector<std::uint16_t>{10, 20, 10, 20}));
  }
  // 时间窗闭区间 [200,300]
  {
    std::vector<std::unique_ptr<Source>> s;
    s.push_back(make_src({100, 200, 300, 400}, 1));
    Merger m(std::move(s), all_unit0(1), one_window(200, 300));
    std::vector<std::int64_t> w;
    while (auto r = m.next()) w.push_back(r->rec.ts_ns);
    CHECK((w == std::vector<std::int64_t>{200, 300}));
  }
  // 窗口空集(start 高于全部)
  {
    std::vector<std::unique_ptr<Source>> s;
    s.push_back(make_src({100, 200}, 1));
    Merger m(std::move(s), all_unit0(1), one_window(500, kNoEnd));
    CHECK(!m.next().has_value());
  }
  // 多 unit:src0→unit0、src1→unit1;全局有序 + 每条带正确 unit + per-unit 窗口各管各
  {
    std::vector<std::unique_ptr<Source>> s;
    s.push_back(make_src({100, 200, 300}, 11));  // src0 → unit0,窗口 [150,250]
    s.push_back(make_src({120, 220, 320}, 22));  // src1 → unit1,窗口无界
    Merger m(std::move(s), std::vector<std::size_t>{0, 1},
             std::vector<std::pair<std::int64_t, std::int64_t>>{{150, 250}, {kNoStart, kNoEnd}});
    std::vector<std::pair<std::int64_t, std::size_t>> got;  // (ts, unit)
    while (auto r = m.next()) got.emplace_back(r->rec.ts_ns, r->unit);
    // unit0 只剩 200(100<150 跳过、300>250 丢);unit1 全保留;全局按 ts 升序
    CHECK((got == std::vector<std::pair<std::int64_t, std::size_t>>{
                      {120, 1}, {200, 0}, {220, 1}, {320, 1}}));
  }
  // 跨 unit 同 ts → tiebreak 严格按 unit-major 源下标(可复现命根:同 ts 谁先出必须确定)
  {
    std::vector<std::unique_ptr<Source>> s;
    s.push_back(make_src({200, 200}, 11));  // src0 → unit0(全在同一 ts 200)
    s.push_back(make_src({200, 200}, 22));  // src1 → unit1
    Merger m(std::move(s), std::vector<std::size_t>{0, 1},
             std::vector<std::pair<std::int64_t, std::int64_t>>{{kNoStart, kNoEnd}, {kNoStart, kNoEnd}});
    std::vector<std::size_t> units;
    while (auto r = m.next()) units.push_back(r->unit);
    // 同 ts:源下标小(unit0)先于源下标大(unit1),逐条交替不乱 → 确定序
    CHECK((units == std::vector<std::size_t>{0, 0, 1, 1}));
  }
}

static void test_config() {
  using namespace mdreplay;
  // happy:顶层 realtime + 单路 [[replays]](input/output inline 表 + per-replay 窗口)
  {
    const auto c = parse_config(toml::parse(R"(
      realtime = 0.5
      [[replays]]
      input  = { format = "csv", dir = "d", kind = "trade" }
      output = { path = "/s", create = true }
    )"));
    CHECK(c.has_value());
    CHECK(c->realtime == 0.5);
    CHECK(c->replays.size() == 1);
    CHECK(c->replays[0].input.dir == "d" && c->replays[0].input.kind == "trade");
    CHECK(c->replays[0].output.path == "/s");
    CHECK(c->replays[0].output.type == "auto");
    CHECK(c->replays[0].start_ns == kNoStart && c->replays[0].end_ns == kNoEnd);  // 空窗口 → 无界
    CHECK(!c->init_ts);  // 没配 init_ts → 自动
  }
  // 多路:两路各自 input/output;路由/校验靠 output.path 两两不同
  {
    const auto c = parse_config(toml::parse(R"(
      [[replays]]
      input  = { dir = "a", kind = "book" }
      output = { path = "/a" }
      [[replays]]
      input  = { dir = "b", kind = "trade" }
      output = { path = "/b" }
    )"));
    CHECK(c.has_value() && c->replays.size() == 2);
    CHECK(c->replays[0].output.path == "/a" && c->replays[1].input.kind == "trade");
  }
  // 坏 realtime / 缺 path / 坏 kind / 空 replays / output.path 重复 / 缺 input 或 output / start>end
  CHECK(!parse_config(toml::parse("realtime=2.0\n[[replays]]\ninput={dir=\"d\",kind=\"book\"}\noutput={path=\"/s\"}")).has_value());
  CHECK(!parse_config(toml::parse("[[replays]]\ninput={dir=\"d\",kind=\"book\"}\noutput={create=true}")).has_value());  // 缺 path
  CHECK(!parse_config(toml::parse("[[replays]]\ninput={dir=\"d\",kind=\"xxx\"}\noutput={path=\"/s\"}")).has_value());   // 坏 kind
  CHECK(!parse_config(toml::parse("realtime=1.0")).has_value());                                                       // 空 replays
  CHECK(!parse_config(toml::parse("[[replays]]\ninput={dir=\"a\",kind=\"book\"}\noutput={path=\"/x\"}\n[[replays]]\ninput={dir=\"b\",kind=\"book\"}\noutput={path=\"/x\"}")).has_value());  // path 重复
  CHECK(!parse_config(toml::parse("[[replays]]\noutput={path=\"/s\"}")).has_value());                                  // 缺 input
  CHECK(!parse_config(toml::parse("[[replays]]\ninput={dir=\"d\",kind=\"book\"}\noutput={path=\"/s\"}\nstart=\"2026-06-23 02:00:00\"\nend=\"2026-06-23 01:00:00\"")).has_value());  // start>end
  CHECK(!parse_config(toml::parse("[[replays]]\ninput={dir=\"d\",format=\"parquet\",kind=\"book\"}\noutput={path=\"/s\"}")).has_value());  // 坏 format
  CHECK(parse_config(toml::parse("[[replays]]\ninput={dir=\"d\",format=\"auto\",kind=\"book\"}\noutput={path=\"/s\"}")).has_value());      // auto 受支持
  CHECK(parse_config(toml::parse("[[replays]]\ninput={dir=\"d\",kind=\"book\"}\noutput={path=\"/s\",type=\"reconstructed_depth\"}")).has_value());
  CHECK(!parse_config(toml::parse("[[replays]]\ninput={dir=\"d\",kind=\"trade\"}\noutput={path=\"/s\",type=\"reconstructed_depth\"}")).has_value());
  CHECK(parse_config(toml::parse("[[replays]]\ninput={dir=\"d\",kind=\"trade\"}\noutput={path=\"/s\",type=\"canonical_trade\"}")).has_value());
  CHECK(!parse_config(toml::parse("[[replays]]\ninput={dir=\"d\",kind=\"book\"}\noutput={path=\"/s\",type=\"canonical_trade\"}")).has_value());
  CHECK(!parse_config(toml::parse("[[replays]]\ninput={dir=\"d\",kind=\"book\"}\noutput={path=\"/s\",type=\"guessed\"}")).has_value());
  CHECK(parse_config(toml::parse("[[replays]]\ninput={dir=\"d\",kind=\"book\"}\noutput={path=\"/s\"}\nstart=\"2026-06-23 01:00:00\"\nend=\"2026-06-23 01:00:00\"")).has_value());  // start==end 单点窗放行
  // per-replay datetime 窗口 → 整秒 ns
  {
    const auto c = parse_config(toml::parse(R"(
      [[replays]]
      input  = { dir = "d", kind = "book" }
      output = { path = "/s" }
      start  = "2026-06-23 00:00:00"
    )"));
    CHECK(c.has_value());
    const auto s = c->replays[0].start_ns;
    CHECK(s != kNoStart && s > 0 && s % 1'000'000'000LL == 0);
  }
  CHECK(!parse_config(toml::parse("[[replays]]\ninput={dir=\"d\",kind=\"book\"}\noutput={path=\"/s\"}\nstart=\"bad\"")).has_value());  // 坏 datetime

  // flow_control section 可选；存在时 path 必填，延迟和超时使用固定默认值。
  {
    const auto c = parse_config(toml::parse(R"(
      [[replays]]
      input  = { dir = "depth", kind = "book" }
      output = { path = "/depth" }
      [[replays]]
      input  = { dir = "trade", kind = "trade" }
      output = { path = "/trade" }
      [flow_control]
      path = "/replay_flow"
    )"));
    CHECK(c.has_value() && c->flow_control.has_value());
    CHECK(c->flow_control->path == "/replay_flow");
    CHECK(c->flow_control->settle_delay_ms == 100);
    CHECK(c->flow_control->consumer_timeout_ms == 30'000);
  }
  CHECK(!parse_config(toml::parse(R"(
    [[replays]]
    input={dir="d",kind="book"}
    output={path="/s"}
    [flow_control]
    path=""
  )")).has_value());
  CHECK(!parse_config(toml::parse(R"(
    [[replays]]
    input={dir="d",kind="book"}
    output={path="/s"}
    [flow_control]
    path="/flow"
    settle_delay_ms=5001
  )")).has_value());
  CHECK(!parse_config(toml::parse(R"(
    [[replays]]
    input={dir="d",kind="book"}
    output={path="/s"}
    [flow_control]
    path="/flow"
    consumer_timeout_ms=0
  )")).has_value());
  CHECK(!parse_config(toml::parse(R"(
    [[replays]]
    input={dir="d",kind="book"}
    output={path="/same"}
    [flow_control]
    path="/same"
  )")).has_value());
}

static void test_replay_flow_control() {
  using namespace mdreplay;
  namespace v2 = gconf::shm::v2;
  CHECK(ceil_local_second_ns(1'000'000'000) == 1'000'000'000);
  CHECK(ceil_local_second_ns(1'000'000'001) == 2'000'000'000);

  v2::ReplayFlowControl control{};
  v2::seg_stamp<v2::ReplayFlowControl>(control, 1);
  ReplayFlowRuntime runtime;
  FlowControlCfg config{
      .path = "/test_flow",
      .settle_delay_ms = 100,
      .consumer_timeout_ms = 100};
  initialize_replay_flow_runtime(runtime, control, config);
  const std::uint64_t session = runtime.session_nonce;
  std::atomic<bool> stop{false};
  std::jthread consumer([&] {
    while (control.body.published_generation.load(std::memory_order_acquire)
           == 0) {
      std::this_thread::yield();
    }
    CHECK(v2::acknowledge_replay_generation(
        control, session, 1, flow_unix_time_ns()));
  });
  CHECK(publish_replay_batch_and_wait(
      runtime, 12, 34, 5'000'000'000, stop));
  CHECK(control.body.depth_head.load() == 12);
  CHECK(control.body.trade_head.load() == 34);
  CHECK(control.body.batch_publish_through_local_ns.load()
        == 5'000'000'000);
  CHECK(control.body.ack_generation.load() == 1);

  v2::ReplayFlowControl timeout_control{};
  v2::seg_stamp<v2::ReplayFlowControl>(timeout_control, 1);
  ReplayFlowRuntime timeout_runtime;
  config.consumer_timeout_ms = 1;
  initialize_replay_flow_runtime(timeout_runtime, timeout_control, config);
  CHECK(!publish_replay_batch_and_wait(
      timeout_runtime, 1, 1, 1'000'000'000, stop));
  CHECK(v2::replay_fatal_code(timeout_control)
        == v2::ReplayFlowFatalCode::ConsumerTimeout);
}

static void test_e2e() {
  using namespace mdreplay;
  namespace v2 = gconf::shm::v2;

  // book sink → BookTickBoard 读回(含 update_id 真值、symbol_lid)
  {
    auto     board = std::make_unique<ReplayBookTickBoard>();
    BookSink sink(board.get());
    Record   r;
    r.kind = Kind::Book; r.ts_ns = 1000; r.local_ns = 1100;
    r.update_id = 555; r.gid = 19;  // SOLUSDT lid
    r.price_scale = 2; r.qty_scale = 2;
    r.bid_px[0] = 6884; r.bid_qty[0] = 190667; r.ask_px[0] = 6885; r.ask_qty[0] = 126072;
    CHECK(sink.write(r).has_value());
    v2::BookTickBoardSlot out;
    CHECK(board->slot[19].read(out));
    CHECK(out.exch_ns == 1000 && out.update_id == 555 && out.bid_px == 6884 && out.ask_px == 6885 &&
          out.symbol_lid == 19 && out.price_scale == 2
          && out.shm_T_ns_frac == 100);
    // claim_if_newer:更旧的 update_id 不覆盖
    Record stale = r; stale.update_id = 100; stale.bid_px[0] = 9999;
    CHECK(sink.write(stale).has_value());
    CHECK(board->slot[19].read(out) && out.update_id == 555 && out.bid_px == 6884);  // 仍是新版
    CHECK(sink.deduped() == 1);  // 非递增 update_id 被去重、计入 deduped(可观测,而非静默)
  }
  // trade sink → Ring drain
  {
    auto      ring = std::make_unique<v2::TradeRing>();
    v2::seg_init(ring->hdr, v2::SegSpec<v2::TradeRing>::kind,
                 v2::SegSpec<v2::TradeRing>::entry_size,
                 v2::SegSpec<v2::TradeRing>::capacity,
                 v2::SegSpec<v2::TradeRing>::schema_hash, 0);
    TradeSink sink(ring.get());
    Record    r;
    r.kind = Kind::Trade; r.ts_ns = 2000; r.local_ns = 2200;
    r.gid = 19; r.side = 1; r.trade_id = 987;
    r.price_scale = 2; r.qty_scale = 2; r.px = 6884; r.qty = 2902;
    CHECK(sink.write(r).has_value());
    std::uint64_t tail = 0;
    int           n = 0;
    std::int64_t  ts = 0;
    std::uint32_t px = 0;
    std::uint8_t  side = 9;
    std::uint16_t lid = 0;
    std::uint32_t shm_fraction = 0;
    std::uint64_t update_id = 0;
    ring->drain(tail, [&](const v2::TradePayload& p) {
      ++n;
      ts = p.exch_ns;
      px = p.px;
      side = p.is_buy_maker;
      lid = p.symbol_lid;
      shm_fraction = p.shm_t_ns_frac;
      update_id = p.update_id;
    });
    CHECK(n == 1 && ts == 2000 && px == 6884 && side == 1);
    CHECK(lid == 19 && shm_fraction == 200 && update_id == 987);
  }
  // canonical trade sink preserves validated input and rejects regressions.
  {
    auto ring = std::make_unique<v2::CanonicalTradeRing>();
    v2::seg_init(ring->hdr, v2::SegSpec<v2::CanonicalTradeRing>::kind,
                 v2::SegSpec<v2::CanonicalTradeRing>::entry_size,
                 v2::SegSpec<v2::CanonicalTradeRing>::capacity,
                 v2::SegSpec<v2::CanonicalTradeRing>::schema_hash, 0);
    CanonicalTradeSink sink(ring.get());
    Record first;
    first.kind = Kind::Trade;
    first.ts_ns = 1'000'000'000;
    first.local_ns = 1'000'000'200;
    first.gid = 19;
    first.trade_id = 658'247'265;
    first.px = 4'104;
    first.qty = 465;
    CHECK(sink.write(first).has_value());
    Record second = first;
    second.trade_id = 658'247'266;
    second.qty = 3'855;
    CHECK(sink.write(second).has_value());
    CHECK(ring->head.load(std::memory_order_acquire) == 2);
    Record regressed = second;
    regressed.trade_id = 658'247'265;
    CHECK(!sink.write(regressed).has_value());
    Record zero = second;
    zero.trade_id += 1;
    zero.px = 0;
    zero.qty = 0;
    CHECK(!sink.write(zero).has_value());
    Record timestamp_regression = second;
    timestamp_regression.trade_id += 1;
    timestamp_regression.ts_ns -= 1;
    CHECK(!sink.write(timestamp_regression).has_value());
  }
  // csv 解析(临时文件):编码正确 + 未知符号跳过
  {
    namespace fs = std::filesystem;
    const std::string dir = "test_tmp";
    fs::create_directories(dir);
    {
      std::ofstream o(dir + "/x_SOLUSDT.book.csv");
      o << "ts,symbol,update_id,bid_px,bid_qty,ask_px,ask_qty,local_ns\n";
      o << "1000,SOL,555,68.84,1906.67,68.85,1260.72,1100\n";
      o << "2000,BADSYM,556,1,2,3,4,2100\n";  // 未知符号 → 跳
    }
    SkipStats   skips;
    const auto  src = load_csv_source(dir + "/x_SOLUSDT.book.csv", Kind::Book, skips);
    CHECK(src.has_value());
    const Record* r = (*src)->peek();
    CHECK(r && r->ts_ns == 1000 && r->local_ns == 1100 && r->gid == 19
          && r->update_id == 555 && r->price_scale == 2 && r->depth == 1);
    CHECK(r->bid_px[0] == 6884 && r->ask_px[0] == 6885 && r->bid_qty[0] == 190667 && r->ask_qty[0] == 126072);
    if (src.has_value()) drain(**src);  // 消费余下 → BADSYM 计入 skip
    CHECK(skips.total() == 1 && skips.count(SkipReason::UnknownSymbol) == 1);  // BADSYM 分类正确
    fs::remove_all(dir);
  }
}

// 手写 CSV 解析(input/csv.hpp)的引号能力:带引号/转义字段正确解析(朴素 split 会把引号留在值里 →
// fixed.hpp 拒为非数字 → 整行静默跳)。同时验证列数不符的 ragged 行仍计数跳过。
static void test_csv_quoting() {
  using namespace mdreplay;
  namespace fs = std::filesystem;
  const std::string dir = "test_tmp_quote";
  fs::create_directories(dir);
  const std::string p = dir + "/q.trade.csv";
  {
    std::ofstream f(p);
    f << "ts,symbol,side,px,qty\n";
    f << "100,\"SOLUSDT\",0,\"68.84\",\"1906.67\"\n";  // 全字段带引号
    f << "200,SOLUSDT,1,69.00,5\n";                     // 普通行
    f << "300,SOLUSDT,1,69\n";                          // 列数不足 → 跳
  }
  SkipStats   sk;
  const auto  src = load_csv_source(p, Kind::Trade, sk);
  CHECK(src.has_value());
  if (src.has_value()) {
    const Record* r0 = (*src)->peek();
    CHECK(r0 && r0->ts_ns == 100 && r0->gid == 19 && r0->side == 0);
    CHECK(r0 && r0->px == 6884 && r0->price_scale == 2 && r0->qty == 190667 && r0->qty_scale == 2);
    (*src)->advance();
    const Record* r1 = (*src)->peek();
    CHECK(r1 && r1->ts_ns == 200 && r1->side == 1 && r1->px == 69 && r1->price_scale == 0);
    (*src)->advance();
    CHECK((*src)->peek() == nullptr);  // 第 3 行跳过后耗尽
  }
  CHECK(sk.total() == 1 && sk.count(SkipReason::Malformed) == 1);  // 消费完:仅第 3 行(列数不符)被跳
  fs::remove_all(dir);
}

// M1:跳过路径分原因归类(bad_ts / bad_field=side / bad_number),与 UnknownSymbol(test_e2e)、
// Malformed(test_csv_quoting)合起来覆盖全部 SkipReason 的可达分支。
static void test_skip_reasons() {
  using namespace mdreplay;
  namespace fs = std::filesystem;
  const std::string dir = "test_tmp_skip";
  fs::create_directories(dir);
  const std::string p = dir + "/s.trade.csv";
  {
    std::ofstream f(p);
    f << "ts,symbol,side,px,qty\n";
    f << "100,SOLUSDT,0,68.84,5\n";    // 好行
    f << "abc,SOLUSDT,0,68.84,5\n";    // ts 非整数 → bad_ts
    f << "200,SOLUSDT,7,68.84,5\n";    // side 非 0/1 → bad_field
    f << "300,SOLUSDT,0,6x.8,5\n";     // px 非数字 → bad_number
  }
  SkipStats   sk;
  const auto  src = load_csv_source(p, Kind::Trade, sk);
  CHECK(src.has_value());
  const Record* r = src.has_value() ? (*src)->peek() : nullptr;
  CHECK(r && r->ts_ns == 100);  // 唯一好行留下(首条)
  if (src.has_value()) drain(**src);  // 消费余下 3 坏行 → 计入 skip
  CHECK(sk.total() == 3);
  CHECK(sk.count(SkipReason::BadTimestamp) == 1);
  CHECK(sk.count(SkipReason::BadField) == 1);
  CHECK(sk.count(SkipReason::BadNumber) == 1);
  fs::remove_all(dir);
}

// 五档:depth=5 解析全 5 档、csv 往返无损(输出端 depth>1 走 DepthLevelRing);
// 档数只认 {1,5,10,15,20,25}——残缺档(只到 _2)须 BookDepthUnsupported 失败(不截断)。
static void test_book_depth5() {
  using namespace mdreplay;
  namespace fs = std::filesystem;
  const std::string dir = "test_tmp_d5";
  fs::create_directories(dir);
  const std::string p = dir + "/d5.book.csv";
  {
    std::ofstream o(p);
    o << "ts,symbol,update_id,bid_px,bid_qty,ask_px,ask_qty,bid_px_1,bid_qty_1,ask_px_1,ask_qty_1,"
         "bid_px_2,bid_qty_2,ask_px_2,ask_qty_2,bid_px_3,bid_qty_3,ask_px_3,ask_qty_3,"
         "bid_px_4,bid_qty_4,ask_px_4,ask_qty_4\n";
    o << "1000,SOLUSDT,555,68.84,10,68.85,20,68.83,11,68.86,21,68.82,12,68.87,22,"
         "68.81,13,68.88,23,68.80,14,68.89,24\n";
  }
  // 5 档表头 → 自动识别 depth=5，逐档正确。
  {
    SkipStats  sk;
    const auto src = load_csv_source(p, Kind::Book, sk);
    CHECK(src.has_value() && sk.total() == 0);
    const Record* r = src.has_value() ? (*src)->peek() : nullptr;
    CHECK(r && r->depth == 5 && r->update_id == 555 && r->price_scale == 2 && r->qty_scale == 0);
    CHECK(r && r->bid_px[0] == 6884 && r->ask_px[0] == 6885);   // 最优档
    CHECK(r && r->bid_px[4] == 6880 && r->ask_px[4] == 6889);   // 第 5 档
    CHECK(r && r->bid_qty[4] == 14 && r->ask_qty[4] == 24);
  }
  // 1 档表头 → 自动识别 depth=1(正常,非报错)
  {
    const std::string p1 = dir + "/bbo.book.csv";
    { std::ofstream o(p1); o << "ts,symbol,update_id,bid_px,bid_qty,ask_px,ask_qty\n1,SOLUSDT,7,1,1,1,1\n"; }
    SkipStats  sk;
    const auto src = load_csv_source(p1, Kind::Book, sk);
    CHECK(src.has_value() && sk.total() == 0);
    const Record* r = src.has_value() ? (*src)->peek() : nullptr;
    CHECK(r && r->depth == 1 && r->update_id == 7 && r->bid_px[0] == 1);
  }
  // 残缺档(只到 _2,缺 _3/_4)→ 既非 1 也非 5 → 整文件拒绝(不截断),错误类型 BookDepthUnsupported(自描述)
  {
    const std::string p2 = dir + "/partial.book.csv";
    { std::ofstream o(p2);
      o << "ts,symbol,update_id,bid_px,bid_qty,ask_px,ask_qty,bid_px_1,bid_qty_1,ask_px_1,ask_qty_1,"
           "bid_px_2,bid_qty_2,ask_px_2,ask_qty_2\n1,SOLUSDT,1,1,1,1,1,1,1,1,1,1,1,1,1\n"; }
    SkipStats  sk;
    const auto src = load_csv_source(p2, Kind::Book, sk);
    CHECK(!src.has_value());
    CHECK(!src.has_value() && src.error() == Error::BookDepthUnsupported);  // 区别于缺列的 CsvSchema
  }
  fs::remove_all(dir);
}

// init_ts:手动数据原点(对齐到首拍墙钟 now)。构造即定 ts0,早于 ts0 的事件偏移钳到 0;缺省=自动锚首事件。
static void test_init_ts() {
  using namespace mdreplay;
  std::atomic<bool> never{false};

  // 手动 init_ts=1000:ts0 构造即定,offset 相对它算
  Clock c(1.0, std::optional<std::int64_t>{1000});
  CHECK(c.offset_ns(1000) == 0);      // ts0 本身偏移 0
  CHECK(c.offset_ns(3000) == 2000);   // (3000-1000)×1
  CHECK(c.offset_ns(500) == 0);       // 早于 ts0 → 钳到 0(立即播,不回到过去)
  c.pace_to(2000, never);             // 首拍后 ts0 仍=1000(不被首事件覆盖)
  CHECK(c.started() && c.offset_ns(2000) == 1000);

  // realtime=0.5(2× 速)
  Clock h(0.5, std::optional<std::int64_t>{1000});
  CHECK(h.offset_ns(3000) == static_cast<std::int64_t>((3000 - 1000) * 0.5));

  // 无 init_ts:自动锚首个被回放事件
  Clock a(1.0);
  a.pace_to(5000, never);
  CHECK(a.offset_ns(5000) == 0 && a.offset_ns(6000) == 1000);

  // realtime=0:尽快,offset 恒 0(纯逻辑序、可复现)
  Clock z(0.0, std::optional<std::int64_t>{1000});
  CHECK(z.offset_ns(9999) == 0);

  // config:顶层 init_ts(ns 写法)
  {
    const auto t = toml::parse(
        "init_ts = 1000\n[[replays]]\ninput={dir=\"d\",kind=\"book\"}\noutput={path=\"/s\"}\n");
    const auto cfg = parse_config(t);
    CHECK(cfg.has_value() && cfg->init_ts && *cfg->init_ts == 1000);
  }
  // config:datetime 写法,值 = parse_datetime_ns 口径
  {
    const auto t = toml::parse(
        "init_ts = \"2026-06-23 08:00:00\"\n[[replays]]\ninput={dir=\"d\",kind=\"book\"}\noutput={path=\"/s\"}\n");
    const auto cfg = parse_config(t);
    CHECK(cfg.has_value() && cfg->init_ts && *cfg->init_ts == *parse_datetime_ns("2026-06-23 08:00:00", 0));
  }
  // 坏 init_ts → ConfigInvalid
  CHECK(!parse_config(toml::parse(
      "init_ts = \"bad\"\n[[replays]]\ninput={dir=\"d\",kind=\"book\"}\noutput={path=\"/s\"}\n")).has_value());
  // 不写 init_ts → nullopt(自动)
  {
    const auto t   = toml::parse("[[replays]]\ninput={dir=\"d\",kind=\"trade\"}\noutput={path=\"/s\"}\n");
    const auto cfg = parse_config(t);
    CHECK(cfg.has_value() && !cfg->init_ts);
  }
}

// format=auto:目录里只一种格式 → 识别;两种并存或都没有 → nullopt(自描述报错由 detect 内部打)。
static void test_format_auto() {
  using namespace mdreplay;
  namespace fs = std::filesystem;
  const std::string dir = "test_tmp_auto";
  fs::create_directories(dir);
  const auto write = [&](const std::string& name, const char* body) {
    std::ofstream o(dir + "/" + name);
    o << body;
  };

  // 仅 csv → 识别 csv
  write("a.book.csv", "ts,symbol,bid_px,bid_qty,ask_px,ask_qty\n1,SOLUSDT,1,1,1,1\n");
  {
    const auto f = detect_input_format(dir, Kind::Book);
    CHECK(f.has_value() && *f == "csv");
  }
  // 加一个 json → csv/json 并存 → 歧义,nullopt
  write("a.book.json", "{\"ts\":1,\"symbol\":\"SOLUSDT\",\"bid_px\":\"1\",\"bid_qty\":\"1\",\"ask_px\":\"1\",\"ask_qty\":\"1\"}\n");
  CHECK(!detect_input_format(dir, Kind::Book).has_value());
  // trade 这个 kind 一个文件都没有 → nullopt
  CHECK(!detect_input_format(dir, Kind::Trade).has_value());
  // 删掉 csv,只剩 json → 识别 json
  fs::remove(dir + "/a.book.csv");
  {
    const auto f = detect_input_format(dir, Kind::Book);
    CHECK(f.has_value() && *f == "json");
  }
  fs::remove_all(dir);
}

// 多档输入喂 BookSink → BookTickBoard 只落最优档(L0,截断),不串档、带 update_id 真值。
static void test_book_l0_to_shm() {
  using namespace mdreplay;
  namespace v2 = gconf::shm::v2;
  Record r;
  r.kind = Kind::Book; r.ts_ns = 3000; r.update_id = 42; r.gid = 19;
  r.price_scale = 2; r.qty_scale = 0; r.depth = 5;
  for (std::size_t k = 0; k < 5; ++k) {
    r.bid_px[k] = 6884 - k; r.bid_qty[k] = 10 + k; r.ask_px[k] = 6885 + k; r.ask_qty[k] = 20 + k;
  }
    auto     board = std::make_unique<ReplayBookTickBoard>();
  BookSink sink(board.get());
  CHECK(sink.write(r).has_value());
  v2::BookTickBoardSlot out;
  CHECK(board->slot[19].read(out));
  CHECK(out.exch_ns == 3000 && out.update_id == 42 && out.bid_px == 6884 && out.ask_px == 6885);  // 仅 L0
}

// json 逐行混档输入:行间可不同档(5 档行 + 1 档行混排),各按自身档数解析;均需 update_id。
static void test_json_depth5() {
  using namespace mdreplay;
  namespace fs = std::filesystem;
  const std::string dir = "test_tmp_jd5";
  fs::create_directories(dir);
  {
    const std::string p = dir + "/mix.book.json";
    { std::ofstream o(p);
      o << R"({"ts":1,"local_ns":101,"symbol":"SOLUSDT","update_id":11,"bid_px":"1","bid_qty":"1","ask_px":"1","ask_qty":"1",)"
           R"("bid_px_1":"1","bid_qty_1":"1","ask_px_1":"1","ask_qty_1":"1",)"
           R"("bid_px_2":"1","bid_qty_2":"1","ask_px_2":"1","ask_qty_2":"1",)"
           R"("bid_px_3":"1","bid_qty_3":"1","ask_px_3":"1","ask_qty_3":"1",)"
           R"("bid_px_4":"1","bid_qty_4":"1","ask_px_4":"1","ask_qty_4":"1"})" << "\n";
      o << R"({"ts":2,"symbol":"SOLUSDT","update_id":"12","bid_px":"2","bid_qty":"2","ask_px":"2","ask_qty":"2"})" << "\n"; }  // update_id 字符串型(容忍)
    SkipStats  sk;
    const auto src = load_json_source(p, Kind::Book, sk);
    CHECK(src.has_value() && sk.total() == 0);
    const Record* r0 = src.has_value() ? (*src)->peek() : nullptr;
    CHECK(r0 && r0->ts_ns == 1 && r0->local_ns == 101
          && r0->depth == 5 && r0->update_id == 11);  // 数字型
    if (src.has_value()) (*src)->advance();
    const Record* r1 = src.has_value() ? (*src)->peek() : nullptr;
    CHECK(r1 && r1->ts_ns == 2 && r1->depth == 1 && r1->update_id == 12);  // 字符串型 "12" → 12
  }
  {
    const std::string path = dir + "/trade.trade.json";
    {
      std::ofstream output(path);
      output << R"({"ts":10,"local_ns":25,"symbol":"SOL","side":1,"px":"68.85","qty":"0.125","trade_id":"987"})"
             << '\n';
    }
    SkipStats skips;
    const auto source = load_json_source(path, Kind::Trade, skips);
    CHECK(source.has_value() && skips.total() == 0);
    const Record* record = source.has_value() ? (*source)->peek() : nullptr;
    CHECK(record && record->ts_ns == 10 && record->local_ns == 25
          && record->gid == 19 && record->side == 1 && record->trade_id == 987);
  }
  fs::remove_all(dir);
}

// 边界:量 ×10^scale 越 u32 → ScaleOverflow 分类;5 档行中任一价非法 → BadNumber 分类(整行跳)。
static void test_overflow_and_badvalue() {
  using namespace mdreplay;
  namespace fs = std::filesystem;
  const std::string dir = "test_tmp_ovf";
  fs::create_directories(dir);
  // trade qty=5e9 > u32(4.29e9),scale 0 仍越界 → ScaleOverflow
  {
    const std::string p = dir + "/o.trade.csv";
    { std::ofstream o(p); o << "ts,symbol,side,px,qty\n1,SOLUSDT,0,68.84,5000000000\n"; }
    SkipStats  sk;
    const auto src = load_csv_source(p, Kind::Trade, sk);
    CHECK(src.has_value() && (*src)->peek() == nullptr);
    CHECK(sk.total() == 1 && sk.count(SkipReason::ScaleOverflow) == 1);
  }
  // 5 档行某档价非数字 → BadNumber(整行跳,不产部分档)
  {
    const std::string p = dir + "/b.book.csv";
    { std::ofstream o(p);
      o << "ts,symbol,update_id,bid_px,bid_qty,ask_px,ask_qty,bid_px_1,bid_qty_1,ask_px_1,ask_qty_1,"
           "bid_px_2,bid_qty_2,ask_px_2,ask_qty_2,bid_px_3,bid_qty_3,ask_px_3,ask_qty_3,"
           "bid_px_4,bid_qty_4,ask_px_4,ask_qty_4\n";
      o << "1,SOLUSDT,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,9x,1,1,1\n"; }  // ask_px_4=9x 非法
    SkipStats  sk;
    const auto src = load_csv_source(p, Kind::Book, sk);
    CHECK(src.has_value() && (*src)->peek() == nullptr);
    CHECK(sk.total() == 1 && sk.count(SkipReason::BadNumber) == 1);
  }
  fs::remove_all(dir);
}

// book_depth_of:档数判定唯一真相源,纯逻辑穷举({1,5,10,15,20,25} 受支持 / 残缺 / 中缺 / 越界)。
static void test_book_depth_of() {
  using namespace mdreplay;
  const auto upto = [](std::size_t hi) { return [hi](std::size_t k) { return k >= 1 && k <= hi; }; };
  // 受支持档:_1.._(d-1) 连续齐 → d 档
  CHECK(book_depth_of([](std::size_t) { return false; }) == std::optional<std::size_t>{1});  // 无高档→1
  CHECK(book_depth_of(upto(4))  == std::optional<std::size_t>{5});    // _1.._4 → 5
  CHECK(book_depth_of(upto(9))  == std::optional<std::size_t>{10});   // _1.._9 → 10
  CHECK(book_depth_of(upto(14)) == std::optional<std::size_t>{15});   // _1.._14 → 15
  CHECK(book_depth_of(upto(19)) == std::optional<std::size_t>{20});   // _1.._19 → 20
  CHECK(book_depth_of(upto(24)) == std::optional<std::size_t>{25});   // _1.._24 → 25
  // 不受支持/畸形:全拒(不截断)
  CHECK(!book_depth_of(upto(2)).has_value());   // 6 档?实为 depth=3 ∉ 集 → 拒(残缺到_2)
  CHECK(!book_depth_of(upto(5)).has_value());   // depth=6 ∉ 集
  CHECK(!book_depth_of(upto(25)).has_value());  // depth=26 不受支持 → 拒
  CHECK(!book_depth_of([](std::size_t k) { return k == 1 || k == 3 || k == 4; }).has_value());  // 中缺_2
  CHECK(!book_depth_of([](std::size_t k) { return k == 1 || k >= 5; }).has_value());            // 跳档(_2.._4 缺)
}

// 多档 Record → DepthLevelSink → DepthLevelRing；每个输入版本都按原顺序保留。
static void test_depth_level_ring() {
  using namespace mdreplay;
  namespace v2 = gconf::shm::v2;
  auto ring = std::make_unique<v2::DepthLevelRing>();
  v2::seg_init(
      ring->hdr,
      v2::SegSpec<v2::DepthLevelRing>::kind,
      v2::SegSpec<v2::DepthLevelRing>::entry_size,
      v2::SegSpec<v2::DepthLevelRing>::capacity,
      v2::SegSpec<v2::DepthLevelRing>::schema_hash,
      0);
  DepthLevelSink sink(ring.get());

  Record r;
  r.kind = Kind::Book; r.ts_ns = 7000; r.local_ns = 7100;
  r.update_id = 100; r.gid = 19;
  r.price_scale = 2; r.qty_scale = 0; r.depth = 10;
  for (std::size_t k = 0; k < 10; ++k) {  // 10 档:bid 递减、ask 递增,量各异
    r.bid_px[k] = 6884 - k; r.bid_qty[k] = 10 + k; r.ask_px[k] = 6885 + k; r.ask_qty[k] = 20 + k;
  }
  CHECK(sink.write(r).has_value());

  // 非递增 update_id 也必须保留；严格消费者负责判定输入质量，回放器不清洗。
  Record stale = r; stale.update_id = 99; stale.bid_px[0] = 9999;
  CHECK(sink.write(stale).has_value());

  // 满档 depth=20(kMaxDepth)。
  Record full;
  full.kind = Kind::Book; full.ts_ns = 8000; full.update_id = 200; full.gid = 19;
  full.price_scale = 2; full.qty_scale = 0; full.depth = v2::kMaxDepth;
  for (std::size_t k = 0; k < v2::kMaxDepth; ++k) {
    full.bid_px[k] = 6885 - k; full.bid_qty[k] = 15 + k; full.ask_px[k] = 6886 + k; full.ask_qty[k] = 25 + k;
  }
  CHECK(sink.write(full).has_value());

  std::uint64_t tail = 0;
  std::vector<v2::DepthLevelPayload> payloads;
  CHECK(ring->drain(tail, [&](const v2::DepthLevelPayload& payload) {
    payloads.push_back(payload);
  }) == 0);
  CHECK(payloads.size() == 3 && tail == 3 && sink.published() == 3);
  CHECK(payloads[0].exch_ns == 7000 && payloads[0].local_ns == 7100);
  CHECK(payloads[0].update_id == 100 && payloads[0].symbol_lid == 19);
  CHECK(payloads[0].depth == 10 && payloads[0].price_scale == 2);
  CHECK(payloads[0].bid_px[0] == 6884 && payloads[0].ask_px[9] == 6894);
  CHECK(payloads[0].bid_px[10] == 0 && payloads[0].ask_px[19] == 0);
  CHECK(payloads[1].update_id == 99 && payloads[1].bid_px[0] == 9999);
  CHECK(payloads[2].update_id == 200 && payloads[2].depth == v2::kMaxDepth);
  CHECK(payloads[2].bid_px[19] == 6866 && payloads[2].ask_px[19] == 6905);
  CHECK(payloads[2].bid_qty[19] == 34 && payloads[2].ask_qty[19] == 44);
}

static void test_reconstructed_depth_ring() {
  using namespace mdreplay;
  namespace v2 = gconf::shm::v2;
  auto ring = std::make_unique<v2::ReconstructedDepthLevelRing>();
  v2::seg_init(
      ring->hdr,
      v2::SegSpec<v2::ReconstructedDepthLevelRing>::kind,
      v2::SegSpec<v2::ReconstructedDepthLevelRing>::entry_size,
      v2::SegSpec<v2::ReconstructedDepthLevelRing>::capacity,
      v2::SegSpec<v2::ReconstructedDepthLevelRing>::schema_hash,
      0);
  ReconstructedDepthSink sink(ring.get());

  Record replay10;
  replay10.kind = Kind::Book;
  replay10.ts_ns = 9'000;
  replay10.local_ns = 9'100;
  replay10.update_id = 300;
  replay10.gid = 19;
  replay10.depth = 10;
  replay10.price_scale = 2;
  replay10.qty_scale = 1;
  for (std::size_t level = 0; level < replay10.depth; ++level) {
    replay10.bid_px[level] = static_cast<std::uint32_t>(7'000 - level);
    replay10.ask_px[level] = static_cast<std::uint32_t>(7'001 + level);
    replay10.bid_qty[level] = static_cast<std::uint32_t>(100 + level);
    replay10.ask_qty[level] = static_cast<std::uint32_t>(200 + level);
  }
  CHECK(sink.write(replay10).has_value());

  Record replay20 = replay10;
  replay20.update_id = 301;
  replay20.depth = 20;
  for (std::size_t level = 10; level < replay20.depth; ++level) {
    replay20.bid_px[level] = static_cast<std::uint32_t>(7'000 - level);
    replay20.ask_px[level] = static_cast<std::uint32_t>(7'001 + level);
    replay20.bid_qty[level] = static_cast<std::uint32_t>(100 + level);
    replay20.ask_qty[level] = static_cast<std::uint32_t>(200 + level);
  }
  CHECK(sink.write(replay20).has_value());

  Record book25 = replay20;
  book25.update_id = 302;
  book25.depth = 25;
  for (std::size_t level = 20; level < book25.depth; ++level) {
    book25.bid_px[level] = static_cast<std::uint32_t>(7'000 - level);
    book25.ask_px[level] = static_cast<std::uint32_t>(7'001 + level);
    book25.bid_qty[level] = static_cast<std::uint32_t>(100 + level);
    book25.ask_qty[level] = static_cast<std::uint32_t>(200 + level);
  }
  CHECK(sink.write(book25).has_value());

  std::uint64_t tail = 0;
  std::vector<v2::ReconstructedDepthLevelPayload> payloads;
  CHECK(ring->drain(
      tail,
      [&](const v2::ReconstructedDepthLevelPayload& payload) {
        payloads.push_back(payload);
      }) == 0);
  CHECK(payloads.size() == 3);
  CHECK(payloads[0].depth == 10 && payloads[0].bid_px[10] == 0);
  CHECK(payloads[1].depth == 20 && payloads[1].bid_px[20] == 0);
  CHECK(payloads[2].depth == 25 && payloads[2].bid_px[24] == 6'976);
  CHECK(payloads[2].ask_qty[24] == 224);
}

// 退化文件:只有表头 → 载入成功但空源(不崩);真空文件(无表头)→ CsvSchema。
static void test_degenerate_files() {
  using namespace mdreplay;
  namespace fs = std::filesystem;
  const std::string dir = "test_tmp_degen";
  fs::create_directories(dir);
  // 只有表头,无数据行
  {
    const std::string p = dir + "/h.book.csv";
    { std::ofstream o(p); o << "ts,symbol,update_id,bid_px,bid_qty,ask_px,ask_qty\n"; }
    SkipStats  sk;
    const auto src = load_csv_source(p, Kind::Book, sk);
    CHECK(src.has_value() && sk.total() == 0);
    CHECK(src.has_value() && (*src)->peek() == nullptr);  // 空源,不崩
  }
  // 真空文件(无表头)→ CsvSchema
  {
    const std::string p = dir + "/e.book.csv";
    { std::ofstream o(p); }  // 0 字节
    SkipStats  sk;
    const auto src = load_csv_source(p, Kind::Book, sk);
    CHECK(!src.has_value());  // 缺表头
  }
  fs::remove_all(dir);
}

int main() {
  test_fixed();
  test_book_depth_of();
  test_degenerate_files();
  test_clock();
  test_signal();
  test_init_ts();
  test_merge();
  test_config();
  test_replay_flow_control();
  test_e2e();
  test_csv_quoting();
  test_skip_reasons();
  test_book_depth5();
  test_format_auto();
  test_book_l0_to_shm();
  test_depth_level_ring();
  test_reconstructed_depth_ring();
  test_json_depth5();
  test_overflow_and_badvalue();
  if (g_fail == 0) std::printf("all tests passed\n");
  else std::printf("%d checks FAILED\n", g_fail);
  return g_fail == 0 ? 0 : 1;
}
