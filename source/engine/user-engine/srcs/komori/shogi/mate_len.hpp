#ifndef KOMORI_SHOGI_MATE_LEN_HPP_
#define KOMORI_SHOGI_MATE_LEN_HPP_

#include <ostream>

#include <komori/saturation_arithmetic.hpp>

#include "komori/common/type_traits.hpp"
#include "komori/shogi/typedefs.hpp"

namespace komori {
namespace detail {
/// `MateLen` と `MateLen16` の実装本体。
/// 初期値として 0 手より小さい手数を表すため、実際の手数に `kOffset` を加えた値を保持する。
template <typename T>
class MateLenImpl : DefineNotEqualByEqual<MateLenImpl<T>>, DefineComparisonOperatorsByLess<MateLenImpl<T>> {
  /// 異なる整数幅の `MateLenImpl` から `offset_len_` を直接コピーするために friend 指定する。
  template <typename S>
  friend class MateLenImpl;

  static_assert(std::is_integral_v<T> && std::is_unsigned_v<T>, "T must be an integer");
  static_assert(sizeof(T) >= 2, "The size of T must be greater than or equal to 2");

 public:
  constexpr explicit MateLenImpl(T len) noexcept : offset_len_{static_cast<T>(len + kOffset)} {}
  template <typename S, Constraints<std::enable_if_t<!IsNarrowingConversion<S, T>::value>> = nullptr>
  // 表現を狭めない MateLen 間の暗黙変換を許可する。
  constexpr MateLenImpl(const MateLenImpl<S>& len) noexcept  // NOLINT(google-explicit-constructor)
      : offset_len_{len.offset_len_} {}
  template <typename S, Constraints<std::enable_if_t<IsNarrowingConversion<S, T>::value>> = nullptr>
  constexpr explicit MateLenImpl(const MateLenImpl<S>& len) noexcept : offset_len_{static_cast<T>(len.offset_len_)} {}
  MateLenImpl() noexcept = default;
  constexpr MateLenImpl(const MateLenImpl&) noexcept = default;
  constexpr MateLenImpl(MateLenImpl&&) noexcept = default;
  constexpr MateLenImpl& operator=(const MateLenImpl&) noexcept = default;
  constexpr MateLenImpl& operator=(MateLenImpl&&) noexcept = default;
  ~MateLenImpl() = default;

  static constexpr MateLenImpl Min() noexcept { return MateLenImpl{DirectConstructTag{}, T{0}}; }

  static constexpr MateLenImpl Infinite() noexcept { return MateLenImpl{kMaxDepthFromRoot + 1}; }

  static constexpr MateLenImpl Minus1() noexcept {
    return MateLenImpl{DirectConstructTag{}, static_cast<T>(kOffset - 1)};
  }

  static constexpr MateLenImpl Zero() noexcept { return MateLenImpl{0}; }

  static constexpr MateLenImpl MaxLen() noexcept { return MateLenImpl{kMaxDepthFromRoot}; }

  constexpr T Len() const noexcept { return sub_sat(offset_len_, kOffset); }

  /// 内部表現（手数 + オフセット）をそのまま返す。値の保存と復元に使う。
  constexpr T OffsetBits() const noexcept { return offset_len_; }
  static constexpr MateLenImpl FromOffsetBits(T bits) noexcept { return MateLenImpl{DirectConstructTag{}, bits}; }

  constexpr MateLenImpl& operator++() noexcept {
    ++offset_len_;
    return *this;
  }
  constexpr MateLenImpl operator++(int) noexcept {
    const MateLenImpl tmp{*this};
    ++offset_len_;
    return tmp;
  }
  constexpr MateLenImpl& operator--() noexcept {
    --offset_len_;
    return *this;
  }
  constexpr MateLenImpl operator--(int) noexcept {
    const MateLenImpl tmp{*this};
    --offset_len_;
    return tmp;
  }

  friend constexpr bool operator==(const MateLenImpl& lhs, const MateLenImpl& rhs) noexcept {
    return lhs.offset_len_ == rhs.offset_len_;
  }

  friend constexpr bool operator<(const MateLenImpl& lhs, const MateLenImpl& rhs) noexcept {
    return lhs.offset_len_ < rhs.offset_len_;
  }

  friend constexpr MateLenImpl operator+(const MateLenImpl& lhs, const T& rhs) noexcept {
    return MateLenImpl{DirectConstructTag{}, static_cast<T>(lhs.offset_len_ + rhs)};
  }

  friend constexpr MateLenImpl operator+(const T& lhs, const MateLenImpl& rhs) noexcept { return rhs + lhs; }

  friend constexpr MateLenImpl operator-(const MateLenImpl& lhs, const T& rhs) noexcept {
    T new_len_plus_ofs = static_cast<T>(lhs.offset_len_ - rhs);
    // 無限からは何を引いても無限
    const auto depth_max_plus_ofs = static_cast<T>(kMaxDepthFromRoot + kOffset);
    if (lhs.offset_len_ >= depth_max_plus_ofs && new_len_plus_ofs < depth_max_plus_ofs) {
      new_len_plus_ofs = depth_max_plus_ofs;
    }
    return MateLenImpl{DirectConstructTag{}, new_len_plus_ofs};
  }

  friend std::ostream& operator<<(std::ostream& os, const MateLenImpl len) {
    if (len.offset_len_ >= kOffset) {
      return os << len.offset_len_ - kOffset;
    }
    return os << "-" << static_cast<int>(-(len.offset_len_ - kOffset));
  }

 private:
  /// 0 手未満の値を表すためのオフセット。
  static constexpr T kOffset = 10;

  /// `len_plus_ofs` から直接構築することを示すタグ。
  struct DirectConstructTag {};
  constexpr MateLenImpl(DirectConstructTag, T len_plus_ofs) : offset_len_{len_plus_ofs} {}

  T offset_len_;
};
}  // namespace detail

using MateLen = detail::MateLenImpl<std::uint32_t>;

/// 16 bit 版の詰み手数。将来拡張への備えとして `MateLen` と型を分けている。
using MateLen16 = detail::MateLenImpl<std::uint16_t>;

}  // namespace komori

#endif  // KOMORI_SHOGI_MATE_LEN_HPP_
