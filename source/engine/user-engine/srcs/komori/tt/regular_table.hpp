#ifndef KOMORI_TT_REGULAR_TABLE_HPP_
#define KOMORI_TT_REGULAR_TABLE_HPP_

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cstdlib>
#include <functional>
#include <limits>
#include <mutex>
#include <numeric>
#include <vector>

#include "komori/common/large_vector.hpp"
#include "komori/shogi/typedefs.hpp"
#include "komori/tt/accessor.hpp"
#include "komori/tt/entry.hpp"

namespace komori::tt {

namespace detail {
/// `CalculateHashRate()` がサンプリングする TTエントリ数。
/// `n = 10000` で真値との差が ±0.01 以内に収まる確率が約 95% になり、速度とのバランスから選んだ。
constexpr std::size_t kHashfullCalcEntries = 10000;

/// GC の削除しきい値を決めるために見るエントリ数。
constexpr std::size_t kGcSamplingEntries = 20000;

/// サンプリングの際に連続した領域を避けるためのステップ幅。素数である 433 を使う
/// ことで周期的な偏りが出にくい。
constexpr std::size_t kSamplingStride = 433;

/// GC の削除数を種別ごとに配分する重み。
/// non-final だけ先に消すと final が表を占有するため final も一定割合で消し、proven は重みを小さくする。
constexpr std::array<std::size_t, 3> kGcKindWeights{10, 5, 1};

/// 手順構築中の GC 用重み。
/// proven final の重みを 0 にし、non-final と disproven final を使い切った端数処理だけで proven final を消す。
constexpr std::array<std::size_t, 3> kGcKeepProvenKindWeights{10, 5, 0};

/// 削除目標数 `target` を `weights * 残りの削除可能数` に比例配分し、使い切った種別の余りを他へ再配分する。
/// 丸めの端数は non-final、disproven、proven の順に埋め、総和は `min(target, 総削除可能数)` に等しい。
inline std::array<std::size_t, 3> AllocateGcTargets(std::size_t target,
                                                    const std::array<std::size_t, 3>& deletable_counts,
                                                    const std::array<std::size_t, 3>& weights = kGcKindWeights) {
  constexpr int kMaxRounds = 4;
  std::array<std::size_t, 3> allocated{};
  std::array<bool, 3> exhausted{};
  std::size_t left = target;
  for (int round = 0; round < kMaxRounds && left > 0; ++round) {
    double total_weight = 0.0;
    for (std::size_t i = 0; i < allocated.size(); ++i) {
      if (!exhausted[i]) {
        total_weight += static_cast<double>(weights[i]) * static_cast<double>(deletable_counts[i] - allocated[i]);
      }
    }
    if (total_weight <= 0.0) {
      break;
    }
    const auto round_target = static_cast<double>(left);
    for (std::size_t i = 0; i < allocated.size(); ++i) {
      if (exhausted[i]) {
        continue;
      }
      const std::size_t room = deletable_counts[i] - allocated[i];
      auto add = static_cast<std::size_t>(round_target * static_cast<double>(weights[i]) * static_cast<double>(room) /
                                          total_weight);
      if (add >= room) {
        add = room;
        exhausted[i] = true;
      }
      add = std::min(add, left);
      allocated[i] += add;
      left -= add;
    }
  }
  for (std::size_t i = 0; i < allocated.size() && left > 0; ++i) {
    const std::size_t add = std::min(left, deletable_counts[i] - allocated[i]);
    allocated[i] += add;
    left -= add;
  }
  return allocated;
}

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

/// 経路に依存しない探索結果を循環配列で管理する通常TT。
/// 挿入位置は `PointerOf()` で決め、衝突時は空きエントリまで後続を線形走査する。
/// 探索中に動的にエントリを削除すると既存の衝突列を参照できなくなるため、削除は GC で行う。
// 置換表の連続配置と統計の 10 分率・1000 分率を式の近傍に保持する。
// NOLINTBEGIN(cppcoreguidelines-pro-bounds-constant-array-index,cppcoreguidelines-pro-bounds-pointer-arithmetic,cppcoreguidelines-pro-type-const-cast,cppcoreguidelines-avoid-magic-numbers)
class RegularTable {
 public:
  static constexpr std::size_t kSizePerEntry = sizeof(Entry);

  /// GC 実行時の集計情報。`*_entries`（`target_*` と `removed_*` を除く）は GC 直前の数を表す。
  /// `final_entries + non_final_entries` が GC 直前の使用中通常エントリ数。
  struct GarbageCollectStats {
    std::size_t scanned_entries{};
    std::size_t sampled_non_final_entries{};  ///< 削除候補に入れた non-final エントリ数
    std::size_t sampled_disproven_entries{};
    std::size_t sampled_proven_entries{};
    std::size_t final_entries{};
    std::size_t proven_entries{};
    std::size_t disproven_entries{};
    std::size_t non_final_entries{};
    std::size_t target_removed_entries{};
    std::size_t target_non_final_entries{};
    std::size_t target_disproven_entries{};
    std::size_t target_proven_entries{};
    std::size_t removed_entries{};
    std::size_t removed_non_final_entries{};
    std::size_t removed_disproven_entries{};
    std::size_t removed_proven_entries{};
    Depth disproven_min_depth_threshold{};
    Depth proven_min_depth_threshold{};
    bool removed_none{false};

    std::size_t UsedBefore() const noexcept { return final_entries + non_final_entries; }
    std::size_t UsedAfter() const noexcept { return final_entries + non_final_entries - removed_entries; }
    std::size_t FinalAfter() const noexcept {
      const std::size_t removed_final = removed_disproven_entries + removed_proven_entries;
      return final_entries > removed_final ? final_entries - removed_final : 0;
    }
    std::size_t RemovalDeficit() const noexcept {
      return removed_entries < target_removed_entries ? target_removed_entries - removed_entries : 0;
    }
    bool IsUnderPressure(std::size_t capacity) const noexcept {
      const bool still_high = UsedAfter() * 2 >= capacity;
      const bool low_removal = removed_entries * 100 < UsedBefore();
      const bool final_dominates = FinalAfter() * 2 >= UsedAfter();
      return still_high && (removed_none || low_removal || final_dominates);
    }
  };

  explicit RegularTable(std::size_t size_byte = 1) { Resize(size_byte); }
  RegularTable(const RegularTable&) = delete;
  RegularTable(RegularTable&&) noexcept = delete;
  RegularTable& operator=(const RegularTable&) = delete;
  RegularTable& operator=(RegularTable&&) noexcept = delete;
  ~RegularTable() = default;

  void Resize(std::size_t size_byte) {
    const std::size_t num_entries = std::max<std::size_t>(size_byte / kSizePerEntry, 1);

    // Entry はデフォルト構築時に無効状態となるため、追加の Clear() は不要である。
    entries_.Reallocate(num_entries);
  }

  /// 探索スレッドが停止している状態で呼ぶ。
  void Clear() {
    for (auto&& entry : entries_) {
      entry.SetNull();
    }
    protection_generation_.store(kInitialProtectionGeneration, std::memory_order_release);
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

  CircularEntryPointer PointerOf(Key board_key) const {
    static_assert(sizeof(Key) == 8);

    // Stockfish の置換表と同じアイデア。少し工夫をすることで mod 演算を回避できる。
    // hash_low が [0, 2^32) の一様分布にしたがうと仮定すると、idx はだいたい [0, entries_.size())
    // の一様分布にしたがう。
    const Key hash_low = board_key & kLow32Mask;
    auto idx = (hash_low * entries_.size()) >> 32;
    auto data = const_cast<Entry*>(entries_.data());
    return {data + idx, data, data + entries_.size()};
  }

  double CalculateHashRate() const {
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

  /// 使用中 TTエントリが 1 個以上ある状態で、低優先度の TTエントリを間引き空きを詰める。
  /// `keep_proven` が true なら `kGcKeepProvenKindWeights` を使い、手順構築中の proven final をできるだけ残す。
  /// `progress` は全 slot を走査する間に繰り返し呼ぶ。呼ぶ時点で保持する entry の lock は圧縮の起点だけである。
  GarbageCollectStats CollectGarbage(double gc_removal_ratio,
                                     Color or_color,
                                     bool keep_proven = false,
                                     const std::function<void()>& progress = {}) {
    assert(0.0 < gc_removal_ratio && gc_removal_ratio < 1.0);
    GarbageCollectStats stats;
    const ProtectionGeneration protection_generation = CurrentProtectionGeneration();

    std::array<std::vector<GcPriority>, 3> samples;
    std::array<std::size_t, 3> deletable_counts{};
    CollectGcSamples(or_color, protection_generation, stats, samples, deletable_counts, progress);

    // TT の最大要素数は double で整数を正確に表現できる範囲内である。
    stats.target_removed_entries =
        std::max<std::size_t>(static_cast<std::size_t>(static_cast<double>(stats.UsedBefore()) * gc_removal_ratio), 1);
    std::array<GcPriority, 3> thresholds{};
    std::array<bool, 3> has_threshold{};
    std::array<bool, 3> delete_all{};
    const auto kind_targets =
        detail::AllocateGcTargets(stats.target_removed_entries, deletable_counts,
                                  keep_proven ? detail::kGcKeepProvenKindWeights : detail::kGcKindWeights);
    for (std::size_t kind_idx = 0; kind_idx < samples.size(); ++kind_idx) {
      const std::size_t kind_target = kind_targets[kind_idx];
      switch (static_cast<GcEntryKind>(kind_idx)) {
        case GcEntryKind::kNonFinal:
          stats.target_non_final_entries = kind_target;
          break;
        case GcEntryKind::kDisprovenFinal:
          stats.target_disproven_entries = kind_target;
          break;
        case GcEntryKind::kProvenFinal:
          stats.target_proven_entries = kind_target;
          break;
      }
      if (kind_target == 0) {
        continue;
      }
      if (kind_target == deletable_counts[kind_idx]) {
        delete_all[kind_idx] = true;
        continue;
      }

      auto& kind_samples = samples[kind_idx];
      const std::size_t sample_target =
          std::max<std::size_t>(kind_samples.size() * kind_target / deletable_counts[kind_idx], 1);
      // サンプル位置は kind_samples の要素数未満なので ptrdiff_t の範囲内である。
      auto threshold_itr =
          kind_samples.begin() + static_cast<std::ptrdiff_t>(std::min(sample_target - 1, kind_samples.size() - 1));
      std::nth_element(kind_samples.begin(), threshold_itr, kind_samples.end(), GcPriorityLess);
      thresholds[kind_idx] = *threshold_itr;
      has_threshold[kind_idx] = true;
    }

    auto compaction_anchor = LockEmptyEntry();
    RemoveEntries(or_color, protection_generation, has_threshold, delete_all, thresholds, compaction_anchor.entry,
                  stats, progress);

    stats.removed_none = stats.removed_entries == 0;
    CompactEntries(compaction_anchor.entry, stats, progress);
    return stats;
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
  struct CompactionAnchor {
    Entry* entry{};
    std::unique_lock<Entry> lock{};
  };

  static constexpr std::size_t kGcProgressInterval = 1 << 16;

  static void ReportGcProgress(const std::function<void()>& progress, std::size_t index) {
    if (index % kGcProgressInterval == 0 && progress) {
      progress();
    }
  }

  enum class GcEntryKind : std::uint8_t { kNonFinal, kDisprovenFinal, kProvenFinal };

  struct GcPriority {
    GcEntryKind kind{};
    Key board_key;
    Hand hand;
    Depth min_depth;
    MateLen searched_len;
    MateLen disproven_len;
    MateLen proven_len;
    PieceCount unused;
    bool is_or;
    PnDn pn;
    PnDn dn;
  };

  void CollectGcSamples(Color or_color,
                        ProtectionGeneration protection_generation,
                        GarbageCollectStats& stats,
                        std::array<std::vector<GcPriority>, 3>& samples,
                        std::array<std::size_t, 3>& deletable_counts,
                        const std::function<void()>& progress) const {
    for (auto& kind_samples : samples) {
      kind_samples.reserve(std::min(detail::kGcSamplingEntries, entries_.size()));
    }
    const std::size_t sampling_stride = detail::SamplingStride(entries_.size());
    std::size_t idx = 0;
    while (stats.scanned_entries < entries_.size()) {
      ReportGcProgress(progress, stats.scanned_entries);
      auto& entry = entries_[idx];
      const auto snapshot = entry.LoadSnapshot();
      if (!snapshot.IsNull()) {
        if (snapshot.IsProven()) {
          stats.final_entries++;
          stats.proven_entries++;
        } else if (snapshot.IsDisproven()) {
          stats.final_entries++;
          stats.disproven_entries++;
        } else {
          stats.non_final_entries++;
        }

        if (!snapshot.IsProtected(protection_generation)) {
          const auto priority = MakeGcPriority(snapshot, or_color);
          const auto kind_idx = static_cast<std::size_t>(priority.kind);
          deletable_counts[kind_idx]++;
          if (samples[kind_idx].size() < detail::kGcSamplingEntries) {
            samples[kind_idx].push_back(priority);
          }
        }
      }
      idx = (idx + sampling_stride) % entries_.size();
      stats.scanned_entries++;
    }

    stats.sampled_non_final_entries = samples[static_cast<std::size_t>(GcEntryKind::kNonFinal)].size();
    stats.sampled_disproven_entries = samples[static_cast<std::size_t>(GcEntryKind::kDisprovenFinal)].size();
    stats.sampled_proven_entries = samples[static_cast<std::size_t>(GcEntryKind::kProvenFinal)].size();
  }

  template <typename EntryLike>
  static GcPriority MakeGcPriority(const EntryLike& entry, Color or_color) noexcept {
    GcEntryKind kind = GcEntryKind::kNonFinal;
    if (entry.IsProven()) {
      kind = GcEntryKind::kProvenFinal;
    } else if (entry.IsDisproven()) {
      kind = GcEntryKind::kDisprovenFinal;
    }
    return GcPriority{kind,
                      entry.BoardKey(),
                      entry.GetHand(),
                      entry.MinDepth(),
                      entry.SearchedLen(),
                      entry.DisprovenLen(),
                      entry.ProvenLen(),
                      entry.Unused(),
                      entry.IsBlack() == (or_color == BLACK),
                      entry.Pn(),
                      entry.Dn()};
  }

  static bool NonFinalGcLess(const GcPriority& lhs, const GcPriority& rhs) noexcept {
    // AND局面の未解決エントリを先に削除し、OR局面は pn/dn が小さいものを優先する。
    if (lhs.is_or != rhs.is_or) {
      return !lhs.is_or;
    }
    if (lhs.is_or) {
      const PnDn lhs_min_pn_dn = std::min(lhs.pn, lhs.dn);
      const PnDn rhs_min_pn_dn = std::min(rhs.pn, rhs.dn);
      if (lhs_min_pn_dn != rhs_min_pn_dn) {
        return lhs_min_pn_dn < rhs_min_pn_dn;
      }
    }
    if (lhs.min_depth != rhs.min_depth) {
      return lhs.min_depth > rhs.min_depth;
    }
    const bool lhs_has_disproven = lhs.disproven_len >= MateLen::Zero();
    const bool rhs_has_disproven = rhs.disproven_len >= MateLen::Zero();
    if (lhs_has_disproven != rhs_has_disproven) {
      return !lhs_has_disproven;
    }
    if (lhs_has_disproven && lhs.disproven_len != rhs.disproven_len) {
      return lhs.disproven_len < rhs.disproven_len;
    }
    const bool lhs_has_searched_len = lhs.searched_len > MateLen::Zero();
    const bool rhs_has_searched_len = rhs.searched_len > MateLen::Zero();
    if (lhs_has_searched_len != rhs_has_searched_len) {
      return !lhs_has_searched_len;
    }
    if (lhs_has_searched_len && lhs.searched_len != rhs.searched_len) {
      return lhs.searched_len > rhs.searched_len;
    }
    if (lhs.board_key != rhs.board_key) {
      return lhs.board_key < rhs.board_key;
    }
    return lhs.hand < rhs.hand;
  }

  static bool DisprovenFinalGcLess(const GcPriority& lhs, const GcPriority& rhs) noexcept {
    // OR局面の不詰を先に削除する。AND局面は短く再探索しやすい結果から削除する。
    if (lhs.is_or != rhs.is_or) {
      return lhs.is_or;
    }
    if (!lhs.is_or && lhs.disproven_len != rhs.disproven_len) {
      return lhs.disproven_len < rhs.disproven_len;
    }
    if (lhs.min_depth != rhs.min_depth) {
      return lhs.min_depth > rhs.min_depth;
    }
    if (lhs.disproven_len != rhs.disproven_len) {
      return lhs.disproven_len < rhs.disproven_len;
    }
    if (lhs.board_key != rhs.board_key) {
      return lhs.board_key < rhs.board_key;
    }
    return lhs.hand < rhs.hand;
  }

  static bool ProvenFinalGcLess(const GcPriority& lhs, const GcPriority& rhs) noexcept {
    // OR/AND を分けず手数の短い証明から削除する。1 手詰の OR は PV 修復で作り直せるので穴にならず、
    // AND の証明や長い証明を消すと親の証明に穴があく。
    if (lhs.proven_len != rhs.proven_len) {
      return lhs.proven_len < rhs.proven_len;
    }
    if (lhs.min_depth != rhs.min_depth) {
      return lhs.min_depth > rhs.min_depth;
    }
    if (lhs.unused != rhs.unused) {
      return lhs.unused > rhs.unused;
    }
    if (lhs.board_key != rhs.board_key) {
      return lhs.board_key < rhs.board_key;
    }
    return lhs.hand < rhs.hand;
  }

  static bool GcPriorityLess(const GcPriority& lhs, const GcPriority& rhs) noexcept {
    if (lhs.kind != rhs.kind) {
      return lhs.kind < rhs.kind;
    }
    switch (lhs.kind) {
      case GcEntryKind::kNonFinal:
        return NonFinalGcLess(lhs, rhs);
      case GcEntryKind::kDisprovenFinal:
        return DisprovenFinalGcLess(lhs, rhs);
      case GcEntryKind::kProvenFinal:
        return ProvenFinalGcLess(lhs, rhs);
    }
    return false;
  }

  void RemoveEntries(Color or_color,
                     ProtectionGeneration protection_generation,
                     const std::array<bool, 3>& has_threshold,
                     const std::array<bool, 3>& delete_all,
                     const std::array<GcPriority, 3>& thresholds,
                     const Entry* compaction_anchor,
                     GarbageCollectStats& stats,
                     const std::function<void()>& progress) {
    std::size_t index = 0;
    for (auto&& entry : entries_) {
      ReportGcProgress(progress, index++);
      if (&entry == compaction_anchor) {
        continue;
      }
      const std::lock_guard lock{entry};
      if (entry.IsNull() || entry.IsProtected(protection_generation)) {
        continue;
      }
      const auto priority = MakeGcPriority(entry, or_color);
      const auto kind_idx = static_cast<std::size_t>(priority.kind);
      if (!delete_all[kind_idx] && (!has_threshold[kind_idx] || GcPriorityLess(thresholds[kind_idx], priority))) {
        continue;
      }

      entry.SetNull();
      stats.removed_entries++;
      switch (priority.kind) {
        case GcEntryKind::kNonFinal:
          stats.removed_non_final_entries++;
          break;
        case GcEntryKind::kDisprovenFinal:
          stats.removed_disproven_entries++;
          stats.disproven_min_depth_threshold = stats.removed_disproven_entries == 1
                                                    ? priority.min_depth
                                                    : std::min(stats.disproven_min_depth_threshold, priority.min_depth);
          break;
        case GcEntryKind::kProvenFinal:
          stats.removed_proven_entries++;
          stats.proven_min_depth_threshold = stats.removed_proven_entries == 1
                                                 ? priority.min_depth
                                                 : std::min(stats.proven_min_depth_threshold, priority.min_depth);
          break;
      }
    }
  }

  /// `anchor` が nullptr でなければ、GC 前から Null だった位置として排他 lock 中に 1 周で詰める。
  void CompactEntries(Entry* anchor, GarbageCollectStats& stats, const std::function<void()>& progress) {
    auto* const begin = entries_.data();
    auto* const end = begin + entries_.size();
    if (anchor != nullptr) {
      // GC 前から Null だった位置をまたぐ探索列は存在しない。その直後から走査すれば、移動元で新たにできた
      // Null は必ず未走査側に残るので、1 周で正確に詰められる。
      auto* first = anchor + 1;
      if (first == end) {
        first = begin;
      }
      CompactEntriesOnePass(CircularEntryPointer{first, begin, end}, entries_.size() - 1, anchor, stats, progress);
      return;
    }

    // GC 前に満杯だった場合は循環配列の切れ目がない。移動のたびに本来位置からの距離は必ず短くなるので、
    // 移動がなくなるまで反復すると最終的にすべての歯抜けが解消する。
    const CircularEntryPointer first{begin, begin, end};
    while (CompactEntriesOnePass(first, entries_.size(), nullptr, stats, progress)) {
    }
  }

  bool CompactEntriesOnePass(CircularEntryPointer entry_ptr,
                             std::size_t count,
                             const Entry* locked_anchor,
                             GarbageCollectStats& stats,
                             const std::function<void()>& progress) {
    bool moved = false;
    for (std::size_t i = 0; i < count; ++i, ++entry_ptr) {
      ReportGcProgress(progress, i);
      auto& entry = *entry_ptr;
      const std::lock_guard lock{entry};
      if (entry.IsNull()) {
        continue;
      }
      if (entry.IsFor(kInvalidKey)) {
        // tombstone は元の board key を失っているため、通常 entry として配置し直せない。
        // compaction 中は hole に戻し、後続の有効 entry を詰める。
        entry.SetNull();
        stats.removed_entries++;
        moved = true;
        continue;
      }

      // 本来の位置に近い手前の空き位置へ移動する。
      for (auto ptr = PointerOf(entry.BoardKey()); &*ptr != &entry; ++ptr) {
        if (&*ptr == locked_anchor) {
          // 並行 writer が GC 中に探索列を延ばした場合は anchor を経由することがある。
          // anchor の lock は呼び出し元が保持しているため、空いていればここへ移動できる。
          if (ptr->IsNull()) {
            *ptr = entry;
            entry.SetNull();
            moved = true;
            break;
          }
          continue;
        }
        const std::lock_guard lock{*ptr};
        if (ptr->IsNull()) {
          *ptr = entry;
          entry.SetNull();
          moved = true;
          break;
        }
      }
    }
    return moved;
  }

  CompactionAnchor LockEmptyEntry() {
    for (auto&& entry : entries_) {
      std::unique_lock lock{entry};
      if (entry.IsNull()) {
        return CompactionAnchor{&entry, std::move(lock)};
      }
    }
    return {};
  }

  LargeVector<Entry> entries_;
  std::atomic<ProtectionGeneration> protection_generation_{kInitialProtectionGeneration};
};
// NOLINTEND(cppcoreguidelines-pro-bounds-constant-array-index,cppcoreguidelines-pro-bounds-pointer-arithmetic,cppcoreguidelines-pro-type-const-cast,cppcoreguidelines-avoid-magic-numbers)
}  // namespace komori::tt

#endif  // KOMORI_TT_REGULAR_TABLE_HPP_
