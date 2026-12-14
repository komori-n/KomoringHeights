#ifndef KOMORI_COMMON_TYPE_TRAITS_HPP_
#define KOMORI_COMMON_TYPE_TRAITS_HPP_

#include <cstddef>
#include <type_traits>

namespace komori {
namespace detail {
template <typename From, typename To, typename = void>
struct IsNarrowingConversionImpl : std::true_type {};

template <typename From, typename To>
struct IsNarrowingConversionImpl<From, To, std::void_t<decltype(To{std::declval<From>()})>> : std::false_type {};
}  // namespace detail

template <typename From, typename To>
struct IsNarrowingConversion : detail::IsNarrowingConversionImpl<From, To>::type {};

namespace detail {
template <typename... Args>
struct ConstraintsImpl {
  using Type = std::nullptr_t;
};
}  // namespace detail

/// `std::enable_if_t` 等を並べて SFINAE 制約を書くための補助エイリアス。
/// すべての制約式が成立するときだけ `std::nullptr_t` になる。
template <typename... Args>
using Constraints = typename detail::ConstraintsImpl<Args...>::Type;

/// 空の `std::function` や nullptr の関数ポインタなら false。bool に変換できない callable (ラムダ等) は常に true。
template <typename F>
constexpr bool IsCallableSet(const F& f) {
  if constexpr (std::is_constructible_v<bool, const F&>) {
    return static_cast<bool>(f);
  } else {
    return true;
  }
}

// template 関数のカバレッジ計測は大変なのでやらない
// LCOV_EXCL_START

/// `operator==` から `operator!=` を CRTP で自動定義する基底クラス。
template <typename T>
struct DefineNotEqualByEqual {
  constexpr friend bool operator!=(const T& lhs, const T& rhs) noexcept(noexcept(lhs == rhs)) { return !(lhs == rhs); }
};

/// `operator<` から `<=`、`>`、`>=` を CRTP で自動定義する基底クラス。
template <typename T>
struct DefineComparisonOperatorsByLess {
  constexpr friend bool operator<=(const T& lhs, const T& rhs) noexcept(noexcept(lhs < rhs)) { return !(rhs < lhs); }
  constexpr friend bool operator>(const T& lhs, const T& rhs) noexcept(noexcept(rhs < lhs)) { return rhs < lhs; }
  constexpr friend bool operator>=(const T& lhs, const T& rhs) noexcept(noexcept(lhs < rhs)) { return !(lhs < rhs); }
};

// LCOV_EXCL_STOP

}  // namespace komori

#endif  // KOMORI_COMMON_TYPE_TRAITS_HPP_
