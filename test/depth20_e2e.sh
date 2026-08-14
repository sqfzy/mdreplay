#!/usr/bin/env bash
# 最大档数跨进程 ABI 验证：20 档 CSV → mdreplay → gconf DepthBoard<27>。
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
"$BIN" --config "$TMP/config.toml" 2>&1 | grep -E 'DepthBoard|done' >/dev/null \
  || die "mdreplay 回放失败"

cat > "$TMP/reader.cpp" <<'CPP'
#include <cstdint>
#include <cstdio>
#include <fcntl.h>
#include <sys/mman.h>
#include <gconf/exchange/binance/bn_fu_lid.h>
#include <gconf/shm/v2/depth_level_board.h>
namespace v2 = gconf::shm::v2;
using Board = v2::DepthBoard<gconf::sym::bnFu::N_LIDS>;
static_assert(v2::kMaxDepth == 20);
static_assert(v2::SegSpec<Board>::capacity == 27);
int main(int argc, char** argv) {
  int fd = ::shm_open(argv[1], O_RDONLY, 0);
  if (fd < 0) return 2;
  auto* board = reinterpret_cast<Board*>(
      ::mmap(nullptr, sizeof(Board), PROT_READ, MAP_SHARED, fd, 0));
  if (board == MAP_FAILED) return 2;
  if (v2::seg_check(board->hdr, v2::SegSpec<Board>::kind,
                    v2::SegSpec<Board>::entry_size,
                    v2::SegSpec<Board>::capacity,
                    v2::SegSpec<Board>::schema_hash) != v2::SegError::Ok) return 1;
  v2::DepthBoardSlot slot;
  if (!board->slot[19].read(slot)) return 1;
  const bool ok = slot.exch_ns == 1782204109601000000LL
      && slot.local_ns == 1782204109601200000LL
      && slot.update_id == 301 && slot.symbol_lid == 19 && slot.depth == 20
      && slot.price_scale == 2 && slot.qty_scale == 0
      && slot.bid_px[0] == 6885 && slot.ask_px[0] == 6886
      && slot.bid_px[12] == 6873 && slot.ask_px[12] == 6898
      && slot.bid_px[19] == 6866 && slot.ask_px[19] == 6905
      && slot.bid_qty[19] == 34 && slot.ask_qty[19] == 44;
  std::printf("depth=%u uid=%lu exch=%ld local=%ld L19=%u/%u\n", slot.depth,
              static_cast<unsigned long>(slot.update_id), static_cast<long>(slot.exch_ns),
              static_cast<long>(slot.local_ns), slot.bid_px[19], slot.ask_px[19]);
  return ok ? 0 : 1;
}
CPP

echo "[2/3] 编译 gconf 20 档独立消费者"
g++ -std=c++23 -O2 -I"$DIR/gconf/include" "$TMP/reader.cpp" -o "$TMP/reader" -lrt \
  || die "消费者编译失败"

echo "[3/3] mmap + schema + L0/L12/L19 核对"
"$TMP/reader" "$SEG" || die "读回核对失败"
echo "✅ DepthBoard<27> 20 档 ABI、时间、update_id、L0/L12/L19 全部一致"
