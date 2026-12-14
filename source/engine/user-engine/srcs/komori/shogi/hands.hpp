#ifndef KOMORI_SHOGI_HANDS_HPP_
#define KOMORI_SHOGI_HANDS_HPP_

#include <algorithm>
#include <optional>

#include "komori/shogi/typedefs.hpp"

namespace komori {

/// `pos` で王手を掛けている駒が 1 枚だけならその升を返し、両王手等なら `std::nullopt` を返す。
inline std::optional<Square> TryGetCheckerSquare(const Position& pos) {
  Bitboard checkers = pos.checkers();
  if (checkers.pop_count() == 1) {
    return {checkers.pop()};
  }
  return std::nullopt;
}
/// `hand` から駒種 `pr` をすべて取り除く。
inline void RemoveAll(Hand& hand, PieceType pr) {
  // pr は持駒の駒種であり、探索ホットパスに境界検査を追加しない。
  hand = static_cast<Hand>(hand & ~PIECE_BIT_MASK2[pr]);  // NOLINT(cppcoreguidelines-pro-bounds-constant-array-index)
}

inline Hand Merge(Hand h1, Hand h2) {
  return static_cast<Hand>(h1 + h2);
}

inline PieceCount Count(Hand hand) {
  PieceCount count = 0;
  KOMORI_HAND_LOOP_UNROLL for (PieceType pr = PIECE_HAND_ZERO; pr < PIECE_HAND_NB; ++pr) {
    count += hand_count(hand, pr);
  }

  return count;
}

inline PieceCount ExtraHandCount(Hand hand, Hand proof_hand) {
  PieceCount count = 0;
  KOMORI_HAND_LOOP_UNROLL for (PieceType pr = PIECE_HAND_ZERO; pr < PIECE_HAND_NB; ++pr) {
    const auto hand_pr_count = hand_count(hand, pr);
    const auto proof_pr_count = hand_count(proof_hand, pr);
    if (hand_pr_count > proof_pr_count) {
      count += hand_pr_count - proof_pr_count;
    }
  }
  return count;
}

inline Hand AfterHand(const Position& n, Move move, Hand before_hand) {
  if (is_drop(move)) {
    const auto pr = move_dropped_piece(move);
    if (hand_exists(before_hand, pr)) {
      sub_hand(before_hand, move_dropped_piece(move));
    }
  } else {
    if (const auto to_pc = n.piece_on(to_sq(move)); to_pc != NO_PIECE) {
      const auto pr = raw_type_of(to_pc);
      add_hand(before_hand, pr);
      if (before_hand & HAND_BORROW_MASK) {
        sub_hand(before_hand, pr);
      }
    }
  }
  return before_hand;
}

inline Hand BeforeHand(Move move, PieceType captured_piece, Hand after_hand) {
  if (is_drop(move)) {
    const auto pr = move_dropped_piece(move);
    add_hand(after_hand, pr);
    if (after_hand & HAND_BORROW_MASK) {
      sub_hand(after_hand, pr);
    }
  } else if (captured_piece != NO_PIECE_TYPE && hand_exists(after_hand, captured_piece)) {
    sub_hand(after_hand, captured_piece);
  }
  return after_hand;
}

inline Hand BeforeHand(const Position& n, Move move, Hand after_hand) {
  return BeforeHand(move, raw_type_of(n.piece_on(to_sq(move))), after_hand);
}

/**
 * 局面 `n` の子局面がすべて反証駒 `disproof_hand` で不詰のとき、`n` の反証駒を計算する。
 *
 * OR局面のときに限り呼び出せる。
 * `disproof_hand` に `n` で持っていない駒が含まれている場合、その駒を打つ手を初手とした詰みがあるかもしれない
 * （`n` に含まれないため、前提となる子局面の探索には含まれない）。
 * そのため、現局面で持っていない駒種で王手できるものは反証駒から除く必要がある。
 *
 * ### 例
 *
 * ```
 * 後手の持駒：飛二 角二 金四 銀四 桂三 香三 歩十六
 *   ９ ８ ７ ６ ５ ４ ３ ２ １
 * +---------------------------+
 * | ・ ・ ・ ・ ・ ・ ・ ・v玉|一
 * | ・ ・ ・ ・ ・ ・ ・ ・ ・|二
 * | ・ ・ ・ ・ ・ ・ ・ ・ 歩|三
 * | ・ ・ ・ ・ ・ ・ ・ ・ ・|四
 * | ・ ・ ・ ・ ・ ・ ・ ・ ・|五
 * | ・ ・ ・ ・ ・ ・ ・ ・ ・|六
 * | ・ ・ ・ ・ ・ ・ ・ ・ ・|七
 * | ・ ・ ・ ・ ・ ・ ・ ・ ・|八
 * | ・ ・ ・ ・ ・ ・ ・ ・ ・|九
 * +---------------------------+
 * 先手の持駒：桂 香 歩
 * ```
 *
 * ↑子局面はすべて金を持っていても詰まないが、現局面で金を持っているなら詰む
 */
inline Hand RemoveIfHandGivesOtherChecks(const Position& n, Hand disproof_hand) {
  const Color us = n.side_to_move();
  const Color them = ~n.side_to_move();
  const Hand hand = n.hand_of(us);
  const Square king_sq = n.king_square(them);
  const auto droppable_bb = ~n.pieces();

  for (PieceType pr = PIECE_HAND_ZERO; pr < PIECE_HAND_NB; ++pr) {
    if (!hand_exists(hand, pr) && hand_exists(disproof_hand, pr)) {
      // 二歩の場合は反証駒を消す必要はない（打てないので）
      if (pr == PAWN && (n.pieces(us, PAWN) & file_bb(file_of(king_sq)))) {
        continue;
      }

      if (n.check_squares(pr) & droppable_bb) {
        // pr を持っていたら王手ができる -> pr は反証駒から除かれるべき
        RemoveAll(disproof_hand, pr);
      }
    }
  }
  return disproof_hand;
}

/**
 * 局面 `n` の子局面がすべて証明駒 `proof_hand` で詰みのとき、`n` の証明駒を計算する。
 *
 * AND局面のときに限り呼び出せる。
 * `proof_hand` に `n` で玉方が持っていない駒が含まれている場合、その駒を打って合駒をすれば詰みを防げたかもしれない
 * （`n` に含まれないため、前提となる子局面の探索には含まれない）。
 * そのため、現局面で玉方が持っていない駒種で合駒できるものは証明駒に加える（攻方が持っていないと合駒が起きない情報）必要がある。
 *
 * ### 例
 *
 * ```
 * 後手の持駒：香
 *   ９ ８ ７ ６ ５ ４ ３ ２ １
 * +---------------------------+
 * | ・ ・ ・ ・ ・ ・ ・ ・ ・|一
 * | ・ ・ ・ ・ ・ ・ ・ ・ ・|二
 * | ・ ・ ・ ・ ・ ・ ・ ・ ・|三
 * | ・ ・ ・ ・ ・ ・ ・v香 ・|四
 * |v金v銀v角v桂 ・ ・ ・v歩v玉|五
 * |v角v飛v飛v桂 ・ ・ ・v香 ・|六
 * |v桂v桂v金 ・ ・ ・ ・ ・ ・|七
 * |v銀v銀v銀 ・ ・ ・ ・ と ・|八
 * |v金v金 ・ ・ ・ ・ ・ ・ 香|九
 * +---------------------------+
 * 先手の持駒：歩十六
 * ```
 *
 * ↑後手の合駒が悪いので詰んでしまう。つまり、「先手が歩を独占している」という情報も証明駒に含める必要がある。
 */
inline Hand AddIfHandGivesOtherEvasions(const Position& n, Hand proof_hand) {
  const auto us = n.side_to_move();
  const auto them = ~us;
  const Hand us_hand = n.hand_of(us);
  const Hand them_hand = n.hand_of(them);
  const auto king_sq = n.king_square(n.side_to_move());
  const auto checker_sq_opt = TryGetCheckerSquare(n);
  if (!checker_sq_opt) {
    return proof_hand;
  }
  const auto checker_sq = *checker_sq_opt;
  const auto interposition_squares = between_bb(king_sq, checker_sq);
  if (!interposition_squares) {
    return proof_hand;
  }

  const auto first_rank = rank_bb(relative_rank(us, RANK_1));

  // 駒を持っていれば合駒で詰みを防げたかもしれない（合法手が増えるから）
  for (PieceType pr = PIECE_HAND_ZERO; pr < PIECE_HAND_NB; ++pr) {
    auto legal_drop_squares = interposition_squares;
    if (pr == PAWN) {
      const auto drop_mask =
          (us == BLACK) ? pawn_drop_mask<BLACK>(n.pieces<BLACK>(PAWN)) : pawn_drop_mask<WHITE>(n.pieces<WHITE>(PAWN));
      legal_drop_squares &= drop_mask;
    } else if (pr == LANCE) {
      legal_drop_squares &= ~first_rank;
    } else if (pr == KNIGHT) {
      const auto dead_ranks = first_rank | rank_bb(relative_rank(us, RANK_2));
      legal_drop_squares &= ~dead_ranks;
    }
    if (!legal_drop_squares) {
      continue;
    }

    if (!hand_exists(us_hand, pr)) {
      // pr を持っていれば詰みを防げた（かもしれない）
      RemoveAll(proof_hand, pr);
      proof_hand = Merge(proof_hand, static_cast<Hand>(hand_exists(them_hand, pr)));
    }
  }

  return proof_hand;
}

}  // namespace komori

#endif  // KOMORI_SHOGI_HANDS_HPP_
