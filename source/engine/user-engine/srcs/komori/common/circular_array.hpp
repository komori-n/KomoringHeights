#ifndef KOMORI_COMMON_CIRCULAR_ARRAY_HPP_
#define KOMORI_COMMON_CIRCULAR_ARRAY_HPP_

#include <array>
#include <cassert>
#include <type_traits>

#include "komori/common/type_traits.hpp"

namespace komori {
// 剰余で正規化した添字を使い、ホットパスに std::array::at() の境界検査を追加しない。
// NOLINTBEGIN(cppcoreguidelines-pro-bounds-constant-array-index)
/// 添字を `mod Size` で循環させて扱う固定長配列。
template <typename T, std::size_t Size>
class CircularArray {
  static_assert(Size > 0, "Size must be positive");

 public:
  constexpr T& operator[](const std::size_t i) noexcept { return data_[i % Size]; }
  constexpr const T& operator[](const std::size_t i) const noexcept { return data_[i % Size]; }

  template <std::nullptr_t Null = nullptr,
            Constraints<std::enable_if_t<Null == nullptr && std::is_default_constructible_v<T>>> = nullptr>
  constexpr void Clear() noexcept(std::is_nothrow_default_constructible_v<T>) {
    for (auto& v : data_) {
      v = T{};
    }
  }

 private:
  std::array<T, Size> data_;
};
// NOLINTEND(cppcoreguidelines-pro-bounds-constant-array-index)
}  // namespace komori

#endif  // KOMORI_COMMON_CIRCULAR_ARRAY_HPP_
