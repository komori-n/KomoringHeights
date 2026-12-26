#ifndef KOMORI_SEARCH_EXPANSION_CHILD_RESULTS_HPP_
#define KOMORI_SEARCH_EXPANSION_CHILD_RESULTS_HPP_

#include <array>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <vector>

#include "komori/search/expansion/delta_cache.hpp"
#include "komori/shogi/ordered_indices.hpp"
#include "komori/shogi/typedefs.hpp"
#include "komori/tt/search_result.hpp"

namespace komori::search {
struct ChildResultsSnapshot {
  struct Child {
    bool active{};
    tt::SearchResult result{};
  };

  std::vector<Child> children;       ///< 生添字順の状態
  std::vector<std::uint32_t> order;  ///< 並び順の生添字
  DeltaCache::Snapshot delta;
};

/// 子局面の探索結果、並び順、δキャッシュを管理するクラス。
/// `Comparer` は `bool operator()(OrderedIndices::IndexType, OrderedIndices::IndexType)` を満たすこと。
/// `SetForInit()` 後に `FinalizeInitialization()` を1度呼び、以後は `Activate()` / `Deactivate()` で
/// ソート済み状態を保つ。
// 添字は合法手数と OrderedIndices で検証し、探索ホットパスに std::array::at() を追加しない。
// NOLINTBEGIN(cppcoreguidelines-pro-bounds-constant-array-index)
template <typename Comparer>
// コピー・ムーブを明示的に禁止し、メンバの通常破棄に任せる。
class ChildResults {  // NOLINT(cppcoreguidelines-special-member-functions)
 public:
  template <typename C>
  explicit ChildResults(NodeType node_type, C&& comparer)
      : comparer_{std::forward<C>(comparer)}, node_type_{node_type} {}

  ChildResults(const ChildResults&) = delete;
  ChildResults& operator=(const ChildResults&) = delete;
  ChildResults(ChildResults&&) = delete;
  ChildResults& operator=(ChildResults&&) = delete;

  /// 先頭 `size` 個の生添字の状態と並び順を値で写す。
  ChildResultsSnapshot ToSnapshot(std::size_t size) const {
    ChildResultsSnapshot snapshot;
    snapshot.children.reserve(size);
    for (std::size_t i = 0; i < size; ++i) {
      snapshot.children.push_back({active_[i], results_[i]});
    }
    snapshot.order.assign(order_.begin(), order_.end());
    snapshot.delta = delta_cache_.ToSnapshot();
    return snapshot;
  }

  /// `ToSnapshot()` の状態へ戻す。値の範囲と並び順の整合は呼び出し側が検査する。
  void Restore(const ChildResultsSnapshot& snapshot) {
    for (std::size_t i = 0; i < snapshot.children.size(); ++i) {
      active_[i] = snapshot.children[i].active;
      results_[i] = snapshot.children[i].result;
    }
    order_.Clear();
    for (const auto i_raw : snapshot.order) {
      order_.PushBack(i_raw);
    }
    delta_cache_.Restore(snapshot.delta);
  }

  void SetForInit(std::uint32_t i_raw, const tt::SearchResult& result, bool is_active) {
    results_[i_raw] = result;
    active_[i_raw] = is_active;
    if (is_active) {
      order_.PushBack(i_raw);
    }
  }

  /// `FinalizeInitialization()` の前か inactive の間に、設定済みの結果だけを置き換える。
  void ReplaceForInit(std::uint32_t i_raw, const tt::SearchResult& result) { results_[i_raw] = result; }

  /// 初期化後に 1 度だけ呼び出し、並び順とδキャッシュを構築する。
  void FinalizeInitialization() {
    order_.Sort(comparer_);
    RecalcDelta();
  }

  /// `activate` が true なら `i_raw` は inactive であること。一括更新後に `FinalizeBatchUpdate()` を呼ぶ。
  void SetForBatchUpdate(std::uint32_t i_raw, const tt::SearchResult& result, bool activate) {
    results_[i_raw] = result;
    if (activate) {
      active_[i_raw] = true;
      order_.PushBack(i_raw);
    }
  }

  void FinalizeBatchUpdate() {
    order_.Sort(comparer_);
    RecalcDelta();
  }

  void Activate(std::uint32_t i_raw) {
    if (active_[i_raw]) {
      return;
    }

    active_[i_raw] = true;
    order_.PushBack(i_raw);
    delta_cache_.Add(results_[i_raw].Delta(node_type_));
    order_.SortElementAt(order_.Size() - 1, comparer_);
  }

  void ActivateAll(std::uint32_t size) {
    ActivateAll(size, [](std::uint32_t) { return true; });
  }

  template <typename Predicate>
  void ActivateAll(std::uint32_t size, Predicate&& should_activate) {
    bool changed = false;
    for (std::uint32_t i_raw = 0; i_raw < size; ++i_raw) {
      if (!active_[i_raw] && should_activate(i_raw)) {
        active_[i_raw] = true;
        order_.PushBack(i_raw);
        changed = true;
      }
    }

    if (changed) {
      order_.Sort(comparer_);
      RecalcDelta();
    }
  }

  void Deactivate(std::uint32_t i_raw) {
    if (!active_[i_raw]) {
      return;
    }

    active_[i_raw] = false;
    const PnDn orig_delta = results_[i_raw].Delta(node_type_);
    order_.Erase(i_raw);
    delta_cache_.Update(orig_delta, 0);
    RecalcDeltaIfNeeded();
  }

  bool IsActive(std::uint32_t i_raw) const { return active_[i_raw]; }

  void Update(std::uint32_t order, const tt::SearchResult& result) {
    const std::uint32_t i_raw = order_(order);
    const PnDn orig_delta = results_[i_raw].Delta(node_type_);
    results_[i_raw] = result;
    order_.SortElementAt(order, comparer_);
    delta_cache_.Update(orig_delta, result.Delta(node_type_));
    RecalcDeltaIfNeeded();
  }

  PnDn Delta() const { return delta_cache_.Delta(); }
  PnDn DeltaExceptMax() const { return delta_cache_.DeltaExceptMax(); }

  std::uint32_t RawIndex(std::uint32_t order) const { return order_(order); }

  const tt::SearchResult& operator[](std::uint32_t i_raw) const { return results_[i_raw]; }

  std::uint32_t Size() const { return order_.Size(); }
  bool Empty() const { return order_.Empty(); }

  auto begin() const { return order_.begin(); }
  auto end() const { return order_.end(); }

 private:
  void RecalcDelta() {
    delta_cache_ = {};
    if (order_.Size() == 1) {
      const auto& result = results_[order_(0)];
      if (result.Phi(node_type_) != 0) {
        delta_cache_.Add(result.Delta(node_type_));
      }
      return;
    }
    for (const auto i_raw : order_) {
      const auto& result = results_[i_raw];
      if (result.Phi(node_type_) == 0) {
        continue;
      }
      if (result.Delta(node_type_) == 0) {
        break;
      }
      delta_cache_.Add(result.Delta(node_type_));
    }
  }

  void RecalcDeltaIfNeeded() {
    if (delta_cache_.NeedRecalculation()) {
      RecalcDelta();
    }
  }

  Comparer comparer_{};
  NodeType node_type_;
  std::array<tt::SearchResult, kMaxMovesPerNode> results_;
  std::bitset<kMaxMovesPerNode> active_{};
  OrderedIndices order_{};
  DeltaCache delta_cache_{};
};
// NOLINTEND(cppcoreguidelines-pro-bounds-constant-array-index)

template <typename C>
ChildResults(NodeType, C) -> ChildResults<std::decay_t<C>>;

}  // namespace komori::search

#endif  // KOMORI_SEARCH_EXPANSION_CHILD_RESULTS_HPP_
