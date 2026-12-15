#include "komori/search/construct/port/proof_state_table.hpp"

#include <cstdint>
#include <map>
#include <random>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

namespace komori::search::detail {
namespace {

Hand RandomHand(std::mt19937_64& rng) {
  constexpr std::pair<PieceType, int> kMaxCounts[] = {{PAWN, 18}, {LANCE, 4},  {KNIGHT, 4}, {SILVER, 4},
                                                      {GOLD, 4},  {BISHOP, 2}, {ROOK, 2}};
  Hand hand = HAND_ZERO;
  for (const auto& [pr, max_count] : kMaxCounts) {
    add_hand(hand, pr, static_cast<int>(rng() % (max_count + 1)));
  }
  return hand;
}

/// 盤面 key の一部の bit だけ、または持駒だけが違う局面を多く含む集合を作る。
std::vector<PvValidationState> SimilarStates(std::mt19937_64& rng) {
  std::vector<PvValidationState> states;
  for (int i = 0; i < 48; ++i) {
    const Key base = rng();
    const Hand hand = RandomHand(rng);
    states.push_back({base, hand});
    for (const int bit : {0, 31, 32, 53, 54, 63}) {
      states.push_back({base ^ (Key{1} << bit), hand});
    }
    for (int j = 0; j < 40; ++j) {
      states.push_back({base, RandomHand(rng)});
    }
  }
  return states;
}

using Model = std::map<std::pair<Key, std::uint32_t>, MateLen>;

std::pair<Key, std::uint32_t> ModelKey(const PvValidationState& state) {
  return {state.board_key, static_cast<std::uint32_t>(state.or_hand)};
}

// 一致の判定が盤面 key の全 bit と持駒で決まり、伸ばす・取り除く・捨てるの後も内容が保たれる。
TEST(ProofStateTableTest, MatchesModelUnderRandomOperations) {
  std::mt19937_64 rng{20261209};
  const auto states = SimilarStates(rng);
  ProofStateTable table;
  Model model;
  std::uint64_t mismatches = 0;
  for (int step = 0; step < 300000; ++step) {
    const auto& state = states[rng() % states.size()];
    const MateLen len{static_cast<std::uint32_t>(rng() % (kMaxDepthFromRoot + 1))};
    const auto key = ModelKey(state);
    switch (rng() % 8) {
      case 0:
      case 1:
        table.Put(state, len);
        model[key] = len;
        break;
      case 2:
      case 3: {
        table.Lower(state, len);
        const auto [it, inserted] = model.try_emplace(key, len);
        if (!inserted && len < it->second) {
          it->second = len;
        }
        break;
      }
      case 4:
      case 5:
        table.Erase(state);
        model.erase(key);
        break;
      default:
        break;
    }
    if (step % 50000 == 49999) {
      table.Clear();
      model.clear();
    }
    const auto found = table.Find(state);
    const auto it = model.find(key);
    mismatches += found.has_value() != (it != model.end()) || (found && *found != it->second);
    mismatches += table.Size() != model.size();
  }
  EXPECT_EQ(mismatches, 0U);

  for (const auto& state : states) {
    const auto found = table.Find(state);
    const auto it = model.find(ModelKey(state));
    ASSERT_EQ(found.has_value(), it != model.end());
    if (found) {
      EXPECT_EQ(*found, it->second);
    }
  }
}

TEST(ProofStateTableTest, StoresLengthRange) {
  ProofStateTable table;
  const PvValidationState state{0x1234'5678'9abc'def0ULL, HAND_ZERO};
  for (const MateLen len : {MateLen::Zero(), MateLen{1}, MateLen{kMaxDepthFromRoot - 1}, MateLen::MaxLen()}) {
    table.Put(state, len);
    ASSERT_TRUE(table.Find(state).has_value());
    EXPECT_EQ(*table.Find(state), len);
  }
  EXPECT_EQ(table.Size(), 1U);
}

// 1 件あたりの領域は 12 byte を充填率で割った大きさに収まり、伸ばす間の最大も先読みした値を超えない。
TEST(ProofStateTableTest, BytesStayWithinPredictedPeak) {
  constexpr std::uint64_t kStates = 200000;
  std::mt19937_64 rng{833};
  ProofStateTable table;
  const std::uint64_t empty_bytes = table.Bytes();
  std::uint64_t over_peak = 0;
  for (std::uint64_t i = 0; i < kStates; ++i) {
    const std::uint64_t peak = table.PeakBytesAfterPut();
    table.Put({rng(), HAND_ZERO}, MateLen{static_cast<std::uint32_t>(i % 1000)});
    over_peak += table.Bytes() > peak;
  }
  EXPECT_EQ(over_peak, 0U);
  ASSERT_EQ(table.Size(), kStates);
  EXPECT_GE(table.Bytes(), kStates * 12);
  EXPECT_LE(table.Bytes(), empty_bytes + kStates * 16);
  // 伸ばす間に同時にある新旧の配列は、分けた表 1 つぶんにとどまる。
  EXPECT_LE(table.PeakBytesAfterPut() - table.Bytes(), table.Bytes() / 256);

  table.Clear();
  EXPECT_EQ(table.Size(), 0U);
  EXPECT_EQ(table.Bytes(), empty_bytes);
}

}  // namespace
}  // namespace komori::search::detail
