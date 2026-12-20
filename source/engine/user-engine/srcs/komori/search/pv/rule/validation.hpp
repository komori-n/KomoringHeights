/**
 * @brief 探索を行わないPV検証。合駒終端の内部契約と厳密詰みを分ける。
 */
#ifndef KOMORI_SEARCH_PV_RULE_VALIDATION_HPP_
#define KOMORI_SEARCH_PV_RULE_VALIDATION_HPP_

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <sstream>
#include <string>
#include <unordered_set>

#include "komori/common/type_traits.hpp"
#include "komori/search/pv/rule/redundant_interposition.hpp"
#include "komori/search/pv/rule/returned_capture_terminal.hpp"
#include "komori/shogi/moves.hpp"
#include "komori/shogi/node.hpp"
#include "search.h"

namespace komori::search {
// 表示用の枝証拠を、その作成時の実履歴に限定する。
class PvDisplayProofContext {
 public:
  explicit PvDisplayProofContext(const Node& n)
      : sfen_{n.Pos().sfen()},
        path_{n.GetPathKey()},
        state_{n.Pos().state()},
        owner_{n.ReceiptOwnerIdentity()},
        repetitions_{n.RepetitionSnapshot()},
        modes_{n.RepetitionModesFromStart()},
        moves_{n.MovesFromStart().begin(), n.MovesFromStart().end()} {}

  bool Matches(const Node& n) const {
    return n.HasReceiptSupportedHistory() && !n.RepetitionStartOrInferior() && sfen_ == n.Pos().sfen() &&
           path_ == n.GetPathKey() && state_ == n.Pos().state() && owner_ == n.ReceiptOwnerIdentity() &&
           modes_ == n.RepetitionModesFromStart() && n.HasRepetitionSnapshot(repetitions_) &&
           moves_.size() == n.MovesFromStart().size() &&
           std::equal(moves_.begin(), moves_.end(), n.MovesFromStart().begin());
  }

 private:
  std::string sfen_;
  Key path_;
  const StateInfo* state_;
  std::shared_ptr<const std::uint8_t> owner_;
  VisitHistory::Snapshot repetitions_;
  std::vector<std::uint8_t> modes_;
  std::vector<Move> moves_;
};

struct PvValidationState {
  Key board_key;
  Hand or_hand;

  bool operator==(const PvValidationState& other) const noexcept {
    return board_key == other.board_key && or_hand == other.or_hand;
  }
};

struct PvValidationStateHash {
  std::size_t operator()(const PvValidationState& state) const noexcept {
    constexpr Key kHandSalt = 0x9e3779b97f4a7c15ULL;
    return static_cast<std::size_t>(state.board_key ^ (static_cast<Key>(state.or_hand) * kHandSalt));
  }
};

inline void SetPvValidationError(std::string* error, const char* kind, std::uint32_t ply, Move move = MOVE_NONE) {
  if (error == nullptr) {
    return;
  }

  std::ostringstream os;
  os << kind << " ply=" << ply;
  if (move != MOVE_NONE) {
    os << " move=" << move;
  }
  *error = os.str();
}

inline bool RememberPvValidationState(Node& n,
                                      std::unordered_set<PvValidationState, PvValidationStateHash>& states,
                                      std::uint32_t ply,
                                      std::string* error) {
  if (states.insert(PvValidationState{n.BoardKey(), n.OrHand()}).second) {
    return true;
  }

  SetPvValidationError(error, "loop", ply);
  return false;
}

inline bool HasOnlyInterpositionEvasions(const Node& n, const MoveList<LEGAL_ALL>& legal_moves) {
  for (const Move move : legal_moves) {
    if (!IsInterposition(n, move)) {
      return false;
    }
  }
  return true;
}

inline bool ValidatePvSuffix(Node& n, const MovesFromRoot& suffix, std::string* error) {
  std::unordered_set<PvValidationState, PvValidationStateHash> states;
  states.reserve(suffix.size() + 1);
  std::uint32_t ply = 0;
  const auto rollback = Defer([&n, &ply] {
    for (std::uint32_t i = 0; i < ply; ++i) {
      n.UndoMove<kSkipRepetitionJudge>();
    }
  });

  if (!RememberPvValidationState(n, states, 0, error)) {
    return false;
  }

  for (const Move move : suffix) {
    const MoveList<LEGAL_ALL> legal_moves{n.Pos()};
    if (move == MOVE_NONE || !legal_moves.contains(move)) {
      SetPvValidationError(error, "illegal", ply, move);
      return false;
    }

    if (n.GetNodeType() == NodeType::kOrNode && !n.Pos().gives_check(move)) {
      SetPvValidationError(error, "or_non_check", ply, move);
      return false;
    }

    n.DoMove<kSkipRepetitionJudge>(move);
    ++ply;

    if (!RememberPvValidationState(n, states, ply, error)) {
      return false;
    }
  }

  if (n.GetNodeType() != NodeType::kAndNode) {
    SetPvValidationError(error, "terminal_not_and", ply);
    return false;
  }
  if (!n.Pos().in_check()) {
    SetPvValidationError(error, "terminal_not_check", ply);
    return false;
  }

  const MoveList<LEGAL_ALL> legal_moves{n.Pos()};
  if (legal_moves.size() != 0) {
    if (HasOnlyInterpositionEvasions(n, legal_moves)) {
      return true;
    }
    SetPvValidationError(error, "terminal_has_evasion", ply);
    return false;
  }
  return true;
}

/// 呼出し前にValidatePvSuffix等で全手の合法性を確認する。探索やTT更新はしない。
inline bool IsStrictPvTerminal(Node& node, const MovesFromRoot& suffix) {
  const auto undo = RollForwardScoped(node, Span<const Move>{suffix.empty() ? nullptr : &suffix[0], suffix.size()});
  return node.GetNodeType() == NodeType::kAndNode && node.Pos().in_check() && node.Pos().is_mated();
}

/// 全手が合法な詰み手順で、終端で玉方に応手がない。
inline bool IsStrictValidPv(Node& node, const MovesFromRoot& suffix) {
  return ValidatePvSuffix(node, suffix, nullptr) && IsStrictPvTerminal(node, suffix);
}

/// 終端の全応手が、IsValidMoveInterposition で無効と判定される盤上の駒による移動合だけなら認証する。
/// 探索のresolveが移動合を除外する規則と同じ。呼出し前にValidatePvSuffix等で全手の合法性を確認する。
inline bool HasInvalidMoveInterpositionTerminal(Node& node, const MovesFromRoot& suffix) {
  const auto undo = RollForwardScoped(node, Span<const Move>{suffix.empty() ? nullptr : &suffix[0], suffix.size()});
  if (node.GetNodeType() != NodeType::kAndNode || !node.Pos().in_check()) {
    return false;
  }
  const MoveList<LEGAL_ALL> evasions{node.Pos()};
  if (evasions.size() == 0) {
    return false;
  }
  for (const Move move : evasions) {
    if (is_drop(move) || !IsInterposition(node, move) || detail::IsValidMoveInterposition(node, move)) {
      return false;
    }
  }
  return true;
}

/// 全終端合駒を合法な王手捕獲で即詰みにできる場合だけ認証する。
/// 線形PVの駒余りから途中の無駄合を推定せず、TTや証明長も更新しない。
/// 中断や履歴上の反復は未認証。すべての手・持駒・履歴を呼出し前へ戻す。
template <typename Consume>
inline bool HasImmediateCaptureMateTerminal(Node& n, const MovesFromRoot& suffix, const Consume& consume) {
  // 終端の合駒・捕獲2手分を確保し、減算のunderflowも避ける。
  if (n.GetDepth() > kMaxDepthFromRoot - 2 ||
      suffix.size() > static_cast<std::size_t>(kMaxDepthFromRoot - 2 - n.GetDepth())) {
    return false;
  }
  std::size_t applied = 0;
  const auto rollback = Defer([&] {
    while (applied > 0) {
      n.UndoMove();
      --applied;
    }
  });
  for (const Move move : suffix) {
    if (!consume() || !MoveList<LEGAL_ALL>{n.Pos()}.contains(move) ||
        (n.GetNodeType() == NodeType::kOrNode && !n.Pos().gives_check(move)) ||
        n.RepetitionStartOrInferiorAfter(move)) {
      return false;
    }
    n.DoMove(move);
    ++applied;
  }
  if (!consume() || n.GetNodeType() != NodeType::kAndNode || !n.Pos().in_check()) {
    return false;
  }
  const MoveList<LEGAL_ALL> evasions{n.Pos()};
  if (evasions.size() == 0) {
    return false;  // strict終端かどうかとは別の認証。
  }
  for (const Move evasion : evasions) {
    if (!consume() || !is_drop(evasion) || !IsInterposition(n, evasion) || n.RepetitionStartOrInferiorAfter(evasion)) {
      return false;
    }
    const auto evasion_scope = n.DoMoveScoped(evasion);
    bool completed = false;
    for (const Move capture : MoveList<LEGAL_ALL>{n.Pos()}) {
      if (!consume()) {
        return false;
      }
      if (is_drop(capture) || to_sq(capture) != to_sq(evasion) || !n.Pos().gives_check(capture) ||
          n.RepetitionStartOrInferiorAfter(capture)) {
        continue;
      }
      const auto capture_scope = n.DoMoveScoped(capture);
      if (n.Pos().is_mated()) {
        completed = true;
        break;
      }
    }
    if (!completed) {
      return false;
    }
  }
  return consume();
}

/// strictと別の終端証拠。長い利きの同駒捕獲と合法な成りだけを認証する。
// kDescendingRookは保存済み証拠の型として保持する。
enum class PvCaptureTerminalKind {
  kNone,
  kImmediate,
  kDescendingRook,
  kDescendingLongEffect,
  kActualCaptureTree,
  kReturnedCaptureTree
};
struct PvCaptureTerminalStatus {
  PvCaptureTerminalKind kind{PvCaptureTerminalKind::kNone};
  std::uint64_t states{}, evasions{};
};

namespace detail {
/// 手駒は元局面のまま、王手駒だけを王に近い空升へ移した比較用局面。
/// これは実履歴の置換ではない。下の全応手・履歴検査でのみ使う。
inline std::string DescendingLongEffectSfen(const Position& pos, Square from, Square dest, Piece checker) {
  std::ostringstream os;
  for (Rank rank = RANK_1; rank <= RANK_9; ++rank) {
    int empty = 0;
    for (File file = FILE_9; file >= FILE_1; --file) {
      const auto sq = file | rank;
      const auto piece = sq == dest ? checker : sq == from ? NO_PIECE : pos.piece_on(sq);
      if (piece == NO_PIECE) {
        ++empty;
      } else {
        if (empty) {
          os << empty;
        }
        empty = 0;
        os << piece;
      }
    }
    if (empty) {
      os << empty;
    }
    if (rank != RANK_9) {
      os << '/';
    }
  }
  const auto original = pos.sfen();
  os << original.substr(original.find(' '));
  return os.str();
}

/// 全合法応手を元の守方持駒で検査する。実枝の守方持駒はその部分集合。
/// 攻方玉なしに限定し、捕獲駒を使わない戦略と王手駒の単調接近を全辺で認証する。
/// 成りは別状態に結ぶ。香成りの金の利きから長い利きの継続を推定しない。
// p99 しきい値導入時点で超過している既存関数 (複雑度=105, nest=6)。分割は行わない。
template <typename Consume>
// NOLINTNEXTLINE(readability-function-cognitive-complexity,readability-function-size)
inline bool HasDescendingLongEffectCaptureTerminal(Node& n,
                                                   const MovesFromRoot& suffix,
                                                   const Consume& consume,
                                                   PvCaptureTerminalStatus& result) {
  if (!consume() || n.GetDepth() > kMaxDepthFromRoot - 2 ||
      suffix.size() > static_cast<std::size_t>(kMaxDepthFromRoot - 2 - n.GetDepth())) {
    return false;
  }
  std::size_t applied = 0;
  const auto rollback = Defer([&] {
    while (applied) {
      n.UndoMove();
      --applied;
    }
  });
  for (const auto move : suffix) {
    if (!consume() || !MoveList<LEGAL_ALL>{n.Pos()}.contains(move) ||
        (n.GetNodeType() == NodeType::kOrNode && !n.Pos().gives_check(move)) ||
        n.RepetitionStartOrInferiorAfter(move)) {
      return false;
    }
    n.DoMove(move);
    ++applied;
  }
  if (!consume() || n.GetNodeType() != NodeType::kAndNode || !n.Pos().in_check() ||
      n.Pos().king_square(n.OrColor()) != SQ_NB || n.Pos().checkers().pop_count() != 1 ||
      ::Search::Limits.enteringKingRule != EKR_NONE) {
    return false;
  }
  const auto checker = n.Pos().checkers().pop();
  const auto piece = n.Pos().piece_on(checker);
  const auto type = type_of(piece);
  const auto king = n.AndKingSquare();
  if (king == SQ_NB || (type != ROOK && type != DRAGON && type != BISHOP && type != HORSE && type != LANCE)) {
    return false;
  }
  const int df = static_cast<int>(file_of(checker)) - static_cast<int>(file_of(king));
  const int dr = static_cast<int>(rank_of(checker)) - static_cast<int>(rank_of(king));
  const int af = std::abs(df), ar = std::abs(dr);
  const bool straight = df == 0 || dr == 0;
  const bool diagonal = af == ar;
  if (((type == ROOK || type == DRAGON) && !straight) || ((type == BISHOP || type == HORSE) && !diagonal) ||
      (type == LANCE && df != 0)) {
    return false;
  }
  const int distance = std::max(af, ar);
  if (distance < 2 || distance > 8 || n.GetDepth() > kMaxDepthFromRoot - 2 * (distance - 1)) {
    return false;
  }
  const int step = (static_cast<int>(checker) - static_cast<int>(king)) / distance;
  const auto absent_from_history = [&](Key key, bool current_allowed) {
    auto* state = n.Pos().state();
    if (current_allowed) {
      state = state->previous;
    }
    for (; state; state = state->previous) {
      if (!consume() || state->board_key() == key) {
        return false;
      }
    }
    return consume();
  };
  const bool promotable = type == ROOK || type == BISHOP || type == LANCE;
  const std::array<Piece, 2> pieces{piece, static_cast<Piece>(piece | PIECE_PROMOTE)};
  std::array<std::array<bool, SQ_NB>, 2> certified{};
  std::array<std::array<Key, SQ_NB>, 2> keys{};
  PvCaptureTerminalStatus complete;
  std::atomic_uint64_t scratch_nodes{0};
  for (int delta = 1; delta <= distance; ++delta) {
    const auto current = static_cast<Square>(static_cast<int>(king) + step * delta);
    if (!consume() || (current != checker && n.Pos().piece_on(current) != NO_PIECE)) {
      return false;
    }
    for (unsigned variant = 0; variant < (promotable ? 2U : 1U); ++variant) {
      if (!consume()) {
        return false;
      }
      Position pos;
      StateInfo state;
      pos.set(DescendingLongEffectSfen(n.Pos(), checker, current, pieces[variant]), &state, nullptr);
      pos.set_nodes(&scratch_nodes);
      if (pos.checkers().pop_count() != 1 || pos.checkers().pop() != current ||
          !absent_from_history(state.board_key(), current == checker && variant == 0)) {
        continue;
      }
      bool completed = true;
      for (const auto evasion : MoveList<LEGAL_ALL>{pos}) {
        if (!consume()) {
          return false;
        }
        if (!is_drop(evasion) || !(between_bb(king, current) & to_sq(evasion))) {
          completed = false;
          break;
        }
        StateInfo drop_state;
        pos.do_move(evasion, drop_state);
        const auto undo_drop = Defer([&] { pos.undo_move(evasion); });
        if (!absent_from_history(drop_state.board_key(), false)) {
          completed = false;
          break;
        }
        const auto dest = to_sq(evasion);
        bool captured = false;
        for (const bool promote : {false, true}) {
          const unsigned next = variant || promote ? 1U : 0U;
          if (!consume()) {
            return false;
          }
          if ((promote && (!promotable || variant != 0)) || !certified[next][dest] ||
              !IsLegalVirtualCheckerVariant(pos, current, dest, promote)) {
            continue;
          }
          const auto capture = MakeVirtualCheckerMove(pos, current, dest, promote);
          StateInfo capture_state;
          pos.do_move(capture, capture_state);
          const auto undo_capture = Defer([&] { pos.undo_move(capture); });
          // 捕獲駒を使わない比較戦略。成りの有無を含め、認証済みの盤面に一致させる。
          if (consume() && capture_state.board_key() == keys[next][dest]) {
            captured = true;
            break;
          }
        }
        if (!captured) {
          completed = false;
          break;
        }
        ++complete.evasions;
      }
      if (completed) {
        certified[variant][current] = true;
        keys[variant][current] = state.board_key();
        ++complete.states;
      }
    }
  }
  if (!consume() || !certified[0][checker] || MoveList<LEGAL_ALL>{n.Pos()}.size() == 0) {
    return false;
  }
  complete.kind = PvCaptureTerminalKind::kDescendingLongEffect;
  result = complete;
  return true;
}
}  // namespace detail

/// 既存の即取り詰み、全比較局面を認証した有限再合駒、または明示された返却比較を許可する。
/// 返却比較は版1の表示用であり、既定では無効。一度の停止はsticky。
/// 探索・TT更新・参照手数・参照合駒による判定は行わない。
template <typename Consume>
inline bool HasCertifiedCaptureMateTerminal(Node& n,
                                            const MovesFromRoot& suffix,
                                            const Consume& consume,
                                            PvCaptureTerminalStatus* output = nullptr,
                                            bool allow_returned_capture = false) {
  if (output) {
    *output = {};
  }
  bool stopped = false;
  std::uint64_t calls = 0;
  const auto step = [&] {
    stopped = stopped || calls++ >= 50000 || !IsCallableSet(consume) || !consume();
    return !stopped;
  };
  PvCaptureTerminalStatus completed;
  if (HasImmediateCaptureMateTerminal(n, suffix, step)) {
    completed.kind = PvCaptureTerminalKind::kImmediate;
  } else if (stopped || !detail::HasDescendingLongEffectCaptureTerminal(n, suffix, step, completed)) {
    detail::ReturnedCaptureTerminalStats returned;
    if (stopped || !allow_returned_capture ||
        !ReadReturnedMate<ReturnedMateRead::kCaptureTreeTerminal>(n, suffix, step, returned)) {
      return false;
    }
    completed.kind = PvCaptureTerminalKind::kReturnedCaptureTree;
    completed.states = returned.states;
    completed.evasions = returned.evasions;
  }
  if (!step()) {
    return false;
  }
  if (output) {
    *output = completed;
  }
  return true;
}

/// 盤上で玉と飛び駒の間の升は最多7つ。同じ飛び駒が取り返す合の続きは7段で尽きる。
inline constexpr int kMaxCaptureTreePairs = 7;

/// 診断専用。実履歴を保持し、全応手に対して合駒の捕獲だけで詰む有限木を検査する。
template <typename Consume>
inline bool HasActualCaptureTreeTerminal(Node& n,
                                         const MovesFromRoot& suffix,
                                         const Consume& consume,
                                         PvCaptureTerminalStatus* output = nullptr,
                                         int max_pairs = kMaxCaptureTreePairs) {
  if (output) {
    *output = {};
  }
  constexpr std::uint64_t kMaxWork = 50000;
  bool stopped = false;
  std::uint64_t work = 0;
  const auto step = [&] {
    stopped = stopped || work++ >= kMaxWork || !IsCallableSet(consume) || !consume();
    return !stopped;
  };
  if (n.GetDepth() > kMaxDepthFromRoot - 2 * max_pairs ||
      suffix.size() > static_cast<std::size_t>(kMaxDepthFromRoot - 2 * max_pairs - n.GetDepth())) {
    return false;
  }
  std::size_t applied = 0;
  const auto rollback = Defer([&] {
    while (applied) {
      n.UndoMove();
      --applied;
    }
  });
  for (const auto move : suffix) {
    if (!step() || !MoveList<LEGAL_ALL>{n.Pos()}.contains(move) ||
        (n.GetNodeType() == NodeType::kOrNode && !n.Pos().gives_check(move)) ||
        n.RepetitionStartOrInferiorAfter(move)) {
      return false;
    }
    n.DoMove(move);
    ++applied;
  }
  PvCaptureTerminalStatus result;
  const auto visit = [&](auto&& self, unsigned remaining) -> bool {
    if (!step() || n.GetNodeType() != NodeType::kAndNode || !n.Pos().in_check()) {
      return false;
    }
    const MoveList<LEGAL_ALL> evasions{n.Pos()};
    if (evasions.size() == 0) {
      return n.Pos().is_mated();
    }
    if (remaining == 0) {
      return false;
    }
    ++result.states;
    for (const auto evasion : evasions) {
      if (!step() || !is_drop(evasion) || !IsInterposition(n, evasion) || n.RepetitionStartOrInferiorAfter(evasion)) {
        return false;
      }
      ++result.evasions;
      const auto drop = n.DoMoveScoped(evasion);
      bool found = false;
      for (const auto capture : MoveList<LEGAL_ALL>{n.Pos()}) {
        // 合駒を取らない手は仕事量に数えない。数えると、攻方の持駒が多い局面では合駒の木と無関係な
        // 打ち手の走査で上限を使い切り、正しい遠い王手の終端を落とす。
        if (is_drop(capture) || to_sq(capture) != to_sq(evasion)) {
          continue;
        }
        if (!step()) {
          return false;
        }
        if (!n.Pos().gives_check(capture) || n.RepetitionStartOrInferiorAfter(capture)) {
          continue;
        }
        const auto take = n.DoMoveScoped(capture);
        if (self(self, remaining - 1)) {
          found = true;
          break;
        }
        if (stopped) {
          return false;
        }
      }
      if (!found) {
        return false;
      }
    }
    return true;
  };
  if (!visit(visit, max_pairs) || result.evasions == 0 || !step()) {
    return false;
  }
  result.kind = PvCaptureTerminalKind::kActualCaptureTree;
  if (output) {
    *output = result;
  }
  return true;
}

}  // namespace komori::search
#endif  // KOMORI_SEARCH_PV_RULE_VALIDATION_HPP_
