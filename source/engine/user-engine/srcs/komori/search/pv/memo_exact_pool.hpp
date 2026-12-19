#ifndef KOMORI_SEARCH_PV_MEMO_EXACT_POOL_HPP_
#define KOMORI_SEARCH_PV_MEMO_EXACT_POOL_HPP_

#include <algorithm>
#include <cstddef>
#include <functional>
#include <new>
#include <type_traits>
#include <vector>

namespace komori::search::memo_exact {

/// 厳密探索器の表の node を塊でまとめて取る。表を捨てるときは node を1件ずつ返さず、塊ごと返す。
class NodePool {
 public:
  NodePool() = default;
  NodePool(const NodePool&) = delete;
  NodePool& operator=(const NodePool&) = delete;
  ~NodePool() { Release({}); }

  /// 1つの pool では同じ型の node だけを取る。
  void* AllocateNode(std::size_t bytes, std::size_t align) {
    if (free_ != nullptr) {
      void* p = free_;
      free_ = free_->next;
      return p;
    }
    bytes = (bytes + align - 1) / align * align;
    if (static_cast<std::size_t>(end_ - cur_) < bytes) {
      chunk_bytes_ = std::max(std::min(chunk_bytes_ * 2, kMaxChunkBytes), bytes);
      cur_ = static_cast<std::byte*>(::operator new(chunk_bytes_));
      end_ = cur_ + chunk_bytes_;
      chunks_.push_back(cur_);
    }
    void* p = cur_;
    cur_ += bytes;
    return p;
  }
  void DeallocateNode(void* p) noexcept { free_ = ::new (p) FreeNode{free_}; }

  void* AllocateBuckets(std::size_t bytes) {
    void* p = ::operator new(bytes);
    buckets_.push_back(p);
    return p;
  }
  void DeallocateBuckets(void* p) noexcept {
    if (const auto it = std::find(buckets_.begin(), buckets_.end(), p); it != buckets_.end()) {
      *it = buckets_.back();
      buckets_.pop_back();
    }
    ::operator delete(p);
  }

  /// 確保した領域をすべて返す。塊を1つ返すたびに `progress` を呼ぶ。
  void Release(const std::function<void()>& progress) noexcept {
    for (void* p : buckets_) {
      ::operator delete(p);
    }
    buckets_.clear();
    for (std::byte* c : chunks_) {
      ::operator delete(c);
      if (progress) {
        progress();
      }
    }
    chunks_.clear();
    free_ = nullptr;
    cur_ = end_ = nullptr;
  }

 private:
  struct FreeNode {
    FreeNode* next;
  };
  static constexpr std::size_t kMaxChunkBytes = std::size_t{1} << 20;

  std::vector<std::byte*> chunks_;
  std::vector<void*> buckets_;
  std::byte* cur_{nullptr};
  std::byte* end_{nullptr};
  std::size_t chunk_bytes_{std::size_t{1} << 11};
  FreeNode* free_{nullptr};
};

/// unordered_map の node を `NodePool` から取る allocator。bucket の配列(指しの配列)は個別に確保する。
template <typename T>
class PoolAllocator {
 public:
  using value_type = T;
  using propagate_on_container_copy_assignment = std::true_type;
  using propagate_on_container_move_assignment = std::true_type;
  using propagate_on_container_swap = std::true_type;

  explicit PoolAllocator(NodePool* pool) noexcept : pool_{pool} {}
  template <typename U>
  PoolAllocator(const PoolAllocator<U>& o) noexcept : pool_{o.pool_} {}  // NOLINT(google-explicit-constructor)

  T* allocate(std::size_t n) {
    static_assert(alignof(T) <= alignof(std::max_align_t));
    if (IsNode(n)) {
      return static_cast<T*>(pool_->AllocateNode(sizeof(T), alignof(T)));
    }
    return static_cast<T*>(pool_->AllocateBuckets(n * sizeof(T)));
  }
  void deallocate(T* p, std::size_t n) noexcept {
    if (IsNode(n)) {
      pool_->DeallocateNode(p);
    } else {
      pool_->DeallocateBuckets(p);
    }
  }

  template <typename U>
  bool operator==(const PoolAllocator<U>& o) const noexcept {
    return pool_ == o.pool_;
  }
  template <typename U>
  bool operator!=(const PoolAllocator<U>& o) const noexcept {
    return pool_ != o.pool_;
  }

 private:
  template <typename U>
  friend class PoolAllocator;

  // 指しの大きさの要素は bucket、それより大きい要素は node(次の node への指しと値)である。
  static constexpr bool IsNode(std::size_t n) noexcept { return n == 1 && sizeof(T) > sizeof(void*); }

  NodePool* pool_;
};

}  // namespace komori::search::memo_exact

#endif  // KOMORI_SEARCH_PV_MEMO_EXACT_POOL_HPP_
