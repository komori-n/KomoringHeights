#ifndef KOMORI_TT_REPETITION_TABLE_HPP_
#define KOMORI_TT_REPETITION_TABLE_HPP_

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <limits>
#include <optional>
#include <shared_mutex>
#include <utility>
#include <vector>

#include <types.h>

#include "komori/common/large_vector.hpp"
#include "komori/common/shared_exclusive_lock.hpp"
#include "komori/shogi/typedefs.hpp"

namespace komori::tt {

/// 千日手手順（経路ハッシュ値）を記録する置換表。
/// `std::unordered_map<std::pair<Key, Depth>>` 相当を配列と線形走査で実装している。
/// LookUp 速度を保つため高々 30% しか格納せず、超えたら GC で古いエントリを消す。
/// `std::unordered_map` より `Insert()` は約 20% 遅いが、`Contains()` が約 20% 速く、全体として高速になる。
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
    Generation next_gc{};
    std::uint64_t entries_per_generation{};
  };

  static constexpr std::size_t kSizePerEntry = sizeof(TableEntry);

  explicit RepetitionTable(std::size_t size_byte = 1) { Resize(size_byte); }
  RepetitionTable(const RepetitionTable&) = delete;
  RepetitionTable(RepetitionTable&&) noexcept = delete;
  RepetitionTable& operator=(const RepetitionTable&) = delete;
  RepetitionTable& operator=(RepetitionTable&&) noexcept = delete;
  ~RepetitionTable() = default;

  void Resize(std::size_t size_byte) {
    const std::size_t table_size = std::max<std::size_t>(size_byte / kSizePerEntry, 1);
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

  /// 以後の `Insert()` を取り消せるようにし、区間終了まで GC を延ばす。
  void BeginUndo() {
    const std::lock_guard lock{lock_};
    assert(!undo_);
    undo_.emplace(UndoLog{{}, generation_, entry_count_, next_generation_update_, next_gc_});
  }

  void CommitUndo() {
    const std::lock_guard lock{lock_};
    undo_.reset();
  }

  void RollbackUndo() {
    const std::lock_guard lock{lock_};
    assert(undo_);
    RestoreUndo(UndoMark{0, undo_->generation, undo_->entry_count, undo_->next_generation_update, undo_->next_gc});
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
    Generation next_gc;
  };

  UndoMark MarkUndo() const {
    const std::lock_guard lock{lock_};
    assert(undo_);
    return UndoMark{undo_->slots.size(), generation_, entry_count_, next_generation_update_, next_gc_};
  }

  /// `mark` 以後の `Insert()` を取り消し、取消しの区間は開いたまま残す。
  void RollbackUndoTo(const UndoMark& mark) {
    const std::lock_guard lock{lock_};
    assert(undo_ && mark.slots <= undo_->slots.size());
    RestoreUndo(mark);
  }

  /// 空きがなければ最も古い世代の TTエントリを置き換える。
  void Insert(Key path_key, Depth depth) {
    const std::lock_guard lock{lock_};
    auto index = StartIndex(path_key);
    auto replacement_index = index;
    auto stale_index = hash_table_.size();
    Generation oldest_age = 0;

    for (std::size_t probe_count = 1; probe_count <= hash_table_.size(); ++probe_count) {
      auto& entry = hash_table_[index];
      if (entry.key == kEmptyKey) {
        const bool reuses_stale = stale_index < hash_table_.size();
        const auto insert_index = reuses_stale ? stale_index : index;
        RecordUndo(insert_index);
        hash_table_[insert_index] = TableEntry{path_key, depth, generation_, epoch_};
        OnEntryInserted();
        return;
      }

      if (entry.epoch == epoch_ && entry.key == path_key) {
        if (entry.depth <= depth) {
          // depth が大きいほどループ開始局面が遅くなるので千日手ではない不詰を示しやすくなる
          RecordUndo(index);
          entry.depth = depth;
          entry.generation = generation_;
        }
        return;
      }

      if (entry.epoch != epoch_) {
        if (stale_index == hash_table_.size()) {
          stale_index = index;
        }
        index = Next(index);
        continue;
      }

      const auto age = static_cast<Generation>(generation_ - entry.generation);
      if (age > oldest_age) {
        replacement_index = index;
        oldest_age = age;
      }
      index = Next(index);
    }

    const bool reuses_stale = stale_index < hash_table_.size();
    const auto insert_index = reuses_stale ? stale_index : replacement_index;
    RecordUndo(insert_index);
    hash_table_[insert_index] = TableEntry{path_key, depth, generation_, epoch_};
    OnEntryInserted();
  }

  std::optional<Depth> Contains(Key path_key) const {
    const std::shared_lock lock{lock_};
    auto index = StartIndex(path_key);
    for (std::size_t probe_count = 1; probe_count <= hash_table_.size(); ++probe_count) {
      const auto& entry = hash_table_[index];
      if (entry.key == kEmptyKey) {
        return std::nullopt;
      }

      // table_len が記録されている => 詰みまでには少なくとも table_len+1 手以上かかる
      if (entry.epoch == epoch_ && entry.key == path_key) {
        return entry.depth;
      }
      index = Next(index);
    }

    return std::nullopt;
  }

  double CalculateHashRate() const {
    const std::shared_lock lock{lock_};
    return CalculateHashRateLocked();
  }

  std::size_t Capacity() const noexcept { return hash_table_.size(); }

  Snapshot ToSnapshot() const noexcept {
    return {epoch_, generation_, entry_count_, next_generation_update_, next_gc_, entries_per_generation_};
  }

  /// 探索が止まった境界での復元用。
  void Restore(const Snapshot& snapshot) noexcept {
    assert(snapshot.entries_per_generation == entries_per_generation_);
    epoch_ = snapshot.epoch;
    generation_ = snapshot.generation;
    entry_count_ = snapshot.entry_count;
    next_generation_update_ = snapshot.next_generation_update;
    next_gc_ = snapshot.next_gc;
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

 private:
  void ResetState() noexcept {
    generation_ = 0;
    entry_count_ = 0;
    next_generation_update_ = entries_per_generation_;
    next_gc_ = kFirstGcDuration;
  }

  void ClearEntries() {
    const TableEntry initial_entry{kEmptyKey, 0, 0, 0};
    std::fill(hash_table_.begin(), hash_table_.end(), initial_entry);
    epoch_ = 0;
    ResetState();
  }

  // 呼び出し側が `lock_` を保持している。
  double CalculateHashRateLocked() const {
    static_assert(kFirstGcDuration >= kGcDuration + kGcKeepGeneration);

    // Generation の引き算がオーバーフローする可能性があるので、必ず計算後にキャストする
    const auto prev_gc = static_cast<Generation>(next_gc_ - kGcKeepGeneration - kGcDuration);
    const auto num_entries = static_cast<Generation>(generation_ - prev_gc) * entries_per_generation_ +
                             (entry_count_ % entries_per_generation_);

    return static_cast<double>(num_entries) / static_cast<double>(hash_table_.size());
  }

  void OnEntryInserted() {
    entry_count_++;
    if (entry_count_ >= next_generation_update_) {
      generation_++;
      next_generation_update_ = entry_count_ + entries_per_generation_;
      // 取消しの区間ではtable全体を書き換えるGCを延ばし、区間後の最初の世代更新で行う。
      if (generation_ >= next_gc_ && !undo_) {
        CollectGarbage();
        next_gc_ = generation_ + kGcDuration;
      }
    }
  }

  /// 置換表全体を何 generation で管理するか
  static constexpr std::uint64_t kGenerationPerTableSize = 20;
  /// 初回のGCタイミング
  static constexpr Generation kFirstGcDuration = 6;
  /// 2回目以降のGCタイミング
  static constexpr Generation kGcDuration = 3;
  /// GCで残す置換表世代数
  static constexpr Generation kGcKeepGeneration = 3;
  static constexpr Key kEmptyKey = 0;  ///< 0 を用いることで `Clear()` が倍近く高速化する

  std::size_t StartIndex(Key path_key) const {
    // Stockfishのアイデア。`path_key` が std::uint64_t 上の一様分布に従うとき、
    // 乗算とシフトにより [0, hash_table_.size()) 上の一様分布に従う変数に変換できる。
    const Key key_low = path_key & kLow32Mask;
    return static_cast<std::size_t>((key_low * hash_table_.size()) >> 32);
  }

  std::size_t Next(std::size_t index) const {
    // index = (index + 1) % hash_table_.size() と書くよりも if 文を用いた方が有意に速い。
    if (index + 1 >= hash_table_.size()) {
      return 0;
    }
    return index + 1;
  }

  /// 現世代から `kGcKeepGeneration` 世代前までを残して古い TTエントリを消し、線形走査のために空きを詰める。
  void CollectGarbage() {
    // [erased_generation, generation_] の範囲のエントリだけを残す。
    const Generation erased_generation = generation_ - kGcKeepGeneration;

    // 対象entryのgenerationが [erased_generation, generation_] の範囲内ならfalse、それ以外ならtrue
    const auto should_erase = [erased_generation, this](const TableEntry& entry) {
      if (entry.epoch != epoch_) {
        return true;
      }

      const auto entry_generation = entry.generation;

      // erased_generationとerased_generationの間にstd::uint16_t::maxの境界をまたいでいる可能性があるので注意
      if (erased_generation < generation_) {
        return entry_generation < erased_generation || generation_ < entry_generation;
      }
      return generation_ < entry_generation && entry_generation < erased_generation;
    };

    for (auto& entry : hash_table_) {
      if (entry.key != kEmptyKey && should_erase(entry)) {
        entry.key = kEmptyKey;
      }
    }

    // 空entryの直後から循環順に走査し、境界をまたぐclusterもprobe chainの先頭側から詰める。
    std::size_t empty_index = 0;
    while (hash_table_[empty_index].key != kEmptyKey) {
      empty_index++;
      if (empty_index >= hash_table_.size()) {
        return;
      }
    }

    for (auto index = Next(empty_index); index != empty_index; index = Next(index)) {
      auto& entry = hash_table_[index];
      if (entry.key == kEmptyKey) {
        continue;
      }

      // 現在位置と本来の挿入位置の間に空entryがあれば、そこに移動する。
      for (auto destination = StartIndex(entry.key); destination != index; destination = Next(destination)) {
        if (hash_table_[destination].key == kEmptyKey) {
          hash_table_[destination] = entry;
          entry.key = kEmptyKey;
          break;
        }
      }
    }
  }

  using UndoSlot = std::pair<std::size_t, TableEntry>;
  struct UndoLog {
    std::vector<UndoSlot> slots;
    Generation generation;
    std::uint64_t entry_count;
    std::uint64_t next_generation_update;
    Generation next_gc;
  };

  /// lock は呼出し側で取る。`mark` 以後の変更を戻し、記録を `mark` まで縮める。
  void RestoreUndo(const UndoMark& mark) {
    auto& slots = undo_->slots;
    while (slots.size() > mark.slots) {
      const auto& [index, entry] = slots.back();
      hash_table_[index] = entry;
      slots.pop_back();
    }
    generation_ = mark.generation;
    entry_count_ = mark.entry_count;
    next_generation_update_ = mark.next_generation_update;
    next_gc_ = mark.next_gc;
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
  Generation next_gc_{};
  std::uint64_t entries_per_generation_{};
  LargeVector<TableEntry> hash_table_;
  std::optional<UndoLog> undo_;
};
static_assert(alignof(RepetitionTable) >= 64);
}  // namespace komori::tt

#endif  // KOMORI_TT_REPETITION_TABLE_HPP_
