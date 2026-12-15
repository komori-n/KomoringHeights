#ifndef KOMORI_COMMON_PERIODIC_ALARM_HPP_
#define KOMORI_COMMON_PERIODIC_ALARM_HPP_

#include <cassert>
#include <chrono>
#include <cstdint>
#include <functional>
#include <utility>

#include <komori/saturation_arithmetic.hpp>

namespace komori {
/// `Tick()` を高頻度で呼ぶ前提で、一定間隔ごとに `true` を返すタイマー。
/// 時刻取得の負荷を抑えるため `kCheckSkip` 回に 1 回だけ時計を確認する。
/// `Tick()` の呼び出し間隔が粗いと通知時刻が遅れる。
class PeriodicAlarm {
 public:
  using Now = std::function<std::uint64_t()>;

  /// 時刻を現在時刻からの相対値で持つ `PeriodicAlarm` の状態スナップショット。
  struct Snapshot {
    std::uint32_t check_skip_remain{};
    std::uint64_t interval_ms{};
    std::int64_t until_notify_ms{};  ///< 過ぎていれば負
  };

  static std::uint64_t DefaultNowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
  }

  PeriodicAlarm() : now_{DefaultNowMs} {}
  explicit PeriodicAlarm(Now now) : now_{std::move(now)} {}
  PeriodicAlarm(const PeriodicAlarm&) = default;
  PeriodicAlarm(PeriodicAlarm&&) noexcept = default;
  PeriodicAlarm& operator=(const PeriodicAlarm&) = default;
  PeriodicAlarm& operator=(PeriodicAlarm&&) noexcept = default;
  ~PeriodicAlarm() = default;

  Snapshot ToSnapshot() const {
    return {check_skip_remain_, interval_ms_, static_cast<std::int64_t>(next_notify_tp_ - now_())};
  }

  /// `snapshot` の状態へ戻す。時計は `DefaultNowMs` に切り替え、相対時間を現在時刻へ付け直す。
  void Restore(const Snapshot& snapshot) {
    now_ = DefaultNowMs;
    check_skip_remain_ = snapshot.check_skip_remain;
    interval_ms_ = snapshot.interval_ms;
    next_notify_tp_ = static_cast<std::uint64_t>(static_cast<std::int64_t>(now_()) + snapshot.until_notify_ms);
  }

  void Start(std::uint64_t interval_ms) {
    assert(interval_ms > 0);
    check_skip_remain_ = kCheckSkip;
    next_notify_tp_ = add_sat(now_(), interval_ms);
    interval_ms_ = interval_ms;
  }

  void Stop() {
    check_skip_remain_ = 0;
    next_notify_tp_ = 0;
    interval_ms_ = 0;
  }

  /// `Start()` 前と `Stop()` 後に呼んではならない（`check_skip_remain_` が桁あふれして 2^32 回 false を返す）。
  bool Tick() {
    assert(interval_ms_ > 0 && check_skip_remain_ > 0);
    --check_skip_remain_;
    if (check_skip_remain_ > 0) {
      return false;
    }

    check_skip_remain_ = kCheckSkip;
    return Poll();
  }

  /// 間引かずに時計を確認する。呼び出しがまばらな長い処理が使う。
  bool Poll() {
    const auto now = now_();
    if (now < next_notify_tp_) {
      return false;
    }

    next_notify_tp_ = add_sat(now, interval_ms_);
    return true;
  }

 private:
  static constexpr std::uint32_t kCheckSkip = 2048;

  Now now_;
  std::uint32_t check_skip_remain_{};
  std::uint64_t interval_ms_{};
  std::uint64_t next_notify_tp_{};
};
}  // namespace komori

#endif  // KOMORI_COMMON_PERIODIC_ALARM_HPP_
