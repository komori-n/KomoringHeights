#ifndef KOMORI_TT_REPETITION_TABLE_HPP_
#define KOMORI_TT_REPETITION_TABLE_HPP_

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <iterator>
#include <limits>
#include <optional>
#include <shared_mutex>
#include <utility>
#include <vector>

#include <misc.h>
#include <types.h>

#include "komori/common/large_vector.hpp"
#include "komori/common/shared_exclusive_lock.hpp"
#include "komori/shogi/typedefs.hpp"

namespace komori::tt {

/// 千日手手順（経路ハッシュ値）を記録する置換表。
///
/// 経路ハッシュ値だけで決まる 2 つのバケット（各 4 件、1 キャッシュライン）の中で読み書きする。
///
/// - 空きの多いバケットへ追加する。候補を 1 つにすると、使用率 6 割でも片寄ったバケットがあふれて TTエントリを失う
/// - どちらも満杯なら、最も古い世代の TTエントリを追い出す。前の探索の TTエントリは空きとして扱う
/// - 経路ハッシュ値の完全一致でしか引かないので、通常TT のようなあふれ先のレベルは要らない
class alignas(64) RepetitionTable {
 public:
  /// メモリ節約のため 16 bit に抑えた置換表世代。
  using Generation = std::uint16_t;
  /// メモリ節約のため 16 bit に抑えた探索 epoch。
  using Epoch = std::uint16_t;

  /// 16 bytes に詰めた置換表エントリ。
  struct TableEntry {
    Key key;  ///< 未使用なら kEmptyKey
    Depth depth;
    Generation generation;
    Epoch epoch;
  };
  static_assert(sizeof(TableEntry) == 16);
  static_assert(std::is_trivially_default_constructible_v<TableEntry>);

  /// 本体の配列を除く状態を写した値型。探索が止まった境界での保存と復元に使う。
  struct Snapshot {
    Epoch epoch{};
    Generation generation{};
    std::uint64_t entry_count{};
    std::uint64_t next_generation_update{};
    std::uint64_t entries_per_generation{};
  };

  static constexpr std::size_t kSizePerEntry = sizeof(TableEntry);
  /// 1 バケットの件数。容量はこの倍数にする。
  static constexpr std::size_t kBucketWays = 4;

  /// デフォルト構築では領域を確保しない。使用前に `Resize()` を呼ぶこと。
  RepetitionTable() = default;
  explicit RepetitionTable(std::size_t size_byte) { Resize(size_byte); }
  RepetitionTable(const RepetitionTable&) = delete;
  RepetitionTable(RepetitionTable&&) noexcept = delete;
  RepetitionTable& operator=(const RepetitionTable&) = delete;
  RepetitionTable& operator=(RepetitionTable&&) noexcept = delete;
  ~RepetitionTable() = default;

  void Resize(std::size_t size_byte) {
    const std::size_t table_size = EntriesFor(size_byte);
    entries_per_generation_ = std::max<std::size_t>(table_size / kGenerationPerTableSize, 1);
    hash_table_.Reallocate(table_size);
    static_assert(kEmptyKey == 0);
    // hash_table_ は LargeVector::Reallocate() でゼロクリア済みなので、全要素の再初期化は不要である。
    epoch_ = 0;
    ResetState();
  }

  void Clear() {
    const std::lock_guard lock{lock_};
    ClearEntries();
  }

  /// epoch を進めて前の探索の TTエントリを論理無効化する。周回時だけ全 TTエントリを消去する。
  void NewSearch() {
    const std::lock_guard lock{lock_};
    if (epoch_ == std::numeric_limits<Epoch>::max()) {
      ClearEntries();
      return;
    }

    ++epoch_;
    ResetState();
  }

  /// 以後の `Insert()` を取り消せるようにする。
  void BeginUndo() {
    const std::lock_guard lock{lock_};
    assert(!undo_);
    undo_.emplace(UndoLog{{}, generation_, entry_count_, next_generation_update_});
  }

  void CommitUndo() {
    const std::lock_guard lock{lock_};
    undo_.reset();
  }

  void RollbackUndo() {
    const std::lock_guard lock{lock_};
    assert(undo_);
    RestoreUndo(UndoMark{0, undo_->generation, undo_->entry_count, undo_->next_generation_update});
    undo_.reset();
  }

  /// 取消しの記録がさらに `more` 件増えるまでに、記録の配列が占める領域の最大（byte）。区間の外では 0。
  /// 配列は倍々に伸びる。新しい領域で常駐するのは複写した分だけなので、伸ばす間の常駐は新しい capacity に収まる。
  std::uint64_t UndoPeakBytesAfter(std::uint64_t more) const {
    const std::shared_lock lock{lock_};
    if (!undo_) {
      return 0;
    }
    std::uint64_t capacity = undo_->slots.capacity();
    while (capacity < undo_->slots.size() + more) {
      capacity = std::max<std::uint64_t>(capacity * 2, 1);
    }
    return capacity * sizeof(UndoSlot);
  }

  /// `RollbackUndoTo()` で戻す途中状態。
  struct UndoMark {
    std::size_t slots;
    Generation generation;
    std::uint64_t entry_count;
    std::uint64_t next_generation_update;
  };

  UndoMark MarkUndo() const {
    const std::lock_guard lock{lock_};
    assert(undo_);
    return UndoMark{undo_->slots.size(), generation_, entry_count_, next_generation_update_};
  }

  /// `mark` 以後の `Insert()` を取り消し、取消しの区間は開いたまま残す。
  void RollbackUndoTo(const UndoMark& mark) {
    const std::lock_guard lock{lock_};
    assert(undo_ && mark.slots <= undo_->slots.size());
    RestoreUndo(mark);
  }

  /// 候補に空きがなければ、最も古い世代の TTエントリを追い出す。
  void Insert(Key path_key, Depth depth) {
    const std::lock_guard lock{lock_};
    if (const auto found = Find(path_key)) {
      auto& entry = hash_table_[*found];
      if (entry.depth <= depth) {
        // depth が大きいほどループ開始局面が遅くなるので千日手ではない不詰を示しやすくなる
        RecordUndo(*found);
        entry.depth = depth;
        entry.generation = generation_;
      }
      return;
    }

    const auto index = SelectSlot(path_key);
    RecordUndo(index);
    WriteSlot(index, TableEntry{path_key, depth, generation_, epoch_});
    OnEntryInserted();
  }

  std::optional<Depth> Contains(Key path_key) const {
    const std::shared_lock lock{lock_};
    // table_len が記録されている => 詰みまでには少なくとも table_len+1 手以上かかる
    const auto found = Find(path_key);
    return found ? std::optional{hash_table_[*found].depth} : std::nullopt;
  }

  /// 今の探索の TTエントリが占める割合。追い出しは満杯のバケットだけで起きるので、挿入を続けると 1 に近づく。
  double CalculateHashRate() const {
    const std::shared_lock lock{lock_};
    if (hash_table_.size() == 0) {
      return 0.0;
    }
    return static_cast<double>(live_entries_) / static_cast<double>(hash_table_.size());
  }

  std::size_t Capacity() const noexcept { return hash_table_.size(); }

  Snapshot ToSnapshot() const noexcept {
    return {epoch_, generation_, entry_count_, next_generation_update_, entries_per_generation_};
  }

  /// 探索が止まった境界での復元用。`WriteEntries()` で全要素を書いた後に呼ぶ。
  void Restore(const Snapshot& snapshot) noexcept {
    assert(snapshot.entries_per_generation == entries_per_generation_);
    epoch_ = snapshot.epoch;
    generation_ = snapshot.generation;
    entry_count_ = snapshot.entry_count;
    next_generation_update_ = snapshot.next_generation_update;
    live_entries_ = static_cast<std::size_t>(
        std::count_if(hash_table_.begin(), hash_table_.end(), [this](const auto& entry) { return IsLive(entry); }));
  }

  /// 探索が止まった境界で、添字 `[first, first + count)` の要素を同期なしで `out` へ写す。
  void ReadEntries(std::size_t first, std::size_t count, TableEntry* out) const noexcept {
    assert(first <= hash_table_.size() && count <= hash_table_.size() - first);
    for (std::size_t i = 0; i < count; ++i) {
      out[i] = hash_table_[first + i];
    }
  }

  /// 探索が止まった境界で、`in` の `count` 個を添字 `first` 以降へ同期なしで書く。
  void WriteEntries(std::size_t first, const TableEntry* in, std::size_t count) noexcept {
    assert(first <= hash_table_.size() && count <= hash_table_.size() - first);
    for (std::size_t i = 0; i < count; ++i) {
      hash_table_[first + i] = in[i];
    }
  }

  /// 復元した表を `Resize(size_byte)` の大きさで使えるようにする。大きさか置き場所の規則が違う版で保存した表なら、
  /// 今の探索の TTエントリを古い順に入れ直す。
  void AdoptRestoredEntries(std::size_t size_byte) {
    std::vector<TableEntry> live;
    live.reserve(live_entries_);
    std::copy_if(hash_table_.begin(), hash_table_.end(), std::back_inserter(live),
                 [this](const auto& entry) { return IsLive(entry); });
    if (EntriesFor(size_byte) == hash_table_.size() &&
        std::all_of(live.begin(), live.end(), [this](const auto& entry) { return Find(entry.key).has_value(); })) {
      return;
    }
    std::stable_sort(live.begin(), live.end(),
                     [this](const auto& lhs, const auto& rhs) { return Age(lhs) > Age(rhs); });
    Resize(size_byte);
    // 古い順に並べた key の置き場所はばらばらなので、先に読み込んでおく。
    constexpr std::size_t kPrefetchDistance = 16;
    for (std::size_t i = 0; i < live.size(); ++i) {
      if (i + kPrefetchDistance < live.size()) {
        for (const auto bucket : BucketsOf(live[i + kPrefetchDistance].key)) {
          ::prefetch(&hash_table_[bucket]);
        }
      }
      Insert(live[i].key, live[i].depth);
    }
  }

 private:
  static std::size_t EntriesFor(std::size_t size_byte) {
    return std::max<std::size_t>(size_byte / kSizePerEntry / kBucketWays, 1) * kBucketWays;
  }

  void ResetState() noexcept {
    generation_ = 0;
    entry_count_ = 0;
    next_generation_update_ = entries_per_generation_;
    live_entries_ = 0;
  }

  void ClearEntries() {
    const TableEntry initial_entry{kEmptyKey, 0, 0, 0};
    std::fill(hash_table_.begin(), hash_table_.end(), initial_entry);
    epoch_ = 0;
    ResetState();
  }

  void OnEntryInserted() {
    entry_count_++;
    if (entry_count_ >= next_generation_update_) {
      generation_++;
      next_generation_update_ = entry_count_ + entries_per_generation_;
    }
  }

  /// 置換表全体を何 generation で管理するか
  static constexpr std::uint64_t kGenerationPerTableSize = 20;
  static constexpr Key kEmptyKey = 0;  ///< 0 を用いることで `Clear()` が倍近く高速化する

  /// 今の探索で書いた TTエントリか。前の探索の TTエントリと未使用の slot は、どちらも空きとして扱う。
  bool IsLive(const TableEntry& entry) const noexcept { return entry.key != kEmptyKey && entry.epoch == epoch_; }

  // Generation の引き算がオーバーフローする可能性があるので、必ず計算後にキャストする
  Generation Age(const TableEntry& entry) const noexcept {
    return static_cast<Generation>(generation_ - entry.generation);
  }

  /// 候補のバケットの先頭の添字。`path_key` の下位と上位の 32 bit から別々に決める。
  std::array<std::size_t, 2> BucketsOf(Key path_key) const noexcept {
    assert(hash_table_.size() > 0);
    // Stockfish と同じく、一様な 32 bit の値を、乗算とシフトで [0, num_buckets) の一様な値に変える。
    const std::uint64_t num_buckets = hash_table_.size() / kBucketWays;
    const auto first_slot = [num_buckets](std::uint64_t hash) {
      return static_cast<std::size_t>((hash * num_buckets) >> 32) * kBucketWays;
    };
    return {first_slot(path_key & kLow32Mask), first_slot(path_key >> 32)};
  }

  std::optional<std::size_t> Find(Key path_key) const noexcept {
    for (const auto bucket : BucketsOf(path_key)) {
      for (auto index = bucket; index < bucket + kBucketWays; ++index) {
        if (hash_table_[index].key == path_key && IsLive(hash_table_[index])) {
          return index;
        }
      }
    }
    return std::nullopt;
  }

  /// 新しい TTエントリを書く slot。空きの多いバケットの空きを選び、空きがなければ最も古い世代の slot を選ぶ。
  std::size_t SelectSlot(Key path_key) const noexcept {
    std::size_t selected = 0;
    std::uint32_t best_score = 0;
    for (const auto bucket : BucketsOf(path_key)) {
      std::uint32_t free_slots = 0;
      for (auto index = bucket; index < bucket + kBucketWays; ++index) {
        free_slots += IsLive(hash_table_[index]) ? 0 : 1;
      }
      for (auto index = bucket; index < bucket + kBucketWays; ++index) {
        constexpr std::uint32_t kFreeScore = std::numeric_limits<Generation>::max() + 1;
        const auto& entry = hash_table_[index];
        const std::uint32_t score = IsLive(entry) ? Age(entry) + 1U : kFreeScore + free_slots;
        if (score > best_score) {
          best_score = score;
          selected = index;
        }
      }
    }
    return selected;
  }

  using UndoSlot = std::pair<std::size_t, TableEntry>;
  struct UndoLog {
    std::vector<UndoSlot> slots;
    Generation generation;
    std::uint64_t entry_count;
    std::uint64_t next_generation_update;
  };

  /// lock は呼出し側で取る。`mark` 以後の変更を戻し、記録を `mark` まで縮める。
  void RestoreUndo(const UndoMark& mark) {
    auto& slots = undo_->slots;
    while (slots.size() > mark.slots) {
      const auto& [index, entry] = slots.back();
      WriteSlot(index, entry);
      slots.pop_back();
    }
    generation_ = mark.generation;
    entry_count_ = mark.entry_count;
    next_generation_update_ = mark.next_generation_update;
  }

  void WriteSlot(std::size_t index, const TableEntry& entry) noexcept {
    live_entries_ += static_cast<std::size_t>(IsLive(entry));
    live_entries_ -= static_cast<std::size_t>(IsLive(hash_table_[index]));
    hash_table_[index] = entry;
  }

  void RecordUndo(std::size_t index) {
    if (undo_) {
      undo_->slots.emplace_back(index, hash_table_[index]);
    }
  }

  mutable SharedExclusiveLock<std::int32_t> lock_{};
  Epoch epoch_{};
  Generation generation_{};
  std::uint64_t entry_count_{};

  std::uint64_t next_generation_update_{};
  std::uint64_t entries_per_generation_{};
  std::size_t live_entries_{};  ///< 今の探索の TTエントリ数
  LargeVector<TableEntry> hash_table_;
  std::optional<UndoLog> undo_;
};
static_assert(alignof(RepetitionTable) >= 64);
}  // namespace komori::tt

#endif  // KOMORI_TT_REPETITION_TABLE_HPP_
