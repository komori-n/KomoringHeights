#ifndef KOMORI_TT_REGULAR_TABLE_HPP_
#define KOMORI_TT_REGULAR_TABLE_HPP_

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdlib>
#include <limits>
#include <mutex>
#include <numeric>
#include <vector>

#include "komori/common/large_vector.hpp"
#include "komori/shogi/typedefs.hpp"
#include "komori/tt/accessor.hpp"
#include "komori/tt/candidate_range.hpp"
#include "komori/tt/entry.hpp"

namespace komori::tt {

namespace detail {
/// `CalculateHashRate()` がサンプリングする TTエントリ数。
/// `n = 10000` で真値との差が ±0.01 以内に収まる確率が約 95% になり、速度とのバランスから選んだ。
constexpr std::size_t kHashfullCalcEntries = 10000;

/// サンプリングの際に連続した領域を避けるためのステップ幅。素数である 433 を使う
/// ことで周期的な偏りが出にくい。
constexpr std::size_t kSamplingStride = 433;

inline std::size_t SamplingStride(std::size_t capacity) {
  assert(capacity > 0);

  std::size_t sampling_stride = kSamplingStride % capacity;
  if (sampling_stride == 0) {
    sampling_stride = 1;
  }
  while (std::gcd(sampling_stride, capacity) != 1) {
    sampling_stride++;
  }
  return sampling_stride;
}

}  // namespace detail

/// 経路に依存しない探索結果を管理する通常TT。
/// 盤面キーだけで決まる候補(`CandidateRange`)の中で置換するので、全表を走査する GC は要らない。
// 置換表の連続配置と統計の 10 分率・1000 分率を式の近傍に保持する。
// NOLINTBEGIN(cppcoreguidelines-pro-bounds-constant-array-index,cppcoreguidelines-pro-bounds-pointer-arithmetic,cppcoreguidelines-pro-type-const-cast,cppcoreguidelines-avoid-magic-numbers)
class RegularTable {
 public:
  static constexpr std::size_t kSizePerEntry = sizeof(Entry);

  /// 1 レベルの件数。容量はこの倍数にする。
  static constexpr std::size_t kLevelEntries = kBucketWays * kLevelBuckets;

  /// デフォルト構築では領域を確保しない。使用前に `Resize()` を呼ぶこと。
  RegularTable() = default;
  explicit RegularTable(std::size_t size_byte) { Resize(size_byte); }
  RegularTable(const RegularTable&) = delete;
  RegularTable(RegularTable&&) noexcept = delete;
  RegularTable& operator=(const RegularTable&) = delete;
  RegularTable& operator=(RegularTable&&) noexcept = delete;
  ~RegularTable() = default;

  void Resize(std::size_t size_byte) {
    // Entry はデフォルト構築時に無効状態となるため、追加の Clear() は不要である。
    entries_.Reallocate(EntriesFor(size_byte));
    state_.Reset();
  }

  /// 探索スレッドが停止している状態で呼ぶ。
  void Clear() {
    for (auto&& entry : entries_) {
      entry.ClearAll();
    }
    protection_generation_.store(kInitialProtectionGeneration, std::memory_order_release);
    state_.Reset();
  }

  void SetUndoRange(EntryUndoLog& log) const noexcept {
    log.begin = entries_.data();
    log.end = entries_.data() + entries_.size();
    log.scope = 1;
    log.stamps.Release();
  }

  /// 位置 `first` より後ろの記録を新しい順に戻し、記録を捨てる。
  void RestoreUndo(EntryUndoLog& log, std::size_t first = 0) {
    assert(tl_entry_undo_log != &log);
    log.records.PopUntil(first, [&](const EntryUndoRecord& record) {
      entries_[record.index].RestoreUndo(record);
      log.stamps.Restore(record.index, record.prev_stamp);
    });
  }

  /// 位置 `first` 以後の記録を `outer` の scope へ移す。`outer` で記録済みの slot の記録は捨てる。
  static void CommitUndo(EntryUndoLog& log, std::size_t first, std::uint32_t outer) {
    log.records.Filter(first, [&](const EntryUndoRecord& record) {
      log.stamps.Exchange(record.index, outer);
      return record.prev_stamp != outer;
    });
  }

  void RestoreUndoUnlessFinal(EntryUndoLog& log) {
    assert(tl_entry_undo_log != &log);
    log.records.PopUntil(0, [&](const EntryUndoRecord& record) {
      entries_[record.index].RestoreUndoUnlessFinal(record);
      log.stamps.Restore(record.index, record.prev_stamp);
    });
  }

  /// 通常は PV保護世代を進めるだけで保護を解除し、周回時だけ全 TTエントリの世代を 0 にする。
  /// `searched_len` と `pv_move` は通常 TT の構築済み情報として残す。
  void AdvanceProtectionGeneration() {
    const ProtectionGeneration generation = CurrentProtectionGeneration();
    if (generation < kMaxProtectionGeneration) {
      protection_generation_.store(static_cast<ProtectionGeneration>(generation + 1), std::memory_order_release);
      return;
    }

    for (auto&& entry : entries_) {
      const std::lock_guard lock{entry};
      if (!entry.IsNull()) {
        entry.ResetProtectionGeneration();
      }
    }
    protection_generation_.store(kInitialProtectionGeneration, std::memory_order_release);
  }

  ProtectionGeneration CurrentProtectionGeneration() const noexcept {
    return protection_generation_.load(std::memory_order_acquire);
  }

  /// 探索が止まった境界での復元用。
  void RestoreProtectionGeneration(ProtectionGeneration generation) noexcept {
    protection_generation_.store(generation, std::memory_order_release);
  }

  /// 探索が止まっている状態で、添字 `[first, first + count)` の TTエントリを同期なしで `out` へ写す。
  void ReadEntries(std::size_t first, std::size_t count, EntrySnapshot* out) const noexcept {
    assert(first <= entries_.size() && count <= entries_.size() - first);
    for (std::size_t i = 0; i < count; ++i) {
      out[i] = entries_[first + i].ExportUnchecked();
    }
  }

  /// 探索が止まっている状態で、`in` の `count` 個を添字 `first` 以降へ同期なしで書く。版と lock bit は 0 に戻る。
  void WriteEntries(std::size_t first, const EntrySnapshot* in, std::size_t count) noexcept {
    assert(first <= entries_.size() && count <= entries_.size() - first);
    for (std::size_t i = 0; i < count; ++i) {
      entries_[first + i].ImportUnchecked(in[i]);
    }
  }

  /// 復元した表を `Resize(size_byte)` の大きさにし、entry を `Candidates()` から引けるようにする。
  /// あふれフラグは保存しないので付け直す。大きさか置き場所の規則が違う版で保存した表なら、全件を入れ直して false
  /// を返す。
  bool AdoptRestoredEntries(std::size_t size_byte) {
    const auto in_use = [](const Entry& entry) { return !entry.IsNull() && !entry.IsFor(kInvalidKey); };
    if (EntriesFor(size_byte) == entries_.size() &&
        std::all_of(entries_.begin(), entries_.end(),
                    [&](const Entry& entry) { return !in_use(entry) || Candidates().RestoreSpillFlags(entry); })) {
      return true;
    }
    // 古い表を残したまま新しい表を確保すると huge page が足りなくなりやすいので、写しを取って先に解放する。
    std::vector<EntrySnapshot> restored;
    restored.reserve(entries_.size());
    for (const auto& entry : entries_) {
      if (in_use(entry)) {
        restored.push_back(entry.ExportUnchecked());
      }
    }
    Resize(size_byte);
    for (const auto& snapshot : restored) {
      Candidates().InsertRestored(snapshot, CurrentProtectionGeneration());
    }
    return false;
  }

  /// 探索が止まっている状態で、混み具合とバケットごとのあふれフラグを、表を保存した時点の値に戻す。
  /// `AdoptRestoredEntries()` が付け直したフラグでは、保存した時点で引けなかった entry も引ける。
  void RestoreSpillState(std::uint32_t crowding, const std::vector<std::uint16_t>& bucket_flags) {
    assert(bucket_flags.size() * kBucketWays == entries_.size());
    state_.crowding.store(crowding, std::memory_order_relaxed);
    for (std::size_t bucket = 0; bucket < bucket_flags.size(); ++bucket) {
      Candidates().ReplaceSpillFlags(bucket, std::uint32_t{bucket_flags[bucket]} << 16);
    }
  }

  CandidateRange Candidates() const {
    assert(entries_.size() > 0);
    return {const_cast<Entry*>(entries_.data()), entries_.size() / kBucketWays, const_cast<ReplacementState*>(&state_)};
  }

  double CalculateHashRate() const {
    if (entries_.size() == 0) {
      return 0.0;
    }
    std::size_t used_count = 0;
    const std::size_t sampling_stride = detail::SamplingStride(entries_.size());
    std::size_t idx = 0;
    for (std::size_t i = 0; i < detail::kHashfullCalcEntries; ++i) {
      {
        if (!entries_[idx].IsNull()) {
          used_count++;
        }
      }

      // 連続領域をカウントすると偏りが出やすくなるので、値をずらしてサンプリングする。
      idx = (idx + sampling_stride) % entries_.size();
    }

    return static_cast<double>(used_count) / detail::kHashfullCalcEntries;
  }

  /// 手順構築の間だけ true にする。手順上の証明を追い出すと、手順構築が同じ局面の再証明を繰り返して進まなくなる。
  void SetKeepProven(bool keep) noexcept { state_.keep_proven.store(keep, std::memory_order_relaxed); }

  /// 詰み探索の証明が同じ証明駒の完成鎖より短いとき、別の entry に残すかを決める。総枠で止まった後の構築し直しの
  /// 間だけ true にする。その前の構築や改善で残すと、組む手順が変わって手数が延びることがある。
  void SetKeepProofShorterThanChain(bool keep) noexcept {
    state_.keep_proof_shorter_than_chain.store(keep, std::memory_order_relaxed);
  }

  std::size_t Capacity() const noexcept { return entries_.size(); }

  friend std::ostream& operator<<(std::ostream& os, const RegularTable& rt) {
    os << "RegularTable{size=" << rt.entries_.size() << ", entries=[";
    for (const auto& entry : rt.entries_) {
      os << entry << ", " << std::endl;
    }
    os << "]}";
    return os;
  }

 private:
  static std::size_t EntriesFor(std::size_t size_byte) {
    return std::max<std::size_t>(size_byte / kSizePerEntry / kLevelEntries, 1) * kLevelEntries;
  }

  LargeVector<Entry> entries_;
  ReplacementState state_;
  std::atomic<ProtectionGeneration> protection_generation_{kInitialProtectionGeneration};
};
// NOLINTEND(cppcoreguidelines-pro-bounds-constant-array-index,cppcoreguidelines-pro-bounds-pointer-arithmetic,cppcoreguidelines-pro-type-const-cast,cppcoreguidelines-avoid-magic-numbers)
}  // namespace komori::tt

#endif  // KOMORI_TT_REGULAR_TABLE_HPP_
