#ifndef KOMORI_SHOGI_NODE_HPP_
#define KOMORI_SHOGI_NODE_HPP_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <utility>
#include <vector>

#include <mate/mate.h>

#include "komori/common/defer.hpp"
#include "komori/common/inline_stack.hpp"
#include "komori/common/span.hpp"
#include "komori/shogi/hands.hpp"
#include "komori/shogi/path_keys.hpp"
#include "komori/shogi/typedefs.hpp"
#include "komori/shogi/visit_history.hpp"

namespace komori {
namespace detail {

enum class DoMoveStrategy : bool {
  kDefault,
  kSkipRepetitionJudge,
};

}  // namespace detail

inline constexpr detail::DoMoveStrategy kSkipRepetitionJudge = detail::DoMoveStrategy::kSkipRepetitionJudge;

/// 千日手判定が当たった祖先の局面。
struct RepetitionAncestor {
  Key board_key;
  Hand hand;
};

/// `Position` に手番（OR/AND）・持駒・経路ハッシュ・深さ・千日手履歴を付加するラッパ。
/// `Position` は参照で保持するため、生存期間中に外部から `Position` を直接書き換えてはならない。
class Node {
 public:
  explicit Node(Position& n, NodeType node_type, Key path_key = 0, Depth depth = 0)
      : n_{std::ref(n)},
        or_color_{node_type == NodeType::kOrNode ? n.side_to_move() : ~n.side_to_move()},
        depth_{depth},
        path_key_{path_key} {}
  Node() = delete;
  Node(const Node&) = delete;
  Node(Node&&) = delete;
  Node& operator=(const Node&) = delete;
  Node& operator=(Node&&) = delete;
  ~Node() = default;

  Position& Pos() { return n_.get(); }
  const Position& Pos() const { return n_.get(); }

  Color Us() const { return Pos().side_to_move(); }
  Color OrColor() const { return or_color_; }
  Color AndColor() const { return ~or_color_; }
  NodeType GetNodeType() const { return Us() == or_color_ ? NodeType::kOrNode : NodeType::kAndNode; }
  Hand OrHand() const { return Pos().hand_of(or_color_); }
  Hand AndHand() const { return Pos().hand_of(~or_color_); }
  NodeType RootNodeType() const { return (GetDepth() % 2 == 0) ? GetNodeType() : ~GetNodeType(); }

  Square AndKingSquare() const { return Pos().king_square(AndColor()); }

  Depth GetDepth() const { return depth_; }

  /// 根の左右対称な手を除かない（MultiPV で対称な候補を両方出すため）。
  void KeepRootMirrorMoves() { keep_root_mirror_moves_ = true; }
  bool KeepsRootMirrorMoves() const { return keep_root_mirror_moves_ && depth_ == 0; }

  Key GetKey() const { return Pos().key(); }
  Key BoardKey() const { return Pos().state()->board_key(); }
  Key GetPathKey() const { return path_key_; }

  // 完全履歴を別Nodeで再生する際の開始path。
  Key ReplayBasePath() const {
    auto key = path_key_;
    auto depth = depth_;
    for (std::size_t i = moves_.size(); i > 0; --i) {
      --depth;
      if (repetition_modes_[i - 1] != 0) {
        key -= kNoRepetitionMoveKey;
      }
      key = ::komori::PathKeyBefore(key, moves_[i - 1], depth);
    }
    return key;
  }

  const MovesFromRoot& MovesFromStart() const { return moves_; }

  /// lifetime identityと反復登録を、通常実履歴の完成receiptだけへ結び付ける。
  const std::shared_ptr<const std::uint8_t>& ReceiptOwnerIdentity() const { return receipt_owner_; }
  bool HasOnlyDefaultHistory() const { return skipped_history_ == 0; }
  /// go/replayは深さ0からの先頭root手だけ反復登録しない。その基底modeも完全履歴へ保存する。
  /// 先頭以外のskipや任意の補正domainをdefaultの継続と混同しない。
  bool HasReceiptSupportedHistory() const {
    if (skipped_history_ == 0) {
      return true;
    }
    return GetDepth() == static_cast<Depth>(moves_.size()) && skipped_history_ == 1 && !repetition_modes_.empty() &&
           repetition_modes_.front() == 1 &&
           std::all_of(repetition_modes_.begin() + 1, repetition_modes_.end(),
                       [](std::uint8_t mode) { return mode == 0; });
  }
  const std::vector<std::uint8_t>& RepetitionModesFromStart() const { return repetition_modes_; }
  /// 取得hint用の軽量query。完成証拠は別途完全snapshotで独立検証する。
  std::optional<Depth> RegisteredStrictSuperiorBefore(Depth maximum) const {
    if (!HasReceiptSupportedHistory() || RepetitionStartOrInferior()) {
      return std::nullopt;
    }
    return visit_history_.StrictSuperiorBefore(BoardKey(), OrHand(), maximum);
  }
  /// 履歴の全エントリ。table を全走査するので、前後の照合には `RepetitionSnapshot()` を使う。
  VisitHistory::Entries RepetitionEntries() const { return visit_history_.CaptureEntries(); }
  VisitHistory::Snapshot RepetitionSnapshot() const { return visit_history_.CaptureSnapshot(); }
  bool HasRepetitionSnapshot(const VisitHistory::Snapshot& snapshot) const {
    return visit_history_.MatchesSnapshot(snapshot);
  }

  Key BoardKeyAfter(Move move) const { return Pos().board_key_after(move); }
  Key PathKeyAfter(Move move) const { return ::komori::PathKeyAfter(path_key_, move, depth_); }
  Hand OrHandAfter(Move move) const {
    if (GetNodeType() == NodeType::kOrNode) {
      return AfterHand(Pos(), move, OrHand());
    }
    return OrHand();
  }

  template <detail::DoMoveStrategy Strategy = detail::DoMoveStrategy::kDefault>
  void DoMove(Move move) {
    moves_.Push(move);
    repetition_modes_.push_back(Strategy == detail::DoMoveStrategy::kDefault ? 0 : 1);
    path_key_ = PathKeyAfter(move);
    if constexpr (Strategy == detail::DoMoveStrategy::kDefault) {
      visit_history_.Visit(BoardKey(), this->OrHand(), depth_);
    } else {
      path_key_ += kNoRepetitionMoveKey;
      ++skipped_history_;
    }

    // StateInfo は do_move() が読む前に全フィールドを書く（previous も do_move() が設定する）ので、
    // ゼロ初期化もコピーも不要。default-init で領域だけ確保する。
    st_info_.EmplaceDefaultInit();
    Pos().do_move(move, st_info_.back());
    depth_++;
  }

  template <detail::DoMoveStrategy Strategy = detail::DoMoveStrategy::kDefault>
  void UndoMove() {
    const auto last_move = moves_.back();
    depth_--;
    Pos().undo_move(last_move);

    st_info_.Pop();
    if constexpr (Strategy == detail::DoMoveStrategy::kDefault) {
      visit_history_.Leave(BoardKey(), this->OrHand(), depth_);
    } else {
      path_key_ -= kNoRepetitionMoveKey;
      --skipped_history_;
    }
    path_key_ = PathKeyBefore(last_move);
    moves_.Pop();
    repetition_modes_.pop_back();
  }

  template <detail::DoMoveStrategy Strategy = detail::DoMoveStrategy::kDefault>
  auto DoMoveScoped(Move move) {
    DoMove<Strategy>(move);
    return Defer([this] { UndoMove<Strategy>(); });
  }

  std::optional<Depth> RepetitionStart() const {
    return NoteRepetition(BoardKey(), visit_history_.Contains(BoardKey(), this->OrHand()));
  }

  std::optional<Depth> RepetitionStartAfter(Move move) const {
    const Key board_key = BoardKeyAfter(move);
    return NoteRepetition(board_key, visit_history_.Contains(board_key, this->OrHandAfter(move)));
  }

  std::optional<Depth> RepetitionStartOrInferior() const {
    return NoteRepetition(BoardKey(), visit_history_.IsInferior(BoardKey(), this->OrHand()));
  }

  std::optional<Depth> RepetitionStartOrInferior(Key board_key, Hand hand) const {
    return NoteRepetition(board_key, visit_history_.IsInferior(board_key, hand));
  }

  std::optional<Depth> RepetitionStartOrInferiorAfter(Move move) const {
    const Key board_key = BoardKeyAfter(move);
    return NoteRepetition(board_key, visit_history_.IsInferior(board_key, this->OrHandAfter(move)));
  }

  std::optional<Depth> RepetitionStartOrSuperior() const {
    return NoteRepetition(BoardKey(), visit_history_.IsSuperior(BoardKey(), this->OrHand()));
  }

  /// 千日手判定が当たった履歴を集める区間を始め、区間の開始位置を返す。区間は入れ子にできる。
  std::size_t BeginRepetitionScope() const {
    ++repetition_scopes_;
    return repetition_hits_.size();
  }

  /// 区間を閉じ、区間内の判定が当たった現局面より浅い祖先を重複なく返す。
  /// 返した祖先は外側の区間にも残す。外側の区間の結果も同じ祖先に依存するため。
  std::vector<RepetitionAncestor> EndRepetitionScope(std::size_t mark) const {
    --repetition_scopes_;
    const auto first = repetition_hits_.begin() + static_cast<std::ptrdiff_t>(mark);
    auto last = std::remove_if(first, repetition_hits_.end(), [this](const auto& hit) { return hit.second >= depth_; });
    std::sort(first, last, [](const auto& lhs, const auto& rhs) { return lhs.second < rhs.second; });
    last = std::unique(first, last, [](const auto& lhs, const auto& rhs) { return lhs.second == rhs.second; });
    repetition_hits_.erase(last, repetition_hits_.end());

    std::vector<RepetitionAncestor> ancestors;
    ancestors.reserve(static_cast<std::size_t>(std::distance(first, last)));
    for (auto itr = first; itr != last; ++itr) {
      ancestors.push_back({itr->first, visit_history_.HandAt(itr->first, itr->second)});
    }
    if (repetition_scopes_ == 0) {
      repetition_hits_.clear();
    }
    return ancestors;
  }

  /// `ancestors` がすべて履歴にあれば true を返す。結果はその祖先に依存するので、区間にも当たりとして記録する。
  bool HasRepetitionAncestors(const std::vector<RepetitionAncestor>& ancestors) const {
    for (const auto& ancestor : ancestors) {
      if (!visit_history_.Contains(ancestor.board_key, ancestor.hand)) {
        return false;
      }
    }
    for (const auto& ancestor : ancestors) {
      NoteRepetition(ancestor.board_key, visit_history_.Contains(ancestor.board_key, ancestor.hand));
    }
    return true;
  }

 private:
  static constexpr Key kNoRepetitionMoveKey = 0x3304330433043304ULL;

  // 展開の子ごとに呼ばれるので、記録の無い通常の経路だけを inline にし、記録は関数呼び出しへ追い出す。
  FORCE_INLINE std::optional<Depth> NoteRepetition(Key board_key, std::optional<Depth> start) const {
    if (start && repetition_scopes_ != 0) [[unlikely]] {
      RecordRepetitionHit(board_key, *start);
    }
    return start;
  }

  [[gnu::noinline]] void RecordRepetitionHit(Key board_key, Depth start) const {
    repetition_hits_.emplace_back(board_key, start);
  }

  Key PathKeyBefore(Move move) const { return ::komori::PathKeyBefore(path_key_, move, depth_); }

  std::reference_wrapper<Position> n_;
  Color or_color_;
  Depth depth_{};
  bool keep_root_mirror_moves_ = false;
  VisitHistory visit_history_;
  MovesFromRoot moves_;
  InlineStack<StateInfo, kMaxDepthFromRoot> st_info_;
  const std::shared_ptr<const std::uint8_t> receipt_owner_{std::make_shared<const std::uint8_t>(0)};
  std::size_t skipped_history_{};
  std::vector<std::uint8_t> repetition_modes_;
  Key path_key_{};
  mutable std::vector<std::pair<Key, Depth>> repetition_hits_;
  mutable std::uint32_t repetition_scopes_{};
};

/// `kSkipRepetitionJudge` で `moves` の手を順に進める。
inline void RollForward(Node& n, Span<const Move> moves) {
  for (const auto move : moves) {
    n.DoMove<kSkipRepetitionJudge>(move);
  }
}

inline void RollBack(Node& n, Span<const Move> moves) {
  for ([[maybe_unused]] const auto _ : moves) {
    n.UndoMove<kSkipRepetitionJudge>();
  }
}

inline auto RollForwardScoped(Node& n, Span<const Move> moves) {
  RollForward(n, moves);
  const auto count = moves.size();
  return Defer([&n, count] {
    for (std::size_t i = 0; i < count; ++i) {
      n.UndoMove<kSkipRepetitionJudge>();
    }
  });
}

/// 手番側が相手の持駒 `piece` を1枚取り上げ(`steal_hand`)、scope を出るときに返す。
inline auto StealHandScoped(Node& n, PieceType piece) {
  n.Pos().steal_hand(piece);
  return Defer([&n, piece] { n.Pos().give_hand(piece); });
}

}  // namespace komori
#endif  // KOMORI_SHOGI_NODE_HPP_
