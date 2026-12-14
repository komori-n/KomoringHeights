#ifndef KOMORI_SHOGI_PATH_KEYS_HPP_
#define KOMORI_SHOGI_PATH_KEYS_HPP_

#include "komori/shogi/typedefs.hpp"

namespace komori {
// 起動時に乱数表を初期化し、探索中は固定 seed の表を直接参照する。
// NOLINTBEGIN(cppcoreguidelines-avoid-c-arrays,cppcoreguidelines-pro-bounds-constant-array-index,cppcoreguidelines-avoid-magic-numbers,cppcoreguidelines-avoid-non-const-global-variables)
namespace detail {
inline HASH_KEY g_move_from[SQ_NB_PLUS1][kMaxDepthFromRoot];
inline HASH_KEY g_move_to[SQ_NB_PLUS1][kMaxDepthFromRoot];
inline HASH_KEY g_promote[kMaxDepthFromRoot];
inline HASH_KEY g_dropped_pr[PIECE_HAND_NB][kMaxDepthFromRoot];
}  // namespace detail

/// 経路ハッシュの乱数表を初期化する。探索開始前に 1 回だけ呼ぶ（呼び出し制御は呼び出し側）。
inline void PathKeyInit() {
  using detail::g_dropped_pr;
  using detail::g_move_from;
  using detail::g_move_to;
  using detail::g_promote;

  PRNG rng(334334);

  for (const auto sq : SQ) {
    for (std::uint32_t depth = 0; depth < kMaxDepthFromRoot; ++depth) {
      SET_HASH(g_move_from[sq][depth], rng.rand<Key>(), rng.rand<Key>(), rng.rand<Key>(), rng.rand<Key>());
      SET_HASH(g_move_to[sq][depth], rng.rand<Key>(), rng.rand<Key>(), rng.rand<Key>(), rng.rand<Key>());
    }
  }

  for (auto& promote_entry : g_promote) {
    SET_HASH(promote_entry, rng.rand<Key>(), rng.rand<Key>(), rng.rand<Key>(), rng.rand<Key>());
  }

  for (PieceType pr = NO_PIECE_TYPE; pr < PIECE_HAND_NB; ++pr) {
    for (std::uint32_t depth = 0; depth < kMaxDepthFromRoot; ++depth) {
      SET_HASH(g_dropped_pr[pr][depth], rng.rand<Key>(), rng.rand<Key>(), rng.rand<Key>(), rng.rand<Key>());
    }
  }
}

/// `depth` を含む経路ハッシュ `path_key` を `move` の 1 手後へ更新する。
/// `depth` を混ぜることで、手順前後で同じ局面に達する別経路の衝突を防ぐ。
inline Key PathKeyAfter(Key path_key, Move move, Depth depth) {
  const auto to = to_sq(move);
  path_key ^= detail::g_move_to[to][depth];
  if (is_drop(move)) {
    const auto pr = move_dropped_piece(move);
    path_key ^= detail::g_dropped_pr[pr][depth];
  } else {
    const auto from = from_sq(move);
    path_key ^= detail::g_move_from[from][depth];
    if (is_promote(move)) {
      path_key ^= detail::g_promote[depth];
    }
  }

  return path_key;
}

/// 1 手後の `path_key` から `move` 前の値へ戻す。`depth` は `move` 直前の深さを渡すこと。
/// XOR による差分計算のため実装は `PathKeyAfter` と同一である。
inline Key PathKeyBefore(Key path_key, Move move, Depth depth) {
  return PathKeyAfter(path_key, move, depth);
}
// NOLINTEND(cppcoreguidelines-avoid-c-arrays,cppcoreguidelines-pro-bounds-constant-array-index,cppcoreguidelines-avoid-magic-numbers,cppcoreguidelines-avoid-non-const-global-variables)

}  // namespace komori

#endif  // KOMORI_SHOGI_PATH_KEYS_HPP_
