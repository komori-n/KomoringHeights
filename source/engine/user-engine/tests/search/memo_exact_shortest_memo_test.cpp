#include "komori/search/pv/memo_exact_shortest_memo.hpp"

#include <optional>

#include <gtest/gtest.h>

namespace komori::search {
namespace {

using memo_exact::ShortestMemo;

TEST(MemoExactShortestMemoTest, UnreadPositionNeedsRead) {
  const ShortestMemo memo;
  EXPECT_EQ(memo.Answer(0), std::nullopt);
  EXPECT_EQ(memo.Answer(21), std::nullopt);
}

TEST(MemoExactShortestMemoTest, ShortestAnswersEveryCap) {
  ShortestMemo memo;
  memo.RecordShortest(9);
  EXPECT_EQ(memo.Answer(13), 9);
  EXPECT_EQ(memo.Answer(9), 9);
  EXPECT_EQ(memo.Answer(7), -1);
}

TEST(MemoExactShortestMemoTest, NoMateAnswersOnlyLowerCaps) {
  ShortestMemo memo;
  memo.RecordNoMate(9);
  memo.RecordNoMate(5);
  EXPECT_EQ(memo.Answer(9), -1);
  EXPECT_EQ(memo.Answer(3), -1);
  EXPECT_EQ(memo.Answer(11), std::nullopt);
}

TEST(MemoExactShortestMemoTest, UndecidedAnswersOnlyHigherCaps) {
  ShortestMemo memo;
  memo.RecordNoMate(7);
  memo.RecordUndecided(13);
  memo.RecordUndecided(11);
  EXPECT_EQ(memo.Answer(17), ShortestMemo::kUndecided);
  EXPECT_EQ(memo.Answer(11), ShortestMemo::kUndecided);
  EXPECT_EQ(memo.Answer(9), std::nullopt);
  EXPECT_EQ(memo.Answer(7), -1);
}

}  // namespace
}  // namespace komori::search
