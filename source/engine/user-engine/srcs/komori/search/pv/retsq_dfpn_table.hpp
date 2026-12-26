#ifndef KOMORI_SEARCH_PV_RETSQ_DFPN_TABLE_HPP_
#define KOMORI_SEARCH_PV_RETSQ_DFPN_TABLE_HPP_

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <type_traits>
#include <utility>

#include "komori/common/large_vector.hpp"
#include "komori/search/pv/budget/memory_budget.hpp"
#include "komori/shogi/typedefs.hpp"

namespace komori::search::memo_exact {

/// 返却則の df-pn が覚える、1 つの問いの答えと pn/dn。
struct RetSqDfpnEntry {
  static constexpr std::int16_t kNotProven = std::numeric_limits<std::int16_t>::max();

  Key key;                    ///< 0 は空き
  Key premise;                ///< `given_no_len` が前提にする局面の鍵
  std::int16_t no_len;        ///< この手数以内には詰まない
  std::int16_t given_no_len;  ///< `premise` の局面が同じ手数以内に詰まないなら、この手数以内には詰まない
  std::int16_t yes_len;       ///< この手数以内に詰む
  std::int16_t cap;           ///< `pn` と `dn` が表す問いの手数
  std::uint16_t pn;
  std::uint16_t dn;
  std::uint16_t best;    ///< `yes_len` 手の詰みの初手か、玉方の局面で最後に詰まないことを示した応手(手の下位の bit)
  std::uint16_t amount;  ///< 作り直すのに要る読み数

  static RetSqDfpnEntry For(Key key) { return {key, 0, -1, -1, kNotProven, -1, 0, 0, 0, 0}; }
};
// 空きは全 bit 0 なので、確保した領域を書き直さずに使う。
static_assert(sizeof(RetSqDfpnEntry) == 32 && std::is_trivially_default_constructible_v<RetSqDfpnEntry>);

/// 返却則の df-pn の表。小さく作り、埋まるにつれて広げる。広げられなければ、作り直しやすい項目から追い出す。
class RetSqDfpnTable {
 public:
  static constexpr std::uint64_t kMinBytes = 2ULL * 1024 * 1024;
  static constexpr std::uint64_t kMaxBytes = 128ULL * 1024 * 1024;

  /// `memory` があれば、使う領域をそこへ数える。
  explicit RetSqDfpnTable(std::shared_ptr<PvMemoryBudget> memory, std::uint64_t max_bytes = kMaxBytes)
      : memory_{std::move(memory)}, max_bytes_{max_bytes} {
    if (Charge(kMinBytes)) {
      buckets_.Reallocate(kMinBytes / sizeof(Bucket));
    }
  }
  ~RetSqDfpnTable() { Refund(Bytes()); }
  RetSqDfpnTable(const RetSqDfpnTable&) = delete;
  RetSqDfpnTable& operator=(const RetSqDfpnTable&) = delete;
  RetSqDfpnTable(RetSqDfpnTable&&) = delete;
  RetSqDfpnTable& operator=(RetSqDfpnTable&&) = delete;

  /// 最初の領域を予約できなければ偽。偽の間は、ほかの関数を呼んではいけない。
  bool Ready() const { return buckets_.size() != 0; }
  std::uint64_t Bytes() const { return buckets_.size() * sizeof(Bucket); }

  void Prefetch(Key key) const {
    const Bucket& bucket = buckets_[Index(key, buckets_.size())];
    __builtin_prefetch(&bucket.slots[0]);
    __builtin_prefetch(&bucket.slots[2]);
  }

  RetSqDfpnEntry* Find(Key key) {
    for (RetSqDfpnEntry& e : buckets_[Index(key, buckets_.size())].slots) {
      if (e.key == key) {
        return &e;
      }
    }
    return nullptr;
  }

  /// `key` の項目。無ければ作る。ほかの項目への参照は無効になりうる。
  RetSqDfpnEntry& FindOrCreate(Key key) {
    if (RetSqDfpnEntry* const e = Find(key)) {
      return *e;
    }
    // 多くの bucket があふれる前に広げる。
    if (++added_ > buckets_.size() * kSlots * 3 / 8) {
      Grow();
    }
    RetSqDfpnEntry& slot = Vacate(buckets_, key);
    slot = RetSqDfpnEntry::For(key);
    return slot;
  }

 private:
  static constexpr std::size_t kSlots = 4;
  struct alignas(kSlots * sizeof(RetSqDfpnEntry)) Bucket {
    std::array<RetSqDfpnEntry, kSlots> slots;
  };

  static std::size_t Index(Key key, std::size_t size) { return static_cast<std::size_t>(((key >> 32) * size) >> 32); }

  static RetSqDfpnEntry& Vacate(LargeVector<Bucket>& buckets, Key key) {
    auto& slots = buckets[Index(key, buckets.size())].slots;
    return *std::min_element(slots.begin(), slots.end(), [](const auto& a, const auto& b) {
      return a.key == 0 ? b.key != 0 : b.key != 0 && a.amount < b.amount;
    });
  }

  void Grow() {
    const std::uint64_t bytes = Bytes() * 2;
    if (bytes > max_bytes_ || !Charge(bytes)) {
      added_ = 0;
      return;
    }
    LargeVector<Bucket> larger{buckets_.size() * 2};
    added_ = 0;
    for (const Bucket& bucket : buckets_) {
      for (const RetSqDfpnEntry& e : bucket.slots) {
        if (e.key != 0) {
          Vacate(larger, e.key) = e;
          ++added_;
        }
      }
    }
    Refund(Bytes());
    buckets_ = std::move(larger);
  }

  bool Charge(std::uint64_t bytes) { return !memory_ || (memory_->CanReserve(bytes) && memory_->Reserve(bytes)); }
  void Refund(std::uint64_t bytes) {
    if (memory_ && bytes != 0) {
      memory_->Release(bytes);
    }
  }

  std::shared_ptr<PvMemoryBudget> memory_;
  std::uint64_t max_bytes_;
  LargeVector<Bucket> buckets_;
  /// 今の大きさになったときの項目の数と、それから足した項目の数。広げられなければ 0 から数え直す。
  std::size_t added_{0};
};

}  // namespace komori::search::memo_exact

#endif  // KOMORI_SEARCH_PV_RETSQ_DFPN_TABLE_HPP_
