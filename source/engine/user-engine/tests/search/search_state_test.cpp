#include "komori/search/report/search_state.hpp"

#include <gtest/gtest.h>

namespace komori::search {
TEST(PVInfo, OwnsPvWithoutMaxDepthInlineStorage) {
  EXPECT_LT(sizeof(PVInfo), sizeof(MovesFromRoot));

  std::vector<Move> moves(kMaxMovesPerNode + 1, MOVE_NULL);
  PVInfo info{std::nullopt, std::nullopt, std::nullopt, moves};
  moves.front() = MOVE_RESIGN;

  EXPECT_EQ(info.pv.size(), kMaxMovesPerNode + 1);
  EXPECT_EQ(info.pv.front(), MOVE_NULL);
}
}  // namespace komori::search
