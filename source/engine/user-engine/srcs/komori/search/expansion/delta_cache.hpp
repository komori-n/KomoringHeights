#ifndef KOMORI_SEARCH_EXPANSION_DELTA_CACHE_HPP_
#define KOMORI_SEARCH_EXPANSION_DELTA_CACHE_HPP_

#include "komori/shogi/typedefs.hpp"

namespace komori::search {
/// 子局面のδ値最大値と有効子数をキャッシュし、子ノード更新時の親δ値の全走査を避ける。
class DeltaCache {
 public:
  struct Snapshot {
    PnDn delta_max{};
    PnDn valid_child_num{};
    bool max_may_not_exist{};
  };

  Snapshot ToSnapshot() const { return {delta_max_, finite_child_count_, max_may_not_exist_}; }

  /// `ToSnapshot()` の状態へ戻す。値の範囲は呼び出し側が検査する。
  void Restore(const Snapshot& snapshot) {
    delta_max_ = snapshot.delta_max;
    finite_child_count_ = snapshot.valid_child_num;
    max_may_not_exist_ = snapshot.max_may_not_exist;
  }

  /// `NeedRecalculation()` が false のときだけ正しい値を返す。
  PnDn Delta() const { return delta_max_ + kPnDnUnit * (finite_child_count_ - 1); }
  PnDn DeltaExceptMax() const { return kPnDnUnit * (finite_child_count_ - 1); }

  void Add(PnDn child_delta) {
    if (child_delta > 0 && child_delta < kInfinitePnDn) {
      if (delta_max_ <= child_delta) {
        delta_max_ = child_delta;
        max_may_not_exist_ = false;
      }
      finite_child_count_++;
    }
  }

  /// Final から non-Final への遷移はサポートしない。
  void Update(PnDn orig_delta, PnDn new_delta) {
    if (orig_delta == 0 || orig_delta == kInfinitePnDn) {
      // Final は Delta の計算対象から外れるため何もしない
    } else if (new_delta == 0 || new_delta == kInfinitePnDn) {
      finite_child_count_--;
      if (delta_max_ == orig_delta) {
        max_may_not_exist_ = true;
      }
    } else {
      if (delta_max_ <= new_delta) {
        delta_max_ = new_delta;
        max_may_not_exist_ = false;
      } else if (delta_max_ == orig_delta) {
        // delta_max_ に対応する子が存在しない可能性がある
        max_may_not_exist_ = true;
      }
    }
  }

  bool NeedRecalculation() const { return max_may_not_exist_; }

 private:
  PnDn delta_max_{};  ///< `max_may_not_exist_` が true のときは上界値
  PnDn finite_child_count_{};
  bool max_may_not_exist_{};
};
}  // namespace komori::search

#endif  // KOMORI_SEARCH_EXPANSION_DELTA_CACHE_HPP_
