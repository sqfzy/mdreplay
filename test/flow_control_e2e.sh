#!/usr/bin/env bash
# 快速严格回放：mdreplay 按 local-time 批次发布，独立消费者 drain 到 sidecar heads 后 ACK。
set -euo pipefail

readonly ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
readonly PLATFORM="$([ "$(uname -s)" = Darwin ] && echo macosx || echo linux)"
readonly ARCH="$([ "$(uname -m)" = aarch64 ] && echo arm64 || uname -m)"
readonly BIN="$ROOT/build/$PLATFORM/$ARCH/release/mdreplay"
readonly SUFFIX="$$"
readonly DEPTH_SEG="/mdreplay_depth_level_flow_${SUFFIX}"
readonly TRADE_SEG="/mdreplay_trade_flow_${SUFFIX}"
readonly FLOW_SEG="/mdreplay_flow_control_${SUFFIX}"
readonly WORK="$(mktemp -d)"

if [ "$(uname -s)" = Darwin ]; then
  echo "flow_control_e2e: SKIP (macOS POSIX SHM limit is smaller than DepthLevelRing)"
  rm -rf "$WORK"
  exit 0
fi

producer_pid=""
cleanup() {
  if [ -n "$producer_pid" ]; then kill "$producer_pid" 2>/dev/null || true; fi
  if [ -x "$WORK/cleanup" ]; then
    "$WORK/cleanup" "$DEPTH_SEG" "$TRADE_SEG" "$FLOW_SEG" || true
  fi
  rm -rf "$WORK"
}
trap cleanup EXIT

[ -x "$BIN" ] || { echo "missing $BIN" >&2; exit 1; }
mkdir -p "$WORK/depth" "$WORK/trade"

cat > "$WORK/depth/SOL.book.csv" <<'CSV'
ts,symbol,update_id,bid_px,bid_qty,ask_px,ask_qty,bid_px_1,bid_qty_1,ask_px_1,ask_qty_1,bid_px_2,bid_qty_2,ask_px_2,ask_qty_2,bid_px_3,bid_qty_3,ask_px_3,ask_qty_3,bid_px_4,bid_qty_4,ask_px_4,ask_qty_4,local_ns
1000000000,SOL,1,68.84,10,68.85,20,68.83,11,68.86,21,68.82,12,68.87,22,68.81,13,68.88,23,68.80,14,68.89,24,1050000000
2000000000,SOL,2,68.85,15,68.86,25,68.84,16,68.87,26,68.83,17,68.88,27,68.82,18,68.89,28,68.81,19,68.90,29,2050000000
3000000000,SOL,3,68.86,20,68.87,30,68.85,21,68.88,31,68.84,22,68.89,32,68.83,23,68.90,33,68.82,24,68.91,34,3050000000
CSV

cat > "$WORK/trade/SOL.trade.csv" <<'CSV'
ts,symbol,side,px,qty,trade_id,local_ns
1020000000,SOL,0,68.84,1,11,1080000000
2020000000,SOL,1,68.85,2,12,2080000000
3020000000,SOL,0,68.86,3,13,3080000000
CSV

cat > "$WORK/config.toml" <<EOF
realtime = 0
[[replays]]
input = { format = "csv", dir = "$WORK/depth", kind = "book" }
output = { path = "$DEPTH_SEG", create = true }
[[replays]]
input = { format = "csv", dir = "$WORK/trade", kind = "trade" }
output = { path = "$TRADE_SEG", create = true }
[flow_control]
path = "$FLOW_SEG"
settle_delay_ms = 100
consumer_timeout_ms = 5000
[log]
level = "debug"
progress_sec = 0
EOF

cat > "$WORK/consumer.cpp" <<'CPP'
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <fcntl.h>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>
#include <gconf/shm/v2/depth_level_ring.h>
#include <gconf/shm/v2/replay_flow_control.h>
#include <gconf/shm/v2/trade_board.h>
namespace v2 = gconf::shm::v2;
template <class T> T* attach(const char* name, int prot) {
  for (int retry = 0; retry < 500; ++retry) {
    const int fd = ::shm_open(name, prot == PROT_READ ? O_RDONLY : O_RDWR, 0);
    if (fd >= 0) {
      void* mapped = ::mmap(nullptr, sizeof(T), prot, MAP_SHARED, fd, 0);
      ::close(fd);
      if (mapped != MAP_FAILED) return static_cast<T*>(mapped);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return nullptr;
}
std::uint64_t now_ns() {
  return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count());
}
int main(int argc, char** argv) {
  auto* depth = attach<v2::DepthLevelRing>(argv[1], PROT_READ);
  auto* trade = attach<v2::TradeRing>(argv[2], PROT_READ);
  auto* flow = attach<v2::ReplayFlowControl>(argv[3], PROT_READ | PROT_WRITE);
  if (!depth || !trade || !flow) return 2;
  if (v2::seg_verify<v2::DepthLevelRing>(depth->hdr) != v2::SegError::Ok
      || v2::seg_verify<v2::TradeRing>(trade->hdr) != v2::SegError::Ok
      || v2::seg_verify<v2::ReplayFlowControl>(flow->hdr) != v2::SegError::Ok) return 3;
  const std::uint64_t session = flow->body.session_nonce.load(std::memory_order_acquire);
  std::uint64_t depth_tail = 0, trade_tail = 0, acknowledged = 0;
  std::uint64_t depth_count = 0, trade_count = 0;
  for (int spin = 0; spin < 100000; ++spin) {
    const std::uint64_t published =
        flow->body.published_generation.load(std::memory_order_acquire);
    if (published > acknowledged) {
      const std::uint64_t required_depth = flow->body.depth_head.load(std::memory_order_relaxed);
      const std::uint64_t required_trade = flow->body.trade_head.load(std::memory_order_relaxed);
      const auto depth_lapped = depth->drain(depth_tail, [&](const auto&) { ++depth_count; });
      const auto trade_lapped = trade->drain(trade_tail, [&](const auto&) { ++trade_count; });
      if (depth_lapped != 0 || trade_lapped != 0) return 4;
      if (depth_tail >= required_depth && trade_tail >= required_trade) {
        if (!v2::acknowledge_replay_generation(
                *flow, session, published, now_ns())) return 5;
        acknowledged = published;
        if (depth_count == 3 && trade_count == 3) {
          std::printf("ack=%lu depth=%lu trade=%lu\n",
              static_cast<unsigned long>(acknowledged),
              static_cast<unsigned long>(depth_count),
              static_cast<unsigned long>(trade_count));
          return 0;
        }
      }
    }
    std::this_thread::sleep_for(std::chrono::microseconds(100));
  }
  return 6;
}
CPP

cat > "$WORK/cleanup.cpp" <<'CPP'
#include <sys/mman.h>
int main(int argc, char** argv) {
  for (int i = 1; i < argc; ++i) ::shm_unlink(argv[i]);
  return 0;
}
CPP

c++ -std=c++23 -O2 -I"$ROOT/gconf/include" "$WORK/consumer.cpp" -o "$WORK/consumer"
c++ -std=c++23 -O2 "$WORK/cleanup.cpp" -o "$WORK/cleanup"

"$BIN" --config "$WORK/config.toml" >"$WORK/mdreplay.log" 2>&1 &
producer_pid="$!"
if ! "$WORK/consumer" "$DEPTH_SEG" "$TRADE_SEG" "$FLOW_SEG"; then
  cat "$WORK/mdreplay.log" >&2
  exit 1
fi
if ! wait "$producer_pid"; then
  cat "$WORK/mdreplay.log" >&2
  exit 1
fi
producer_pid=""
grep -q 'done: 6 events' "$WORK/mdreplay.log"
! grep -Eq 'fatal|timeout|lapped' "$WORK/mdreplay.log"
echo "flow_control_e2e: PASS"
