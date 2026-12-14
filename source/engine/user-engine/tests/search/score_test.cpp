#include "komori/search/report/score.hpp"

#include <gtest/gtest.h>

#include "komori/shogi/typedefs.hpp"

namespace komori::search {
using komori::kMaxDepthFromRoot;
using komori::MateLen;
using komori::NodeType;
using komori::ScoreCalculationMethod;
using tt::SearchResult;
TEST(ScoreTest, MakeUnknown_None) {
  const SearchResult result = SearchResult::MakeFirstVisit(33, 4);

  const ScoreMaker m1{ScoreCalculationMethod::kNone, NodeType::kOrNode};
  const auto s1 = m1.Make(result);
  EXPECT_EQ(s1.GetKind(), Score::Kind::kUnknown);
  EXPECT_EQ(s1.GetValue(), 0);

  const ScoreMaker m2{ScoreCalculationMethod::kNone, NodeType::kAndNode};
  const auto s2 = m2.Make(result);
  EXPECT_EQ(s2.GetKind(), Score::Kind::kUnknown);
  EXPECT_EQ(s2.GetValue(), 0);
}

TEST(ScoreTest, MakeUnknown_Dn) {
  const SearchResult result = SearchResult::MakeFirstVisit(33, 4);

  const ScoreMaker m1{ScoreCalculationMethod::kDn, NodeType::kOrNode};
  const auto s1 = m1.Make(result);
  EXPECT_EQ(s1.GetKind(), Score::Kind::kUnknown);
  EXPECT_EQ(s1.GetValue(), 4);

  const ScoreMaker m2{ScoreCalculationMethod::kDn, NodeType::kAndNode};
  const auto s2 = m2.Make(result);
  EXPECT_EQ(s2.GetKind(), Score::Kind::kUnknown);
  EXPECT_EQ(s2.GetValue(), -4);
}

TEST(ScoreTest, MakeUnknown_MinusPn) {
  const SearchResult result = SearchResult::MakeFirstVisit(33, 4);

  const ScoreMaker m1{ScoreCalculationMethod::kMinusPn, NodeType::kOrNode};
  const auto s1 = m1.Make(result);
  EXPECT_EQ(s1.GetKind(), Score::Kind::kUnknown);
  EXPECT_EQ(s1.GetValue(), -33);

  const ScoreMaker m2{ScoreCalculationMethod::kMinusPn, NodeType::kAndNode};
  const auto s2 = m2.Make(result);
  EXPECT_EQ(s2.GetKind(), Score::Kind::kUnknown);
  EXPECT_EQ(s2.GetValue(), 33);
}

TEST(ScoreTest, MakeUnknown_Ponanza) {
  const SearchResult result = SearchResult::MakeFirstVisit(33, 4);

  const ScoreMaker m1{ScoreCalculationMethod::kPonanza, NodeType::kOrNode};
  const auto s1 = m1.Make(result);
  EXPECT_EQ(s1.GetKind(), Score::Kind::kUnknown);
  EXPECT_EQ(s1.GetValue(), -1266);

  const ScoreMaker m2{ScoreCalculationMethod::kPonanza, NodeType::kAndNode};
  const auto s2 = m2.Make(result);
  EXPECT_EQ(s2.GetKind(), Score::Kind::kUnknown);
  EXPECT_EQ(s2.GetValue(), 1266);
}

TEST(ScoreTest, MakeUnknown_PonanzaLargePnDn) {
  const ScoreMaker maker_or{ScoreCalculationMethod::kPonanza, NodeType::kOrNode};
  const ScoreMaker maker_and{ScoreCalculationMethod::kPonanza, NodeType::kAndNode};

  const SearchResult symmetric = SearchResult::MakeFirstVisit(kInfinitePnDn, kInfinitePnDn);
  EXPECT_EQ(maker_or.Make(symmetric).GetValue(), 0);
  EXPECT_EQ(maker_and.Make(symmetric).GetValue(), 0);

  const SearchResult asymmetric = SearchResult::MakeFirstVisit(kInfinitePnDn, kInfinitePnDn / 2);
  EXPECT_EQ(maker_or.Make(asymmetric).GetValue(), -415);
  EXPECT_EQ(maker_and.Make(asymmetric).GetValue(), 415);
}

TEST(ScoreTest, MakeUnknown_Proven) {
  const SearchResult result = SearchResult::MakeProven(HAND_ZERO, MateLen{264}, 0);

  const ScoreMaker m1{ScoreCalculationMethod::kNone, NodeType::kOrNode};
  const auto s1 = m1.Make(result);
  EXPECT_EQ(s1.GetKind(), Score::Kind::kWin);
  EXPECT_EQ(s1.GetValue(), 264);

  const ScoreMaker m2{ScoreCalculationMethod::kNone, NodeType::kAndNode};
  const auto s2 = m2.Make(result);
  EXPECT_EQ(s2.GetKind(), Score::Kind::kLose);
  EXPECT_EQ(s2.GetValue(), 264);
}

TEST(ScoreTest, MakeUnknown_Disproven) {
  const SearchResult result = SearchResult::MakeDisproven(HAND_ZERO);

  const ScoreMaker m1{ScoreCalculationMethod::kNone, NodeType::kOrNode};
  const auto s1 = m1.Make(result);
  EXPECT_EQ(s1.GetKind(), Score::Kind::kLose);
  EXPECT_EQ(s1.GetValue(), kMaxDepthFromRoot);

  const ScoreMaker m2{ScoreCalculationMethod::kNone, NodeType::kAndNode};
  const auto s2 = m2.Make(result);
  EXPECT_EQ(s2.GetKind(), Score::Kind::kWin);
  EXPECT_EQ(s2.GetValue(), kMaxDepthFromRoot);
}

TEST(ScoreTest, MakeUnknown_Repetition) {
  const SearchResult result = SearchResult::MakeRepetition(HAND_ZERO, 334);

  const ScoreMaker m1{ScoreCalculationMethod::kNone, NodeType::kOrNode};
  const auto s1 = m1.Make(result);
  EXPECT_EQ(s1.GetKind(), Score::Kind::kLose);
  EXPECT_EQ(s1.GetValue(), kMaxDepthFromRoot);

  const ScoreMaker m2{ScoreCalculationMethod::kNone, NodeType::kAndNode};
  const auto s2 = m2.Make(result);
  EXPECT_EQ(s2.GetKind(), Score::Kind::kWin);
  EXPECT_EQ(s2.GetValue(), kMaxDepthFromRoot);
}

TEST(ScoreTest, IsFinal) {
  const ScoreMaker m{ScoreCalculationMethod::kNone, NodeType::kOrNode};

  const SearchResult r1 = SearchResult::MakeFirstVisit(33, 4);
  const auto s1 = m.Make(r1);
  EXPECT_FALSE(s1.IsFinal());

  const SearchResult r2 = SearchResult::MakeProven(HAND_ZERO, MateLen{264}, 0);
  const auto s2 = m.Make(r2);
  EXPECT_TRUE(s2.IsFinal());

  const SearchResult r3 = SearchResult::MakeDisproven(HAND_ZERO);
  const auto s3 = m.Make(r3);
  EXPECT_TRUE(s3.IsFinal());
}

TEST(ScoreTest, AddOneIfFinal) {
  const ScoreMaker m{ScoreCalculationMethod::kDn, NodeType::kOrNode};

  const SearchResult r1 = SearchResult::MakeFirstVisit(33, 4);
  auto s1 = m.Make(r1);
  s1.AddOneIfFinal();
  EXPECT_EQ(s1.GetKind(), Score::Kind::kUnknown);
  EXPECT_EQ(s1.GetValue(), 4);

  const SearchResult r2 = SearchResult::MakeProven(HAND_ZERO, MateLen{263}, 0);
  auto s2 = m.Make(r2);
  s2.AddOneIfFinal();
  EXPECT_EQ(s2.GetKind(), Score::Kind::kWin);
  EXPECT_EQ(s2.GetValue(), 264);

  const SearchResult r3 = SearchResult::MakeDisproven(HAND_ZERO);
  auto s3 = m.Make(r3);
  s3.AddOneIfFinal();
  EXPECT_EQ(s3.GetKind(), Score::Kind::kLose);
  EXPECT_EQ(s3.GetValue(), kMaxDepthFromRoot);
}

TEST(ScoreTest, Comparison) {
  const ScoreMaker maker_or{ScoreCalculationMethod::kPonanza, NodeType::kOrNode};
  const ScoreMaker maker_and{ScoreCalculationMethod::kPonanza, NodeType::kAndNode};

  const SearchResult pr1 = SearchResult::MakeProven(HAND_ZERO, MateLen{334}, 1);
  const SearchResult pr2 = SearchResult::MakeProven(HAND_ZERO, MateLen{264}, 1);
  const SearchResult ur1 = SearchResult::MakeUnknown(33, 4);
  const SearchResult ur2 = SearchResult::MakeUnknown(26, 4);

  // Win は手数が短いほうがえらい
  const auto w1 = maker_or.Make(pr1);
  const auto w2 = maker_or.Make(pr2);
  EXPECT_TRUE(w1 < w2);

  // Lose は手数が長いほうがえらい
  const auto l1 = maker_and.Make(pr1);
  const auto l2 = maker_and.Make(pr2);
  EXPECT_TRUE(l1 > l2);

  // Unknown は cp が大きいほうがえらい
  const auto u1 = maker_or.Make(ur1);
  const auto u2 = maker_or.Make(ur2);
  EXPECT_TRUE(u1 < u2);

  // Lose < Unknown < Win の順でえらい
  EXPECT_TRUE(l1 < u1);
  EXPECT_TRUE(u1 < w1);
  EXPECT_TRUE(l1 < w1);
}
}  // namespace komori::search
