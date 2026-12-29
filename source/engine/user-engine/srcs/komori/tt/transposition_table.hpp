#ifndef KOMORI_TT_TRANSPOSITION_TABLE_HPP_
#define KOMORI_TT_TRANSPOSITION_TABLE_HPP_

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include <misc.h>

#include "komori/shogi/node.hpp"
#include "komori/tt/accessor.hpp"
#include "komori/tt/regular_table.hpp"
#include "komori/tt/repetition_table.hpp"

namespace komori::tt {
/// 専有TTのStore/Resize/NewSearch完了後、書込みのない認証scopeだけで使う。
/// 選択結果やhistory/queryは保存せず、同boardの完全走査から得たraw snapshotだけを保持する。
struct ImmutableDebugSnapshotCache {
  const void* owner{};
  std::unordered_map<Key, std::vector<EntrySnapshot>> snapshots;
  std::size_t board_limit{16384};
  // vectorの確保済みsnapshot枠を合計する。保持payloadは最大2.5MiB（40 bytes×65,536）。
  // 再確保中は旧新領域が共存し、一時payloadは5MiB未満。map/allocator metadataは別。
  // 容量不足は証明の結果を変えず、元のbudgeted読取へ戻す。scope途中で上限を縮めない。
  std::size_t entry_capacity_limit{65536};
  std::size_t reserved_entry_capacity{};
  std::size_t peak_entry_capacity{};
  std::uint64_t board_capacity_fallbacks{};
  std::uint64_t entry_capacity_fallbacks{};
  std::uint64_t lookups{};
  std::uint64_t hits{};
  std::uint64_t misses{};
  std::uint64_t cached_entry_reads{};
};

namespace detail {
/// Retrieve に初期値計算関数を渡さなかったときの既定。毎回の Retrieve で型消去を作らないよう関数オブジェクトにする。
struct DefaultEvalFunc {
  std::pair<PnDn, PnDn> operator()() const { return {kPnDnUnit, kPnDnUnit}; }
};

/// USI_Hash のうちどの程度を RegularTable に使用するかを示す割合。
constexpr inline double kRegularRepetitionRatio = 0.9;
template <typename AccessStrategy, typename RegularTable, typename RepetitionTable>
class TranspositionTableImpl {
 public:
  TranspositionTableImpl() = default;
  TranspositionTableImpl(const TranspositionTableImpl&) = delete;
  TranspositionTableImpl(TranspositionTableImpl&&) noexcept = delete;
  TranspositionTableImpl& operator=(const TranspositionTableImpl&) = delete;
  TranspositionTableImpl& operator=(TranspositionTableImpl&&) noexcept = delete;
  ~TranspositionTableImpl() = default;

  /// `hash_size_mb >= 1`。通常TTと千日手表の合計が `hash_size_mb` MB を超えないよう配分し、内容を消去する。
  void Resize(std::uint64_t hash_size_mb) {
    const auto [regular_bytes, repetition_bytes] = SplitHash(hash_size_mb);
    regular_table_.Resize(regular_bytes);
    repetition_table_.Resize(repetition_bytes);
    pv_integrity_failed_.store(false, std::memory_order_release);
    memo_definition_proofs_.store(false, std::memory_order_release);
  }

  /// 保存した表を読む前に、各表を保存時の件数にする。配分は違ってよいが、`hash_size_mb` が今と違えば false を返す。
  bool ResizeToRestore(std::uint64_t regular_entries, std::uint64_t repetition_entries) {
    if (regular_entries == regular_table_.Capacity() && repetition_entries == repetition_table_.Capacity()) {
      return true;
    }
    const std::uint64_t hash_size_mb = HashSizeMb(regular_table_.Capacity(), repetition_table_.Capacity());
    const std::uint64_t max_bytes = hash_size_mb * kMegaByte;
    if (regular_entries > max_bytes / RegularTable::kSizePerEntry ||
        repetition_entries > max_bytes / RepetitionTable::kSizePerEntry ||
        HashSizeMb(regular_entries, repetition_entries) != hash_size_mb) {
      return false;
    }
    regular_table_.Resize(regular_entries * RegularTable::kSizePerEntry);
    repetition_table_.Resize(repetition_entries * RepetitionTable::kSizePerEntry);
    return regular_entries == regular_table_.Capacity() && repetition_entries == repetition_table_.Capacity();
  }

  /// 復元した表を今の配分と置き場所の規則に合わせる。探索が止まっている状態で、復元の照合の後に呼ぶ。
  /// 通常TT の entry を保存時の TTスロットに残せたら true を返す。
  bool AdoptRestoredEntries() {
    const auto [regular_bytes, repetition_bytes] =
        SplitHash(HashSizeMb(regular_table_.Capacity(), repetition_table_.Capacity()));
    const bool kept_in_place = regular_table_.AdoptRestoredEntries(regular_bytes);
    repetition_table_.AdoptRestoredEntries(repetition_bytes);
    return kept_in_place;
  }

  /// 前回の全探索thread停止後に呼ぶ。千日手表は epoch で論理無効化するが、
  /// 通常 TTエントリは削除コストを避けるため残す（全消去は `Clear()`）。
  void NewSearch() {
    // 前回PV担当の履歴破損時だけ、全探索thread停止後の次回開始境界で破棄する。
    if (PvIntegrityFailed()) {
      Clear();
    }
    repetition_table_.NewSearch();
  }

  /// 他threadが同時に書き込まない区間だけで使い、`CommitWriteUndo()` か `RollbackWriteUndo()` で閉じる。
  void BeginWriteUndo() {
    assert(tl_entry_undo_log == nullptr);
    entry_undo_log_.records.clear();
    regular_table_.SetUndoRange(entry_undo_log_);
    repetition_table_.BeginUndo();
    tl_entry_undo_log = &entry_undo_log_;
  }

  bool WriteUndoActive() const { return tl_entry_undo_log != nullptr; }

  void CommitWriteUndo() {
    assert(tl_entry_undo_log == &entry_undo_log_);
    tl_entry_undo_log = nullptr;
    repetition_table_.CommitUndo();
    ReleaseWriteUndo();
  }

  void RollbackWriteUndo() {
    assert(tl_entry_undo_log == &entry_undo_log_);
    tl_entry_undo_log = nullptr;
    regular_table_.RestoreUndo(entry_undo_log_);
    repetition_table_.RollbackUndo();
    ReleaseWriteUndo();
  }

  /// 区間の書込みのうち確定した詰み・不詰の entry だけを残し、未解決の entry と千日手の記録を戻す。
  void RollbackWriteUndoUnlessFinal() {
    assert(tl_entry_undo_log == &entry_undo_log_);
    tl_entry_undo_log = nullptr;
    regular_table_.RestoreUndoUnlessFinal(entry_undo_log_);
    repetition_table_.RollbackUndo();
    ReleaseWriteUndo();
  }

  /// 取消しの区間の途中の状態。`RollbackWriteUndoTo()` でここまで戻す。
  struct WriteUndoMark {
    std::size_t entry_records;  ///< 通常TTの記録の列の位置
    std::uint32_t entry_scope;
    typename RepetitionTable::UndoMark repetition;
  };

  WriteUndoMark MarkWriteUndo() const {
    assert(tl_entry_undo_log == &entry_undo_log_);
    // 印より前に記録済みの slot も、印以後の最初の書込みで再び記録する。そうしないと印までの巻戻しで戻せない。
    const auto scope = entry_undo_log_.scope++;
    return WriteUndoMark{entry_undo_log_.records.End(), scope, repetition_table_.MarkUndo()};
  }

  /// `mark` 以後の書込みを戻し、取消しの区間は開いたまま残す。
  void RollbackWriteUndoTo(const WriteUndoMark& mark) {
    assert(tl_entry_undo_log == &entry_undo_log_ && mark.entry_records <= entry_undo_log_.records.End());
    tl_entry_undo_log = nullptr;
    regular_table_.RestoreUndo(entry_undo_log_, mark.entry_records);
    entry_undo_log_.scope = mark.entry_scope;
    repetition_table_.RollbackUndoTo(mark.repetition);
    tl_entry_undo_log = &entry_undo_log_;
  }

  /// `mark` へ戻す必要が無くなったときに呼ぶ。`mark` の前の scope で記録済みの slot の記録を捨て、残りの印をその scope
  /// へ付け替える。捨てた記録は同じ slot のより前の記録と重なるので、外側の印への巻戻しの結果は変わらない。
  /// 呼ばないと、同じ slot を印ごとに記録し直す。印は `mark` より内側のものから順に閉じる。
  void CommitWriteUndoTo(const WriteUndoMark& mark) {
    assert(tl_entry_undo_log == &entry_undo_log_ && mark.entry_records <= entry_undo_log_.records.End());
    regular_table_.CommitUndo(entry_undo_log_, mark.entry_records, mark.entry_scope);
    entry_undo_log_.scope = mark.entry_scope;
  }

  std::size_t WriteUndoRecords() const { return entry_undo_log_.records.size(); }
  /// 取消しの区間が確保している領域のバイト数。通常TTの記録の塊と slot の印の表、千日手表の記録の配列を capacity で
  /// 数える（巻戻しでは縮まない）。区間を閉じると0になる。
  std::uint64_t WriteUndoBytes() const { return WriteUndoPeakBytesAfter(0); }
  /// 通常TTと千日手表の取消しの記録がそれぞれ `more` 件増えるまでに、取消しの区間が確保する領域の最大（byte）。
  /// 千日手表の記録の配列は倍々に伸びる。新しい領域で常駐するのは複写した分だけなので、伸ばす間の常駐は新しい
  /// capacity に収まる。
  std::uint64_t WriteUndoPeakBytesAfter(std::uint64_t more) const {
    return entry_undo_log_.records.PeakBytesAfter(more) + entry_undo_log_.stamps.PeakBytesAfter(more) +
           repetition_table_.UndoPeakBytesAfter(more);
  }

  void MarkPvIntegrityFailure() { pv_integrity_failed_.store(true, std::memory_order_release); }
  bool PvIntegrityFailed() const { return pv_integrity_failed_.load(std::memory_order_acquire); }

  /// メモ定義で縮めた証明は探索をまたいで TT に残るので、`Clear()` まで下ろさない。
  void MarkMemoDefinitionProofs() { memo_definition_proofs_.store(true, std::memory_order_release); }
  bool MemoDefinitionProofsMayRemain() const { return memo_definition_proofs_.load(std::memory_order_acquire); }

  void Clear() {
    regular_table_.Clear();
    repetition_table_.Clear();
    pv_integrity_failed_.store(false, std::memory_order_release);
    memo_definition_proofs_.store(false, std::memory_order_release);
  }

  void AdvanceProtectionGeneration() { regular_table_.AdvanceProtectionGeneration(); }

  /// 子の先頭 cache line だけ先読みする。snapshot 取得、TT 更新、反復判定は行わない。
  Key PrefetchAfter(const Node& n, Move move) const {
    const Key board_key = n.BoardKeyAfter(move);
    regular_table_.Candidates().Prefetch(board_key);
    return board_key;
  }

  /// 経路によらない答え。
  struct Facts {
    bool disproven{false};                    ///< 何手でも詰まない
    MateLen proven_len{MateLen::Infinite()};  ///< この手数以内に詰む。詰むと分かっていなければ無限
  };
  /// 盤面が `board_key`、攻方の持駒が `hand` の局面の答えを、持駒の優劣も使って集める。
  Facts FindFacts(Key board_key, Hand hand) const {
    Facts facts;
    // メモ定義で縮めた証明は、実際に指す手数より短いことがある。
    const bool actual_proofs = !MemoDefinitionProofsMayRemain();
    regular_table_.Candidates().WalkSnapshots(board_key, [&](const EntrySnapshot& entry, Entry&) {
      if (entry.IsProven()) {
        if (actual_proofs && hand_is_equal_or_superior(hand, entry.GetHand())) {
          facts.proven_len = std::min(facts.proven_len, MateLen{entry.ProvenLen()});
        }
      } else if (entry.IsDisproven() && hand_is_equal_or_superior(entry.GetHand(), hand)) {
        facts.disproven = true;
      }
      return !facts.disproven;
    });
    return facts;
  }

  /// 見つからないときだけ計算コストの高い `eval_func` で初期値を計算する。
  template <LookupMode S, typename EvalFunc = DefaultEvalFunc>
  RetrieveResult Retrieve(const Node& n, EvalFunc&& eval_func = EvalFunc{}) {
    const Context context = BuildContext(n);
    const auto repetition_judge = [this](Key key) { return repetition_table_.Contains(key); };
    return AccessStrategy::template Retrieve<S>(context, repetition_judge, std::forward<EvalFunc>(eval_func));
  }

  /// 詰み探索の hot path を遅くしないため len なし版と分離している。
  /// `len == MateLen::MaxLen()` のときは len なし版と同じ。
  template <LookupMode S, typename EvalFunc = DefaultEvalFunc>
  RetrieveResult Retrieve(const Node& n, MateLen len, EvalFunc&& eval_func = EvalFunc{}) {
    const Context context = BuildContext(n);
    const auto repetition_judge = [this](Key key) { return repetition_table_.Contains(key); };
    return AccessStrategy::template Retrieve<S>(context, len, repetition_judge, std::forward<EvalFunc>(eval_func));
  }

  template <LookupMode S, typename EvalFunc = DefaultEvalFunc>
  RetrieveResult RetrieveAfter(const Node& n, Move move, EvalFunc&& f = EvalFunc{}) {
    const Context context = BuildChildContext(n, move);
    const auto repetition_judge = [this](Key key) { return repetition_table_.Contains(key); };
    return AccessStrategy::template Retrieve<S>(context, repetition_judge, std::forward<EvalFunc>(f));
  }

  template <LookupMode S, typename EvalFunc = DefaultEvalFunc>
  RetrieveResult RetrieveAfter(const Node& n, Move move, MateLen len, EvalFunc&& f = EvalFunc{}) {
    const Context context = BuildChildContext(n, move);
    const auto repetition_judge = [this](Key key) { return repetition_table_.Contains(key); };
    return AccessStrategy::template Retrieve<S>(context, len - 1, repetition_judge, std::forward<EvalFunc>(f));
  }

  template <LookupMode S, typename EvalFunc>
  RetrieveResult RetrieveAfter(const Node& n, Move move, MateLen len, Key board_key, Hand hand, EvalFunc&& f) {
    assert(board_key == n.BoardKeyAfter(move));
    assert(hand == n.OrHandAfter(move));
    const Context context = BuildChildContext(n, move, board_key, hand);
    const auto repetition_judge = [this](Key key) { return repetition_table_.Contains(key); };
    return AccessStrategy::template Retrieve<S>(context, len - 1, repetition_judge, std::forward<EvalFunc>(f));
  }

  /// `pr` を 1 枚除いても詰むなら詰み手数、詰まなければ `std::nullopt`。
  std::optional<MateLen> JudgeIfProvenWithout(const Node& n, PieceType pr) {
    return AccessStrategy::JudgeIfProvenWithout(BuildContext(n), pr);
  }

  void Store(const Node& n, const SearchResult& result) {
    const Context context = BuildContext(n);
    const auto repetition_store = [this](Key key, Depth depth) { repetition_table_.Insert(key, depth); };
    AccessStrategy::Store(context, result, repetition_store);
  }

  /// `pv_chain_complete` は採用手から terminal までの PV 鎖が完成済みか、
  /// `replace_complete` は選択監査による再構築で既存の完成済み結果を置換するかを表す。
  void StoreProtected(const Node& n,
                      const SearchResult& result,
                      bool pv_chain_complete = false,
                      bool replace_complete = false) {
    const Context context = BuildContext(n);
    AccessStrategy::StoreProtected(context, result, pv_chain_complete, replace_complete);
  }

  /// `is_protected` が true なら PV保護付きで保存する。既存の保護なし結果より長い手数への置換は行わない。
  void StoreProvenForPv(const Node& n, const SearchResult& result, bool is_protected) {
    const Context context = BuildContext(n);
    AccessStrategy::StoreProvenForPv(context, result, is_protected);
  }

  /// 詰み証明の値は残し、一致する完成済み PV 鎖の印だけを落とす。
  bool ClearPvChainComplete(const Node& n, Hand hand, MateLen len, PieceCount unused) {
    const Context context = BuildContext(n);
    bool cleared = false;
    context.candidates.WalkLocked(context.board_key, [&](Entry& entry) {
      if (entry.IsProven() && entry.GetHand() == hand && entry.ProvenLen() == len && entry.Unused() == unused &&
          entry.IsPvChainComplete()) {
        entry.ClearPvChainComplete();
        cleared = true;
      }
    });
    return cleared;
  }

  /// 千日手で循環した証明を詰み探索で証明し直すため、`n` の持駒で使える
  /// （同一または劣等持駒の）詰み TTエントリを取り除く。不詰と未解決の TTエントリは残す。
  std::uint32_t InvalidateProven(const Node& n) {
    const Context context = BuildContext(n);
    std::uint32_t removed = 0;
    context.candidates.WalkLocked(context.board_key, [&](Entry& entry) {
      if (entry.IsProven() && hand_is_equal_or_superior(context.hand, entry.GetHand())) {
        entry.InvalidateBoardKey();
        ++removed;
      }
    });
    return removed;
  }

  /// `callback` が `bool` を返す場合、`false` で走査を打ち切る。
  // callback は複数回呼び出すため、各反復で右辺値へ戻さない。
  template <typename Callback>
  void ForEachEntry(const Node& n, Callback&& callback) {  // NOLINT(cppcoreguidelines-missing-std-forward)
    const Context context = BuildContext(n);
    std::size_t scanned = 0;
    context.candidates.WalkSnapshots(context.board_key, [&](const EntrySnapshot& entry, Entry&) {
      if constexpr (std::is_same_v<std::invoke_result_t<Callback&, const Context&, const EntrySnapshot&, std::size_t>,
                                   bool>) {
        return callback(context, entry, scanned++);
      } else {
        callback(context, entry, scanned++);
        return true;
      }
    });
  }

  /// 有限専有探索用。board不一致/nullを含む全physical slotを予算へ計上する。
  /// callbackによる終了は成功、consume停止だけfalse。保存後own-readbackには使わない。
  template <typename Consume, typename Callback>
  bool ForEachEntryBudgeted(const Node& n, Consume&& consume, Callback&& callback) {
    return ForEachEntryBudgeted(n, consume, callback, [](const Entry*) {});
  }

  /// 観測callbackは成功したphysical readだけを受ける。予算と選択規則は変更しない。
  template <typename Consume, typename Callback, typename Observer>
  bool ForEachEntryBudgeted(const Node& n, Consume&& consume, Callback&& callback, Observer&& observer) {
    const Context context = BuildContext(n);
    bool within_budget = true;
    std::size_t scanned = 0;
    context.candidates.WalkSlots(context.board_key, [&](Entry& slot) {
      within_budget = consume();
      if (!within_budget) {
        return false;
      }
      observer(&slot);
      EntrySnapshot entry;
      const auto probed = slot.ProbeSnapshot(context.board_key, entry);
      return probed == Entry::ProbeResult::kHit ? callback(context, entry, scanned++)
                                                : probed != Entry::ProbeResult::kNull;
    });
    return within_budget;
  }

  /// 不変TTの完全読取だけを再利用する。lookup/実snapshot評価/physical readを予算へ課金する。
  /// TTを更新する前にcacheを破棄すること。通常TTや探索中のTTでは使用しない。
  template <typename Consume, typename Callback, typename Observer>
  bool ForEachImmutableEntryBudgeted(const Node& n,
                                     ImmutableDebugSnapshotCache& cache,
                                     Consume&& consume,
                                     Callback&& callback,
                                     Observer&& observer) {
    if (!consume()) {
      return false;
    }
    ++cache.lookups;
    if (cache.owner != this) {
      cache.snapshots.clear();
      cache.reserved_entry_capacity = 0;
      cache.owner = this;
    }
    const Context context = BuildContext(n);  // 現history/hand/世代は毎回取り直す。
    const auto found = cache.snapshots.find(context.board_key);
    if (found != cache.snapshots.end()) {
      ++cache.hits;
      for (const auto& entry : found->second) {
        if (!consume()) {
          return false;
        }
        ++cache.cached_entry_reads;
        if (!callback(context, entry)) {
          return true;
        }
      }
      return true;
    }
    ++cache.misses;
    std::vector<EntrySnapshot> entries;
    const auto remaining =
        cache.entry_capacity_limit - std::min(cache.entry_capacity_limit, cache.reserved_entry_capacity);
    bool retain = cache.snapshots.size() < cache.board_limit;
    if (!retain) {
      ++cache.board_capacity_fallbacks;
    }
    bool callback_stopped = false;
    const bool complete = ForEachEntryBudgeted(
        n, consume,
        [&](const Context& current, const EntrySnapshot& entry, std::size_t) {
          if (retain) {
            if (entries.size() == remaining) {
              retain = false;  // 部分snapshotは公開せず、全走査と選択はそのまま続ける。
              ++cache.entry_capacity_fallbacks;
            } else {
              if (entries.size() == entries.capacity()) {
                const auto growth =
                    std::min(std::max<std::size_t>(1, entries.capacity()), remaining - entries.capacity());
                entries.reserve(entries.capacity() + growth);
                cache.peak_entry_capacity =
                    std::max(cache.peak_entry_capacity, cache.reserved_entry_capacity + entries.capacity());
              }
              entries.push_back(entry);
            }
          }
          callback_stopped = !callback(current, entry);
          return !callback_stopped;
        },
        observer);
    // 中断、callback早期終了、unknownな部分走査はcacheしない。
    if (complete && !callback_stopped && retain) {
      cache.reserved_entry_capacity += entries.capacity();
      cache.snapshots.emplace(context.board_key, std::move(entries));
    }
    return complete;
  }

  /// `callback` が `bool` を返す場合、`false` で走査を打ち切る。
  // callback は複数回呼び出すため、各反復で右辺値へ戻さない。
  template <typename Callback>
  void ForEachEntryAfter(const Node& n,
                         Move move,
                         Callback&& callback) {  // NOLINT(cppcoreguidelines-missing-std-forward)
    const Context context = BuildChildContext(n, move);
    std::size_t scanned = 0;
    context.candidates.WalkSnapshots(context.board_key, [&](const EntrySnapshot& entry, Entry&) {
      if constexpr (std::is_same_v<std::invoke_result_t<Callback&, const Context&, const EntrySnapshot&, std::size_t>,
                                   bool>) {
        return callback(context, entry, scanned++);
      } else {
        callback(context, entry, scanned++);
        return true;
      }
    });
  }

  void StoreAfter(const Node& n, Move move, const SearchResult& result) {
    StoreAfter(n, move, result, n.BoardKeyAfter(move));
  }

  void StoreAfter(const Node& n, Move move, const SearchResult& result, Key board_key) {
    assert(board_key == n.BoardKeyAfter(move));
    const Context context = BuildChildContext(n, move, board_key, n.OrHandAfter(move));
    const auto repetition_store = [this](Key key, Depth depth) { repetition_table_.Insert(key, depth); };
    AccessStrategy::Store(context, result, repetition_store);
  }

  /// サンプリングを伴うため計算コストが高い。1秒に1回程度を想定し、高頻度で呼ばないこと。
  double CalculateHashRate() const {
    const auto regular_hash_rate = regular_table_.CalculateHashRate();
    const auto rep_hash_rate = repetition_table_.CalculateHashRate();
    // 通常TT : 千日手表 = kRegularRepetitionRatio : 1 - kRegularRepetitionRatio
    return kRegularRepetitionRatio * regular_hash_rate + (1 - kRegularRepetitionRatio) * rep_hash_rate;
  }

  void SetKeepProven(bool keep) { regular_table_.SetKeepProven(keep); }
  void SetKeepProofShorterThanChain(bool keep) { regular_table_.SetKeepProofShorterThanChain(keep); }

  /// 手数つきの不詰を覚える表を付ける。nullptr で外す。ほかの thread がこの TT を使わない間だけ呼ぶ。
  void SetLengthBounds(LengthBoundTable* bounds) { length_bounds_ = bounds; }

  auto& GetRegularTable() { return regular_table_; }
  auto& GetRepetitionTable() { return repetition_table_; }

 private:
  static constexpr std::uint64_t kMegaByte = std::uint64_t{1024} * 1024;

  struct HashBytes {
    std::size_t regular;
    std::size_t repetition;
  };

  static HashBytes SplitHash(std::uint64_t hash_size_mb) {
    const auto bytes = hash_size_mb * kMegaByte;
    const auto regular_bytes = static_cast<std::uint64_t>(static_cast<double>(bytes) * kRegularRepetitionRatio);
    return {static_cast<std::size_t>(regular_bytes), static_cast<std::size_t>(bytes - regular_bytes)};
  }

  /// `Resize()` に渡した MB 数を件数から戻す。各表は件数をバケットの倍数へ切り捨てるので、合計を切り上げる。
  static std::uint64_t HashSizeMb(std::uint64_t regular_entries, std::uint64_t repetition_entries) {
    const auto bytes =
        regular_entries * RegularTable::kSizePerEntry + repetition_entries * RepetitionTable::kSizePerEntry;
    return (bytes + kMegaByte - 1) / kMegaByte;
  }

  Context BuildContext(const Node& n) {
    const auto board_key = n.Pos().state()->board_key();
    const auto path_key = n.GetPathKey();
    const auto hand = n.OrHand();
    const auto depth = n.GetDepth();

    return {board_key,
            path_key,
            hand,
            depth,
            &n.Pos(),
            regular_table_.CurrentProtectionGeneration(),
            regular_table_.Candidates(),
            n.OrColor(),
            length_bounds_};
  }

  Context BuildChildContext(const Node& n, Move move) {
    return BuildChildContext(n, move, n.BoardKeyAfter(move), n.OrHandAfter(move));
  }

  Context BuildChildContext(const Node& n, Move move, Key board_key, Hand hand) {
    const auto path_key = n.PathKeyAfter(move);
    const auto depth = n.GetDepth() + 1;

    return {board_key,
            path_key,
            hand,
            depth,
            nullptr,
            regular_table_.CurrentProtectionGeneration(),
            regular_table_.Candidates(),
            n.OrColor(),
            length_bounds_};
  }

  void ReleaseWriteUndo() {
    entry_undo_log_.records.Release();
    entry_undo_log_.stamps.Release();
  }

  RegularTable regular_table_{};
  RepetitionTable repetition_table_{};
  mutable EntryUndoLog entry_undo_log_{};

  std::atomic_bool pv_integrity_failed_{false};
  std::atomic_bool memo_definition_proofs_{false};
  LengthBoundTable* length_bounds_{nullptr};  ///< 非所有
};
}  // namespace detail

using TranspositionTable = detail::TranspositionTableImpl<AccessStrategy, RegularTable, RepetitionTable>;
}  // namespace komori::tt

#endif  // KOMORI_TT_TRANSPOSITION_TABLE_HPP_
