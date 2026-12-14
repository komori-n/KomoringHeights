#ifndef KOMORI_COMMON_INLINE_STACK_HPP_
#define KOMORI_COMMON_INLINE_STACK_HPP_

#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <iterator>
#include <new>
#include <type_traits>
#include <utility>

namespace komori {
/// 動的メモリ確保を行わない最大容量 `Size` の固定長スタック。
/// 要素は古い順に 0 から添字付けされ、高速化のため release build では範囲チェックを行わない。
template <typename T,
          std::size_t Size,
          bool CopyConstructible = std::is_copy_constructible_v<T>,
          bool MoveConstructible = std::is_move_constructible_v<T>>
class InlineStack;

namespace detail {
// 固定長の未初期化領域を管理し、assert で検証した添字を使うため、生ストレージと直接アクセスを維持する。
// NOLINTBEGIN(cppcoreguidelines-avoid-c-arrays,cppcoreguidelines-pro-bounds-constant-array-index,cppcoreguidelines-pro-type-member-init,cppcoreguidelines-pro-type-reinterpret-cast)
template <typename T, std::size_t Size>
class InlineStackBase {
 public:
  static_assert(Size > 0, "Size shall be greater than 0");

  InlineStackBase() = default;
  InlineStackBase(std::initializer_list<T> init) {
    for (auto&& val : init) {
      Emplace(std::move(val));
    }
  }
  InlineStackBase(const InlineStackBase&) = delete;
  InlineStackBase(InlineStackBase&&) = delete;
  InlineStackBase& operator=(const InlineStackBase&) = delete;
  InlineStackBase& operator=(InlineStackBase&&) = delete;
  template <typename ForwardItr>
  InlineStackBase(ForwardItr first, ForwardItr last) {
    for (ForwardItr itr = first; itr != last; ++itr) {
      Emplace(*itr);
    }
  }
  ~InlineStackBase() { clear(); }

  template <bool IsConst>
  class Iterator {
   private:
    using parent = std::conditional_t<IsConst, const InlineStackBase, InlineStackBase>;

   public:
    using difference_type = std::ptrdiff_t;
    using value_type = std::conditional_t<IsConst, const T, T>;
    using pointer = std::conditional_t<IsConst, const T*, T*>;
    using reference = std::conditional_t<IsConst, const T&, T>&;
    using iterator_category = std::random_access_iterator_tag;

    Iterator() = default;
    Iterator(parent& stack, std::uint32_t index) : stack_{&stack}, index_{index} {}
    Iterator(const Iterator&) = default;
    Iterator(Iterator&&) noexcept = default;
    Iterator& operator=(const Iterator&) = default;
    Iterator& operator=(Iterator&&) noexcept = default;
    ~Iterator() = default;

    Iterator& operator++() {
      ++index_;
      return *this;
    }
    Iterator operator++(int) {
      const auto tmp = *this;
      ++index_;
      return tmp;
    }
    Iterator& operator--() {
      --index_;
      return *this;
    }
    Iterator operator--(int) {
      const auto tmp = *this;
      --index_;
      return tmp;
    }

    reference operator*() { return (*stack_)[index_]; }
    reference operator*() const { return (*stack_)[index_]; }
    pointer operator->() const { return &(*stack_)[index_]; }
    reference operator[](difference_type n) const { return (*stack_)[index_ + n]; }
    friend difference_type operator-(const Iterator& lhs, const Iterator& rhs) {
      assert(lhs.stack_ == rhs.stack_);
      return static_cast<difference_type>(lhs.index_) - static_cast<difference_type>(rhs.index_);
    }
    friend Iterator& operator+=(Iterator& lhs, difference_type rhs) {
      lhs.index_ += rhs;
      return lhs;
    }
    friend Iterator operator+(const Iterator& lhs, difference_type rhs) {
      return Iterator(lhs.stack_, lhs.index_ + rhs);
    }
    friend Iterator operator+(difference_type lhs, const Iterator& rhs) {
      return Iterator(rhs.stack_, lhs + rhs.index_);
    }
    friend Iterator& operator-=(Iterator& lhs, difference_type rhs) {
      lhs.index_ -= rhs;
      return lhs;
    }
    friend Iterator operator-(const Iterator& lhs, difference_type rhs) {
      return Iterator(lhs.stack_, lhs.index_ - rhs);
    }
    friend bool operator==(const Iterator& lhs, const Iterator& rhs) {
      return lhs.stack_ == rhs.stack_ && lhs.index_ == rhs.index_;
    }
    friend bool operator!=(const Iterator& lhs, const Iterator& rhs) { return !(lhs == rhs); }
    friend bool operator<(const Iterator& lhs, const Iterator& rhs) {
      assert(lhs.stack_ == rhs.stack_);
      return lhs.index_ < rhs.index_;
    }
    friend bool operator>(const Iterator& lhs, const Iterator& rhs) { return rhs < lhs; }
    friend bool operator<=(const Iterator& lhs, const Iterator& rhs) { return !(rhs < lhs); }
    friend bool operator>=(const Iterator& lhs, const Iterator& rhs) { return !(lhs < rhs); }

   private:
    Iterator(parent* stack, std::uint32_t index) : stack_{stack}, index_{index} {}

    parent* stack_{nullptr};
    std::uint32_t index_{0};
  };

  std::uint32_t Push(T val) {
    assert(len_ < Size);
    const auto i = len_++;

    new (&data_[i].bytes) T(std::move(val));
    return i;
  }
  template <typename... Args>
  std::uint32_t Emplace(Args&&... args) {
    assert(len_ < Size);
    const auto i = len_++;

    new (&data_[i].bytes) T(std::forward<Args>(args)...);
    return i;
  }
  /// `Emplace()` と違い、要素を default-init するため trivial な型の領域はゼロ初期化されない。
  std::uint32_t EmplaceDefaultInit() {
    assert(len_ < Size);
    const auto i = len_++;

    new (&data_[i].bytes) T;
    return i;
  }
  void Pop() {
    assert(len_ > 0);
    --len_;
    reinterpret_cast<T*>(&data_[len_].bytes)->~T();
  }

  auto begin() { return Iterator<false>(*this, 0); }
  auto begin() const { return Iterator<true>(*this, 0); }
  auto cbegin() const { return Iterator<true>(*this, 0); }
  friend auto begin(InlineStackBase& stack) { return stack.begin(); }
  friend auto begin(const InlineStackBase& stack) { return stack.begin(); }
  friend auto cbegin(const InlineStackBase& stack) { return stack.cbegin(); }
  auto end() { return Iterator<false>(*this, len_); }
  auto end() const { return Iterator<true>(*this, len_); }
  auto cend() const { return Iterator<true>(*this, len_); }
  friend auto end(InlineStackBase& stack) { return stack.end(); }
  friend auto end(const InlineStackBase& stack) { return stack.end(); }
  friend auto cend(const InlineStackBase& stack) { return stack.cend(); }
  T& front() {
    assert(len_ > 0);
    return *std::launder(reinterpret_cast<T*>(&data_[0].bytes));
  }
  const T& front() const {
    assert(len_ > 0);
    return *std::launder(reinterpret_cast<const T*>(&data_[0].bytes));
  }
  T& back() {
    assert(len_ > 0);
    return *std::launder(reinterpret_cast<T*>(&data_[len_ - 1].bytes));
  }
  const T& back() const {
    assert(len_ > 0);
    return *std::launder(reinterpret_cast<const T*>(&data_[len_ - 1].bytes));
  }
  std::uint32_t size() const { return len_; }
  std::uint32_t max_size() const { return Size; }
  bool empty() const { return len_ == 0; }
  T& operator[](std::uint32_t i) {
    assert(i < len_);
    return *std::launder(reinterpret_cast<T*>(&data_[i].bytes));
  }
  const T& operator[](std::uint32_t i) const {
    assert(i < len_);
    return *std::launder(reinterpret_cast<const T*>(&data_[i].bytes));
  }

  void clear() { clear_after(0); }

  template <std::nullptr_t Null = nullptr>
  void clear_after(std::uint32_t i) {
    assert(i <= len_);
    if constexpr (std::is_trivially_destructible_v<T>) {
      len_ = i;
    } else {
      while (len_ > i) {
        Pop();
      }
    }
  }

 protected:
  void CopyFrom(const InlineStackBase& rhs) noexcept(std::is_nothrow_copy_constructible_v<T>) {
    assert(len_ == 0);
    if constexpr (std::is_trivially_copyable_v<T>) {
      len_ = rhs.len_;
      std::copy(rhs.data_.begin(), rhs.data_.begin() + len_, data_.begin());
    } else {
      while (len_ < rhs.len_) {
        new (&data_[len_].bytes) T(rhs[len_]);
        ++len_;
      }
    }
  }

  void MoveFrom(InlineStackBase& rhs) noexcept(std::is_nothrow_move_constructible_v<T> &&
                                               std::is_nothrow_destructible_v<T>) {
    assert(len_ == 0);
    if constexpr (std::is_trivially_copyable_v<T>) {
      len_ = rhs.len_;
      std::copy(rhs.data_.begin(), rhs.data_.begin() + len_, data_.begin());
      rhs.len_ = 0;
    } else {
      while (len_ < rhs.len_) {
        new (&data_[len_].bytes) T(std::move(rhs[len_]));
        ++len_;
      }
      rhs.clear();
    }
  }

 private:
  struct alignas(alignof(T)) Data {
    std::byte bytes[sizeof(T)];
  };

  std::array<Data, Size> data_;
  std::uint32_t len_{0};
};
// NOLINTEND(cppcoreguidelines-avoid-c-arrays,cppcoreguidelines-pro-bounds-constant-array-index,cppcoreguidelines-pro-type-member-init,cppcoreguidelines-pro-type-reinterpret-cast)

}  // namespace detail

/// `InlineStack` の生存中の要素を `T*` のポインタ演算なしで参照する読み取り専用 view。
/// 参照先のスタックを破棄するか、参照中の要素を削除すると無効になる。
template <typename T, std::size_t Size>
class InlineStackView {
  using Stack = detail::InlineStackBase<T, Size>;

 public:
  using value_type = T;
  using reference = const T&;
  using iterator = typename Stack::template Iterator<true>;
  using const_iterator = iterator;

  InlineStackView() = default;

  iterator begin() const { return stack_ == nullptr ? iterator{} : iterator{*stack_, 0}; }
  iterator end() const { return stack_ == nullptr ? iterator{} : iterator{*stack_, size_}; }
  reference operator[](std::uint32_t i) const {
    assert(i < size_);
    return (*stack_)[i];
  }
  std::uint32_t size() const { return size_; }
  bool empty() const { return size_ == 0; }

 private:
  template <typename U, std::size_t OtherSize>
  friend InlineStackView<U, OtherSize> ToView(const InlineStack<U, OtherSize>& stack);

  explicit InlineStackView(const Stack& stack) : stack_{&stack}, size_{stack.size()} {}

  const Stack* stack_{nullptr};
  std::uint32_t size_{0};
};

// 各特殊化はコピー・ムーブ可否を明示し、要素の破棄は基底クラスに集約する。
// NOLINTBEGIN(cppcoreguidelines-special-member-functions)
template <typename T, std::size_t Size>
class InlineStack<T, Size, true, true> : public detail::InlineStackBase<T, Size> {
  using Base = detail::InlineStackBase<T, Size>;

 public:
  using Base::Base;
  InlineStack() = default;
  InlineStack(const InlineStack& rhs) noexcept(std::is_nothrow_copy_constructible_v<T>) : Base() {
    this->CopyFrom(rhs);
  }
  InlineStack(InlineStack&& rhs) noexcept(std::is_nothrow_move_constructible_v<T> &&
                                          std::is_nothrow_destructible_v<T>) {
    this->MoveFrom(rhs);
  }
  InlineStack& operator=(const InlineStack& rhs) noexcept(std::is_nothrow_copy_constructible_v<T> &&
                                                          std::is_nothrow_destructible_v<T>) {
    if (this != &rhs) {
      this->clear();
      this->CopyFrom(rhs);
    }
    return *this;
  }
  InlineStack& operator=(InlineStack&& rhs) noexcept(std::is_nothrow_move_constructible_v<T> &&
                                                     std::is_nothrow_destructible_v<T>) {
    if (this != &rhs) {
      this->clear();
      this->MoveFrom(rhs);
    }
    return *this;
  }
};

template <typename T, std::size_t Size>
class InlineStack<T, Size, true, false> : public detail::InlineStackBase<T, Size> {
  using Base = detail::InlineStackBase<T, Size>;

 public:
  using Base::Base;
  InlineStack() = default;
  InlineStack(const InlineStack& rhs) noexcept(std::is_nothrow_copy_constructible_v<T>) : Base() {
    this->CopyFrom(rhs);
  }
  InlineStack(InlineStack&&) = delete;
  InlineStack& operator=(const InlineStack& rhs) noexcept(std::is_nothrow_copy_constructible_v<T> &&
                                                          std::is_nothrow_destructible_v<T>) {
    if (this != &rhs) {
      this->clear();
      this->CopyFrom(rhs);
    }
    return *this;
  }
  InlineStack& operator=(InlineStack&&) = delete;
};

template <typename T, std::size_t Size>
class InlineStack<T, Size, false, true> : public detail::InlineStackBase<T, Size> {
  using Base = detail::InlineStackBase<T, Size>;

 public:
  using Base::Base;
  InlineStack() = default;
  InlineStack(const InlineStack&) = delete;
  InlineStack(InlineStack&& rhs) noexcept(std::is_nothrow_move_constructible_v<T> &&
                                          std::is_nothrow_destructible_v<T>) {
    this->MoveFrom(rhs);
  }
  InlineStack& operator=(const InlineStack&) = delete;
  InlineStack& operator=(InlineStack&& rhs) noexcept(std::is_nothrow_move_constructible_v<T> &&
                                                     std::is_nothrow_destructible_v<T>) {
    if (this != &rhs) {
      this->clear();
      this->MoveFrom(rhs);
    }
    return *this;
  }
};

template <typename T, std::size_t Size>
class InlineStack<T, Size, false, false> : public detail::InlineStackBase<T, Size> {
  using Base = detail::InlineStackBase<T, Size>;

 public:
  using Base::Base;
  InlineStack() = default;
  InlineStack(const InlineStack&) = delete;
  InlineStack(InlineStack&&) = delete;
  InlineStack& operator=(const InlineStack&) = delete;
  InlineStack& operator=(InlineStack&&) = delete;
};
// NOLINTEND(cppcoreguidelines-special-member-functions)

template <typename T, std::size_t Size>
inline InlineStackView<T, Size> ToView(const InlineStack<T, Size>& stack) {
  return InlineStackView<T, Size>{stack};
}

template <typename T, std::size_t Size>
InlineStackView<T, Size> ToView(InlineStack<T, Size>&&) = delete;

template <typename T, std::size_t Size>
InlineStackView<T, Size> ToView(const InlineStack<T, Size>&&) = delete;
}  // namespace komori

#endif  // KOMORI_COMMON_INLINE_STACK_HPP_
