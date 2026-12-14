#ifndef KOMORI_COMMON_SPAN_HPP_
#define KOMORI_COMMON_SPAN_HPP_

#include <array>
#include <cassert>
#include <cstddef>
#include <initializer_list>
#include <type_traits>
#include <vector>

namespace komori {
namespace detail {

/// C++20 の `std::span` 相当の読み書き可能な非所有 view。
template <typename T>
class NonConstSpan {
 public:
  using value_type = T;
  using pointer = T*;
  using reference = T&;
  using iterator = T*;

  constexpr NonConstSpan() noexcept = default;
  constexpr NonConstSpan(pointer ptr, std::size_t size) noexcept : ptr_{ptr}, size_{size} {}
  template <typename Allocator>
  constexpr NonConstSpan(std::vector<T, Allocator>& vec) noexcept  // NOLINT
      : ptr_{vec.data()}, size_{vec.size()} {}
  template <std::size_t N>
  constexpr NonConstSpan(std::array<T, N>& arr) noexcept  // NOLINT
      : ptr_{arr.data()}, size_{N} {}

  constexpr reference operator[](std::size_t index) const noexcept {
    assert(index < size_);
    return ptr_[index];
  }
  constexpr iterator begin() const noexcept { return ptr_; }
  constexpr iterator end() const noexcept { return ptr_ + size_; }
  constexpr pointer data() const noexcept { return ptr_; }
  constexpr bool empty() const noexcept { return size_ == 0; }
  constexpr std::size_t size() const noexcept { return size_; }

 private:
  pointer ptr_{nullptr};
  std::size_t size_{0};
};

/// 読み取り専用の非所有 view。`NonConstSpan` からの暗黙変換を許す。
template <typename T>
class ConstSpan {
 public:
  using value_type = T;
  using pointer = const T*;
  using reference = const T&;
  using iterator = const T*;

  constexpr ConstSpan() noexcept = default;
  constexpr ConstSpan(pointer ptr, std::size_t size) noexcept : ptr_{ptr}, size_{size} {}
  template <typename Allocator>
  constexpr ConstSpan(const std::vector<T, Allocator>& vec) noexcept  // NOLINT
      : ptr_{vec.data()}, size_{vec.size()} {}
  template <std::size_t N>
  constexpr ConstSpan(const std::array<T, N>& arr) noexcept  // NOLINT
      : ptr_{arr.data()}, size_{N} {}
  constexpr ConstSpan(std::initializer_list<T> init) noexcept : ptr_{init.begin()}, size_{init.size()} {}
  constexpr ConstSpan(NonConstSpan<T> other) noexcept  // NOLINT
      : ptr_{other.data()}, size_{other.size()} {}

  constexpr reference operator[](std::size_t index) const noexcept {
    assert(index < size_);
    return ptr_[index];
  }
  constexpr iterator begin() const noexcept { return ptr_; }
  constexpr iterator end() const noexcept { return ptr_ + size_; }
  constexpr pointer data() const noexcept { return ptr_; }
  constexpr bool empty() const noexcept { return size_ == 0; }
  constexpr std::size_t size() const noexcept { return size_; }

 private:
  pointer ptr_{nullptr};
  std::size_t size_{0};
};

}  // namespace detail

template <typename T>
using Span = std::conditional_t<std::is_const_v<T>,
                                detail::ConstSpan<std::remove_const_t<T>>,
                                detail::NonConstSpan<std::remove_const_t<T>>>;

}  // namespace komori

#endif  // KOMORI_COMMON_SPAN_HPP_
