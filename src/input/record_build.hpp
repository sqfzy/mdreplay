#pragma once
// record_build.hpp — 字段(已拆好的字符串)→ Record。csv 与 json 两个解析器共用的输入契约逻辑。
//
// symbol→LID 用 gconf;价/量经 fixed.hpp 编码成定点(精度沿用数据)。失败返回**分类的** SkipReason
// (未知符号 / 数值非法 / scale 溢出),让调用方按原因归账而非笼统跳过。
// book 的 bid/ask 用公共 price_scale、两量用公共 qty_scale。

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string_view>

#include "core/error.hpp"
#include "core/fixed.hpp"
#include "core/gid.hpp"
#include "core/record.hpp"
#include "core/skip.hpp"

namespace mdreplay {

// fixed.hpp 的编码错误 → 跳过原因:scale 越界单列,其余归数值非法。
[[nodiscard]] inline SkipReason skip_of(Error e) noexcept {
  return e == Error::ScaleOverflow ? SkipReason::ScaleOverflow : SkipReason::BadNumber;
}

// 受支持档数集合:{1,5,10,15,20}(20 == kMaxDepth,DepthLevelPayload 定长上限)。
[[nodiscard]] inline constexpr bool is_supported_depth(std::size_t d) noexcept {
  return d == 1 || d == 5 || d == 10 || d == 15 || d == 20;
}

// book 档数判定(唯一真相源,csv 表头与 json 每行键共用):只接受 {1,5,10,15,20},残缺/跳档/越界 → nullopt。
// marker(k) 报第 k 档(_k 后缀,k≥1)是否存在;level0 无后缀恒在。
// 规则:从 _1 起连续存在到 _(depth-1)、且 _depth 起再无任何档 → depth 档(含 level0);否则拒(不截断)。
//   无任何 _k → 1 档(BBO);_1.._4 齐且无更高 → 5 档;_1.._9 → 10;_1.._14 → 15;_1.._19 → 20。
template <class MarkerFn>
[[nodiscard]] inline std::optional<std::size_t> book_depth_of(MarkerFn marker) {
  constexpr std::size_t kProbeMax = 2 * kMaxDepth + 2;
  std::size_t           k         = 1;
  while (k <= kProbeMax && marker(k)) ++k;  // markers 1..k-1 连续存在,marker(k) 缺
  const std::size_t depth = k;              // level0 恒在 → depth 档
  for (std::size_t j = k + 1; j <= kProbeMax; ++j)
    if (marker(j)) return std::nullopt;     // k 之后又冒出档 = 跳档/中缺 → 拒
  return is_supported_depth(depth) ? std::optional<std::size_t>{depth} : std::nullopt;
}

// 诊断用(仅在 book_depth_of 拒绝后,为自描述报错数出实际档数):返回呈现的最高档号
// (level0 无后缀记为 0,有 _k 则记最大 k)。探到 kProbeMax 足以区分"100 档"与"1/5 档"。
// 用最高档号 + 1 即"档数",输入 100 档(有 _1.._99)→ 返回 99 → 报"100 档"。
template <class MarkerFn>
[[nodiscard]] inline std::size_t highest_book_level(MarkerFn marker) {
  constexpr std::size_t kProbeMax = 128;
  std::size_t           hi = 0;
  for (std::size_t k = 1; k <= kProbeMax; ++k)
    if (marker(k)) hi = k;
  return hi;
}

// 多档 book:每个 span 含 depth 档(0=最优)。全档价共用 price_scale、全档量共用 qty_scale
// (把 bid/ask 全档拼成一组编码,对齐 slot 单 scale);depth=1 即退化为 BBO,与旧契约逐字一致。
[[nodiscard]] inline std::expected<Record, SkipReason> make_book_record(
    std::int64_t ts, std::uint64_t update_id, std::string_view sym,
    std::span<const std::string_view> bid_px, std::span<const std::string_view> bid_qty,
    std::span<const std::string_view> ask_px, std::span<const std::string_view> ask_qty,
    std::int64_t local_ns = 0) {
  const auto lid = lid_of(sym);  // book 段按 LID 索引 slot
  if (!lid) return std::unexpected(SkipReason::UnknownSymbol);
  const std::size_t depth = bid_px.size();  // 调用方保证 4 个 span 等长且 ∈[1,kMaxDepth]

  // 价组 = [bid0..bid_{d-1}, ask0..ask_{d-1}];量组同序。
  std::array<std::string_view, 2 * kMaxDepth> px_in, qty_in;
  std::array<std::uint32_t, 2 * kMaxDepth>    px_out{}, qty_out{};
  for (std::size_t k = 0; k < depth; ++k) {
    px_in[k]  = bid_px[k];  px_in[depth + k]  = ask_px[k];
    qty_in[k] = bid_qty[k]; qty_in[depth + k] = ask_qty[k];
  }
  const auto psc = encode_group(std::span(px_in).first(2 * depth), std::span(px_out).first(2 * depth));
  if (!psc) return std::unexpected(skip_of(psc.error()));
  const auto qsc = encode_group(std::span(qty_in).first(2 * depth), std::span(qty_out).first(2 * depth));
  if (!qsc) return std::unexpected(skip_of(qsc.error()));

  Record r;
  r.kind        = Kind::Book;
  r.ts_ns       = ts;
  r.local_ns    = local_ns > 0 ? local_ns : ts;
  r.update_id   = update_id;
  r.gid         = *lid;
  r.depth       = static_cast<std::uint8_t>(depth);
  r.schema_depth = static_cast<std::uint8_t>(depth);
  r.price_scale = *psc;
  r.qty_scale   = *qsc;
  for (std::size_t k = 0; k < depth; ++k) {
    r.bid_px[k]  = px_out[k];      r.ask_px[k]  = px_out[depth + k];
    r.bid_qty[k] = qty_out[k];     r.ask_qty[k] = qty_out[depth + k];
  }
  return r;
}

[[nodiscard]] inline std::expected<Record, SkipReason> make_invalid_book_record(
    std::int64_t ts, std::uint64_t update_id, std::string_view symbol,
    std::size_t schema_depth, std::int64_t local_ns = 0) {
  const auto lid = lid_of(symbol);
  if (!lid) return std::unexpected(SkipReason::UnknownSymbol);
  if (!is_supported_depth(schema_depth) || schema_depth == 1) {
    return std::unexpected(SkipReason::BadField);
  }
  Record record;
  record.kind = Kind::Book;
  record.ts_ns = ts;
  record.local_ns = local_ns > 0 ? local_ns : ts;
  record.update_id = update_id;
  record.gid = *lid;
  record.depth = 0;
  record.schema_depth = static_cast<std::uint8_t>(schema_depth);
  return record;
}

[[nodiscard]] inline std::expected<Record, SkipReason> make_trade_record(
    std::int64_t ts, std::string_view sym, std::int64_t side, std::string_view px,
    std::string_view qty, std::string_view trade_id = std::string_view{"0"},
    std::int64_t local_ns = 0) {
  if (side != 0 && side != 1) return std::unexpected(SkipReason::BadField);
  const auto gid = gid_of(sym);
  if (!gid) return std::unexpected(SkipReason::UnknownSymbol);
  std::uint32_t          pv[1]{}, qv[1]{};
  const std::string_view ps[1] = {px}, qs[1] = {qty};
  const auto psc = encode_group(ps, pv);
  if (!psc) return std::unexpected(skip_of(psc.error()));
  const auto qsc = encode_group(qs, qv);
  if (!qsc) return std::unexpected(skip_of(qsc.error()));
  Record r;
  r.kind = Kind::Trade;
  r.ts_ns = ts;
  r.local_ns = local_ns > 0 ? local_ns : ts;
  r.gid = *gid;
  r.side = static_cast<std::uint8_t>(side);
  r.price_scale = *psc;
  r.qty_scale = *qsc;
  r.px = pv[0];
  r.qty = qv[0];
  std::uint64_t tid = 0;   // 交易所成交 ID;解析失败(空/非数)→ 0
  std::from_chars(trade_id.data(), trade_id.data() + trade_id.size(), tid);
  r.trade_id = tid;
  return r;
}

}  // namespace mdreplay
