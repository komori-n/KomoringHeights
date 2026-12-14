#ifndef KOMORI_COMMON_RANGES_HPP_
#define KOMORI_COMMON_RANGES_HPP_

#include <cstddef>
#include <iterator>
#include <type_traits>
#include <utility>

#include "komori/common/type_traits.hpp"

namespace komori {
namespace detail {
// オーバーロード優先順位を下げるダミー引数には組み込み型の long が必要である。
template <typename Range>
std::false_type HasBeginAndEndMembersCheck(long);  // NOLINT(google-runtime-int)

template <typename Range,
          Constraints<decltype(std::declval<Range>().begin()), decltype(std::declval<Range>().end())> = nullptr>
std::true_type HasBeginAndEndMembersCheck(int);

template <typename Range>
struct HasBeginAndEndMembers : decltype(HasBeginAndEndMembersCheck<Range>(0)) {};

template <typename Range, Constraints<std::enable_if_t<std::is_array_v<std::remove_reference_t<Range>>>> = nullptr>
constexpr auto call_begin(Range&& range) noexcept(noexcept(std::begin(std::forward<Range>(range)))) {
  return std::begin(std::forward<Range>(range));
}

template <typename Range,
          Constraints<std::enable_if_t<!std::is_array_v<std::remove_reference_t<Range>> &&
                                       HasBeginAndEndMembers<Range>::value>> = nullptr>
constexpr auto call_begin(Range&& range) noexcept(noexcept(std::forward<Range>(range).begin())) {
  return std::forward<Range>(range).begin();
}

template <typename Range,
          Constraints<std::enable_if_t<!std::is_array_v<std::remove_reference_t<Range>> &&
                                       !HasBeginAndEndMembers<Range>::value>> = nullptr>
constexpr auto call_begin(Range&& range) noexcept(noexcept(begin(std::forward<Range>(range)))) {
  return begin(std::forward<Range>(range));
}

template <typename Range, Constraints<std::enable_if_t<std::is_array_v<std::remove_reference_t<Range>>>> = nullptr>
constexpr auto call_end(Range&& range) noexcept(noexcept(std::end(std::forward<Range>(range)))) {
  return std::end(std::forward<Range>(range));
}

template <typename Range,
          Constraints<std::enable_if_t<!std::is_array_v<std::remove_reference_t<Range>> &&
                                       HasBeginAndEndMembers<Range>::value>> = nullptr>
constexpr auto call_end(Range&& range) noexcept(noexcept(std::forward<Range>(range).end())) {
  return std::forward<Range>(range).end();
}

template <typename Range,
          Constraints<std::enable_if_t<!std::is_array_v<std::remove_reference_t<Range>> &&
                                       !HasBeginAndEndMembers<Range>::value>> = nullptr>
constexpr auto call_end(Range&& range) noexcept(noexcept(end(std::forward<Range>(range)))) {
  return end(std::forward<Range>(range));
}

template <typename IndexType, typename Range>
class WithIndexImpl {
  static_assert(std::is_integral_v<IndexType>, "IndexType must be an integer type");

  /// クラス外からの構築を防ぐための private タグ。
  struct PrivateConstructionTag {};

 public:
  template <typename Iterator>
  class WithIndexIterator {
   public:
    constexpr WithIndexIterator(PrivateConstructionTag,
                                IndexType index,
                                Iterator&& iterator) noexcept(std::is_nothrow_move_constructible_v<Iterator>)
        : index_{index}, iterator_{std::move(iterator)} {}

    constexpr std::pair<IndexType, decltype(*std::declval<Iterator&>())> operator*() noexcept(
        noexcept(*std::declval<Iterator>())) {
      return {index_, std::forward<decltype(*iterator_)>(*iterator_)};
    }

    constexpr WithIndexIterator& operator++() noexcept(noexcept(++std::declval<Iterator&>())) {
      ++index_;
      ++iterator_;
      return *this;
    }

    template <typename EndIterator,
              Constraints<decltype(std::declval<const Iterator>() != std::declval<const EndIterator&>())> = nullptr>
    friend constexpr bool operator!=(const WithIndexIterator& lhs,
                                     const EndIterator& rhs) noexcept(noexcept(lhs.iterator_ != rhs)) {
      return lhs.iterator_ != rhs;
    }

   private:
    IndexType index_;
    Iterator iterator_;
  };

  constexpr explicit WithIndexImpl(Range range) noexcept(
      std::is_nothrow_constructible_v<Range, decltype(std::forward<Range>(range))>)
      : range_{std::forward<Range>(range)} {}
  WithIndexImpl() = delete;

  constexpr auto begin() const noexcept(noexcept(call_begin(std::declval<Range&>()))) {
    using ConstRangeBeginIterator = decltype(call_begin(range_));
    return WithIndexIterator<ConstRangeBeginIterator>{PrivateConstructionTag{}, IndexType{0}, call_begin(range_)};
  }

  constexpr auto end() const noexcept(noexcept(call_end(std::declval<Range&>()))) { return call_end(range_); }

 private:
  // lvalue は参照のまま保持する非所有viewであり、呼び出し元が生存期間を保証する。
  Range range_;  // NOLINT(cppcoreguidelines-avoid-const-or-ref-data-members)
};
}  // namespace detail

/// 添字つきの range-based for 用アダプタ（Python の `enumerate` 相当）。
/// インデックス型だけを指定しやすいよう `IndexType` を先頭のテンプレート引数にしている。
template <typename IndexType = std::size_t, typename Range = std::nullptr_t>
constexpr detail::WithIndexImpl<IndexType, Range> WithIndex(Range&& range) noexcept(
    noexcept(detail::WithIndexImpl<IndexType, Range>{std::forward<Range>(range)})) {
  static_assert(std::is_lvalue_reference_v<Range> || std::is_nothrow_move_constructible_v<Range>);
  return detail::WithIndexImpl<IndexType, Range>{std::forward<Range>(range)};
}

namespace detail {
template <typename Range>
class TakeImpl {
 public:
  constexpr TakeImpl(Range range, std::size_t take) noexcept(
      std::is_nothrow_constructible_v<Range, decltype(std::forward<Range>(range))>)
      : range_{std::forward<Range>(range)}, take_{take} {}

  constexpr auto begin() const noexcept(noexcept(call_begin(std::declval<Range&>()))) { return call_begin(range_); }

  constexpr auto end() const noexcept(noexcept(++std::declval<decltype(call_begin(std::declval<Range&>()))&>(),
                                               call_begin(std::declval<Range&>()),
                                               call_end(std::declval<Range&>()))) {
    auto itr = call_begin(range_);
    auto last = call_end(range_);
    for (std::size_t i = 0; i < take_ && itr != last; ++i) {
      ++itr;
    }
    return itr;
  }

 private:
  // lvalue は参照のまま保持する非所有viewであり、呼び出し元が生存期間を保証する。
  Range range_;  // NOLINT(cppcoreguidelines-avoid-const-or-ref-data-members)
  std::size_t take_;
};
}  // namespace detail

template <typename Range>
constexpr auto Take(Range&& range,
                    std::size_t take) noexcept(noexcept(detail::TakeImpl<Range>{std::forward<Range>(range), take})) {
  return detail::TakeImpl<Range>{std::forward<Range>(range), take};
}

}  // namespace komori

#endif  // KOMORI_COMMON_RANGES_HPP_
