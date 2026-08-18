#pragma once
// shm.hpp — 输出去向之一:gconf v2 共享内存段。
//   ShmSegment  POSIX shm_open/ftruncate/mmap 的 RAII 封装 + 建段写头 / 连段自校验。
//   BookSink       Book Record → Board.slot[lid].write(BBO, latest-wins)。
//   DepthLevelSink 多档(≤20) Book Record → DepthLevelRing.publish。
//   ReconstructedDepthSink 10/20/25档 Book Record → reconstructed Top25 ring。
//   TradeSink      Trade Record → TradeRing.publish(fetch_add + seqlock)。
//   CanonicalTradeSink 已预处理 Trade Record → CanonicalTradeRing。
//
// create=true:O_TRUNC 清零重建(幂等可复现)→ seg_init 写段头(zeroed 内存即各段初始态)。
// create=false:attach → seg_check;BadMagic/BadVersion/AbiMismatch → SegMismatch,SchemaDrift 容忍。

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <spdlog/spdlog.h>

#include <gconf/shm/v2/booktick_board.h>
#include <gconf/shm/v2/canonical_trade_ring.h>
#include <gconf/shm/v2/depth_level_board.h>
#include <gconf/shm/v2/depth_level_ring.h>
#include <gconf/shm/v2/reconstructed_depth_level_ring.h>
#include <gconf/shm/v2/seg_header.h>
#include <gconf/shm/v2/trade_board.h>
#include <gconf/exchange/binance/bn_fu_lid.h>

#include "core/error.hpp"
#include "core/record.hpp"
static_assert(mdreplay::kMaxDepth == gconf::shm::v2::RECONSTRUCTED_DEPTH_LEVELS);
static_assert(mdreplay::kMaxDepth >= gconf::shm::v2::kMaxDepth);
static_assert(gconf::sym::bnFu::N_LIDS == 27);
static_assert(gconf::shm::v2::TRADE_RING_CAP == 8192);
static_assert(gconf::shm::v2::CANONICAL_TRADE_RING_CAP == 32768);
static_assert(sizeof(gconf::shm::v2::TradePayload) == 56);
static_assert(sizeof(gconf::shm::v2::TradeEntry) == 64);
static_assert(
    gconf::shm::v2::SegSpec<gconf::shm::v2::CanonicalTradeRing>::entry_size
    == 64);
#include "output/sink.hpp"

namespace mdreplay {

using ReplayBookTickBoard = gconf::shm::v2::BookTickBoard<
    gconf::sym::bnFu::N_LIDS>;
static_assert(gconf::shm::v2::SegSpec<ReplayBookTickBoard>::capacity == 27);
static_assert(gconf::shm::v2::DepthLevelRing::CAP == 32768);
static_assert(sizeof(gconf::shm::v2::DepthLevelPayload) == 352);
static_assert(sizeof(gconf::shm::v2::DepthLevelEntry) == 384);
static_assert(gconf::shm::v2::ReconstructedDepthLevelRing::CAP == 32768);
static_assert(sizeof(gconf::shm::v2::ReconstructedDepthLevelPayload) == 432);
static_assert(sizeof(gconf::shm::v2::ReconstructedDepthLevelEntry) == 448);

[[nodiscard]] inline std::uint32_t latency_fraction_ns(
    std::int64_t exchange_ns, std::int64_t local_ns) noexcept {
  if (local_ns <= exchange_ns) return 0;
  const auto difference = static_cast<std::uint64_t>(local_ns - exchange_ns);
  return static_cast<std::uint32_t>(std::min<std::uint64_t>(
      difference, std::numeric_limits<std::uint32_t>::max()
  ));
}

class ShmSegment {
public:
  ShmSegment() = default;
  ShmSegment(const ShmSegment&) = delete;
  ShmSegment& operator=(const ShmSegment&) = delete;
  ShmSegment(ShmSegment&& o) noexcept { swap(o); }
  ShmSegment& operator=(ShmSegment&& o) noexcept {
    if (this != &o) { close_(); swap(o); }
    return *this;
  }
  ~ShmSegment() { close_(); }

  [[nodiscard]] void* base() const noexcept { return base_; }

  static Result<ShmSegment> open(const std::string& name, std::size_t bytes,
                                 gconf::shm::v2::SegKind kind, std::uint32_t entry_size,
                                 std::uint32_t capacity, std::uint64_t schema_hash, bool create) {
    namespace v2 = gconf::shm::v2;
    const int flags = create ? (O_CREAT | O_RDWR | O_TRUNC) : O_RDWR;
    const int fd = ::shm_open(name.c_str(), flags, 0660);
    if (fd < 0) return std::unexpected(Error::ShmOpen);
    if (create && ::ftruncate(fd, static_cast<off_t>(bytes)) != 0) {
      ::close(fd);
      return std::unexpected(Error::ShmOpen);
    }
    void* base = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (base == MAP_FAILED) {
      ::close(fd);
      return std::unexpected(Error::ShmOpen);
    }

    auto* hdr = static_cast<v2::SegHeader*>(base);
    if (create) {
      // 回放段是被动制品，不提供 owner liveness。时间与 pid 均归零，保证相同输入的段逐字节可复现。
      v2::seg_init(*hdr, kind, entry_size, capacity, schema_hash, 0);
      hdr->creator_pid = 0;
    } else {
      const v2::SegError e = v2::seg_check(*hdr, kind, entry_size, capacity, schema_hash);
      if (e != v2::SegError::Ok && e != v2::SegError::SchemaDrift) {
        ::munmap(base, bytes);
        ::close(fd);
        return std::unexpected(Error::SegMismatch);
      }
    }

    ShmSegment s;
    s.base_  = base;
    s.bytes_ = bytes;
    s.fd_    = fd;
    return s;
  }

private:
  void close_() noexcept {
    if (base_) ::munmap(base_, bytes_);
    if (fd_ >= 0) ::close(fd_);
    base_  = nullptr;
    fd_    = -1;
    bytes_ = 0;
  }
  void swap(ShmSegment& o) noexcept {
    std::swap(base_, o.base_);
    std::swap(bytes_, o.bytes_);
    std::swap(fd_, o.fd_);
  }

  void*       base_{nullptr};
  std::size_t bytes_{0};
  int         fd_{-1};
};

template <class Segment>
[[nodiscard]] Result<ShmSegment> open_segment(
    const std::string& name, bool create) {
  using Spec = gconf::shm::v2::SegSpec<Segment>;
  return ShmSegment::open(name, sizeof(Segment), Spec::kind, Spec::entry_size,
                          Spec::capacity, Spec::schema_hash, create);
}

// Book Record → BookTickBoard.slot[lid] 写 BBO(最优档)。
// 输入若多档则只取 L0(截断)。先 claim_if_newer(update_id 真值)赢得本槽再 write(单写者天然赢;
// 若遇非递增的陈旧 update_id 则跳过,符合"只接受更新的盘口版本"语义)。
class BookSink : public Sink {
public:
  explicit BookSink(ReplayBookTickBoard* board) : board_(board) {}
  Result<void> write(const Record& r) override {
    std::uint64_t replaced_old = 0;  // claim_if_newer 出参:被替换的旧 uid;单写者回放用不到
    if (board_->claim_if_newer(r.gid, r.update_id, replaced_old))  // r.gid 即 LID
      board_->slot[r.gid].write(r.ts_ns, r.update_id, r.bid_px[0], r.bid_qty[0], r.ask_px[0],
                                r.ask_qty[0], 0, latency_fraction_ns(r.ts_ns, r.local_ns), 0,
                                r.gid, r.price_scale, r.qty_scale, 0 /*path_idx*/, 0 /*nic*/, 0 /*remote_ip*/);
    else
      ++deduped_;  // update_id ≤ 该 LID 已记录(非递增)→ **未写段**。clean 回放数据恒 0
    return {};
  }

  // 回放结束:若有非递增 update_id 被去重丢弃,告警——回放数据每 symbol 的 update_id 本应单调,
  // >0 说明输入 update_id 有重复/倒退(段里少了记录,而 `done` 计数把它们也算了 → 这里补可观测)。
  void on_finish(bool) override {
    if (deduped_ > 0)
      spdlog::warn("book: {} 条 update_id 非递增(≤已记录)被 claim_if_newer 去重、**未写入段**;"
                   "回放 update_id 本应每 symbol 单调,请检查输入是否有重复/倒退序号", deduped_);
  }

  [[nodiscard]] std::uint64_t deduped() const noexcept { return deduped_; }

private:
  ReplayBookTickBoard* board_;
  std::uint64_t        deduped_{0};
};

[[nodiscard]] inline gconf::shm::v2::DepthLevelPayload
make_depth_level_payload(const Record& record) noexcept {
  gconf::shm::v2::DepthLevelPayload payload{};
  payload.exch_ns = record.ts_ns;
  payload.local_ns = record.local_ns;
  payload.update_id = record.update_id;
  payload.symbol_lid = record.gid;
  payload.price_scale = record.price_scale;
  payload.qty_scale = record.qty_scale;
  payload.depth = record.depth;
  std::copy_n(record.bid_px.begin(), record.depth, payload.bid_px);
  std::copy_n(record.bid_qty.begin(), record.depth, payload.bid_qty);
  std::copy_n(record.ask_px.begin(), record.depth, payload.ask_px);
  std::copy_n(record.ask_qty.begin(), record.depth, payload.ask_qty);
  return payload;
}

// 多档 Record → DepthLevelRing，完整保留输入顺序与每个版本。depth==1 仍走
// BookSink/BookTickBoard；多档路径不按 update_id 去重，异常序号由下游严格审计。
class DepthLevelSink : public Sink {
public:
  explicit DepthLevelSink(gconf::shm::v2::DepthLevelRing* ring)
      : ring_(ring) {}

  Result<void> write(const Record& r) override {
    if (r.depth > gconf::shm::v2::kMaxDepth) {
      return std::unexpected(Error::BookDepthUnsupported);
    }
    ring_->publish(make_depth_level_payload(r));
    ++published_;
    return {};
  }

  void on_finish(bool) override {
    spdlog::info(
        "depth_level: published={} capacity={} head={}",
        published_,
        gconf::shm::v2::DepthLevelRing::CAP,
        ring_->head.load(std::memory_order_acquire));
  }

  [[nodiscard]] std::uint64_t published() const noexcept {
    return published_;
  }

private:
  gconf::shm::v2::DepthLevelRing* ring_;
  std::uint64_t published_{0};
};

[[nodiscard]] inline gconf::shm::v2::ReconstructedDepthLevelPayload
make_reconstructed_depth_payload(const Record& record) noexcept {
  gconf::shm::v2::ReconstructedDepthLevelPayload payload{};
  payload.exch_ns = record.ts_ns;
  payload.local_ns = record.local_ns;
  payload.update_id = record.update_id;
  payload.symbol_lid = record.gid;
  payload.price_scale = record.price_scale;
  payload.qty_scale = record.qty_scale;
  payload.depth = record.depth;
  std::copy_n(record.bid_px.begin(), record.depth, payload.bid_px);
  std::copy_n(record.bid_qty.begin(), record.depth, payload.bid_qty);
  std::copy_n(record.ask_px.begin(), record.depth, payload.ask_px);
  std::copy_n(record.ask_qty.begin(), record.depth, payload.ask_qty);
  return payload;
}

class ReconstructedDepthSink : public Sink {
public:
  explicit ReconstructedDepthSink(
      gconf::shm::v2::ReconstructedDepthLevelRing* ring)
      : ring_(ring) {}

  Result<void> write(const Record& record) override {
    if (record.depth != 10
        && record.depth != 20
        && record.depth != gconf::shm::v2::RECONSTRUCTED_DEPTH_LEVELS) {
      return std::unexpected(Error::BookDepthUnsupported);
    }
    ring_->publish(make_reconstructed_depth_payload(record));
    ++published_;
    return {};
  }

  void on_finish(bool) override {
    spdlog::info(
        "reconstructed_depth: published={} capacity={} head={}",
        published_,
        gconf::shm::v2::ReconstructedDepthLevelRing::CAP,
        ring_->head.load(std::memory_order_acquire));
  }

  [[nodiscard]] std::uint64_t published() const noexcept {
    return published_;
  }

private:
  gconf::shm::v2::ReconstructedDepthLevelRing* ring_;
  std::uint64_t published_{0};
};

class TradeSink : public Sink {
public:
  explicit TradeSink(gconf::shm::v2::TradeRing* ring) : ring_(ring) {}
  Result<void> write(const Record& r) override {
    gconf::shm::v2::TradePayload p{};
    p.exch_ns          = r.ts_ns;
    p.px               = r.px;
    p.qty              = r.qty;
    p.symbol_lid       = r.gid;
    p.is_buy_maker     = r.side;
    p.price_scale      = r.price_scale;
    p.qty_scale        = r.qty_scale;
    p.shm_t_ns_frac    = latency_fraction_ns(r.ts_ns, r.local_ns);
    p.update_id        = r.trade_id;
    ring_->publish(p);
    ++published_;
    return {};
  }

  // 无流控时累计发布数超过环容量意味着消费者可能被绕圈；逐批 ACK 流控会在
  // 每个容量内批次后等待消费者，因此累计数可以安全地超过容量。
  void on_finish(bool flow_control_enabled) override {
    constexpr std::uint64_t cap = gconf::shm::v2::TRADE_RING_CAP;
    if (published_ > cap && flow_control_enabled) {
      spdlog::info(
          "trade: published={} capacity={} with acknowledged flow-control batches",
          published_,
          cap);
    } else if (published_ > cap) {
      spdlog::warn("trade 共发布 {} 条 > 环容量 {} → 广播环绕圈 ~{} 次;realtime=0 全速灌时消费者只拿"
                   "最近一圈(要无损跟上,用 realtime=1.0 真盘节奏)", published_, cap, published_ / cap);
    }
  }

private:
  gconf::shm::v2::TradeRing* ring_;
  std::uint64_t              published_{0};
};

struct CanonicalTradeSequenceState {
  std::uint64_t trade_id{0};
  std::int64_t exchange_ns{0};
};

class CanonicalTradeSink : public Sink {
public:
  explicit CanonicalTradeSink(gconf::shm::v2::CanonicalTradeRing* ring)
      : ring_(ring) {}

  Result<void> write(const Record& record) override {
    if (record.gid >= sequences_.size() || record.ts_ns <= 0
        || record.px == 0 || record.qty == 0 || record.trade_id == 0) {
      spdlog::error(
          "canonical_trade: invalid values lid={} trade_id={} ts_ns={} price={} quantity={}",
          record.gid, record.trade_id, record.ts_ns, record.px, record.qty);
      return std::unexpected(Error::ConfigInvalid);
    }
    CanonicalTradeSequenceState& sequence = sequences_[record.gid];
    if ((sequence.trade_id != 0 && record.trade_id <= sequence.trade_id)
        || (sequence.exchange_ns != 0
            && record.ts_ns < sequence.exchange_ns)) {
      spdlog::error(
          "canonical_trade: order violation lid={} trade_id={} previous_trade_id={} "
          "ts_ns={} previous_ts_ns={}",
          record.gid, record.trade_id, sequence.trade_id, record.ts_ns,
          sequence.exchange_ns);
      return std::unexpected(Error::ConfigInvalid);
    }
    sequence.trade_id = record.trade_id;
    sequence.exchange_ns = record.ts_ns;

    gconf::shm::v2::TradePayload payload{};
    payload.exch_ns = record.ts_ns;
    payload.px = record.px;
    payload.qty = record.qty;
    payload.symbol_lid = record.gid;
    payload.is_buy_maker = record.side;
    payload.price_scale = record.price_scale;
    payload.qty_scale = record.qty_scale;
    payload.shm_t_ns_frac = latency_fraction_ns(record.ts_ns, record.local_ns);
    payload.update_id = record.trade_id;
    ring_->publish(payload);
    ++published_;
    return {};
  }

  void on_finish(bool flow_control_enabled) override {
    constexpr std::uint64_t capacity =
        gconf::shm::v2::CANONICAL_TRADE_RING_CAP;
    if (published_ > capacity && !flow_control_enabled) {
      spdlog::warn(
          "canonical_trade 共发布 {} 条 > 环容量 {}，无 ACK 流控的消费者可能套圈",
          published_, capacity);
    }
  }

private:
  gconf::shm::v2::CanonicalTradeRing* ring_;
  std::array<CanonicalTradeSequenceState, gconf::sym::bnFu::N_LIDS>
      sequences_{};
  std::uint64_t published_{0};
};

}  // namespace mdreplay
