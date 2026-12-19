#ifndef KOMORI_SHOGI_TYPEDEFS_HPP_
#define KOMORI_SHOGI_TYPEDEFS_HPP_

#include <cassert>
#include <limits>
#include <string>

#include <bitboard.h>
#include <position.h>
#include <types.h>
#include <usi.h>

#include "komori/common/inline_stack.hpp"

// 文字列化とコンパイラ固有 pragma はプリプロセッサを必要とし、10 は 10 進表現の基数として用いる。
// NOLINTBEGIN(cppcoreguidelines-macro-usage,cppcoreguidelines-avoid-magic-numbers)
#if !defined(DOXYGEN_SHOULD_SKIP_THIS)
// X を文字列にする。このままでは文字列化できないので IMPL マクロを経由する。
#define KOMORI_TO_STRING(X) KOMORI_TO_STRING_IMPL(X)
#define KOMORI_TO_STRING_IMPL(X) #X

#if defined(__clang__)
#define KOMORI_UNROLL(n) _Pragma(KOMORI_TO_STRING(unroll n))
#elif defined(__GNUC__)
#define KOMORI_UNROLL(n) _Pragma(KOMORI_TO_STRING(GCC unroll n))
#else
#define KOMORI_UNROLL(n)
#endif

#define KOMORI_HAND_LOOP_UNROLL KOMORI_UNROLL(7)
#endif  // !defined(DOXYGEN_SHOULD_SKIP_THIS)

namespace komori {

/// 1局面の最大王手/王手回避の着手数
inline constexpr std::uint32_t kMaxMovesPerNode = 110;
/// 詰将棋の最大手数。既知の長手数詰より十分大きな値を設定する
inline constexpr Depth kMaxDepthFromRoot = 4000;
/// どの深さの node でも `repetition_start < depth` を満たすので root まで伝わる。root では不詰でなく timeout にする。
inline constexpr Depth kRepetitionStartDepthLimit = -1;
inline constexpr Hand kInvalidHand = Hand{HAND_BORROW_MASK};
inline constexpr Key kInvalidKey = Key{0x3343343343343340ULL};
inline constexpr Key kLow32Mask = Key{0xffff'ffffULL};

enum class NodeType : bool {
  kAndNode,  ///< 玉方
  kOrNode,   ///< 攻方
};

constexpr NodeType operator~(NodeType node_type) noexcept {
  return node_type == NodeType::kOrNode ? NodeType::kAndNode : NodeType::kOrNode;
}

enum class NodeState : std::uint8_t {
  kUnknown,
  kProven,
  kDisproven,   ///< 千日手ではない不詰
  kRepetition,  ///< 千日手による不詰
};

enum class VisitState : bool {
  kFirstVisit,
  kRevisited,
};

/// `pn` / `dn` を格納する型。16 bit だと 11 手詰（294217 番）等で `dn` がオーバーフローするため 32 bit を使う。
using PnDn = std::uint32_t;
/// pn/dn の最大値。オーバーフローを避けるために、max() より少し小さな値を設定する。
inline constexpr PnDn kInfinitePnDn = std::numeric_limits<PnDn>::max() - 2 * kMaxMovesPerNode;
/// しきい値の +1 や丸めに使う pn/dn の刻み（旧来の 1）。初期値はこれより細かい差も持てる。
inline constexpr PnDn kPnDnStep = 4;
/// pn/dn 値の単位。df-pn+ では「評価値0.5」のような小数を扱いたいので刻みの2倍にする。
inline constexpr PnDn kPnDnUnit = 2 * kPnDnStep;
constexpr PnDn ClampPnDn(PnDn val, PnDn min = 0, PnDn max = kInfinitePnDn) {
  return std::clamp(val, min, max);
}

constexpr PnDn Phi(PnDn pn, PnDn dn, NodeType node_type) noexcept {
  return node_type == NodeType::kOrNode ? pn : dn;
}

constexpr PnDn Delta(PnDn pn, PnDn dn, NodeType node_type) noexcept {
  return node_type == NodeType::kOrNode ? dn : pn;
}

/// 持駒の枚数。38枚以下なので uint8_t で十分。
using PieceCount = std::uint_fast8_t;
using PieceCount8 = std::uint8_t;

// 持駒の最大枚数。玉を除く全駒（歩18、香桂銀金各4、角飛各2）が持駒になった場合の38枚。
constexpr inline PieceCount kMaxHandCount = 38;

using MovesFromRoot = InlineStack<Move, kMaxDepthFromRoot>;
using MovesFromRootView = InlineStackView<Move, kMaxDepthFromRoot>;

enum class LookupMode : bool {
  kRelaxed,   ///< ゆるい look up（高速）。本探索では基本的にこちらを用いる
  kExactLen,  ///< 要求手数まで厳密に読む look up（低速）。余詰探索で用いる
};

template <LookupMode S>
struct LookupModeTag {};

using RelaxedTag = LookupModeTag<LookupMode::kRelaxed>;
using ExactLenTag = LookupModeTag<LookupMode::kExactLen>;

/// 評価値の計算方法。
enum class ScoreCalculationMethod : std::uint8_t {
  kNone,     ///< 詰み／不詰が確定するまで評価値を表示しない
  kDn,       ///< dnをそのまま評価値として出す
  kMinusPn,  ///< -pnをそのまま評価値として出す
  kPonanza,  ///< ポナンザ定数を用いた勝率 <-> 評価値変換
};

/// OR局面 `n` で指し手生成せずに詰みの可能性を簡易判定する。
/// `false` なら確実に不詰だが、`true` でも合法手がなく詰まない場合がある。
inline bool DoesHaveMatePossibility(const Position& n) {
  const auto us = n.side_to_move();
  const auto them = ~us;
  const auto hand = n.hand_of(us);
  const auto king_sq = n.king_square(them);
  const auto droppable_bb = ~n.pieces();

  if (n.pieces(us).pop_count() == 0) {
    // 無仕掛け玉で、長い利きを持つ駒がない場合は絶対に詰まない
    constexpr Hand kLongEffectMask = static_cast<Hand>(PIECE_BIT_MASK2[ROOK] | PIECE_BIT_MASK2[BISHOP] |
                                                       PIECE_BIT_MASK2[LANCE] | PIECE_BIT_MASK2[KNIGHT]);
    if ((hand & kLongEffectMask) == 0) {
      return false;
    }
  }

  if (n.pieces(us, ROOK_DRAGON) || n.pieces(us, BISHOP)) {
    // 盤面に飛車または角がある場合は early return
    return true;
  }

  KOMORI_HAND_LOOP_UNROLL for (PieceType pr = PIECE_HAND_ZERO; pr < PIECE_HAND_NB; ++pr) {
    if (hand_exists(hand, pr)) {
      if (pr == PAWN && (n.pieces(us, PAWN) & file_bb(file_of(king_sq)))) {
        continue;
      }

      if (n.check_squares(pr) & droppable_bb) {
        return true;
      }
    }
  }

  const auto x = ((n.pieces(PAWN) & check_candidate_bb(us, PAWN, king_sq)) |
                  (n.pieces(LANCE) & check_candidate_bb(us, LANCE, king_sq)) |
                  (n.pieces(KNIGHT) & check_candidate_bb(us, KNIGHT, king_sq)) |
                  (n.pieces(SILVER) & check_candidate_bb(us, SILVER, king_sq)) |
                  (n.pieces(GOLDS) & check_candidate_bb(us, GOLD, king_sq)) |
                  (n.pieces(BISHOP) & check_candidate_bb(us, BISHOP, king_sq)) |
                  (n.pieces(HORSE) & check_candidate_bb(us, ROOK, king_sq))) &
                 n.pieces(us);
  const auto y = n.blockers_for_king(them) & n.pieces(us);

  return x.pop_count() > 0 || y.pop_count() > 0;
}
}  // namespace komori
// NOLINTEND(cppcoreguidelines-macro-usage,cppcoreguidelines-avoid-magic-numbers)

#endif  // KOMORI_SHOGI_TYPEDEFS_HPP_
