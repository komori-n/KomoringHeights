#ifndef KOMORI_SHOGI_MOVE_PICKER_HPP_
#define KOMORI_SHOGI_MOVE_PICKER_HPP_

#include <algorithm>
#include <array>
#include <vector>

#include "komori/common/span.hpp"
#include "komori/shogi/node.hpp"
#include "komori/shogi/typedefs.hpp"

namespace komori {
namespace detail {
/// 合法手リストのキャッシュに載せる最大手数。これより多い局面は毎回生成する。
inline constexpr std::uint32_t kMoveListCacheMaxMoves = 8;
/// キャッシュのエントリ数の対数。2^12 エントリ（約 220 KB / thread）以上は wall が頭打ちになる。
inline constexpr std::size_t kMoveListCacheBits = 12;
inline constexpr std::size_t kMoveListCacheSize = std::size_t{1} << kMoveListCacheBits;

/// 局面ごとの合法手リスト。df-pn の再訪問で同じ局面の手を何度も生成するのを避ける。
/// thread ごとの direct-mapped で、局面 key・盤面 key・手番の種類（OR/AND）がすべて一致したときだけ使う。
struct MoveListCacheEntry {
  Key key{};
  Key board_key{};
  std::uint8_t size{};
  bool or_node{};
  std::array<Move, kMoveListCacheMaxMoves> moves;
};

inline MoveListCacheEntry& MoveListCacheSlot(Key key) {
  thread_local std::vector<MoveListCacheEntry> cache;
  if (cache.empty()) {
    cache.resize(kMoveListCacheSize);
  }
  return cache[(key ^ (key >> 29)) & (kMoveListCacheSize - 1)];
}

/// 左右対称局面の枝刈りを試みる盤上の駒数の上限。これを超える局面では判定コードに入らない（駒数の比較1回のみ）。
inline constexpr int kSymmetryPruningMaxPieces = 12;

/// 左右対称局面の枝刈りを試みる探索深さの上限。根付近だけで対称性を使い、深い局面では判定コードに入らない。
inline constexpr int kSymmetryPruningMaxDepth = 5;

/// 盤面が5筋について左右対称かどうか。持駒は筋を持たないので対称性に影響しない。
inline bool IsMirrorSymmetric(const Position& pos) {
  auto bb = pos.pieces();
  while (bb) {
    const Square sq = bb.pop();
    if (file_of(sq) != FILE_5 && pos.piece_on(sq) != pos.piece_on(Mir(sq))) {
      return false;
    }
  }
  return true;
}

/// 5筋で左右反転した指し手。
inline Move MirrorMove(Move m) {
  constexpr std::uint32_t kToMask = 0x7f;
  constexpr std::uint32_t kFromMask = 0x7f << 7;
  const auto bits = static_cast<std::uint32_t>(m);
  auto mirrored = (bits & ~kToMask) | static_cast<std::uint32_t>(Mir(to_sq(m)));
  if (!is_drop(m)) {
    mirrored = (mirrored & ~kFromMask) | (static_cast<std::uint32_t>(Mir(from_sq(m))) << 7);
  }
  return static_cast<Move>(mirrored);
}

/// 左右対称局面で、`m` と `MirrorMove(m)` のうち探索に残さない側かどうか。
/// 目的地の筋を比べ、同じ筋（5筋）なら移動元の筋を比べる。`m` が自己対称なら常に false。
inline bool IsMirrorDuplicate(Move m) {
  const int to_file = file_of(to_sq(m));
  if (to_file != FILE_5) {
    return to_file > FILE_5;
  }
  return !is_drop(m) && file_of(from_sq(m)) > FILE_5;
}
}  // namespace detail

/// 詰将棋用の合法手生成器（攻方は王手、玉方は王手回避のみを残す）。
/// 固定長配列を抱えてサイズが大きいため、再帰関数内でのスタック消費に注意する。
// 生成した合法手数で使用範囲を管理し、未使用領域の初期化とホットパスの境界検査を避ける。
// NOLINTBEGIN(cppcoreguidelines-pro-bounds-constant-array-index,cppcoreguidelines-pro-bounds-pointer-arithmetic,cppcoreguidelines-pro-type-member-init)
class MovePicker {
 public:
  MovePicker() = delete;
  MovePicker(const MovePicker&) = delete;
  MovePicker(MovePicker&& rhs) noexcept = delete;
  MovePicker& operator=(const MovePicker&) = delete;
  MovePicker& operator=(MovePicker&& rhs) noexcept = delete;
  ~MovePicker() = default;

  explicit MovePicker(const Node& n) {
    const Key key = n.Pos().key();
    const Key board_key = n.Pos().state()->board_key();
    const bool or_node = n.GetNodeType() == NodeType::kOrNode;
    auto& slot = detail::MoveListCacheSlot(key);
    if (slot.key == key && slot.board_key == board_key && slot.or_node == or_node) {
      size_ = slot.size;
      for (std::uint32_t i = 0; i < size_; ++i) {
        move_list_[i].move = slot.moves[i];
        move_list_[i].value = 0;
      }
    } else {
      Generate(n);
      if (size_ <= detail::kMoveListCacheMaxMoves) {
        slot.key = key;
        slot.board_key = board_key;
        slot.size = static_cast<std::uint8_t>(size_);
        slot.or_node = or_node;
        for (std::uint32_t i = 0; i < size_; ++i) {
          slot.moves[i] = move_list_[i].move;
        }
      }
    }

    // 駒が少ない局面だけ、左右対称な手の片側を除く。キャッシュには除外前の手を載せる。
    if (MayRemoveMirrorDuplicates(n)) {
      RemoveMirrorDuplicates(n);
    }
  }

  /// `n` の手の一覧から左右対称な手の片側を除くことがあるか。
  static bool MayRemoveMirrorDuplicates(const Node& n) {
    return n.Pos().pieces().pop_count() <= detail::kSymmetryPruningMaxPieces &&
           n.GetDepth() <= detail::kSymmetryPruningMaxDepth && !n.KeepsRootMirrorMoves();
  }

  std::uint32_t size() const { return size_; }
  bool empty() const { return size() == 0; }
  ExtMove* data() { return move_list_.data(); }
  const ExtMove* data() const { return move_list_.data(); }
  ExtMove* begin() { return move_list_.data(); }
  const ExtMove* begin() const { return move_list_.data(); }
  ExtMove* end() { return begin() + size_; }
  const ExtMove* end() const { return begin() + size_; }

  auto& operator[](std::uint32_t i) { return move_list_[i]; }
  const auto& operator[](std::uint32_t i) const { return move_list_[i]; }

 private:
  /**
   * 左右対称局面で、鏡映の関係にある手の片側を `move_list_` から取り除く。
   *
   * 局面が5筋で左右対称なら、手 `m` と鏡映手 `MirrorMove(m)` の後の局面は互いに鏡映で、探索結果が一致する。
   * 次の場合は何もしない。
   *
   * - 局面が左右対称でない
   * - 鏡映手が合法手リストにない（除外した手の代わりがなくなるのを避ける）
   * - どれかの手が千日手・劣等局面になる（経路依存の結果が鏡映で一致しない）
   */
  void RemoveMirrorDuplicates(const Node& n) {
    // 玉が5筋にいなければ対称ではない（大半の局面はここで抜ける）。
    if (size_ < 2 || file_of(n.AndKingSquare()) != FILE_5 || !detail::IsMirrorSymmetric(n.Pos())) {
      return;
    }

    bool any_duplicate = false;
    for (std::uint32_t i = 0; i < size_; ++i) {
      const Move m = move_list_[i].move;
      if (n.RepetitionStartOrInferiorAfter(m)) {
        return;
      }
      if (detail::IsMirrorDuplicate(m)) {
        const Move mirrored = detail::MirrorMove(m);
        const auto& self = *this;
        if (std::none_of(self.begin(), self.end(), [mirrored](const ExtMove& e) { return e.move == mirrored; })) {
          return;
        }
        any_duplicate = true;
      }
    }
    if (!any_duplicate) {
      return;
    }

    ExtMove* last =
        std::remove_if(begin(), begin() + size_, [](const ExtMove& e) { return detail::IsMirrorDuplicate(e.move); });
    size_ = static_cast<std::uint32_t>(last - begin());
  }

  void Generate(const Node& n) {
    bool judge_check = false;
    ExtMove* last = nullptr;
    if (n.GetNodeType() == NodeType::kOrNode) {
      if (n.Pos().in_check()) {
        last = generateMoves<EVASIONS_ALL>(n.Pos(), move_list_.data());
        // 逆王手になっているかチェックする必要がある
        judge_check = true;
      } else {
        last = generateMoves<CHECKS_ALL>(n.Pos(), move_list_.data());
      }
    } else {
      last = generateMoves<EVASIONS_ALL>(n.Pos(), move_list_.data());
    }

    // OrNodeで王手ではない手と違法手を取り除く
    last = std::remove_if(move_list_.data(), last, [&](const auto& m) {
      return (judge_check && !n.Pos().gives_check(m.move)) || !n.Pos().legal(m.move);
    });
    size_ = last - move_list_.data();
  }

  std::array<ExtMove, kMaxMovesPerNode> move_list_;
  std::uint32_t size_;
};
// NOLINTEND(cppcoreguidelines-pro-bounds-constant-array-index,cppcoreguidelines-pro-bounds-pointer-arithmetic,cppcoreguidelines-pro-type-member-init)

inline Span<const ExtMove> ToSpan(const MovePicker& mp) {
  return {mp.data(), mp.size()};
}

inline Span<ExtMove> ToSpan(MovePicker& mp) {
  return {mp.data(), mp.size()};
}

}  // namespace komori

#endif  // KOMORI_SHOGI_MOVE_PICKER_HPP_
