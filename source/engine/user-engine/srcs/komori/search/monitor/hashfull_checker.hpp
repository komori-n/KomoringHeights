#ifndef KOMORI_SEARCH_MONITOR_HASHFULL_CHECKER_HPP_
#define KOMORI_SEARCH_MONITOR_HASHFULL_CHECKER_HPP_

#include <cstdint>

#include "komori/search/monitor/node_counter.hpp"
#include "komori/search/monitor/search_monitor_defs.hpp"

namespace komori::search {
class HashfullChecker {
 public:
  struct Snapshot {
    std::uint64_t check_interval{};
    std::uint32_t skip_ratio{};
    std::uint32_t skip{};
    std::uint64_t next_check{};
  };

  HashfullChecker(NodeCounter& counter, std::uint64_t tt_capacity)
      : counter_{counter},
        hashfull_check_interval_{detail::HashfullCheckInterval(tt_capacity)},
        hashfull_check_skip_ratio_{detail::HashfullCheckSkipRatio(tt_capacity)} {}

  Snapshot ToSnapshot() const {
    return {hashfull_check_interval_, hashfull_check_skip_ratio_, hashfull_check_skip_, next_hashfull_check_};
  }

  /// `ToSnapshot()` の状態へ戻す。値の範囲は呼び出し側が検査する。
  void Restore(const Snapshot& snapshot) {
    hashfull_check_interval_ = snapshot.check_interval;
    hashfull_check_skip_ratio_ = snapshot.skip_ratio;
    hashfull_check_skip_ = snapshot.skip;
    next_hashfull_check_ = snapshot.next_check;
  }

  void ResetNext() {
    hashfull_check_skip_ = hashfull_check_skip_ratio_;
    next_hashfull_check_ = counter_.NodeCount() + hashfull_check_interval_;
  }

  /// 数え直しで node 数を `nodes` だけ戻したとき、次の確認も同じだけ前へ戻す。
  void RewindNext(std::uint64_t nodes) {
    next_hashfull_check_ = next_hashfull_check_ > nodes ? next_hashfull_check_ - nodes : 0;
  }

  bool ShouldCheck() {
    --hashfull_check_skip_;
    if (hashfull_check_skip_ > 0) {
      return false;
    }
    hashfull_check_skip_ = hashfull_check_skip_ratio_;
    return counter_.NodeCount() >= next_hashfull_check_;
  }

 private:
  // 呼び出し元が所有するカウンタを追跡する非所有参照。
  NodeCounter& counter_;  // NOLINT(cppcoreguidelines-avoid-const-or-ref-data-members)
  std::uint64_t hashfull_check_interval_{};
  std::uint32_t hashfull_check_skip_ratio_{};
  std::uint32_t hashfull_check_skip_{};
  std::uint64_t next_hashfull_check_{};
};

}  // namespace komori::search

#endif  // KOMORI_SEARCH_MONITOR_HASHFULL_CHECKER_HPP_
