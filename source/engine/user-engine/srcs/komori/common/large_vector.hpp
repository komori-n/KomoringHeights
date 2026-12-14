#ifndef KOMORI_COMMON_LARGE_VECTOR_HPP_
#define KOMORI_COMMON_LARGE_VECTOR_HPP_

#include <cassert>
#include <cstddef>
#include <memory>
#include <type_traits>

#include <misc.h>

namespace komori {

// LargeMemory の連続領域を iterator として公開し、assert で検証した範囲内だけでポインタ演算を行う。
// NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic)
/// `LargeMemory` で確保した領域に要素を保存する簡易ベクター。
/// 全要素をデフォルト構築するがデストラクタは呼ばないため、`T` は trivially destructible に限る。
template <typename T>
class LargeVector {
  static_assert(std::is_default_constructible_v<T>);
  static_assert(std::is_trivially_destructible_v<T>);

 public:
  LargeVector() = default;
  explicit LargeVector(std::size_t n) { Reallocate(n); }
  LargeVector(const LargeVector&) = delete;
  LargeVector& operator=(const LargeVector&) = delete;
  LargeVector(LargeVector&& rhs) noexcept : data_{rhs.data_}, size_{rhs.size_} {
    rhs.data_ = nullptr;
    rhs.size_ = 0;
  }
  LargeVector& operator=(LargeVector&& rhs) noexcept {
    if (this != &rhs) {
      Free();
      data_ = rhs.data_;
      size_ = rhs.size_;
      rhs.data_ = nullptr;
      rhs.size_ = 0;
    }
    return *this;
  }
  ~LargeVector() { Free(); }

  /// 既存要素をすべて破棄し、`n` 要素分の領域を新たに確保・デフォルト構築する。
  void Reallocate(std::size_t n) {
    Free();
    size_ = n;
    // 大容量領域の初回タッチを並列化するため、ゼロクリアは維持する。
    data_ = static_cast<T*>(LargeMemory::static_alloc(sizeof(T) * n, alignof(T), true));
    // ゼロクリアだけではオブジェクトの生存期間が始まらないため、全要素を明示的に構築する。
    std::uninitialized_default_construct_n(data_, n);
  }

  [[nodiscard]] std::size_t size() const noexcept { return size_; }
  [[nodiscard]] T* data() noexcept { return data_; }
  [[nodiscard]] const T* data() const noexcept { return data_; }
  [[nodiscard]] T* begin() noexcept { return data_; }
  [[nodiscard]] const T* begin() const noexcept { return data_; }
  [[nodiscard]] T* end() noexcept { return data_ + size_; }
  [[nodiscard]] const T* end() const noexcept { return data_ + size_; }
  T& operator[](std::size_t idx) noexcept {
    assert(idx < size_);
    return data_[idx];
  }
  const T& operator[](std::size_t idx) const noexcept {
    assert(idx < size_);
    return data_[idx];
  }

 private:
  void Free() noexcept {
    if (data_) {
      LargeMemory::static_free(data_);
      data_ = nullptr;
      size_ = 0;
    }
  }
  T* data_{nullptr};
  std::size_t size_{0};
};
// NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)

}  // namespace komori

#endif  // KOMORI_COMMON_LARGE_VECTOR_HPP_
