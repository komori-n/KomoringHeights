#ifndef KOMORI_SEARCH_PV_BUDGET_MEMORY_BUDGET_HPP_
#define KOMORI_SEARCH_PV_BUDGET_MEMORY_BUDGET_HPP_

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "komori/search/pv/budget/node_handle.hpp"

namespace komori::search {

/// 所有中の主要PV型の保守的概算。累計work予約やRSSではなく、解放時に残量を戻す。
/// 通常TTは対象外。補助枠とledger容量予約も同じ上限内へ含める。
class PvMemoryBudget {
 public:
  static constexpr std::uint64_t kLimit = 512ULL * 1024 * 1024;
  static constexpr std::uint64_t kOuterAuxiliary = 96ULL * 1024 * 1024;
  static constexpr std::uint64_t kNestedAuxiliary = 64ULL * 1024 * 1024;
  /// probe の探索本体 1 つの見積り。`sizeof(SearchCore)` の上界(static_assert で検査)。
  /// 固定値にするのは、構造体の大きさの変化で予約が境界を跨ぎ、探索のノード数が変わるのを防ぐため。
  static constexpr std::uint64_t kProbeCoreEstimate = 21ULL * 1024 * 1024;
  explicit PvMemoryBudget(std::uint64_t limit = kLimit) : limit_{limit} {}
  // 同じownerへの予約/Begin/peak/hit参照はPV thread一つだけ。別threadはReleaseとReserveConcurrentのみ可能。
  bool Reserve(std::uint64_t bytes) {
    // 別threadのReserveConcurrentと上限を超えて重ならないよう、確認と加算を不可分にする。
    auto used = Used();
    do {
      if (Hit() || used > limit_ || bytes > limit_ - used) {
        hit_ = true;
        return false;
      }
    } while (!used_.compare_exchange_weak(used, used + bytes, std::memory_order_relaxed));
    peak_ = std::max(peak_, used + bytes);
    return true;
  }
  /// PV thread と並行に動く別 thread の予約。hit と peak は PV thread のものなので変えない。
  bool ReserveConcurrent(std::uint64_t bytes) {
    auto used = Used();
    do {
      if (used > limit_ || bytes > limit_ - used) {
        return false;
      }
    } while (!used_.compare_exchange_weak(used, used + bytes, std::memory_order_relaxed));
    return true;
  }
  bool CanReserve(std::uint64_t bytes) { return !Hit() && Used() <= limit_ && bytes <= limit_ - Used(); }
  void Release(std::uint64_t bytes) {
    [[maybe_unused]] const auto previous = used_.fetch_sub(bytes, std::memory_order_relaxed);
    assert(previous >= bytes);
  }
  void Begin() {
    hit_ = false;
    peak_ = Used();
    pool_peak_.store(PoolPacked(), std::memory_order_relaxed);
  }
  std::uint64_t Used() const { return used_.load(std::memory_order_relaxed); }
  std::uint64_t Peak() const { return peak_; }
  std::uint64_t Limit() const { return limit_; }
  std::uint64_t Remaining() const {
    const auto used = Used();
    return used <= limit_ ? limit_ - used : 0;
  }
  bool Hit() const { return hit_; }
  // canonical allocationと外部handle数を一つのatomicで数え、同じeventのpeakを保存する。
  // 外部handleの実格納領域はcontainer/補助枠の一部。graph表示では32B/handleを別に示す。
  bool ReservePool(std::uint64_t bytes) {
    if (bytes > UINT32_MAX || !Reserve(bytes)) {
      return false;
    }
    AdjustPool(static_cast<std::int64_t>(bytes), 0);
    return true;
  }
  void ReleasePool(std::uint64_t bytes) {
    AdjustPool(-static_cast<std::int64_t>(bytes), 0);
    Release(bytes);
  }
  void PoolExternal(std::int64_t delta) { AdjustPool(0, delta); }
  std::uint64_t PoolPacked() const { return pool_.load(std::memory_order_relaxed); }
  std::uint64_t PoolPeakPacked() const { return pool_peak_.load(std::memory_order_relaxed); }
  static std::uint64_t PoolFootprint(std::uint64_t packed) {
    return static_cast<std::uint32_t>(packed) + 32ULL * (packed >> 32);
  }
  void RejectPoolCapacity() { hit_ = true; }  // 生成/Reserve/Beginと同じPV threadだけ。

 private:
  std::atomic<std::uint64_t> pool_{0}, pool_peak_{0};
  void AdjustPool(std::int64_t bytes, std::int64_t handles) {
    auto old = pool_.load(std::memory_order_relaxed);
    std::uint64_t next;
    do {
      const auto b = static_cast<std::int64_t>(static_cast<std::uint32_t>(old)) + bytes;
      const auto h = static_cast<std::int64_t>(old >> 32) + handles;
      if (b < 0 || h < 0 || b > UINT32_MAX || h > UINT32_MAX) {
        std::abort();
      }
      next = static_cast<std::uint64_t>(b) | (static_cast<std::uint64_t>(h) << 32);
    } while (!pool_.compare_exchange_weak(old, next, std::memory_order_relaxed));
    auto peak = pool_peak_.load(std::memory_order_relaxed);
    while (PoolFootprint(next) > PoolFootprint(peak) &&
           !pool_peak_.compare_exchange_weak(peak, next, std::memory_order_relaxed)) {
    }
  }

 public:
  static std::shared_ptr<PvMemoryBudget>& Current() {
    static thread_local std::shared_ptr<PvMemoryBudget> current;
    return current;
  }
  static bool LimitHit() { return Current() && Current()->Hit(); }

 private:
  const std::uint64_t limit_;
  std::atomic<std::uint64_t> used_{0};
  std::uint64_t peak_{0};
  bool hit_{false};
};

/// 入れ子は同じownerへ課金。旧graphを次sessionでも数え、hitだけ新outerで解除する。
class PvMemoryBudgetScope {
 public:
  PvMemoryBudgetScope(const std::shared_ptr<PvMemoryBudget>& requested, std::uint64_t auxiliary)
      : previous_{PvMemoryBudget::Current()}, owner_{previous_ ? previous_ : requested}, auxiliary_{auxiliary} {
    if (owner_ && !previous_) {
      owner_->Begin();
    }
    ready_ = !owner_ || owner_->Reserve(auxiliary_);
    PvMemoryBudget::Current() = owner_;
  }
  ~PvMemoryBudgetScope() {
    if (owner_ && ready_) {
      owner_->Release(auxiliary_);
    }
    PvMemoryBudget::Current() = previous_;
  }
  bool Ready() const { return ready_; }
  PvMemoryBudgetScope(const PvMemoryBudgetScope&) = delete;
  PvMemoryBudgetScope& operator=(const PvMemoryBudgetScope&) = delete;

 private:
  const std::shared_ptr<PvMemoryBudget> previous_, owner_;
  const std::uint64_t auxiliary_;
  bool ready_{};
};

template <typename T, typename = void>
struct PvOwnedMemoryReady {
  static bool Check(const T&) { return true; }
};
template <typename T>
struct PvOwnedMemoryReady<T, std::void_t<decltype(std::declval<const T&>().PvMemoryReady())>> {
  static bool Check(const T& value) { return value.PvMemoryReady(); }
};

/// 型layoutを変えず、共有は一度、コピーは別に概算する。最後の強参照で削除後に返却する。
template <typename T, typename... Args>
PvOwnedPtr<T> MakePvMemoryOwned(std::uint64_t estimate, Args&&... args) {
  const auto& owner = PvMemoryBudget::Current();
  if (!owner) {
    auto value = std::make_shared<T>(std::forward<Args>(args)...);
    return PvOwnedMemoryReady<T>::Check(*value) ? value : nullptr;
  }
  if (!owner->Reserve(estimate)) {
    return nullptr;
  }
  struct Charge {
    std::shared_ptr<PvMemoryBudget> owner;
    std::uint64_t estimate;
    Charge(const std::shared_ptr<PvMemoryBudget>& source, std::uint64_t bytes) : owner{source}, estimate{bytes} {}
    Charge(Charge&& other) noexcept : owner{std::move(other.owner)}, estimate{other.estimate} {}
    ~Charge() {
      if (owner) {
        owner->Release(estimate);
      }
    }
  };
  struct Storage {
    Charge charge;  // 逆順破棄でvalue/children解放後に返す。
    T value;
    explicit Storage(Charge&& reservation, Args&&... values)
        : charge{std::move(reservation)}, value(std::forward<Args>(values)...) {}
  };
  Charge reserved{owner, estimate};  // 確保やconstructor失敗も返却し、move後の二重返却を防ぐ。
  const auto storage = std::make_shared<Storage>(std::move(reserved), std::forward<Args>(args)...);
  if (!PvOwnedMemoryReady<T>::Check(storage->value)) {
    return nullptr;
  }
  return PvOwnedPtr<T>{std::shared_ptr<T>{storage, std::addressof(storage->value)}};
}

/// batch用の失敗を返せる所有配列。確保前に新旧両領域を予約し、解放後に旧課金を戻す。
/// allocatorの隠れたgrowthや例外による予算拒否を使わず、capacityは確保要素数そのもの。
template <typename T>
class PvOwnedCapacity {
 public:
  static_assert(std::is_nothrow_move_constructible_v<T>);
  static_assert(std::is_empty_v<std::allocator<T>> && std::allocator_traits<std::allocator<T>>::is_always_equal::value);
  using iterator = T*;
  using const_iterator = const T*;
  PvOwnedCapacity() = default;
  PvOwnedCapacity(std::initializer_list<T> values) { assign(values.begin(), values.end()); }
  PvOwnedCapacity(const PvOwnedCapacity& other)
      : owner_{PvMemoryBudget::Current() ? PvMemoryBudget::Current() : other.owner_} {
    CopyFrom(other);
  }
  PvOwnedCapacity(PvOwnedCapacity&& other) noexcept { *this = std::move(other); }
  ~PvOwnedCapacity() { Reset(); }
  PvOwnedCapacity& operator=(const PvOwnedCapacity& other) {
    if (this != &other) {
      CopyFrom(other);
    }
    return *this;
  }
  PvOwnedCapacity& operator=(PvOwnedCapacity&& other) noexcept {
    if (this != &other) {
      // scope外で作った領域も、移管先にownerがあれば確保済み量を先に引き受ける。
      const auto next_owner = other.owner_ ? other.owner_ : owner_ ? owner_ : PvMemoryBudget::Current();
      if (!other.owner_ && next_owner) {
        if (!next_owner->Reserve(AllocationBytes(other.capacity_))) {
          ready_ = false;
          return *this;  // 元と先の領域・証拠を保持する。
        }
        other.owner_ = next_owner;
      }
      Reset();
      Swap(other);
    }
    return *this;
  }
  PvOwnedCapacity& operator=(const std::vector<T>& other) {
    assign(other.begin(), other.end());
    return *this;
  }
  PvOwnedCapacity& operator=(std::initializer_list<T> values) {
    assign(values.begin(), values.end());
    return *this;
  }

  static constexpr std::uint64_t AllocationBytes(std::size_t capacity) {
    // allocation毎の管理領域。R本体の96Bとは別の領域だけを数える。
    return capacity == 0 ? 0 : capacity * sizeof(T) + 96;
  }
  bool Ready() const { return ready_; }
  /// scope外で作った領域を所有factoryへ渡す場合だけ、既存capacityを移管する。
  bool AdoptCurrent() const {
    if (!ready_) {
      return false;
    }
    if (!owner_ && PvMemoryBudget::Current()) {
      const auto next = PvMemoryBudget::Current();
      if (!next->Reserve(AllocationBytes(capacity_))) {
        return false;
      }
      owner_ = next;
    }
    return true;
  }
  bool reserve(std::size_t count) {
    if (!AdoptCurrent()) {
      ready_ = false;
      return false;
    }
    if (count <= capacity_) {
      return true;
    }
    if (count > (std::numeric_limits<std::uint64_t>::max() - 96) / sizeof(T)) {
      ready_ = false;
      return false;
    }
    const auto bytes = AllocationBytes(count);
    if (owner_ && !owner_->Reserve(bytes)) {
      ready_ = false;
      return false;
    }
    struct PendingReservation {
      std::shared_ptr<PvMemoryBudget> owner;
      std::uint64_t bytes;
      ~PendingReservation() {
        if (owner) {
          owner->Release(bytes);
        }
      }
    } pending{owner_, bytes};  // allocator自体が失敗しても未使用の予約を返す。
    // 要素型はMoveまたは共有証拠のtuple。移動中にcallbackや新規探索を呼ばない。
    // std::allocatorは状態を持たず常に等価。所有owner/capacity/readyだけを領域に保持する。
    std::allocator<T> allocator;
    auto* next = allocator.allocate(count);
    for (std::size_t i = 0; i < size_; ++i) {
      std::allocator_traits<std::allocator<T>>::construct(allocator, next + i, std::move(data_[i]));
    }
    DestroyStorage();
    data_ = next;
    capacity_ = count;
    pending.owner.reset();
    return true;
  }
  // gcc 13 は std::optional / std::shared_ptr を含む T のコピー経路で未初期化読出しを誤検知する。
  // value は T の構築で全メンバーが初期化される。
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#endif
  template <typename... Args>
  bool emplace_back(Args&&... args) {
    if constexpr (sizeof...(Args) == 1 && (std::is_same_v<std::remove_cv_t<std::remove_reference_t<Args>>, T> && ...)) {
      // temporaryを介さず直接構築する。引数が自身の要素ならgrowthで動くので添字で追い直す。
      const auto own_index = OwnIndex(args...);
      if (!ready_ || !EnsureRoomForOne()) {
        return false;
      }
      std::allocator<T> allocator;
      if (own_index) {
        std::allocator_traits<std::allocator<T>>::construct(allocator, data_ + size_,
                                                            static_cast<Args&&>(data_[*own_index])...);
      } else {
        std::allocator_traits<std::allocator<T>>::construct(allocator, data_ + size_, std::forward<Args>(args)...);
      }
      ++size_;
      return true;
    } else {
      T value(std::forward<Args>(args)...);
      if (!ready_ || !EnsureRoomForOne()) {
        return false;
      }
      std::allocator<T> allocator;
      std::allocator_traits<std::allocator<T>>::construct(allocator, data_ + size_, std::move(value));
      ++size_;
      return true;
    }
  }
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif
  bool push_back(const T& value) { return emplace_back(value); }
  bool push_back(T&& value) { return emplace_back(std::move(value)); }
  template <typename Iter>
  bool assign(Iter first, Iter last) {
    PvOwnedCapacity next;
    if (owner_) {
      next.owner_ = owner_;
    }
    const auto count = first == last ? 0 : static_cast<std::size_t>(std::distance(first, last));
    if (!ready_ || !next.reserve(count)) {
      ready_ = false;
      return false;
    }
    for (; first != last; ++first) {
      next.emplace_back(*first);
    }
    Swap(next);
    return true;
  }
  bool resize(std::size_t count) {
    if (!ready_ || !reserve(count)) {
      return false;
    }
    while (size_ > count) {
      pop_back();
    }
    while (size_ < count) {
      emplace_back();
    }
    return true;
  }
  void pop_back() {
    assert(size_ > 0);
    std::allocator<T> allocator;
    std::allocator_traits<std::allocator<T>>::destroy(allocator, data_ + --size_);
  }
  void clear() {
    while (size_ > 0) {
      pop_back();
    }
  }
  iterator erase(const_iterator position) {
    const auto index = static_cast<std::size_t>(position - data_);
    assert(index < size_);
    for (auto i = index + 1; i < size_; ++i) {
      data_[i - 1] = std::move(data_[i]);
    }
    pop_back();
    return data_ + index;
  }
  std::size_t size() const { return size_; }
  std::size_t capacity() const { return capacity_; }
  bool empty() const { return size_ == 0; }
  T* data() { return data_; }
  const T* data() const { return data_; }
  iterator begin() { return data_; }
  const_iterator begin() const { return data_; }
  iterator end() { return size_ ? data_ + size_ : data_; }
  const_iterator end() const { return size_ ? data_ + size_ : data_; }
  T& operator[](std::size_t i) { return data_[i]; }
  const T& operator[](std::size_t i) const { return data_[i]; }
  T& front() { return data_[0]; }
  const T& front() const { return data_[0]; }
  T& back() { return data_[size_ - 1]; }
  const T& back() const { return data_[size_ - 1]; }

 private:
  /// 引数がこの領域の要素そのものなら、その添字を返す。
  std::optional<std::size_t> OwnIndex(const T& arg) const {
    if (std::less_equal<const T*>{}(data_, &arg) && std::less<const T*>{}(&arg, data_ + size_)) {
      return static_cast<std::size_t>(&arg - data_);
    }
    return std::nullopt;
  }
  bool EnsureRoomForOne() {
    if (size_ < capacity_) {
      return true;
    }
    constexpr auto max_count = (std::numeric_limits<std::uint64_t>::max() - 96) / sizeof(T);
    if (capacity_ > max_count / 2) {
      ready_ = false;
      return false;
    }
    return reserve(capacity_ == 0 ? 1 : capacity_ * 2);
  }
  bool CopyFrom(const PvOwnedCapacity& other) {
    PvOwnedCapacity next;
    next.owner_ = PvMemoryBudget::Current() ? PvMemoryBudget::Current() : owner_ ? owner_ : other.owner_;
    if (!other.ready_ || !next.reserve(other.capacity_)) {
      ready_ = false;
      return false;
    }
    // copy途中の失敗もtemporaryの解体で既存要素・領域・予約を返す。
    // nextは別領域でother.capacity_を予約済み。別名にならないのでtemporaryを介さず直接構築する。
    std::allocator<T> allocator;
    for (const auto& value : other) {
      std::allocator_traits<std::allocator<T>>::construct(allocator, next.data_ + next.size_, value);
      ++next.size_;
    }
    Swap(next);
    return true;
  }
  void DestroyStorage() {
    if (!data_) {
      return;
    }
    std::allocator<T> allocator;
    for (std::size_t i = 0; i < size_; ++i) {
      std::allocator_traits<std::allocator<T>>::destroy(allocator, data_ + i);
    }
    allocator.deallocate(data_, capacity_);
    if (owner_) {
      owner_->Release(AllocationBytes(capacity_));
    }
  }
  void Reset() {
    DestroyStorage();
    data_ = nullptr;
    size_ = capacity_ = 0;
  }
  void Swap(PvOwnedCapacity& other) noexcept {
    using std::swap;
    swap(owner_, other.owner_);
    swap(data_, other.data_);
    swap(size_, other.size_);
    swap(capacity_, other.capacity_);
    swap(ready_, other.ready_);
  }
  mutable std::shared_ptr<PvMemoryBudget> owner_{PvMemoryBudget::Current()};
  T* data_{};
  std::size_t size_{}, capacity_{};
  bool ready_{true};
};

/// SFENもNULを含む同じcapacity会計へ置く。暗黙のstring growthやSSO見積りを使わない。
class PvOwnedSfen {
 public:
  bool Ready() const { return storage_.Ready(); }
  bool AdoptCurrent() const { return storage_.AdoptCurrent(); }
  std::string_view View() const { return {data(), size()}; }
  operator std::string_view() const { return View(); }  // NOLINT(google-explicit-constructor)
  const char* data() const { return size() == 0 ? "" : storage_.data(); }
  const char* c_str() const { return data(); }
  std::size_t size() const { return storage_.empty() ? 0 : storage_.size() - 1; }
  std::size_t capacity() const { return storage_.capacity() ? storage_.capacity() - 1 : 0; }
  bool reserve(std::size_t count) {
    return count != std::numeric_limits<std::size_t>::max() && storage_.reserve(count + 1);
  }
  bool assign(std::string_view text) {
    if (!storage_.resize(text.size() + 1)) {
      return false;
    }
    if (!text.empty()) {
      std::memmove(storage_.data(), text.data(), text.size());
    }
    storage_[text.size()] = '\0';
    return true;
  }
  PvOwnedSfen& operator=(std::string_view text) {
    assign(text);
    return *this;
  }
  PvOwnedSfen& operator+=(std::string_view text) {
    const auto offset = size();
    const auto text_address = reinterpret_cast<std::uintptr_t>(text.data());
    const auto own_address = reinterpret_cast<std::uintptr_t>(data());
    const bool aliases = text_address >= own_address && text_address - own_address <= offset;
    const auto source_offset = aliases ? text_address - own_address : 0;
    if (storage_.resize(offset + text.size() + 1)) {
      const auto* source = aliases ? data() + source_offset : text.data();
      if (!text.empty()) {
        std::memmove(storage_.data() + offset, source, text.size());
      }
      storage_.back() = '\0';
    }
    return *this;
  }
  friend bool operator==(const PvOwnedSfen& a, std::string_view b) { return a.View() == b; }
  friend bool operator!=(const PvOwnedSfen& a, std::string_view b) { return !(a == b); }

 private:
  PvOwnedCapacity<char> storage_;
};

}  // namespace komori::search
#endif  // KOMORI_SEARCH_PV_BUDGET_MEMORY_BUDGET_HPP_
