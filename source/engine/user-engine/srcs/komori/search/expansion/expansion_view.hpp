#ifndef KOMORI_SEARCH_EXPANSION_EXPANSION_VIEW_HPP_
#define KOMORI_SEARCH_EXPANSION_EXPANSION_VIEW_HPP_

#include <optional>

#include "komori/common/span.hpp"
#include "komori/search/expansion/child_results.hpp"
#include "komori/tt/search_result.hpp"

namespace komori::search {

/// MovePicker の合法手列と ChildResults を結び付け、並び順で走査するビュー。
template <typename Comparer>
class ExpansionView {
 public:
  ExpansionView(Span<const ExtMove> mp, const ChildResults<Comparer>& results) : mp_{mp}, results_{&results} {}

  std::pair<Move, tt::SearchResult> operator[](std::uint32_t i) const {
    const std::uint32_t i_raw = results_->RawIndex(i);
    return {mp_[i_raw].move, (*results_)[i_raw]};
  }
  Move GetMove(std::uint32_t i) const { return (*this)[i].first; }
  ExtMove GetExtMove(std::uint32_t i) const { return mp_[results_->RawIndex(i)]; }
  tt::SearchResult GetResult(std::uint32_t i) const { return (*this)[i].second; }

  [[nodiscard]] std::optional<std::uint32_t> GetOrderIndex(Move move) const {
    std::uint32_t i = 0;
    for (const auto& [m, _] : *this) {
      if (m == move) {
        return i;
      }
      ++i;
    }
    return std::nullopt;
  }

  std::uint32_t Size() const { return static_cast<std::uint32_t>(results_->Size()); }
  bool Empty() const { return Size() == 0; }

  class Iterator {
   public:
    Iterator(std::uint32_t i, const ExpansionView* ref) : i_{i}, ref_{ref} {}
    Iterator& operator++() {
      ++i_;
      return *this;
    }
    bool operator!=(const Iterator& rhs) const { return i_ != rhs.i_; }
    std::pair<Move, tt::SearchResult> operator*() const { return (*ref_)[i_]; }

   private:
    std::uint32_t i_ = 0;
    const ExpansionView* ref_;
  };

  Iterator begin() const { return Iterator{0, this}; }
  Iterator end() const { return Iterator{Size(), this}; }

  const ChildResults<Comparer>& Results() const { return *results_; }

 private:
  Span<const ExtMove> mp_;
  const ChildResults<Comparer>* results_;
};

}  // namespace komori::search

#endif  // KOMORI_SEARCH_EXPANSION_EXPANSION_VIEW_HPP_
