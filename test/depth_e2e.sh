#!/usr/bin/env bash
# depth_e2e.sh —— 多档 book → mdreplay → gconf DepthLevelRing。
# 独立消费者按原顺序读回每个完整 depth_level 版本，包括非递增 update_id。
#
# booktick_e2e.sh 验单档 BBO；本脚本验证 depth>1 不再退化为 latest-only board。
set -euo pipefail

readonly DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"   # 脚本在 test/,工程根在上一级
readonly ARCH="$([ "$(uname -m)" = aarch64 ] && echo arm64 || uname -m)"
readonly BIN="$DIR/build/linux/$ARCH/release/mdreplay"
readonly SEG="/shm_depth_e2e"
readonly TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"; rm -f "/dev/shm${SEG}"' EXIT

die() { echo "depth_e2e: $*" >&2; exit 1; }
[ -x "$BIN" ] || die "找不到 $BIN —— 先 xmake build mdreplay"

# ── 拟真 5 档 book 数据；最后一行故意让 update_id 倒退，仍必须原样发布 ──
mkdir -p "$TMP/data"
cat > "$TMP/data/okx_SOLUSDT.book.csv" <<'CSV'
ts,symbol,update_id,bid_px,bid_qty,ask_px,ask_qty,bid_px_1,bid_qty_1,ask_px_1,ask_qty_1,bid_px_2,bid_qty_2,ask_px_2,ask_qty_2,bid_px_3,bid_qty_3,ask_px_3,ask_qty_3,bid_px_4,bid_qty_4,ask_px_4,ask_qty_4,local_ns
1782204109501000000,SOLUSDT,200,68.84,10,68.85,20,68.83,11,68.86,21,68.82,12,68.87,22,68.81,13,68.88,23,68.80,14,68.89,24,1782204109501100000
1782204109601000000,SOLUSDT,201,68.85,15,68.86,25,68.84,16,68.87,26,68.83,17,68.88,27,68.82,18,68.89,28,68.81,19,68.90,29,1782204109601200000
1782204109701000000,SOLUSDT,199,99.99,1,99.99,1,99.99,1,99.99,1,99.99,1,99.99,1,99.99,1,99.99,1,99.99,1,99.99,1,1782204109701300000
CSV

# ── 跑 mdreplay：depth=5 → DepthLevelRing ──
echo "[1/3] mdreplay book(5 档) → $SEG"
cat > "$TMP/config.toml" <<EOF
realtime = 0
[[replays]]
input  = { format = "csv", dir = "$TMP/data", kind = "book" }
output = { path = "$SEG", create = true }
[log]
level = "info"
EOF
"$BIN" --config "$TMP/config.toml" \
  2>&1 | grep -E 'DepthLevelRing|done' || die "mdreplay 回放失败(或未走 DepthLevelRing)"

# ── 编译独立消费者，按 gconf DepthLevelRing 布局读回 ──
echo "[2/3] 编译消费者(独立 drain DepthLevelRing)"
cat > "$TMP/reader.cpp" <<'CPP'
#include <cstdint>
#include <cstdio>
#include <fcntl.h>
#include <sys/mman.h>
#include <gconf/shm/v2/depth_level_ring.h>
namespace v2 = gconf::shm::v2;
int main(int argc, char** argv) {
  int fd = ::shm_open(argv[1], O_RDONLY, 0);
  if (fd < 0) { std::perror("shm_open"); return 2; }
  auto* ring = reinterpret_cast<v2::DepthLevelRing*>(
      ::mmap(nullptr, sizeof(v2::DepthLevelRing), PROT_READ, MAP_SHARED, fd, 0));
  if (ring == MAP_FAILED) { std::perror("mmap"); return 2; }
  if (v2::seg_check(ring->hdr, v2::SegSpec<v2::DepthLevelRing>::kind,
                    v2::SegSpec<v2::DepthLevelRing>::entry_size,
                    v2::SegSpec<v2::DepthLevelRing>::capacity,
                    v2::SegSpec<v2::DepthLevelRing>::schema_hash) != v2::SegError::Ok) return 1;
  std::uint64_t tail = 0;
  int index = 0;
  bool ok = true;
  const std::uint64_t expected_uid[] = {200, 201, 199};
  const std::uint32_t expected_bid[] = {6884, 6885, 9999};
  const auto lapped = ring->drain(tail, [&](const v2::DepthLevelPayload& payload) {
    if (index >= 3 || payload.update_id != expected_uid[index]
        || payload.bid_px[0] != expected_bid[index] || payload.symbol_lid != 19
        || payload.depth != 5 || payload.bid_px[5] != 0
        || payload.ask_px[19] != 0) ok = false;
    ++index;
  });
  std::printf("depth_level rows=%d tail=%lu lapped=%lu\n", index,
              static_cast<unsigned long>(tail), static_cast<unsigned long>(lapped));
  return ok && index == 3 && tail == 3 && lapped == 0 ? 0 : 1;
}
CPP
g++ -std=c++23 -O2 -I"$DIR/src" -I"$DIR/gconf/include" "$TMP/reader.cpp" -o "$TMP/reader" -lrt \
  || die "消费者编译失败"

echo "[3/3] 跨进程读回 + 逐档核对"
if "$TMP/reader" "$SEG"; then
  echo "✅ DepthLevelRing 端到端一致(三条完整更新原序保留，含倒退 update_id)"
else
  die "❌ 读回核对不一致"
fi
