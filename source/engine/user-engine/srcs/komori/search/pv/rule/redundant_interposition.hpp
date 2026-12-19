#ifndef KOMORI_SEARCH_PV_RULE_REDUNDANT_INTERPOSITION_HPP_
#define KOMORI_SEARCH_PV_RULE_REDUNDANT_INTERPOSITION_HPP_

#include <algorithm>
#include <cstdint>
#include <optional>

#include "komori/search/pv/rule/returned_mate.hpp"
#include "komori/shogi/mate_len.hpp"
#include "komori/shogi/move_picker.hpp"
#include "komori/shogi/moves.hpp"
#include "komori/shogi/node.hpp"
#include "komori/shogi/typedefs.hpp"

namespace komori::search {
// 無駄合の除外条件が許す長さ余裕。固定捕獲後の上界が valid_len + この値以下なら除外する。
constexpr int kRedundantInterpositionLengthSlack = 3;
}  // namespace komori::search

namespace komori::search::detail {

// 現在の総読取枠の残り4分の1で、一局面が読取を独占することを抑える。
inline constexpr bool FixedCaptureReadLimitHit(bool enabled,
                                               std::uint64_t total_reads,
                                               std::uint64_t total_limit,
                                               std::uint64_t local_reads) {
  return enabled && total_reads >= total_limit - total_limit / 4 && local_reads >= 1024;
}

// 固定捕獲の読取課金。共有枠は防御・捕獲・局面の読取単位で課金し、局面内のTT entry走査は局所カウンタだけで数える。
// entry単位で共有枠を課金すると、局面あたり数十倍を消費してwitness構築前に共有枠が尽きる。
class FixedCaptureReadMeter {
 public:
  FixedCaptureReadMeter(const bool& limit_local, std::uint64_t& shared_reads, const std::uint64_t& shared_limit)
      : limit_local_{limit_local}, shared_reads_{shared_reads}, shared_limit_{shared_limit} {}

  bool ConsumeRead(bool should_stop) {
    if (Stopped(should_stop)) {
      return false;
    }
    ++local_reads_;
    ++shared_reads_;
    return true;
  }

  bool ConsumeEntry(bool should_stop) {
    if (Stopped(should_stop)) {
      return false;
    }
    ++local_reads_;
    return true;
  }

  std::uint64_t LocalReads() const { return local_reads_; }

 private:
  bool Stopped(bool should_stop) const {
    return should_stop || FixedCaptureReadLimitHit(limit_local_, shared_reads_, shared_limit_, local_reads_) ||
           shared_reads_ >= shared_limit_;
  }

  const bool& limit_local_;
  std::uint64_t& shared_reads_;
  const std::uint64_t& shared_limit_;
  std::uint64_t local_reads_{0};
};

// 分類は手の合法性と升だけに依存し、TT値や省略可否とは分ける。
inline bool IsGroupedInvalidDrop(const Node& n, Move move, Square invalid_square) {
  return is_drop(move) && to_sq(move) == invalid_square && IsInterposition(n, move) &&
         n.Pos().template pseudo_legal_s<true>(move) && n.Pos().legal(move);
}

struct FixedInterpositionCapture {
  Move capture;
  MateLen branch_upper;
};

// 長さ比較だけを即捕獲へ固定する。通常のOR指手選択は変更しない。
template <typename Read, typename Consume>
std::optional<FixedInterpositionCapture> ReadReturnedMateAs(ReturnedMateKind<ReturnedMateRead::kFixedCapture>,
                                                            Node& n,
                                                            Move defense,
                                                            std::optional<Move> required_capture,
                                                            Read&& read,
                                                            Consume&& consume) {
  if (!consume() || n.GetNodeType() != NodeType::kAndNode || n.GetDepth() >= kMaxDepthFromRoot - 2 ||
      !n.Pos().template pseudo_legal_s<true>(defense) || !n.Pos().legal(defense) ||
      n.RepetitionStartOrInferiorAfter(defense)) {
    return std::nullopt;
  }
  const auto defense_scope = n.DoMoveScoped(defense);
  std::optional<FixedInterpositionCapture> best;
  for (const auto capture : MoveList<LEGAL_ALL>{n.Pos()}) {
    if (is_drop(capture.move) || to_sq(capture.move) != to_sq(defense) ||
        (required_capture && capture.move != *required_capture) || !n.Pos().gives_check(capture.move) ||
        n.RepetitionStartOrInferiorAfter(capture.move)) {
      continue;
    }
    if (!consume()) {
      return std::nullopt;
    }
    const auto capture_scope = n.DoMoveScoped(capture.move);
    const auto bound = MoveList<LEGAL_ALL>{n.Pos()}.size() == 0 ? std::optional{MateLen::Zero()} : read(n);
    if (bound && *bound < MateLen::MaxLen() && (!best || *bound + 2 < best->branch_upper)) {
      best = FixedInterpositionCapture{capture.move, *bound + 2};
    }
  }
  return consume() ? best : std::nullopt;
}

inline int SquareDistance(Square lhs, Square rhs) {
  const int file_dist = std::abs(static_cast<int>(file_of(lhs)) - static_cast<int>(file_of(rhs)));
  const int rank_dist = std::abs(static_cast<int>(rank_of(lhs)) - static_cast<int>(rank_of(rhs)));
  return std::max(file_dist, rank_dist);
}

inline std::optional<int> InterpositionDistanceFromKing(const Node& n, Move move) {
  const auto checker_sq = TryGetCheckerSquare(n);
  if (!checker_sq || !IsInterposition(n, move)) {
    return std::nullopt;
  }
  return SquareDistance(n.AndKingSquare(), to_sq(move));
}

inline bool HasUnpinnedDefenderEffectTo(const Node& n, Square dest, Square from = SQ_NB) {
  Bitboard occupied = n.Pos().pieces();
  Bitboard pinned = n.Pos().pinned_pieces(n.Us());
  if (from != SQ_NB) {
    occupied = (occupied ^ Bitboard(from)) | Bitboard(dest);
    pinned = n.Pos().pinned_pieces(n.Us(), from, dest);
  }

  Bitboard attackers = n.Pos().attackers_to(n.Us(), dest, occupied) & ~pinned;
  if (from != SQ_NB) {
    attackers &= ~Bitboard(from);
  }
  return attackers.pop_count() > 0;
}

inline bool HasOrBishopEffectTo(const Node& n, Square dest) {
  Bitboard attackers = n.Pos().attackers_to(n.OrColor(), dest);
  attackers &= n.Pos().pieces(n.OrColor(), BISHOP_HORSE);
  return attackers.pop_count() > 0;
}

inline bool MayNeedCrossPointCheck(const Node& n, Square dest) {
  const auto checker_sq = TryGetCheckerSquare(n);
  if (!checker_sq) {
    return false;
  }

  const PieceType checker_type = type_of(n.Pos().piece_on(*checker_sq));
  // 香は捕獲時の成りで長い利きが失われる。距離2の幾何だけから同じ継続を推定しない。
  // 成・不成と捕獲駒返却を既存の仮想捕獲比較で検査し、不明なら応手を保持する。
  if (checker_type == LANCE) {
    return true;
  }
  return HasOrBishopEffectTo(n, dest) && checker_type == ROOK && !canPromote(n.OrColor(), *checker_sq, dest);
}

/// 打合を無効合と判定する方法。
enum class DropInvalidity : std::uint8_t {
  kNever,           ///< 合駒でないので無効合にならない
  kStatic,          ///< 形だけで無効合とする
  kVirtualCapture,  ///< 取って取り駒を返した局面の詰み手数(仮想捕獲)と比べる
};

/// 玉から距離 `distance` の打合の無効合の判定方法。静的な無効合の条件はここだけに書く。証明書は記録した升の性質で呼ぶ。
/// 玉の隣と玉方の利きがある升の打合は、取り返しで詰み方が変わりうるので仮想捕獲で比べる。
/// 利きのない距離2以上の打合は、cross-point候補を除き形だけで無効合とする。
constexpr DropInvalidity ClassifyDropInvalidity(int distance, bool defender_effect, bool cross_point) {
  if (distance == 1 || defender_effect || (distance == 2 && cross_point)) {
    return DropInvalidity::kVirtualCapture;
  }
  return DropInvalidity::kStatic;
}

inline DropInvalidity ClassifyDropInvalidity(const Node& n, Move drop) {
  const auto distance = InterpositionDistanceFromKing(n, drop);
  if (!distance) {
    return DropInvalidity::kNever;
  }
  const Square dest = to_sq(drop);
  return ClassifyDropInvalidity(*distance, HasUnpinnedDefenderEffectTo(n, dest), MayNeedCrossPointCheck(n, dest));
}

inline Move MakeVirtualCheckerMove(const Position& pos, Square checker, Square dest, bool promote) {
  const Piece checker_piece = pos.piece_on(checker);
  return promote ? make_move_promote(checker, dest, checker_piece) : make_move(checker, dest, checker_piece);
}

inline bool IsLegalVirtualCheckerVariant(const Position& pos, Square checker, Square dest, bool promote) {
  const Piece checker_piece = pos.piece_on(checker);
  if (checker_piece == NO_PIECE || color_of(checker_piece) != pos.side_to_move()) {
    return false;
  }

  const Color checker_color = color_of(checker_piece);
  const PieceType checker_type = type_of(checker_piece);
  if (promote) {
    if (!canPromote(checker_color, checker, dest)) {
      return false;
    }
  } else {
    const Rank relative_dest_rank = relative_rank(checker_color, rank_of(dest));
    if (((checker_type == PAWN || checker_type == LANCE) && relative_dest_rank == RANK_1) ||
        (checker_type == KNIGHT && relative_dest_rank <= RANK_2)) {
      return false;
    }
  }

  const Move move = MakeVirtualCheckerMove(pos, checker, dest, promote);
  return pos.template pseudo_legal_s<true>(move) && pos.legal(move) && pos.gives_check(move);
}

inline bool HasVirtualKingEscape(const Node& n, Square from) {
  const Bitboard occupied = n.Pos().pieces() ^ Bitboard(from) ^ Bitboard(n.AndKingSquare());
  const Bitboard own_pieces = n.Pos().pieces(n.Us()) ^ Bitboard(from);
  Bitboard king_moves = kingEffect(n.AndKingSquare()) & ~own_pieces;
  while (king_moves) {
    const Square to = king_moves.pop();
    Bitboard occupied_after = occupied;
    const Piece to_piece = n.Pos().piece_on(to);
    if (to_piece != NO_PIECE && color_of(to_piece) != n.Us()) {
      occupied_after ^= Bitboard(to);
    }

    if (n.Pos().attackers_to(n.OrColor(), to, occupied_after).pop_count() == 0) {
      return true;
    }
  }
  return false;
}

/// `len` 手以内の詰みがあるかを、TTを使わず全応手で調べる。`budget` 局面を超えたら std::nullopt。
/// TTを引く有限探索は既存の長い証明を返すので、「`len` 手以内に詰みが無い」はこの探索でしか確かめられない。
/// `skip_blocks` なら玉方の合駒を全て省く。合駒の有無で手数が変わる局面の手数の下界を得る。
inline std::optional<bool> ReadReturnedMateAs(ReturnedMateKind<ReturnedMateRead::kWithin>,
                                              Node& n,
                                              int len,
                                              std::uint64_t& budget,
                                              bool skip_blocks = false) {
  if (budget == 0) {
    return std::nullopt;
  }
  --budget;
  const MovePicker moves{n};
  if (n.GetNodeType() == NodeType::kOrNode) {
    if (len < 1) {
      return false;
    }
    for (const auto& move : moves) {
      if (n.RepetitionStartOrInferiorAfter(move.move)) {
        continue;
      }
      const auto scope = n.DoMoveScoped(move.move);
      const auto mate = ReadReturnedMate<ReturnedMateRead::kWithin>(n, len - 1, budget, skip_blocks);
      if (!mate || *mate) {
        return mate;
      }
    }
    return false;
  }
  const auto skipped = [&](Move move) { return skip_blocks && IsInterposition(n, move); };
  if (std::all_of(moves.begin(), moves.end(), [&](const auto& move) { return skipped(move.move); })) {
    return true;
  }
  if (len < 2) {
    return false;
  }
  for (const auto& move : moves) {
    if (skipped(move.move)) {
      continue;
    }
    if (n.RepetitionStartOrInferiorAfter(move.move)) {
      return false;
    }
    const auto scope = n.DoMoveScoped(move.move);
    const auto mate = ReadReturnedMate<ReturnedMateRead::kWithin>(n, len - 1, budget, skip_blocks);
    if (!mate || !*mate) {
      return mate;
    }
  }
  return true;
}

inline bool IsValidMoveInterposition(const Node& n, Move move) {
  if (const auto distance = InterpositionDistanceFromKing(n, move); distance && *distance > 1) {
    if (HasVirtualKingEscape(n, from_sq(move))) {
      return true;
    }
  }

  if (n.Pos().is_discovery_check_on_king(n.OrColor(), move)) {
    return true;
  }
  return HasUnpinnedDefenderEffectTo(n, to_sq(move), from_sq(move));
}

}  // namespace komori::search::detail

#endif  // KOMORI_SEARCH_PV_RULE_REDUNDANT_INTERPOSITION_HPP_
