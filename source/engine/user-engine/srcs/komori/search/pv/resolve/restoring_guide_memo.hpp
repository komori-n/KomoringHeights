#ifndef KOMORI_SEARCH_PV_RESOLVE_RESTORING_GUIDE_MEMO_HPP_
#define KOMORI_SEARCH_PV_RESOLVE_RESTORING_GUIDE_MEMO_HPP_

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <tuple>

#include "komori/search/pv/budget/memory_budget.hpp"
#include "komori/tt/transposition_table.hpp"

namespace komori::search {

/// 静止TTのstrict候補選択だけを再利用する。R/履歴/除外可否/詰み証明は保持しない。
/// callerは全workerの合流後、Store/GC/Clear/PV保護世代更新のない単一pass内でだけ使う。
/// SelectStrictProvenFinalはboard内の順序付きentry、hand、PV保護世代だけに依存する。
/// path/depthの異なるhitも単なるguideで、各履歴の全応手証明と独立Verifierは省略しない。
class PvRestoringGuideMemo {
 public:
  static constexpr std::size_t kCapacity = 65536;
  explicit PvRestoringGuideMemo(tt::TranspositionTable& table, std::size_t capacity = kCapacity)
      : memory_{PvMemoryBudget::Current(), ReservationBytes(capacity)},
        table_{table},
        capacity_{std::min(capacity, kCapacity)} {}
  bool Ready() const { return memory_.Ready(); }
  static std::uint64_t ReservationBytes(std::size_t capacity = kCapacity) {
    // 対象64bit ABI: value<=80B + tree links/color<=32B + allocator余白<=16B。
    // mapはrehashせず、key数を制限する。最大8MiBとobjectをlive枠へ先に予約する。
    static_assert(sizeof(typename Storage::value_type) <= 80);
    return sizeof(PvRestoringGuideMemo) + 128ULL * std::min(capacity, kCapacity);
  }
  std::size_t Size() const { return selected_.size(); }

  template <typename Consume>
  std::optional<Move16> Lookup(const Node& node, Consume&& consume) {
    if (!Ready() || !consume()) {
      return std::nullopt;
    }
    ++lookups;
    const CacheKey key{node.Pos().state()->board_key(), node.OrHand(),
                       table_.GetRegularTable().CurrentProtectionGeneration()};
    const auto found = selected_.find(key);
    if (found != selected_.end()) {
      ++hits;
      return found->second;
    }
    ++misses;
    tt::detail::StrictProvenFinalSelection selection;
    const bool complete = table_.ForEachEntryBudgeted(
        node, consume,
        [&](const tt::Context& current, const tt::EntrySnapshot& entry, std::size_t) {
          if (entry.IsProven()) {
            tt::detail::SelectStrictProvenFinal(current, entry, selection);
          }
          return true;
        },
        [&](const tt::Entry*) { ++physical_slots; });
    if (!complete) {
      return std::nullopt;  // 途中までの選択や停止をnegative hitとして残さない。
    }
    const auto move = selection.selected && selection.selected->pv_move != Move16{MOVE_NONE}
                          ? std::optional<Move16>{selection.selected->pv_move}
                          : std::nullopt;
    if (selected_.size() < capacity_) {
      selected_.emplace(key, move);  // 完走した候補なしも、この静止pass内だけ再利用。
    } else {
      ++capacity_fallbacks;
    }
    return move;
  }

  std::uint64_t lookups{}, hits{}, misses{}, physical_slots{}, capacity_fallbacks{};

 private:
  using CacheKey = std::tuple<Key, Hand, std::uint64_t>;
  using Storage = std::map<CacheKey, std::optional<Move16>>;
  const PvMemoryBudgetScope memory_;  // 最初に予約し、map破棄後に最後に返却する。
  tt::TranspositionTable& table_;
  const std::size_t capacity_;
  Storage selected_;
};
}  // namespace komori::search
#endif  // KOMORI_SEARCH_PV_RESOLVE_RESTORING_GUIDE_MEMO_HPP_
