#include "komori/shogi/path_keys.hpp"

#include <gtest/gtest.h>

namespace komori {
TEST(PathKeysTest, PathKeyAfter_drop) {
  const Key before_key = 0x334334;
  const Key after_key = komori::PathKeyAfter(before_key, make_move_drop(PAWN, SQ_88, BLACK), 264);

  Key expected_key = before_key;

  expected_key ^= komori::detail::g_move_to[SQ_88][264];
  expected_key ^= komori::detail::g_dropped_pr[PAWN][264];

  EXPECT_EQ(after_key, expected_key);
}

TEST(PathKeysTest, PathKeyBeforeReverseAfter) {
  const Key before_key = 0x123456789abcdef0ULL;
  const Depth depth = 15;
  const Move moves[] = {
      make_move(SQ_77, SQ_76, B_PAWN),
      make_move_drop(PAWN, SQ_55, BLACK),
      make_move_promote(SQ_33, SQ_32, B_PAWN),
  };

  for (const auto move : moves) {
    const Key after_key = komori::PathKeyAfter(before_key, move, depth);
    const Key restored_key = komori::PathKeyBefore(after_key, move, depth);

    EXPECT_EQ(restored_key, before_key);
  }
}
}  // namespace komori
