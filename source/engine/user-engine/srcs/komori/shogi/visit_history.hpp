#ifndef KOMORI_SHOGI_VISIT_HISTORY_HPP_
#define KOMORI_SHOGI_VISIT_HISTORY_HPP_

#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <vector>

#include "komori/shogi/typedefs.hpp"

namespace komori {
/// 経路上の (`board_key`, `hand`, `depth`) を管理し、千日手・優等・劣等局面を判定するクラス。
/// `kMaxDepthFromRoot` 件以内の履歴を前提に、`std::array` の開番地法と `kInvalidHand` センチネルで高速化している。
// コンストラクタで全要素をSetNull()し、マスク済み添字の直接アクセスと事前初期化の省略を維持する。
// NOLINTBEGIN(cppcoreguidelines-pro-bounds-constant-array-index,cppcoreguidelines-pro-type-member-init)
class VisitHistory {
 public:
  VisitHistory() {
    for (auto& entry : hash_table_) {
      entry = TableEntry{};
      entry.SetNull();
    }
  }

  VisitHistory(const VisitHistory&) = delete;
  VisitHistory(VisitHistory&&) noexcept = default;
  VisitHistory& operator=(const VisitHistory&) = delete;
  VisitHistory& operator=(VisitHistory&&) noexcept = default;
  ~VisitHistory() = default;

  /// 履歴の要約値。登録件数と各エントリのハッシュ総和を `Visit()`/`Leave()` で更新し、O(1) で照合する。
  struct Snapshot {
    std::uint32_t count = 0;
    std::uint64_t hash = 0;
#ifdef KOMORI_VISIT_HISTORY_VERIFY_SNAPSHOT
    /// 診断 build だけが持つ全エントリ。(`board_key`, `hand`, `depth`) の昇順。
    std::vector<std::array<std::uint64_t, 3>> entries;
#endif
    friend bool operator==(const Snapshot& lhs, const Snapshot& rhs) {
      bool equal = lhs.count == rhs.count && lhs.hash == rhs.hash;
#ifdef KOMORI_VISIT_HISTORY_VERIFY_SNAPSHOT
      equal = equal && lhs.entries == rhs.entries;
#endif
      return equal;
    }
    friend bool operator!=(const Snapshot& lhs, const Snapshot& rhs) { return !(lhs == rhs); }
  };

  /// 非null slotだけの全エントリ。穴/衝突順を添字で表し、空slotの未初期化値を読まない。table を全走査する。
  using Entries = std::vector<std::array<std::uint64_t, 4>>;
  Entries CaptureEntries() const {
    Entries result;
    for (std::uint32_t i = 0; i < kTableSize; ++i) {
      const auto& entry = hash_table_[i];
      if (!entry.IsNull()) {
        result.push_back(
            {i, entry.board_key, static_cast<std::uint64_t>(entry.hand), static_cast<std::uint64_t>(entry.depth)});
      }
    }
    return result;
  }

  Snapshot CaptureSnapshot() const {
    Snapshot result;
    result.count = count_;
    result.hash = hash_sum_;
#ifdef KOMORI_VISIT_HISTORY_VERIFY_SNAPSHOT
    result.entries = SortedEntries();
#endif
    return result;
  }

  bool MatchesSnapshot(const Snapshot& snapshot) const {
    const bool matches = count_ == snapshot.count && hash_sum_ == snapshot.hash;
#ifdef KOMORI_VISIT_HISTORY_VERIFY_SNAPSHOT
    // 要約値の結果が、全エントリの照合結果と食い違ってはならない。
    if (matches != (SortedEntries() == snapshot.entries)) {
      std::fprintf(stderr, "VisitHistory: snapshot summary disagrees with full comparison (summary=%d)\n",
                   static_cast<int>(matches));
      std::abort();
    }
#endif
    return matches;
  }

  /// (`board_key`, `hand`) を `depth` で登録する。千日手を歩く経路のように、同じ組を重ねて登録してもよい。
  void Visit(Key board_key, Hand hand, Depth depth) {
    auto index = StartIndex(board_key);
    for (; !hash_table_[index].IsNull(); index = Next(index)) {
    }

    hash_table_[index].board_key = board_key;
    hash_table_[index].hand = hand;
    hash_table_[index].depth = depth;
    ++count_;
    hash_sum_ += EntryHash(board_key, hand, depth);
  }

  /// 登録済みの (`board_key`, `hand`, `depth`) を削除する。`Visit()` と逆の順に呼ぶ。
  // 同じ組を重ねて登録したとき、古い方を抜くと連鎖の途中に空きができ、`Contains()` などが後ろの登録を見落とす。
  // depth で最後の登録を選んで逆順に抜けば、表は `Visit()` の前と同じになり、連鎖の途中に空きは残らない。
  void Leave(Key board_key, Hand hand, Depth depth) {
    auto index = StartIndex(board_key);
    for (; hash_table_[index].hand != hand || hash_table_[index].board_key != board_key ||
           hash_table_[index].depth != depth;
         index = Next(index)) {
      // ↑ 細かいところだが、hand を先に判定したほうが 10% 高速。
      assert(!hash_table_[index].IsNull() && "Leave of an unregistered (board_key, hand, depth)");
    }

    --count_;
    hash_sum_ -= EntryHash(board_key, hand, depth);
    hash_table_[index].SetNull();
  }

  std::optional<Depth> Contains(Key board_key, Hand hand) const {
    auto index = StartIndex(board_key);
    for (; !hash_table_[index].IsNull(); index = Next(index)) {
      const auto& entry = hash_table_[index];
      if (entry.hand == hand && entry.board_key == board_key) {
        return {entry.depth};
      }
    }

    return std::nullopt;
  }

  /// 履歴中に同盤面かつ `entry.hand >= hand`（現局面が劣等）のエントリがあれば深さを返す。
  std::optional<Depth> IsInferior(Key board_key, Hand hand) const {
    auto index = StartIndex(board_key);
    for (; !hash_table_[index].IsNull(); index = Next(index)) {
      const auto& entry = hash_table_[index];
      if (entry.board_key == board_key && hand_is_equal_or_superior(entry.hand, hand)) {
        return {entry.depth};
      }
    }

    return std::nullopt;
  }

  /// 履歴中に同盤面かつ `hand >= entry.hand`（現局面が優等）のエントリがあれば深さを返す。
  std::optional<Depth> IsSuperior(Key board_key, Hand hand) const {
    auto index = StartIndex(board_key);
    for (; !hash_table_[index].IsNull(); index = Next(index)) {
      const auto& entry = hash_table_[index];
      if (entry.board_key == board_key && hand_is_equal_or_superior(hand, entry.hand)) {
        return {entry.depth};
      }
    }

    return std::nullopt;
  }

  /// 履歴にある (`board_key`, `depth`) のエントリの持駒を返す。未登録の組を渡してはならない。
  Hand HandAt(Key board_key, Depth depth) const {
    for (auto index = StartIndex(board_key);; index = Next(index)) {
      const auto& entry = hash_table_[index];
      assert(!entry.IsNull() && "HandAt of an unregistered (board_key, depth)");
      if (entry.board_key == board_key && entry.depth == depth) {
        return entry.hand;
      }
    }
  }

  /// 持駒交換を伴う同盤面循環の検出用に、持駒の優劣を比較できない履歴エントリの有無を返す。
  bool HasIncomparable(Key board_key, Hand hand) const {
    for (auto index = StartIndex(board_key); !hash_table_[index].IsNull(); index = Next(index)) {
      const auto& entry = hash_table_[index];
      if (entry.board_key == board_key && !hand_is_equal_or_superior(entry.hand, hand) &&
          !hand_is_equal_or_superior(hand, entry.hand)) {
        return true;
      }
    }
    return false;
  }

  /// 登録済み祖先だけの厳密優等判定。新しいprefix内祖先をcutoffで除き、最小depthを返す。
  std::optional<Depth> StrictSuperiorBefore(Key board_key, Hand hand, Depth maximum) const {
    std::optional<Depth> found;
    for (auto index = StartIndex(board_key); !hash_table_[index].IsNull(); index = Next(index)) {
      const auto& entry = hash_table_[index];
      if (entry.board_key == board_key && entry.depth <= maximum && entry.hand != hand &&
          hand_is_equal_or_superior(hand, entry.hand) && (!found || entry.depth < *found)) {
        found = entry.depth;
      }
    }
    return found;
  }

 private:
  /// 照会の固まりを短くするため、必要最小限より大きい 32,768 にしている（最長手順での負荷率は 0.12）。
  /// snapshot の照合は要約値で行うため、table を大きくしても照合費用は増えない。
  static constexpr std::uint32_t kTableSize = static_cast<std::uint32_t>(32768);
  static constexpr std::uint32_t kTableIndexMask = kTableSize - 1;

  static_assert((kTableSize & (kTableSize - 1)) == 0);
  static_assert(kTableSize > kMaxDepthFromRoot);

  /// 未使用時は `hand == kInvalidHand` とする 16 byte エントリ。
  struct TableEntry {
    Key board_key;
    Hand hand;
    Depth depth;

    void SetNull() noexcept { hand = kInvalidHand; }
    bool IsNull() const noexcept { return hand == kInvalidHand; }
  };
  static_assert(sizeof(TableEntry) == 16);
  static_assert(std::is_trivial_v<TableEntry>);

  /// 要約値に加えるエントリ 1 件分のハッシュを求める。`board_key` に `hand`・`depth` の積を混ぜて splitmix64 で撹拌する
  static constexpr std::uint64_t EntryHash(Key board_key, Hand hand, Depth depth) noexcept {
    const auto hand_depth = (static_cast<std::uint64_t>(hand) << 32) | static_cast<std::uint32_t>(depth);
    auto x = board_key ^ (hand_depth * 0x9e3779b97f4a7c15ULL);
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ULL;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
  }

#ifdef KOMORI_VISIT_HISTORY_VERIFY_SNAPSHOT
  /// 非null slot のエントリを (`board_key`, `hand`, `depth`) の昇順で返す。診断用の全件走査。
  std::vector<std::array<std::uint64_t, 3>> SortedEntries() const {
    std::vector<std::array<std::uint64_t, 3>> result;
    for (const auto& entry : hash_table_) {
      if (!entry.IsNull()) {
        result.push_back(
            {entry.board_key, static_cast<std::uint64_t>(entry.hand), static_cast<std::uint64_t>(entry.depth)});
      }
    }
    std::sort(result.begin(), result.end());
    return result;
  }
#endif

  constexpr std::uint32_t StartIndex(Key board_key) const noexcept { return (board_key >> 32) & kTableIndexMask; }
  constexpr std::uint32_t Next(std::uint32_t index) const noexcept { return (index + 1) & kTableIndexMask; }

  alignas(64) std::array<TableEntry, kTableSize> hash_table_;
  std::uint32_t count_ = 0;
  std::uint64_t hash_sum_ = 0;
};
// NOLINTEND(cppcoreguidelines-pro-bounds-constant-array-index,cppcoreguidelines-pro-type-member-init)
}  // namespace komori

#endif  // KOMORI_SHOGI_VISIT_HISTORY_HPP_
