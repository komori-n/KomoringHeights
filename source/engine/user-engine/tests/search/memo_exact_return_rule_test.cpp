#include "komori/search/pv/memo_exact_return_rule.hpp"

#include <algorithm>
#include <array>
#include <map>
#include <random>
#include <vector>

#include <gtest/gtest.h>

namespace komori::search::memo_exact {
namespace {

RetResp Drop(Square sq, PieceType pt, bool air, bool adjacent, int l, int r) {
  return RetResp{make_move_drop(pt, sq, WHITE), true, air, adjacent, l, r};
}

// v6 unsound rank 1194 の入れ子の返却局面(cap 4)。玉の隣の合で M = 4 なので、L = 4 の空中の合が無駄合かに
// よらず値は 4 である。捕獲の問いを読まずに決める。
TEST(MemoExactReturnRuleTest, WithinDecidesWithoutCaptureQuestionThatCannotChangeAnswer) {
  std::vector<RetResp> rs{
      Drop(SQ_16, GOLD, false, true, 4, 4),
      Drop(SQ_17, BISHOP, true, false, 4, 4),
      Drop(SQ_17, PAWN, true, false, 4, 4),
      Drop(SQ_18, GOLD, true, false, 6, 4),
  };
  rs[1].cap_unknown = true;
  rs[2].cap_unknown = true;
  rs[3].cap_unknown = true;
  EXPECT_EQ(ReturnRuleWithin(rs, 4).within, true);
  EXPECT_EQ(ReturnRuleWithin(rs, 2).within, false);
}

RetResp KingMove(int l) {
  return RetResp{make_move(SQ_21, SQ_22, W_KING), false, false, false, l, 0};
}

// v6 default train-00020-of-00027.parquet#184174 の R*4c の後。残した P*4f の 6 手が次の基準になり、P*4e と P*4d は
// 6 手以内に取って返して詰むので無駄合になる。
TEST(MemoExactReturnRuleTest, KeptAirDropBecomesBaseForLongerAirDrops) {
  std::vector<RetResp> rs{
      KingMove(2),
      Drop(SQ_47, PAWN, true, false, 4, 2),
      Drop(SQ_46, PAWN, true, false, 6, 4),
      Drop(SQ_45, PAWN, true, false, 8, 6),
      Drop(SQ_44, PAWN, true, false, 8, 6),
  };
  EXPECT_EQ(ReturnRuleValue(rs), 6);
  EXPECT_TRUE(rs[1].futile);
  EXPECT_FALSE(rs[2].futile);
  EXPECT_TRUE(rs[3].futile);
  EXPECT_TRUE(rs[4].futile);
}

// 残した無効の空中の合は、利きのある升の合を判定する基準には入らない。
TEST(MemoExactReturnRuleTest, KeptInvalidAirDropIsNotBaseForSupportedDrops) {
  std::vector<RetResp> rs{
      KingMove(2),
      Drop(SQ_46, PAWN, true, false, 6, 4),
      Drop(SQ_45, PAWN, false, false, 8, 6),
  };
  EXPECT_EQ(ReturnRuleValue(rs), 8);
  EXPECT_FALSE(rs[1].futile);
  EXPECT_FALSE(rs[2].futile);
}

// 取る手が最短の空中の有効合は、残した空中の合の手数以内に取って詰めば無駄合になる。
TEST(MemoExactReturnRuleTest, KeptAirDropRemovesCaptureMateOfValidAirDrop) {
  std::vector<RetResp> rs{
      KingMove(2),
      Drop(SQ_46, PAWN, true, false, 6, 4),
      Drop(SQ_45, PAWN, true, false, 8, 8),
  };
  EXPECT_EQ(ReturnRuleValue(rs), 8);
  rs[2].cap_mate = true;
  EXPECT_EQ(ReturnRuleValue(rs), 6);
}

struct TestResponse {
  RetResp resp;
  int captured;  // 同じ升で取って駒を持ったままの最短手数
};

// 文書の定義を、打ち切りも捕獲の問いの省略も無しで書いた値。
int DefinitionValue(const std::vector<TestResponse>& responses) {
  std::map<Square, bool> invalid_square;
  for (const auto& [x, captured] : responses) {
    if (x.drop && x.L > x.r) {
      invalid_square[to_sq(x.move)] = true;
    }
  }
  const auto invalid = [&](const RetResp& x) { return x.drop && invalid_square[to_sq(x.move)]; };
  int m = 0;
  for (const auto& [x, captured] : responses) {
    if (!x.air && !invalid(x)) {
      m = std::max(m, x.L);
    }
  }
  int b = m;
  for (const auto& [x, captured] : responses) {
    if (x.adjacent && !(invalid(x) && x.r <= m)) {
      b = std::max(b, x.L);
    }
  }
  std::vector<int> bases{b};
  const auto air_futile = [&](const TestResponse& t) {
    int base = b;
    for (const int k : bases) {
      base = k < t.resp.L ? k : base;
    }
    return t.captured <= base || (invalid(t.resp) && t.resp.r <= base);
  };
  while (true) {
    std::map<Square, int> longest;
    for (const auto& t : responses) {
      if (t.resp.air && t.resp.L > bases.back() && !air_futile(t)) {
        int& l = longest[to_sq(t.resp.move)];
        l = std::max(l, t.resp.L);
      }
    }
    if (longest.empty()) {
      break;
    }
    bases.push_back(std::min_element(longest.begin(), longest.end(), [](const auto& p, const auto& q) {
                      return p.second < q.second;
                    })->second);
  }
  int m2 = m;
  for (const auto& t : responses) {
    if (t.resp.air && !invalid(t.resp) && !air_futile(t)) {
      m2 = std::max(m2, t.resp.L);
    }
  }
  int v = 0;
  for (const auto& t : responses) {
    if (!(t.resp.air ? air_futile(t) : invalid(t.resp) && t.resp.r <= m2)) {
      v = std::max(v, t.resp.L);
    }
  }
  return v;
}

// 値は定義どおりで、打ち切った値と要る問いだけで決めた「cap 以下か」も定義の値と一致する。
TEST(MemoExactReturnRuleTest, WithinAndValueAgreeWithDefinition) {
  std::mt19937 rng{2020};
  const auto pick = [&](int n) { return static_cast<int>(rng() % static_cast<unsigned>(n)); };
  constexpr std::array<Square, 5> kSquares{SQ_14, SQ_15, SQ_16, SQ_17, SQ_18};
  int asked = 0;
  int unasked = 0;
  for (int t = 0; t < 20000; ++t) {
    std::vector<TestResponse> responses;
    for (int i = pick(3); i > 0; --i) {
      responses.push_back({KingMove(2 + 2 * pick(5)), 0});
    }
    for (int s = 1 + pick(5); s > 0; --s) {
      const int r = 2 * pick(8);
      const int kind = pick(4);
      for (int i = 1 + pick(3); i > 0; --i) {
        const int captured = 2 * pick(9);
        // 取らない手がより短いことがあるので、L は captured + 2 以下である。
        const int l = std::max(2, captured + 2 - 2 * std::max(0, pick(6) - 2));
        responses.push_back(
            {Drop(kSquares[s - 1], static_cast<PieceType>(PAWN + i), kind <= 1, kind == 2, l, r), captured});
      }
    }
    const int expected = DefinitionValue(responses);

    std::vector<RetResp> full;
    for (const auto& x : responses) {
      full.push_back(x.resp);
      full.back().cap_unknown = x.resp.air;
    }
    constexpr int kNoLimit = 100;
    const int full_base = ReturnRuleBase(full);
    while (const auto ask = NextMarkQuestion(full, full_base)) {
      auto& x = full[*ask];
      x.cap_mate = responses[*ask].captured <= CaptureQuestionLimit(x, full_base, kNoLimit);
      x.cap_unknown = false;
    }
    ASSERT_EQ(ReturnRuleValue(full), expected);

    for (int cap = 0; cap <= 20; cap += 2) {
      std::vector<RetResp> rs;
      for (const auto& x : responses) {
        rs.push_back(x.resp);
        rs.back().L = std::min(x.resp.L, cap + 2);
        rs.back().r = std::min(x.resp.r, cap + 2);
        rs.back().cap_unknown = x.resp.air;
      }
      const int base = ReturnRuleBase(rs);
      if (base > cap) {
        // B を打ち切るので、定義の値とは比べない。
        continue;
      }
      auto answer = ReturnRuleWithin(rs, cap);
      while (!answer.within) {
        auto& x = rs[answer.ask];
        ASSERT_TRUE(x.cap_unknown);
        x.cap_mate = responses[answer.ask].captured <= CaptureQuestionLimit(x, base, cap);
        x.cap_unknown = false;
        ++asked;
        answer = ReturnRuleWithin(rs, cap);
      }
      ASSERT_EQ(*answer.within, expected <= cap) << "cap " << cap << " value " << expected;
      unasked += static_cast<int>(std::count_if(rs.begin(), rs.end(), [](const auto& x) { return x.cap_unknown; }));
    }
  }
  EXPECT_GT(asked, 0);
  EXPECT_GT(unasked, 0);
}

// B > cap のとき、捕獲の問いの一部が未定でも、決めた答えは全部を求めたときの答えと同じである。
TEST(MemoExactReturnRuleTest, WithinWithLongBaseAgreesWithValueForAnyUnknownSubset) {
  std::mt19937 rng{1798};
  const auto pick = [&](int n) { return static_cast<int>(rng() % static_cast<unsigned>(n)); };
  constexpr std::array<Square, 3> kSquares{SQ_16, SQ_17, SQ_18};
  int decided = 0;
  int undecided = 0;
  for (int t = 0; t < 40000; ++t) {
    const int cap = 2 * pick(7);
    std::array<int, 3> r_sq{};
    for (int& r : r_sq) {
      r = std::min(2 * pick(7), cap + 2);
    }
    std::vector<RetResp> rs;
    for (int i = 1 + pick(6); i > 0; --i) {
      const int s = pick(3);
      const bool air = pick(2) == 0;
      const int l = std::min(2 + 2 * pick(6), cap + 2);
      rs.push_back(Drop(kSquares[s], static_cast<PieceType>(PAWN + i), air, !air && pick(2) == 0, l, r_sq[s]));
      rs.back().cap_mate = air && pick(2) == 0;
    }
    if (ReturnRuleBase(rs) <= cap) {
      continue;
    }
    auto exact = rs;
    const bool expected = ReturnRuleValue(exact) <= cap;
    ASSERT_EQ(ReturnRuleWithin(rs, cap).within, expected);
    for (auto& x : rs) {
      x.cap_unknown = x.air && pick(2) == 0;
    }
    if (const auto answer = ReturnRuleWithin(rs, cap); answer.within) {
      ASSERT_EQ(*answer.within, expected);
      ++decided;
    } else {
      ASSERT_TRUE(rs[answer.ask].cap_unknown);
      ++undecided;
    }
  }
  EXPECT_GT(decided, 0);
  EXPECT_GT(undecided, 0);
}

}  // namespace
}  // namespace komori::search::memo_exact
