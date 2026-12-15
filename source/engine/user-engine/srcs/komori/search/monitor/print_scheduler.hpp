#ifndef KOMORI_SEARCH_MONITOR_PRINT_SCHEDULER_HPP_
#define KOMORI_SEARCH_MONITOR_PRINT_SCHEDULER_HPP_

#include <cstdint>
#include <utility>

#include "komori/common/periodic_alarm.hpp"

namespace komori::search {
class PrintScheduler {
 public:
  struct Snapshot {
    bool enabled{};
    PeriodicAlarm::Snapshot alarm{};
  };

  explicit PrintScheduler(std::uint64_t interval_ms, PeriodicAlarm::Now now = {})
      : alarm_{now ? PeriodicAlarm{std::move(now)} : PeriodicAlarm{}}, enabled_{interval_ms > 0} {
    if (enabled_) {
      alarm_.Start(interval_ms);
    }
  }

  bool Enabled() const { return enabled_; }

  Snapshot ToSnapshot() const { return {enabled_, alarm_.ToSnapshot()}; }

  /// `ToSnapshot()` の状態へ戻す。有効・無効の切り替えは行わず、有効な場合だけタイマーを戻す。
  /// 値の範囲は呼び出し側が検査する。
  void Restore(const Snapshot& snapshot) {
    if (enabled_) {
      alarm_.Restore(snapshot.alarm);
    }
  }

  bool ShouldPrint() { return enabled_ && alarm_.Tick(); }
  /// 呼び出しの間引きをしない `ShouldPrint()`。
  bool ShouldPrintNow() { return enabled_ && alarm_.Poll(); }

 private:
  PeriodicAlarm alarm_;
  bool enabled_;
};

}  // namespace komori::search

#endif  // KOMORI_SEARCH_MONITOR_PRINT_SCHEDULER_HPP_
