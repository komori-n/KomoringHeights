#ifndef KOMORI_SHOGI_ORDERED_INDICES_HPP_
#define KOMORI_SHOGI_ORDERED_INDICES_HPP_

#include <algorithm>

#include "komori/common/inline_stack.hpp"
#include "komori/shogi/typedefs.hpp"

namespace komori {
/// 手の添字を良い順に保持し、1 要素更新時の再整列を挿入ソートで高速に行う配列。
/// `PushBack()` で登録して `Sort()` で初期整列した後、順位変化時は `SortElementAt()` で部分整列する。
class OrderedIndices {
 public:
  using IndexType = std::uint32_t;

  void Clear() { indices_.clear(); }
  bool Empty() const { return indices_.empty(); }
  IndexType Size() const { return indices_.size(); }

  void PushBack(IndexType raw_index) { indices_.Push(raw_index); }
  IndexType operator()(IndexType order) const { return indices_[order]; }

  void Erase(IndexType raw_index) {
    const auto itr = std::find(indices_.begin(), indices_.end(), raw_index);
    if (itr != indices_.end()) {
      std::move(itr + 1, indices_.end(), itr);
      indices_.Pop();
    }
  }

  template <typename Comparer>
  void Sort(const Comparer& comparer) {
    if (Size() <= 2) {
      if (Size() == 2 && comparer(indices_[1], indices_[0])) {
        std::swap(indices_[0], indices_[1]);
      }
      return;
    }
    if (Size() <= 16) {
      for (IndexType i = 1; i < Size(); ++i) {
        const auto value = indices_[i];
        auto j = i;
        while (j > 0 && comparer(value, indices_[j - 1])) {
          indices_[j] = indices_[j - 1];
          --j;
        }
        indices_[j] = value;
      }
    } else {
      std::sort(indices_.begin(), indices_.end(), comparer);
    }
  }

  /// `[0, i)` と `[i + 1, Size())` がソート済みのとき、`i` 番目の要素を正しい位置へ移動する。
  /// 同値の要素があるときは、それらの先頭へ置く。
  template <typename Comparer>
  void SortElementAt(IndexType i, const Comparer& comparer) {
    if (Size() <= 1) {
      return;
    }

    // 順位が変わらない場合が多いので、二分探索せず現在位置の隣から調べる。
    const auto value = indices_[i];
    auto j = i;
    if (i == 0 || comparer(indices_[i - 1], value)) {
      while (j + 1 < Size() && comparer(indices_[j + 1], value)) {
        indices_[j] = indices_[j + 1];
        ++j;
      }
    } else {
      do {
        indices_[j] = indices_[j - 1];
        --j;
      } while (j > 0 && !comparer(indices_[j - 1], value));
    }
    indices_[j] = value;
  }

  auto begin() { return indices_.begin(); }
  auto end() { return indices_.end(); }
  auto begin() const { return indices_.begin(); }
  auto end() const { return indices_.end(); }

 private:
  InlineStack<IndexType, kMaxMovesPerNode> indices_;
};
}  // namespace komori

#endif  // KOMORI_SHOGI_ORDERED_INDICES_HPP_
