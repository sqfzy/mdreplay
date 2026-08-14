#!/usr/bin/env bash
# booktick_e2e.sh —— 拟真 book 数据 → mdreplay → gconf BookTickBoard<27>。
#
# 纯逻辑单测(xmake run test)在进程内验 BookSink→Board→read;本脚本验「mdreplay 二进制写出的 shm 段
# 真能被独立消费者按当前模板 ABI 读懂」—— 跨进程契约只有这样才测得到。退出码 0=通过。
set -euo pipefail

readonly DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"   # 脚本在 test/,工程根在上一级
readonly ARCH="$([ "$(uname -m)" = aarch64 ] && echo arm64 || uname -m)"
readonly BIN="$DIR/build/linux/$ARCH/release/mdreplay"
readonly SEG="/shm_booktick_e2e"
readonly TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"; rm -f "/dev/shm${SEG}"' EXIT

die() { echo "booktick_e2e: $*" >&2; exit 1; }
[ -x "$BIN" ] || die "找不到 $BIN —— 先 xmake build mdreplay"

# ── 拟真 book 数据(带 update_id 列;update_id 倒退的行应被 claim_if_newer 拒)──────────────
mkdir -p "$TMP/data"
cat > "$TMP/data/okx_SOLUSDT.book.csv" <<'CSV'
ts,symbol,update_id,bid_px,bid_qty,ask_px,ask_qty,local_ns
1782204109501000000,SOLUSDT,100,68.84,1906.67,68.85,1260.72,1782204109501100000
1782204109601000000,SOLUSDT,101,68.85,1900.00,68.86,1200.00,1782204109601200000
1782204109701000000,SOLUSDT,99,99.99,1,99.99,1,1782204109701300000
CSV
cat > "$TMP/data/okx_BNBUSDT.book.csv" <<'CSV'
ts,symbol,update_id,bid_px,bid_qty,ask_px,ask_qty,local_ns
1782204109550000000,BNBUSDT,5000,600.1,10,600.2,12,1782204109550150000
CSV

# ── 跑 mdreplay：book → BookTickBoard 段 ──────────────────────────────────────────────────
echo "[1/3] mdreplay book → $SEG"
cat > "$TMP/config.toml" <<EOF
realtime = 0
[[replays]]
input  = { format = "csv", dir = "$TMP/data", kind = "book" }
output = { path = "$SEG", create = true }
[log]
level = "info"
EOF
"$BIN" --config "$TMP/config.toml" \
  2>&1 | grep -E 'done' || die "mdreplay 回放失败"

# ── 编译独立消费者，按模板 BookTickBoard 契约读回 ───────────────────────────────────────
echo "[2/3] 编译消费者(独立按 BookTickBoard<27> 契约读)"
cat > "$TMP/reader.cpp" <<'CPP'
#include <cstdint>
#include <cstdio>
#include <fcntl.h>
#include <sys/mman.h>
#include <gconf/exchange/binance/bn_fu_lid.h>
#include <gconf/shm/v2/booktick_board.h>
namespace v2 = gconf::shm::v2;
using Board = v2::BookTickBoard<gconf::sym::bnFu::N_LIDS>;
int main(int argc, char** argv) {
  int fd = ::shm_open(argv[1], O_RDONLY, 0);
  if (fd < 0) { std::perror("shm_open"); return 2; }
  auto* b = reinterpret_cast<Board*>(
      ::mmap(nullptr, sizeof(Board), PROT_READ, MAP_SHARED, fd, 0));
  if (b == MAP_FAILED) return 2;
  if (v2::seg_check(b->hdr, v2::SegSpec<Board>::kind, v2::SegSpec<Board>::entry_size,
                    v2::SegSpec<Board>::capacity, v2::SegSpec<Board>::schema_hash)
      != v2::SegError::Ok) return 1;
  int rc = 0;
  auto chk = [&](int lid, const char* nm, std::uint64_t uid, std::uint32_t bid,
                 std::uint32_t ask, std::uint32_t shm_frac) {
    v2::BookTickBoardSlot s; bool ok = b->slot[lid].read(s);
    std::printf("  %-8s lid=%2d update_id=%lu bid_px=%u ask_px=%u\n", nm, lid,
                (unsigned long)s.update_id, s.bid_px, s.ask_px);
    if (!ok || s.update_id != uid || s.bid_px != bid || s.ask_px != ask
        || s.symbol_lid != lid || s.shm_T_ns_frac != shm_frac) {
      std::printf("    \xe2\x9d\x8c MISMATCH(\xe6\x9c\x9f\xe6\x9c\x9b uid=%lu bid=%u ask=%u)\n",
                  (unsigned long)uid, bid, ask);
      rc = 1;
    }
  };
  chk(19, "SOLUSDT", 101, 6885, 6886, 200000);
  chk(7,  "BNBUSDT", 5000, 6001, 6002, 150000);
  return rc;
}
CPP
g++ -std=c++23 -O2 -I"$DIR/gconf/include" "$TMP/reader.cpp" -o "$TMP/reader" -lrt || die "消费者编译失败"

echo "[3/3] 跨进程读回 + 逐字段核对"
if "$TMP/reader" "$SEG"; then
  echo "✅ BookTickBoard<27> ABI、exchange/local fraction、update_id、LID 全部一致"
else
  die "❌ 读回核对不一致"
fi
