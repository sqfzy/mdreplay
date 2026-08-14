#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>
#include <thread>

#include <spdlog/spdlog.h>

#include <gconf/shm/v2/replay_flow_control.h>

#include "core/config.hpp"

namespace mdreplay {

inline constexpr std::int64_t kLocalSecondNs = 1'000'000'000LL;

struct ReplayFlowRuntime {
  gconf::shm::v2::ReplayFlowControl* control{nullptr};
  FlowControlCfg config;
  std::uint64_t session_nonce{0};
  std::uint64_t next_generation{1};
};

[[nodiscard]] inline std::uint64_t flow_unix_time_ns() noexcept {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::system_clock::now().time_since_epoch()).count());
}

[[nodiscard]] inline std::uint64_t make_replay_session_nonce() noexcept {
  const auto system = flow_unix_time_ns();
  const auto steady = static_cast<std::uint64_t>(
      std::chrono::steady_clock::now().time_since_epoch().count());
  std::uint64_t nonce = system ^ (steady + 0x9e3779b97f4a7c15ULL
      + (system << 6) + (system >> 2));
  return nonce == 0 ? 1 : nonce;
}

[[nodiscard]] inline std::int64_t ceil_local_second_ns(
    std::int64_t timestamp_ns) noexcept {
  const std::int64_t remainder = timestamp_ns % kLocalSecondNs;
  return remainder == 0
      ? timestamp_ns
      : timestamp_ns + (kLocalSecondNs - remainder);
}

inline void initialize_replay_flow_runtime(
    ReplayFlowRuntime& runtime,
    gconf::shm::v2::ReplayFlowControl& control,
    const FlowControlCfg& config) noexcept {
  runtime.control = &control;
  runtime.config = config;
  runtime.session_nonce = make_replay_session_nonce();
  runtime.next_generation = 1;
  gconf::shm::v2::initialize_replay_flow_control(
      control, runtime.session_nonce, flow_unix_time_ns());
}

[[nodiscard]] inline bool replay_flow_has_fatal(
    const ReplayFlowRuntime& runtime) noexcept {
  return gconf::shm::v2::replay_fatal_code(*runtime.control)
      != gconf::shm::v2::ReplayFlowFatalCode::None;
}

inline void fail_replay_flow(
    ReplayFlowRuntime& runtime,
    gconf::shm::v2::ReplayFlowFatalCode code) noexcept {
  gconf::shm::v2::set_replay_fatal_code(*runtime.control, code);
}

[[nodiscard]] inline bool wait_for_replay_ack(
    ReplayFlowRuntime& runtime,
    std::uint64_t generation,
    std::int64_t batch_publish_through_local_ns,
    const std::atomic<bool>& stop_requested) {
  using clock = std::chrono::steady_clock;
  const auto started = clock::now();
  const auto timeout = std::chrono::milliseconds(
      runtime.config.consumer_timeout_ms);
  while (!stop_requested.load(std::memory_order_relaxed)) {
    if (replay_flow_has_fatal(runtime)) {
      spdlog::error(
          "flow_control: fatal={} generation={} "
          "batch_publish_through_local_ns={}",
          static_cast<std::uint32_t>(
              gconf::shm::v2::replay_fatal_code(*runtime.control)),
          generation,
          batch_publish_through_local_ns);
      return false;
    }
    const std::uint64_t acknowledged =
        runtime.control->body.ack_generation.load(std::memory_order_acquire);
    if (acknowledged >= generation) return true;
    const auto now = clock::now();
    if (now - started >= timeout) {
      fail_replay_flow(
          runtime, gconf::shm::v2::ReplayFlowFatalCode::ConsumerTimeout);
      spdlog::error(
          "flow_control: consumer timeout generation={} ack_generation={} "
          "batch_publish_through_local_ns={} timeout_ms={} "
          "consumer_heartbeat_ns={}",
          generation,
          acknowledged,
          batch_publish_through_local_ns,
          runtime.config.consumer_timeout_ms,
          runtime.control->body.consumer_heartbeat_ns.load(
              std::memory_order_acquire));
      return false;
    }
    gconf::shm::v2::update_replay_producer_heartbeat(
        *runtime.control, flow_unix_time_ns());
    std::this_thread::sleep_for(std::chrono::microseconds(100));
  }
  fail_replay_flow(
      runtime, gconf::shm::v2::ReplayFlowFatalCode::ProducerStopped);
  return false;
}

[[nodiscard]] inline bool publish_replay_batch_and_wait(
    ReplayFlowRuntime& runtime,
    std::uint64_t depth_head,
    std::uint64_t trade_head,
    std::int64_t batch_publish_through_local_ns,
    const std::atomic<bool>& stop_requested) {
  const std::uint64_t generation = runtime.next_generation++;
  gconf::shm::v2::publish_replay_generation(
      *runtime.control,
      generation,
      depth_head,
      trade_head,
      batch_publish_through_local_ns,
      flow_unix_time_ns());
  spdlog::debug(
      "flow_control: published generation={} "
      "batch_publish_through_local_ns={} "
      "depth_head={} trade_head={}",
      generation,
      batch_publish_through_local_ns,
      depth_head,
      trade_head);
  return wait_for_replay_ack(
      runtime, generation, batch_publish_through_local_ns, stop_requested);
}

}  // namespace mdreplay
