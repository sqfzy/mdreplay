#pragma once
// gid.hpp — symbol 名 → Binance Futures LID(用 gconf 共享符号层,非自带)。
// book 段按 LID 索引 slot[lid]，trade payload 也写 symbol_lid。
// 非 subset 符号返回 nullopt,由调用方计数跳过。

#include <cstdint>
#include <optional>
#include <string_view>

#include <gconf/exchange/binance/bn_fu_lid.h>

namespace mdreplay {

// 回放面向当前 27 币公共 LID。输入既可写 wire 名 SOLUSDT，也可写目录名 SOL。
[[nodiscard]] inline std::optional<std::uint16_t> gid_of(std::string_view name) {
  for (std::uint16_t lid = 0; lid < gconf::sym::bnFu::N_LIDS; ++lid) {
    const std::string_view wire = gconf::sym::bnFu::kLidNames[lid];
    if (wire == name) return lid;
    if (wire.ends_with("USDT")
        && wire.substr(0, wire.size() - 4) == name) {
      return lid;
    }
  }
  return std::nullopt;
}

// symbol → LID(book 段 slot 下标)。保留函数名区分调用语义。
[[nodiscard]] inline std::optional<std::uint16_t> lid_of(std::string_view name) {
  return gid_of(name);
}

}  // namespace mdreplay
