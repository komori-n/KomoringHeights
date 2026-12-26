#ifndef KOMORI_SEARCH_MONITOR_SEARCH_MONITOR_DEFS_HPP_
#define KOMORI_SEARCH_MONITOR_SEARCH_MONITOR_DEFS_HPP_

#include <cstdint>

namespace komori::search {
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
