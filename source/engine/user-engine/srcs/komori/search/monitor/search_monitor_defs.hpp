#ifndef KOMORI_SEARCH_MONITOR_SEARCH_MONITOR_DEFS_HPP_
#define KOMORI_SEARCH_MONITOR_SEARCH_MONITOR_DEFS_HPP_

#include <cstdint>

namespace komori::search {
constexpr double kExecuteGcHashRate = 0.5;
static_assert(kExecuteGcHashRate > 0 && kExecuteGcHashRate < 1.0,
              "kExecuteGcHashRate must be greater than 0 and less than 1");

namespace detail {
constexpr std::uint32_t kMinHashfullCheckSkipRatio = 256;
constexpr std::uint32_t kMaxHashfullCheckSkipRatio = 4096;
constexpr std::uint64_t kHashfullCheckSkipCapacityDivisor = 64;
constexpr std::uint32_t HashfullCheckSkipRatio(std::uint64_t capacity) noexcept {
  const std::uint64_t scaled = capacity / kHashfullCheckSkipCapacityDivisor;
  if (scaled < kMinHashfullCheckSkipRatio) {
    return kMinHashfullCheckSkipRatio;
  }
  if (scaled > kMaxHashfullCheckSkipRatio) {
    return kMaxHashfullCheckSkipRatio;
  }
  return static_cast<std::uint32_t>(scaled);
}
constexpr std::uint64_t HashfullCheckInterval(std::uint64_t capacity) noexcept {
  return capacity / 20;
}
}  // namespace detail

// atomic<uint32_t> のビットマスクとして直接読み書きする。
enum StopReason : std::uint32_t {  // NOLINT(performance-enum-size)
  kNone = 0,
  kThreadsStop = 1 << 0,
  kNodeLimit = 1 << 1,
  kTimeLimit = 1 << 2,
  kSolutionFound = 1 << 3,
  kPvIntegrityFailure = 1 << 4,
};

constexpr const char* PvWorkStatus(bool config_valid, std::uint32_t reason) noexcept {
  return (reason & kPvIntegrityFailure) ? "internal_error"
         : !config_valid                ? "invalid_configuration"
         : (reason & kThreadsStop)      ? "user_stop"
         : (reason & kTimeLimit)        ? "explicit_time_limit"
         : (reason & kNodeLimit)        ? "explicit_node_limit"
                                        : "completed";
}

}  // namespace komori::search

#endif  // KOMORI_SEARCH_MONITOR_SEARCH_MONITOR_DEFS_HPP_
