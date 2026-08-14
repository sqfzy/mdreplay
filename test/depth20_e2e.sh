#!/usr/bin/env bash
# 最大档数跨进程 ABI 验证：20 档 CSV → mdreplay → gconf DepthLevelRing。
set -euo pipefail

readonly DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
readonly ARCH="$([ "$(uname -m)" = aarch64 ] && echo arm64 || uname -m)"
readonly BIN="$DIR/build/linux/$ARCH/release/mdreplay"
readonly SEG="/shm_depth20_e2e"
readonly TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"; rm -f "/dev/shm${SEG}"' EXIT

die() { echo "depth20_e2e: $*" >&2; exit 1; }
[ -x "$BIN" ] || die "找不到 $BIN —— 先 xmake f -m release && xmake build mdreplay"

mkdir -p "$TMP/data"
awk 'BEGIN{
  OFS=",";
  h="ts,symbol,update_id,bid_px,bid_qty,ask_px,ask_qty,local_ns";
  for(k=1;k<20;k++) h=h",bid_px_"k",bid_qty_"k",ask_px_"k",ask_qty_"k;
  print h;
  emit("1782204109501000000",300,6884,6885,10,20,"1782204109501100000");
  emit("1782204109601000000",301,6885,6886,15,25,"1782204109601200000");
  emit("1782204109701000000",299,9999,9999,1,1,"1782204109701300000");
}
function dec(c, d,r){ d=int(c/100); r=c%100; return d"."sprintf("%02d",r) }
function emit(ts,uid,bb,ab,bq,aq,local, line,k){
  line=ts",SOLUSDT,"uid","dec(bb)","bq","dec(ab)","aq","local;
  for(k=1;k<20;k++){
    if(uid==299) line=line",99.99,1,99.99,1";
    else line=line","dec(bb-k)","(bq+k)","dec(ab+k)","(aq+k);
  }
  print line;
}' > "$TMP/data/bn_SOLUSDT.book.csv"

ncols=$(head -1 "$TMP/data/bn_SOLUSDT.book.csv" | awk -F',' '{print NF}')
[ "$ncols" = "84" ] || die "fixture 列数 $ncols != 84"

cat > "$TMP/config.toml" <<EOF
realtime = 0
[[replays]]
input  = { format = "csv", dir = "$TMP/data", kind = "book" }
output = { path = "$SEG", create = true }
[log]
level = "info"
EOF

echo "[1/3] mdreplay book(20 档) → $SEG"
"$BIN" --config "$TMP/config.toml" 2>&1 | grep -E 'DepthLevelRing|done' >/dev/null \
  || die "mdreplay 回放失败"

cat > "$TMP/reader.cpp" <<'CPP'
#include <cstdint>
#include <cstdio>
#include <fcntl.h>
#include <sys/mman.h>
#include <gconf/shm/v2/depth_level_ring.h>
namespace v2 = gconf::shm::v2;
static_assert(v2::kMaxDepth == 20);
static_assert(v2::SegSpec<v2::DepthLevelRing>::capacity == 32768);
int main(int argc, char** argv) {
  int fd = ::shm_open(argv[1], O_RDONLY, 0);
  if (fd < 0) return 2;
  auto* ring = reinterpret_cast<v2::DepthLevelRing*>(
      ::mmap(nullptr, sizeof(v2::DepthLevelRing), PROT_READ, MAP_SHARED, fd, 0));
  if (ring == MAP_FAILED) return 2;
  if (v2::seg_check(ring->hdr, v2::SegSpec<v2::DepthLevelRing>::kind,
                    v2::SegSpec<v2::DepthLevelRing>::entry_size,
                    v2::SegSpec<v2::DepthLevelRing>::capacity,
                    v2::SegSpec<v2::DepthLevelRing>::schema_hash) != v2::SegError::Ok) return 1;
  std::uint64_t tail = 0;
  int count = 0;
  bool ok = true;
  const std::uint64_t expected_uid[] = {300, 301, 299};
  const auto lapped = ring->drain(tail, [&](const v2::DepthLevelPayload& payload) {
    if (count >= 3 || payload.update_id != expected_uid[count]
        || payload.symbol_lid != 19 || payload.depth != 20) ok = false;
    if (count == 1 && (payload.exch_ns != 1782204109601000000LL
        || payload.local_ns != 1782204109601200000LL
        || payload.bid_px[0] != 6885 || payload.ask_px[12] != 6898
        || payload.bid_px[19] != 6866 || payload.ask_px[19] != 6905
        || payload.bid_qty[19] != 34 || payload.ask_qty[19] != 44)) ok = false;
    ++count;
  });
  std::printf("depth_level rows=%d tail=%lu lapped=%lu\n", count,
              static_cast<unsigned long>(tail), static_cast<unsigned long>(lapped));
  return ok && count == 3 && tail == 3 && lapped == 0 ? 0 : 1;
}
CPP

echo "[2/3] 编译 gconf 20 档独立消费者"
g++ -std=c++23 -O2 -I"$DIR/gconf/include" "$TMP/reader.cpp" -o "$TMP/reader" -lrt \
  || die "消费者编译失败"

echo "[3/3] mmap + schema + L0/L12/L19 核对"
"$TMP/reader" "$SEG" || die "读回核对失败"
echo "✅ DepthLevelRing 20 档 ABI、原序、时间、update_id、L0/L12/L19 全部一致"
