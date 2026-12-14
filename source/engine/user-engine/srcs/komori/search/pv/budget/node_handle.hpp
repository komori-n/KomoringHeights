#ifndef KOMORI_SEARCH_PV_BUDGET_NODE_HANDLE_HPP_
#define KOMORI_SEARCH_PV_BUDGET_NODE_HANDLE_HPP_

#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <type_traits>
#include <utility>

namespace komori::search {
class PvProofCertificateNode;
struct PvWitnessNode;
struct PvNodeLookup {
  void* pointer{};
  std::uint64_t ticket{};
};

// 全操作は具体ownerの非再帰mutexを通す。payload getter自体はこのinterfaceを呼ばない。
class PvNodeOwner : public std::enable_shared_from_this<PvNodeOwner> {
 public:
  virtual ~PvNodeOwner() = default;
  virtual bool TryRetain(std::uint64_t ticket) = 0;
  virtual PvNodeLookup RetainInternal(std::uint32_t id) = 0;
  virtual PvNodeLookup Lookup(std::uint32_t id) = 0;
  virtual bool Alive(std::uint64_t ticket) = 0;
  virtual void Release(std::uint64_t ticket) = 0;
  virtual void Internalize(std::uint64_t ticket) = 0;
  virtual void RetainForInternal(std::uint64_t ticket) = 0;
  virtual long UseCount(std::uint64_t ticket) = 0;  // NOLINT(google-runtime-int)
};

template <typename T>
class PvNodePtr;
template <typename T>
class PvNodeBorrow;

// shared owner、安定payload pointer、ID32/generation32。raw fallbackも同じ外側の型。
template <typename T>
class PvNodePtr {
  template <typename>
  friend class PvNodePtr;
  template <typename>
  friend class PvNodeBorrow;
  std::shared_ptr<const void> owner_;
  T* pointer_{};
  std::uint64_t ticket_{};

  PvNodeOwner* PoolOwner() const {
    return ticket_ ? const_cast<PvNodeOwner*>(static_cast<const PvNodeOwner*>(owner_.get())) : nullptr;
  }
  void Retain() {
    if (ticket_ && !PoolOwner()->TryRetain(ticket_)) {
      std::abort();
    }
  }

 public:
  PvNodePtr() = default;
  PvNodePtr(std::nullptr_t) {}  // NOLINT(google-explicit-constructor)
  template <typename U, std::enable_if_t<std::is_convertible_v<U*, T*>, int> = 0>
  PvNodePtr(const std::shared_ptr<U>& raw) : owner_{raw}, pointer_{raw.get()} {}  // NOLINT(google-explicit-constructor)
  PvNodePtr(const PvNodePtr& value) : owner_{value.owner_}, pointer_{value.pointer_}, ticket_{value.ticket_} {
    Retain();
  }
  template <typename U, std::enable_if_t<std::is_convertible_v<U*, T*>, int> = 0>
  PvNodePtr(const PvNodePtr<U>& value)  // NOLINT(google-explicit-constructor)
      : owner_{value.owner_}, pointer_{value.pointer_}, ticket_{value.ticket_} {
    Retain();
  }
  PvNodePtr(PvNodePtr&& value) noexcept
      : owner_{std::move(value.owner_)},
        pointer_{std::exchange(value.pointer_, nullptr)},
        ticket_{std::exchange(value.ticket_, 0)} {}
  template <typename U, std::enable_if_t<std::is_convertible_v<U*, T*>, int> = 0>
  PvNodePtr(PvNodePtr<U>&& value) noexcept  // NOLINT(google-explicit-constructor)
      : owner_{std::move(value.owner_)},
        pointer_{std::exchange(value.pointer_, nullptr)},
        ticket_{std::exchange(value.ticket_, 0)} {}
  ~PvNodePtr() {
    if (ticket_) {
      PoolOwner()->Release(ticket_);  // owner_の最後の破棄はReleaseがunlockして戻った後。
    }
  }
  PvNodePtr& operator=(PvNodePtr value) noexcept {
    swap(value);
    return *this;
  }
  void swap(PvNodePtr& value) noexcept {
    owner_.swap(value.owner_);
    std::swap(pointer_, value.pointer_);
    std::swap(ticket_, value.ticket_);
  }
  void reset() { PvNodePtr{}.swap(*this); }
  T* get() const { return pointer_; }
  T* operator->() const {
    assert(pointer_);
    return pointer_;
  }
  T& operator*() const {
    assert(pointer_);
    return *pointer_;
  }
  explicit operator bool() const { return pointer_ != nullptr; }
  bool IsPooled() const { return ticket_ != 0; }
  PvNodeOwner* OwnerIdentity() const { return PoolOwner(); }
  std::uint32_t InternalId() const {
    assert(ticket_);
    return static_cast<std::uint32_t>(ticket_);
  }
  std::uint64_t Ticket() const { return ticket_; }
  long use_count() const {  // NOLINT(google-runtime-int)
    return ticket_ ? PoolOwner()->UseCount(ticket_) : owner_.use_count();
  }
  PvNodeBorrow<T> Borrow() const&;
  PvNodeBorrow<T> Borrow() const&& = delete;
  // 作成中の親へ強参照を移す。失敗可能な確保を全て終えた後だけ使う。
  void TransferToInternal([[maybe_unused]] PvNodeOwner* expected) {
    assert(ticket_ && PoolOwner() == expected);
    PoolOwner()->Internalize(ticket_);
    pointer_ = nullptr;
    ticket_ = 0;
    owner_.reset();
  }
  // 外部handleを経由せず、親の内部参照を直接1つ増やす。TransferToInternalに相当するが保持中の強参照は要らない。
  void RetainForInternal([[maybe_unused]] PvNodeOwner* expected) const {
    assert(ticket_ && PoolOwner() == expected);
    PoolOwner()->RetainForInternal(ticket_);
  }
  static PvNodePtr Adopt(std::shared_ptr<PvNodeOwner> owner, T* pointer, std::uint64_t ticket) {
    assert(ticket && pointer);
    PvNodePtr value;
    value.owner_ = std::move(owner);
    value.pointer_ = pointer;
    value.ticket_ = ticket;
    return value;
  }
};

// 非所有view。root/親handleによるpin中だけ使い、保存するときだけ強参照へ変換する。
template <typename T>
class PvNodeBorrow {
  template <typename>
  friend class PvNodePtr;
  template <typename>
  friend class PvNodeBorrow;
  T* pointer_{};
  std::uintptr_t context_{};  // low bit1はfallback handleへの参照。
  std::uint64_t ticket_{};

 public:
  PvNodeBorrow() = default;
  PvNodeBorrow(std::nullptr_t) {}  // NOLINT(google-explicit-constructor)
  template <typename U, std::enable_if_t<std::is_convertible_v<U*, T*>, int> = 0>
  PvNodeBorrow(const PvNodePtr<U>& value)  // NOLINT(google-explicit-constructor)
      : pointer_{value.get()},
        context_{value.IsPooled() ? reinterpret_cast<std::uintptr_t>(value.OwnerIdentity())
                                  : (reinterpret_cast<std::uintptr_t>(&value.owner_) | 1U)},
        ticket_{value.Ticket()} {}
  template <typename U>
  PvNodeBorrow(PvNodePtr<U>&&) = delete;  // NOLINT(google-explicit-constructor)
  template <typename U>
  PvNodeBorrow(const PvNodePtr<U>&&) = delete;  // NOLINT(google-explicit-constructor)
  static PvNodeBorrow Internal(PvNodeOwner* owner, T* pointer, std::uint32_t id) {
    PvNodeBorrow value;
    value.pointer_ = pointer;
    value.context_ = reinterpret_cast<std::uintptr_t>(owner);
    value.ticket_ = id;
    return value;
  }
  T* get() const { return pointer_; }
  T* operator->() const {
    assert(pointer_);
    return pointer_;
  }
  T& operator*() const {
    assert(pointer_);
    return *pointer_;
  }
  explicit operator bool() const { return pointer_ != nullptr; }
  operator PvNodePtr<T>() const {  // NOLINT(google-explicit-constructor)
    if (!pointer_) {
      return {};
    }
    if (context_ & 1U) {
      PvNodePtr<T> value;
      value.owner_ = *reinterpret_cast<const std::shared_ptr<const void>*>(context_ & ~std::uintptr_t{1});
      value.pointer_ = pointer_;
      return value;
    }
    auto* owner = reinterpret_cast<PvNodeOwner*>(context_);
    const auto retained = owner->RetainInternal(static_cast<std::uint32_t>(ticket_));
    assert(retained.pointer == pointer_);
    return PvNodePtr<T>::Adopt(owner->shared_from_this(), pointer_, retained.ticket);
  }
};
template <typename T>
PvNodeBorrow<T> PvNodePtr<T>::Borrow() const& {
  return PvNodeBorrow<T>{*this};
}

template <typename A, typename B>
bool operator==(const PvNodePtr<A>& a, const PvNodePtr<B>& b) {
  return a.get() == b.get();
}
template <typename A, typename B>
bool operator!=(const PvNodePtr<A>& a, const PvNodePtr<B>& b) {
  return !(a == b);
}
template <typename A, typename B>
bool operator==(const PvNodePtr<A>& a, const std::shared_ptr<B>& b) {
  return a.get() == b.get();
}
template <typename A, typename B>
bool operator==(const std::shared_ptr<A>& a, const PvNodePtr<B>& b) {
  return a.get() == b.get();
}
template <typename A, typename B>
bool operator!=(const PvNodePtr<A>& a, const std::shared_ptr<B>& b) {
  return !(a == b);
}
template <typename A>
bool operator==(const PvNodePtr<A>& a, std::nullptr_t) {
  return !a;
}
template <typename A>
bool operator!=(const PvNodePtr<A>& a, std::nullptr_t) {
  return !!a;
}
template <typename A>
bool operator==(std::nullptr_t, const PvNodePtr<A>& a) {
  return !a;
}
template <typename A>
bool operator!=(std::nullptr_t, const PvNodePtr<A>& a) {
  return !!a;
}
template <typename A, typename B>
bool operator==(const PvNodeBorrow<A>& a, const PvNodeBorrow<B>& b) {
  return a.get() == b.get();
}
template <typename A, typename B>
bool operator!=(const PvNodeBorrow<A>& a, const PvNodeBorrow<B>& b) {
  return !(a == b);
}
template <typename A, typename B>
bool operator==(const PvNodeBorrow<A>& a, const PvNodePtr<B>& b) {
  return a.get() == b.get();
}
template <typename A, typename B>
bool operator!=(const PvNodeBorrow<A>& a, const PvNodePtr<B>& b) {
  return !(a == b);
}
template <typename A, typename B>
bool operator==(const PvNodePtr<A>& a, const PvNodeBorrow<B>& b) {
  return a.get() == b.get();
}
template <typename A, typename B>
bool operator!=(const PvNodePtr<A>& a, const PvNodeBorrow<B>& b) {
  return !(a == b);
}
template <typename A>
bool operator==(const PvNodeBorrow<A>& a, std::nullptr_t) {
  return !a;
}
template <typename A>
bool operator!=(const PvNodeBorrow<A>& a, std::nullptr_t) {
  return !!a;
}
template <typename T>
constexpr bool kPvNodeType = std::is_same_v<std::remove_const_t<T>, PvWitnessNode> ||
                             std::is_same_v<std::remove_const_t<T>, PvProofCertificateNode>;
template <typename T>
using PvOwnedPtr = std::conditional_t<kPvNodeType<T>, PvNodePtr<T>, std::shared_ptr<T>>;
// owner/pointerの幅と64bit ticketのalignmentによるpaddingだけを許す。
static_assert(sizeof(PvNodePtr<const PvWitnessNode>) ==
              (sizeof(void*) == 8 ? 32 : (alignof(std::uint64_t) == 8 ? 24 : 20)));
}  // namespace komori::search
#endif  // KOMORI_SEARCH_PV_BUDGET_NODE_HANDLE_HPP_
