#include "komori/tt/accessor.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <mutex>
#include <numeric>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "test_lib.hpp"

namespace komori::tt {
using detail::GetEntryToInsert;
namespace {
class CircularEntryPointerTest : public ::testing::Test {
 protected:
  void SetUp() override {
    auto begin = vals_.data();
    auto back = vals_.data() + (vals_.size() - 1);
    auto end = vals_.data() + vals_.size();
    p_begin_ = CircularEntryPointer{begin, begin, end};
    p_begin_plus_1_ = CircularEntryPointer{begin + 1, begin, end};
    p_back_minus_1_ = CircularEntryPointer{back - 1, begin, end};
    p_back_ = CircularEntryPointer{back, begin, end};
  }

  std::array<Entry, 10> vals_;
  CircularEntryPointer p_begin_;
  CircularEntryPointer p_begin_plus_1_;
  CircularEntryPointer p_back_minus_1_;
  CircularEntryPointer p_back_;
};
}  // namespace

TEST_F(CircularEntryPointerTest, Increment) {
  EXPECT_EQ(&*(++p_begin_), &*p_begin_plus_1_);
  --p_begin_;
  EXPECT_EQ(&*(++p_back_minus_1_), &*p_back_);
  --p_back_minus_1_;
  EXPECT_EQ(&*(++p_back_), &*p_begin_);
}

TEST_F(CircularEntryPointerTest, Decrement) {
  EXPECT_EQ(&*(--p_begin_), &*p_back_);
  ++p_begin_;
  EXPECT_EQ(&*(--p_begin_plus_1_), &*p_begin_);
  EXPECT_EQ(&*(--p_back_), &*p_back_minus_1_);
}

TEST_F(CircularEntryPointerTest, Access) {
  EXPECT_EQ(&p_begin_.operator*(), p_begin_.operator->());

  const auto& cp_begin = p_begin_;
  EXPECT_EQ(&cp_begin.operator*(), cp_begin.operator->());
}

TEST_F(CircularEntryPointerTest, RangeSize) {
  EXPECT_EQ(p_begin_.RangeSize(), vals_.size());
  EXPECT_EQ(p_back_.RangeSize(), vals_.size());
}

namespace {
class AccessStrategyTest : public testing::Test {
 protected:
  void SetUp() override {
    context_.board_key = 0x334;
    context_.path_key = 0x334334;
    context_.hand = MakeHand<PAWN, PAWN, LANCE>();
    context_.depth = 334;
    context_.range_begin = {entries_.data(), entries_.data(), entries_.data() + entries_.size()};

    for (Entry& entry : entries_) {
      entry.SetNull();
    }
  }

  Context context_;
  std::array<Entry, 10> entries_;
};
}  // namespace

TEST_F(AccessStrategyTest, FiniteQueryDoesNotTreatLongerProofAsSearchedLowerBound) {
  entries_[0].Init(context_.board_key, context_.hand, context_.depth);
  entries_[0].UpdateProven(MateLen{9}, 2, MOVE_NONE, true);
  const auto judge = [](Key) { return std::optional<Depth>{}; };
  const auto eval = [] { return std::pair<PnDn, PnDn>{1, 1}; };
  const auto strict = AccessStrategy::Retrieve<LookupMode::kExactLen>(context_, MateLen{7}, judge, eval);
  const auto relaxed = AccessStrategy::Retrieve<LookupMode::kRelaxed>(context_, MateLen{7}, judge, eval);
  for (const auto& retrieved : {strict, relaxed}) {
    EXPECT_EQ(retrieved.result.Pn(), kPnDnStep);
    EXPECT_EQ(retrieved.result.Dn(), kPnDnStep);
    EXPECT_EQ(retrieved.result.SearchedLen(), MateLen::Zero());
    EXPECT_FALSE(retrieved.result.IsFinal());
  }
  EXPECT_TRUE(entries_[0].IsProven());
  EXPECT_EQ(entries_[0].ProvenLen(), MateLen{9});
  EXPECT_TRUE(entries_[0].IsProtected(context_.protection_generation));
  EXPECT_EQ(AccessStrategy::Retrieve<LookupMode::kExactLen>(context_, MateLen{9}, judge, eval).result.Pn(), 0U);
}

// len >= MaxLen の読取りは len なし版と同じ。root の証明は 4000 手を超えうるため、見える側にそろえる。
TEST_F(AccessStrategyTest, StoredProofLongerThanDepthMaxIsVisibleToLenQuery) {
  const auto judge = [](Key) { return std::optional<Depth>{}; };
  const auto eval = [] { return std::pair<PnDn, PnDn>{1, 1}; };
  for (const MateLen len : {MateLen::MaxLen(), MateLen::Infinite(), MateLen{4029}}) {
    for (auto& entry : entries_) {
      entry.SetNull();
    }
    entries_[0].Init(context_.board_key, context_.hand, context_.depth);
    entries_[0].UpdateProven(len, 0);
    const auto without_len = AccessStrategy::Retrieve<LookupMode::kExactLen>(context_, judge, eval).result;
    ASSERT_EQ(without_len.Pn(), 0U) << len;
    for (const MateLen max_len : {MateLen::MaxLen(), MateLen::Infinite()}) {
      const auto with_len = AccessStrategy::Retrieve<LookupMode::kExactLen>(context_, max_len, judge, eval).result;
      ASSERT_EQ(with_len.Pn(), 0U) << len;
      EXPECT_EQ(with_len.GetProvenData().len, without_len.GetProvenData().len) << len;
    }
  }
}

TEST_F(AccessStrategyTest, LongProofSlotsDoNotOverwriteGenuineUnknownSearchedBound) {
  const auto judge = [](Key) { return std::optional<Depth>{}; };
  const auto eval = [] { return std::pair<PnDn, PnDn>{1, 1}; };
  for (std::size_t proof_slot : {0U, 1U}) {
    for (auto& entry : entries_) {
      entry.SetNull();
    }
    entries_[proof_slot].Init(context_.board_key, context_.hand, context_.depth);
    entries_[proof_slot].UpdateProven(MateLen{9}, 0);
    entries_[1 - proof_slot].Init(context_.board_key, context_.hand, context_.depth);
    entries_[1 - proof_slot].UpdateUnknown(context_.depth, 2 * kPnDnStep, 3 * kPnDnStep, MateLen{5});
    const auto retrieved = AccessStrategy::Retrieve<LookupMode::kExactLen>(context_, MateLen{7}, judge, eval);
    EXPECT_EQ(retrieved.result.Pn(), 2 * kPnDnStep);
    EXPECT_EQ(retrieved.result.Dn(), 3 * kPnDnStep);
    EXPECT_EQ(retrieved.result.SearchedLen(), MateLen{5});
  }
}

TEST_F(AccessStrategyTest, FiniteQueryKeepsUnknownAndDisproofBounds) {
  const auto judge = [](Key) { return std::optional<Depth>{}; };
  const auto eval = [] { return std::pair<PnDn, PnDn>{1, 1}; };
  entries_[0].Init(context_.board_key, context_.hand, context_.depth);
  entries_[0].UpdateUnknown(context_.depth, 2, 3, MateLen{5});
  EXPECT_EQ(AccessStrategy::Retrieve<LookupMode::kExactLen>(context_, MateLen{7}, judge, eval).result.SearchedLen(),
            MateLen{5});
  entries_[0].UpdateDisproven();
  const auto disproven = AccessStrategy::Retrieve<LookupMode::kExactLen>(context_, MateLen{7}, judge, eval);
  EXPECT_EQ(disproven.result.Dn(), 0U);
  EXPECT_EQ(disproven.result.SearchedLen(), MateLen::MaxLen());
}

TEST_F(AccessStrategyTest, GetEntryToInsertNotFound) {
  entries_[0].Init(0x334334, HAND_ZERO, 334);
  auto* const entry = detail::GetEntryToInsert(context_, HAND_ZERO);
  ASSERT_NE(entry, nullptr);
  const std::lock_guard lock{*entry, std::adopt_lock};
  EXPECT_EQ(entry, entries_.data() + 1);
}

TEST_F(AccessStrategyTest, GetEntryToInsertFound) {
  entries_[0].Init(0x334334, HAND_ZERO, 334);
  entries_[1].Init(0x334, HAND_ZERO, 3340);
  auto* const entry = detail::GetEntryToInsert(context_, HAND_ZERO);
  ASSERT_NE(entry, nullptr);
  const std::lock_guard lock{*entry, std::adopt_lock};
  EXPECT_EQ(entry, entries_.data() + 1);
}

TEST_F(AccessStrategyTest, GetEntryToInsertFindsExistingEntry) {
  entries_[0].Init(context_.board_key, context_.hand, 334);
  entries_[0].UpdateProven(MateLen{7}, 0, MOVE_NONE, true);

  Entry* const entry = detail::GetEntryToInsert(context_, context_.hand);
  ASSERT_NE(entry, nullptr);
  const std::lock_guard lock{*entry, std::adopt_lock};
  EXPECT_EQ(entry, entries_.data());
  EXPECT_TRUE(entry->IsProtected(context_.protection_generation));
}

TEST_F(AccessStrategyTest, GetEntryToInsertReturnsNullWhenTableIsFull) {
  for (std::size_t i = 0; i < entries_.size(); ++i) {
    entries_[i].Init(0x1000 + i, HAND_ZERO, 334);
  }

  EXPECT_EQ(detail::GetEntryToInsert(context_, HAND_ZERO), nullptr);
}

TEST_F(AccessStrategyTest, RetrieveStopsAfterFullTableScan) {
  for (std::size_t i = 0; i < entries_.size(); ++i) {
    entries_[i].Init(0x1000 + i, HAND_ZERO, 334);
  }

  const auto repetition_judge = [](Key) { return std::optional<Depth>{}; };
  const auto eval_func = [] { return std::pair<PnDn, PnDn>{334, 433}; };
  const auto result = AccessStrategy::Retrieve<LookupMode::kRelaxed>(context_, repetition_judge, eval_func);

  EXPECT_EQ(result.result.Pn(), 334);
  EXPECT_EQ(result.result.Dn(), 433);
  EXPECT_FALSE(result.has_old_child);
}

TEST_F(AccessStrategyTest, ReadPathsStopAtFirstNull) {
  entries_[1].Init(context_.board_key, HAND_ZERO, context_.depth);
  entries_[1].UpdateProven(MateLen{7}, 0);

  const auto repetition_judge = [](Key) { return std::optional<Depth>{}; };
  const auto eval_func = [] { return std::pair<PnDn, PnDn>{334, 433}; };
  const auto result = AccessStrategy::Retrieve<LookupMode::kRelaxed>(context_, repetition_judge, eval_func);

  EXPECT_EQ(result.result.Pn(), 334);
  EXPECT_EQ(result.result.Dn(), 433);
  EXPECT_FALSE(AccessStrategy::JudgeIfProvenWithout(context_, PAWN).has_value());
}

TEST_F(AccessStrategyTest, RetrieveLowersStoredMinDepth) {
  entries_[0].Init(context_.board_key, context_.hand, context_.depth);
  entries_[0].UpdateUnknown(context_.depth, 2 * kPnDnStep, 3 * kPnDnStep);
  context_.depth = 100;

  const auto repetition_judge = [](Key) { return std::optional<Depth>{}; };
  const auto eval_func = [] { return std::pair<PnDn, PnDn>{1, 1}; };
  const auto result = AccessStrategy::Retrieve<LookupMode::kRelaxed>(context_, repetition_judge, eval_func);

  EXPECT_EQ(result.result.Pn(), 2 * kPnDnStep);
  EXPECT_EQ(result.result.Dn(), 3 * kPnDnStep);
  EXPECT_EQ(entries_[0].MinDepth(), context_.depth);
}

TEST_F(AccessStrategyTest, StoreSkipsWhenTableIsFull) {
  for (std::size_t i = 0; i < entries_.size(); ++i) {
    entries_[i].Init(0x1000 + i, HAND_ZERO, 334);
  }

  const auto repetition_store = [](Key, Depth) { FAIL() << "repetition table should not be updated"; };
  AccessStrategy::Store(context_, SearchResult::MakeUnknown(334, 433), repetition_store);

  for (const Entry& entry : entries_) {
    EXPECT_FALSE(entry.IsFor(context_.board_key, context_.hand));
  }
}

TEST_F(AccessStrategyTest, StoreKeepsRepetitionWhenTableIsFull) {
  for (std::size_t i = 0; i < entries_.size(); ++i) {
    entries_[i].Init(0x1000 + i, HAND_ZERO, 334);
  }

  Key stored_key = 0;
  Depth stored_depth = 0;
  const auto repetition_store = [&](Key key, Depth depth) {
    stored_key = key;
    stored_depth = depth;
  };
  AccessStrategy::Store(context_, SearchResult::MakeRepetition(context_.hand, Depth{7}), repetition_store);

  EXPECT_EQ(stored_key, context_.path_key);
  EXPECT_EQ(stored_depth, Depth{7});
}

TEST_F(AccessStrategyTest, StoreAndRetrieveKeepsProvenLen) {
  const MateLen proven_len{9};
  const auto repetition_store = [](Key, Depth) { FAIL() << "repetition table should not be updated"; };
  const auto repetition_judge = [](Key) { return std::optional<Depth>{}; };
  const auto eval_func = [] { return std::pair<PnDn, PnDn>{1, 1}; };

  AccessStrategy::Store(context_, SearchResult::MakeProven(context_.hand, proven_len, 0), repetition_store);
  const auto retrieved = AccessStrategy::Retrieve<LookupMode::kRelaxed>(context_, repetition_judge, eval_func);

  ASSERT_EQ(retrieved.result.Pn(), 0);
  EXPECT_EQ(retrieved.result.GetProvenData().len, proven_len);
}

TEST_F(AccessStrategyTest, StoreUnknownDoesNotDowngradeProven) {
  const MateLen proven_len{9};
  const auto repetition_store = [](Key, Depth) { FAIL() << "repetition table should not be updated"; };

  AccessStrategy::Store(context_, SearchResult::MakeProven(context_.hand, proven_len, 0), repetition_store);
  AccessStrategy::Store(context_, SearchResult::MakeUnknown(2, 3), repetition_store);

  ASSERT_TRUE(entries_[0].IsFor(context_.board_key, context_.hand));
  EXPECT_TRUE(entries_[0].IsProven());
  EXPECT_EQ(entries_[0].ProvenLen(), proven_len);
}

TEST_F(AccessStrategyTest, StoreRepetitionDoesNotDowngradeProven) {
  const MateLen proven_len{9};
  Key stored_key = 0;
  Depth stored_depth = 0;
  const auto repetition_store = [&](Key key, Depth depth) {
    stored_key = key;
    stored_depth = depth;
  };

  AccessStrategy::Store(context_, SearchResult::MakeProven(context_.hand, proven_len, 0), repetition_store);
  AccessStrategy::Store(context_, SearchResult::MakeRepetition(context_.hand, Depth{7}), repetition_store);

  ASSERT_TRUE(entries_[0].IsFor(context_.board_key, context_.hand));
  EXPECT_TRUE(entries_[0].IsProven());
  EXPECT_FALSE(entries_[0].IsPossibleRepetition());
  EXPECT_EQ(entries_[0].ProvenLen(), proven_len);
  EXPECT_EQ(stored_key, context_.path_key);
  EXPECT_EQ(stored_depth, Depth{7});
}

TEST_F(AccessStrategyTest, StoreNonFinalDoesNotDowngradeDisproven) {
  const auto repetition_store = [](Key, Depth) {};

  AccessStrategy::Store(context_, SearchResult::MakeDisproven(context_.hand), repetition_store);
  AccessStrategy::Store(context_, SearchResult::MakeUnknown(2, 3), repetition_store);
  AccessStrategy::Store(context_, SearchResult::MakeRepetition(context_.hand, Depth{7}), repetition_store);

  ASSERT_TRUE(entries_[0].IsFor(context_.board_key, context_.hand));
  EXPECT_TRUE(entries_[0].IsDisproven());
  EXPECT_FALSE(entries_[0].IsPossibleRepetition());
}

TEST_F(AccessStrategyTest, StoreDisprovenReusesDominatedUnknownEntry) {
  const auto repetition_store = [](Key, Depth) {};
  Context dominated = context_;
  dominated.hand = MakeHand<PAWN>();

  AccessStrategy::Store(dominated, SearchResult::MakeUnknown(2, 3), repetition_store);
  ASSERT_TRUE(entries_[0].IsFor(context_.board_key, dominated.hand));
  AccessStrategy::Store(context_, SearchResult::MakeDisproven(context_.hand), repetition_store);

  ASSERT_TRUE(entries_[0].IsFor(context_.board_key, context_.hand));
  EXPECT_TRUE(entries_[0].IsDisproven());
  EXPECT_TRUE(entries_[1].IsNull());
}

TEST_F(AccessStrategyTest, RetrieveSuperProvenPrefersMoreGeneralProofHand) {
  context_.hand = MakeHand<PAWN, LANCE, GOLD>();
  const Hand specific_hand = MakeHand<PAWN, LANCE>();
  const Hand general_hand = MakeHand<PAWN>();
  const auto repetition_store = [](Key, Depth) { FAIL() << "repetition table should not be updated"; };
  const auto repetition_judge = [](Key) { return std::optional<Depth>{}; };
  const auto eval_func = [] { return std::pair<PnDn, PnDn>{1, 1}; };

  AccessStrategy::Store(context_, SearchResult::MakeProven(specific_hand, MateLen{7}, 0), repetition_store);
  AccessStrategy::Store(context_, SearchResult::MakeProven(general_hand, MateLen{11}, 0), repetition_store);

  const auto retrieved = AccessStrategy::Retrieve<LookupMode::kRelaxed>(context_, repetition_judge, eval_func);

  ASSERT_EQ(retrieved.result.Pn(), 0);
  EXPECT_EQ(retrieved.result.GetProvenData().proof_hand, general_hand);
  EXPECT_EQ(retrieved.result.GetProvenData().len, MateLen{11});
}

TEST_F(AccessStrategyTest, StrictRetrievePrefersShorterExactProofWithoutChangingRelaxedSelection) {
  context_.hand = MakeHand<PAWN, LANCE, GOLD>();
  const Hand general_hand = MakeHand<PAWN>();
  const Hand disproof_hand = MakeHand<PAWN, LANCE, GOLD, SILVER>();
  entries_[0].Init(context_.board_key, general_hand, context_.depth);
  entries_[0].UpdateProven(MateLen{11}, 0);
  entries_[1].Init(context_.board_key, context_.hand, context_.depth);
  entries_[1].UpdateProven(MateLen{7}, 0);
  entries_[2].Init(context_.board_key, disproof_hand, context_.depth);
  entries_[2].UpdateDisproven();
  const auto repetition_judge = [](Key) { return std::optional<Depth>{}; };
  const auto eval_func = [] { return std::pair<PnDn, PnDn>{1, 1}; };

  const auto strict = AccessStrategy::Retrieve<LookupMode::kExactLen>(context_, repetition_judge, eval_func);
  const auto relaxed = AccessStrategy::Retrieve<LookupMode::kRelaxed>(context_, repetition_judge, eval_func);

  ASSERT_EQ(strict.result.Pn(), 0);
  EXPECT_EQ(strict.result.GetProvenData().proof_hand, context_.hand);
  EXPECT_EQ(strict.result.GetProvenData().len, MateLen{7});
  ASSERT_EQ(relaxed.result.Pn(), 0);
  EXPECT_EQ(relaxed.result.GetProvenData().proof_hand, general_hand);
  EXPECT_EQ(relaxed.result.GetProvenData().len, MateLen{11});
}

TEST_F(AccessStrategyTest, StrictRetrievePrefersShorterSuperProof) {
  context_.hand = MakeHand<PAWN, LANCE, GOLD>();
  const Hand general_hand = MakeHand<PAWN>();
  const Hand specific_hand = MakeHand<PAWN, LANCE>();
  entries_[0].Init(context_.board_key, general_hand, context_.depth);
  entries_[0].UpdateProven(MateLen{11}, 0);
  entries_[1].Init(context_.board_key, specific_hand, context_.depth);
  entries_[1].UpdateProven(MateLen{7}, 0);
  const auto repetition_judge = [](Key) { return std::optional<Depth>{}; };
  const auto eval_func = [] { return std::pair<PnDn, PnDn>{1, 1}; };

  const auto retrieved = AccessStrategy::Retrieve<LookupMode::kExactLen>(context_, repetition_judge, eval_func);

  ASSERT_EQ(retrieved.result.Pn(), 0);
  EXPECT_EQ(retrieved.result.GetProvenData().proof_hand, context_.hand);
  EXPECT_EQ(retrieved.result.GetProvenData().len, MateLen{7});
  EXPECT_EQ(retrieved.result.GetProvenData().unused, 1);
}

TEST_F(AccessStrategyTest, StrictRetrievePrefersSmallerEffectiveUnused) {
  context_.hand = MakeHand<PAWN, LANCE>();
  const Hand general_hand = MakeHand<PAWN>();
  entries_[0].Init(context_.board_key, general_hand, context_.depth);
  entries_[0].UpdateProven(MateLen{7}, 1);
  entries_[1].Init(context_.board_key, context_.hand, context_.depth);
  entries_[1].UpdateProven(MateLen{7}, 1);
  const auto repetition_judge = [](Key) { return std::optional<Depth>{}; };
  const auto eval_func = [] { return std::pair<PnDn, PnDn>{1, 1}; };

  const auto retrieved = AccessStrategy::Retrieve<LookupMode::kExactLen>(context_, repetition_judge, eval_func);

  ASSERT_EQ(retrieved.result.Pn(), 0);
  EXPECT_EQ(retrieved.result.GetProvenData().proof_hand, context_.hand);
  EXPECT_EQ(retrieved.result.GetProvenData().len, MateLen{7});
  EXPECT_EQ(retrieved.result.GetProvenData().unused, 1);
}

TEST_F(AccessStrategyTest, StrictRetrieveUsesProtectionAsFinalTieBreaker) {
  context_.hand = MakeHand<PAWN, LANCE>();
  const Hand general_hand = MakeHand<PAWN>();
  entries_[0].Init(context_.board_key, general_hand, context_.depth);
  entries_[0].UpdateProven(MateLen{7}, 0);
  entries_[1].Init(context_.board_key, context_.hand, context_.depth);
  entries_[1].UpdateProven(MateLen{7}, 1, MOVE_NONE, true, context_.protection_generation);

  detail::StrictProvenFinalSelection selection;
  detail::SelectStrictProvenFinal(context_, entries_[0].LoadSnapshot(), selection);
  detail::SelectStrictProvenFinal(context_, entries_[1].LoadSnapshot(), selection);

  ASSERT_TRUE(selection.selected.has_value());
  EXPECT_EQ(selection.selected->hand, context_.hand);
  EXPECT_TRUE(selection.protected_entry);
}

TEST_F(AccessStrategyTest, StoreProvenPreservesShorterSpecificProofHands) {
  context_.hand = MakeHand<PAWN, LANCE, GOLD, SILVER>();
  const Hand specific_lance_hand = MakeHand<PAWN, LANCE>();
  const Hand specific_gold_hand = MakeHand<PAWN, GOLD>();
  const Hand general_hand = MakeHand<PAWN>();
  const Hand unrelated_hand = MakeHand<SILVER>();
  const auto repetition_store = [](Key, Depth) { FAIL() << "repetition table should not be updated"; };

  AccessStrategy::Store(context_, SearchResult::MakeProven(specific_lance_hand, MateLen{7}, 0), repetition_store);
  AccessStrategy::Store(context_, SearchResult::MakeProven(specific_gold_hand, MateLen{9}, 0), repetition_store);
  AccessStrategy::Store(context_, SearchResult::MakeProven(unrelated_hand, MateLen{5}, 0), repetition_store);
  AccessStrategy::Store(context_, SearchResult::MakeProven(general_hand, MateLen{11}, 0), repetition_store);

  std::size_t specific_entries = 0;
  std::size_t general_entries = 0;
  std::size_t unrelated_entries = 0;
  for (const Entry& entry : entries_) {
    if (entry.IsNull() || !entry.IsFor(context_.board_key)) {
      continue;
    }
    if (entry.GetHand() == specific_lance_hand || entry.GetHand() == specific_gold_hand) {
      ++specific_entries;
    }
    if (entry.GetHand() == general_hand) {
      ++general_entries;
    }
    if (entry.GetHand() == unrelated_hand) {
      ++unrelated_entries;
    }
  }

  EXPECT_EQ(specific_entries, 2);
  EXPECT_EQ(general_entries, 1);
  EXPECT_EQ(unrelated_entries, 1);
}

TEST_F(AccessStrategyTest, StoreProvenInheritsMinDepthWhenProofHandDiffersFromCurrentHand) {
  const Hand proof_hand = MakeHand<PAWN>();
  ASSERT_NE(proof_hand, context_.hand);
  entries_[0].Init(context_.board_key, context_.hand, 12);
  entries_[0].UpdateUnknown(12, 2, 3);
  ASSERT_GT(context_.depth, 12);
  const auto repetition_store = [](Key, Depth) { FAIL() << "repetition table should not be updated"; };

  AccessStrategy::Store(context_, SearchResult::MakeProven(proof_hand, MateLen{7}, 0), repetition_store);

  std::size_t proven_entries = 0;
  for (const Entry& entry : entries_) {
    if (entry.IsNull() || !entry.IsFor(context_.board_key)) {
      continue;
    }
    EXPECT_EQ(entry.GetHand(), proof_hand);
    EXPECT_TRUE(entry.IsProven());
    EXPECT_EQ(entry.MinDepth(), 12);
    ++proven_entries;
  }
  EXPECT_EQ(proven_entries, 1);
}

TEST_F(AccessStrategyTest, StoreProvenAggregatesDuplicateUnprotectedEntries) {
  const Hand proof_hand = MakeHand<PAWN>();
  for (std::size_t i = 0; i < 2; ++i) {
    entries_[i].Init(context_.board_key, proof_hand, context_.depth);
    entries_[i].UpdateProven(MateLen{7}, 0);
  }
  const auto repetition_store = [](Key, Depth) { FAIL() << "repetition table should not be updated"; };

  AccessStrategy::Store(context_, SearchResult::MakeProven(proof_hand, MateLen{5}, 0), repetition_store);

  std::size_t proof_entries = 0;
  for (const Entry& entry : entries_) {
    if (!entry.IsNull() && entry.IsFor(context_.board_key, proof_hand)) {
      ++proof_entries;
    }
  }
  EXPECT_EQ(proof_entries, 1);
}

TEST_F(AccessStrategyTest, HighLoadGeneralizationReusesSlotWithoutChangingProbeLength) {
  context_.hand = MakeHand<PAWN, LANCE, GOLD>();
  const Hand specific_lance_hand = MakeHand<PAWN, LANCE>();
  const Hand specific_gold_hand = MakeHand<PAWN, GOLD>();
  const Hand general_hand = MakeHand<PAWN>();
  entries_[0].Init(context_.board_key, specific_lance_hand, context_.depth);
  entries_[0].UpdateProven(MateLen{7}, 0);
  entries_[1].Init(context_.board_key, specific_gold_hand, context_.depth);
  entries_[1].UpdateProven(MateLen{9}, 0);
  for (std::size_t i = 2; i < entries_.size(); ++i) {
    entries_[i].Init(0x1000 + i, HAND_ZERO, context_.depth);
    entries_[i].UpdateUnknown(context_.depth, static_cast<PnDn>(i + 2), static_cast<PnDn>(i + 3), MateLen::Zero());
  }

  const auto repetition_store = [](Key, Depth) { FAIL() << "repetition table should not be updated"; };
  Context skipped_context = context_;
  skipped_context.board_key = 0x2000;
  skipped_context.hand = HAND_ZERO;
  AccessStrategy::Store(skipped_context, SearchResult::MakeUnknown(23, 29), repetition_store);
  EXPECT_FALSE(entries_[0].IsFor(skipped_context.board_key, skipped_context.hand));

  const auto probe_length = [](const Context& context) {
    auto itr = context.range_begin;
    std::size_t scanned = 0;
    for (; scanned < itr.RangeSize() && !itr->IsNull(); ++scanned, ++itr) {
    }
    return scanned;
  };
  const std::size_t scans_before = probe_length(context_);

  AccessStrategy::Store(context_, SearchResult::MakeProven(general_hand, MateLen{5}, 0), repetition_store);

  Context tail_context = context_;
  tail_context.board_key = 0x1000 + entries_.size() - 1;
  tail_context.hand = HAND_ZERO;
  const auto repetition_judge = [](Key) { return std::optional<Depth>{}; };
  const auto eval_func = [] { return std::pair<PnDn, PnDn>{100, 100}; };
  const auto tail_result =
      AccessStrategy::Retrieve<LookupMode::kRelaxed>(tail_context, repetition_judge, eval_func).result;
  EXPECT_EQ(tail_result.Pn(), 11);
  EXPECT_EQ(tail_result.Dn(), 12);

  Context stored_context = context_;
  stored_context.board_key = 0x3000;
  stored_context.hand = HAND_ZERO;
  AccessStrategy::Store(stored_context, SearchResult::MakeUnknown(31, 37), repetition_store);

  const auto stored_result =
      AccessStrategy::Retrieve<LookupMode::kRelaxed>(stored_context, repetition_judge, eval_func).result;
  EXPECT_EQ(stored_result.Pn(), 31);
  EXPECT_EQ(stored_result.Dn(), 37);
  EXPECT_EQ(scans_before, entries_.size());
  EXPECT_EQ(probe_length(context_), scans_before);
}

TEST_F(AccessStrategyTest, StoreProvenPreservesProtectedSameHandAndStoresShorterProofSeparately) {
  const auto repetition_store = [](Key, Depth) { FAIL() << "repetition table should not be updated"; };
  entries_[0].Init(context_.board_key, context_.hand, context_.depth);
  entries_[0].UpdateProtectedProven(MateLen{7}, 0, MOVE_NONE, true);

  AccessStrategy::Store(context_, SearchResult::MakeProven(context_.hand, MateLen{3}, 0), repetition_store);

  EXPECT_TRUE(entries_[0].IsProtected(context_.protection_generation));
  EXPECT_EQ(entries_[0].ProvenLen(), MateLen{7});
  ASSERT_TRUE(entries_[1].IsFor(context_.board_key, context_.hand));
  EXPECT_FALSE(entries_[1].IsProtected(context_.protection_generation));
  EXPECT_EQ(entries_[1].ProvenLen(), MateLen{3});

  const auto repetition_judge = [](Key) { return std::optional<Depth>{}; };
  const auto eval_func = [] { return std::pair<PnDn, PnDn>{1, 1}; };
  const auto retrieved = AccessStrategy::Retrieve<LookupMode::kRelaxed>(context_, repetition_judge, eval_func);
  ASSERT_EQ(retrieved.result.Pn(), 0);
  EXPECT_EQ(retrieved.result.GetProvenData().len, MateLen{3});
}

TEST_F(AccessStrategyTest, StoreProvenDoesNotPreservePreviousGeneration) {
  const auto repetition_store = [](Key, Depth) { FAIL() << "repetition table should not be updated"; };
  entries_[0].Init(context_.board_key, context_.hand, context_.depth);
  entries_[0].UpdateProtectedProven(MateLen{7}, 0, MOVE_NONE, true);
  context_.protection_generation = 2;

  AccessStrategy::Store(context_, SearchResult::MakeProven(context_.hand, MateLen{3}, 0), repetition_store);

  EXPECT_TRUE(entries_[0].IsFor(context_.board_key, context_.hand));
  EXPECT_FALSE(entries_[0].IsProtected(context_.protection_generation));
  EXPECT_EQ(entries_[0].ProvenLen(), MateLen{3});
  EXPECT_TRUE(entries_[1].IsNull());
}

TEST_F(AccessStrategyTest, StoreProvenPreservesProtectedSpecificHandAndStoresGeneralProofSeparately) {
  context_.hand = MakeHand<PAWN, LANCE, GOLD>();
  const Hand specific_hand = MakeHand<PAWN, LANCE>();
  const Hand general_hand = MakeHand<PAWN>();
  const auto repetition_store = [](Key, Depth) { FAIL() << "repetition table should not be updated"; };
  entries_[0].Init(context_.board_key, specific_hand, context_.depth);
  entries_[0].UpdateProtectedProven(MateLen{7}, 0, MOVE_NONE, true);

  AccessStrategy::Store(context_, SearchResult::MakeProven(general_hand, MateLen{9}, 0), repetition_store);

  EXPECT_TRUE(entries_[0].IsFor(context_.board_key, specific_hand));
  EXPECT_TRUE(entries_[0].IsProtected(context_.protection_generation));
  EXPECT_EQ(entries_[0].ProvenLen(), MateLen{7});
  ASSERT_TRUE(entries_[1].IsFor(context_.board_key, general_hand));
  EXPECT_FALSE(entries_[1].IsProtected(context_.protection_generation));
  EXPECT_EQ(entries_[1].ProvenLen(), MateLen{9});
}

namespace {
struct StoredTuple {
  MateLen len;
  PieceCount unused;
  Move pv_move;
};

using StoreFn = void (*)(const Context&, const SearchResult&);

void StoreRegular(const Context& context, const SearchResult& result) {
  AccessStrategy::Store(context, result, [](Key, Depth) { FAIL() << "repetition table should not be updated"; });
}

void StoreProvenUnprotected(const Context& context, const SearchResult& result) {
  AccessStrategy::StoreProvenForPv(context, result, /*is_protected=*/false);
}

void StoreProvenProtected(const Context& context, const SearchResult& result) {
  AccessStrategy::StoreProtected(context, result);
}

SearchResult MakeCandidate(Hand hand, const StoredTuple& t) {
  return SearchResult::MakeProven(hand, t.len, t.unused, t.pv_move);
}
}  // namespace

// 通常保存とPV用の保存で、同一proof handの len と unused の優先順が一致する。
// pv_move は同じ len なら後から来た設定済みの手が勝つため、保存順に依存する。
TEST_F(AccessStrategyTest, SameHandProofCandidatesConvergeLenAndNotUsedAcrossStoreKindsAndOrders) {
  const Move small_move = make_move(SQ_53, SQ_52, B_PAWN);
  const Move large_move = make_move(SQ_54, SQ_53, B_PAWN);
  const std::vector<StoredTuple> candidates{
      {MateLen{7}, 1, large_move}, {MateLen{7}, 0, large_move}, {MateLen{7}, 0, small_move},
      {MateLen{7}, 0, MOVE_NONE},  {MateLen{9}, 0, small_move},
  };
  const StoredTuple best = candidates[2];

  for (const StoreFn store : {StoreRegular, StoreProvenUnprotected, StoreProvenProtected}) {
    std::vector<std::size_t> order(candidates.size());
    std::iota(order.begin(), order.end(), 0);
    do {
      for (Entry& entry : entries_) {
        entry.SetNull();
      }
      for (const std::size_t i : order) {
        store(context_, MakeCandidate(context_.hand, candidates[i]));
      }
      const Entry& entry = entries_[0];
      ASSERT_TRUE(entry.IsFor(context_.board_key, context_.hand));
      EXPECT_EQ(entry.ProvenLen(), best.len);
      EXPECT_EQ(entry.Unused(), best.unused);
      EXPECT_TRUE(entries_[1].IsNull());
    } while (std::next_permutation(order.begin(), order.end()));
  }
}

// 同じ len では、unused が悪くても後から来た設定済みの pv_move が勝つ。
TEST_F(AccessStrategyTest, SameHandProofCandidatesLaterPvMoveWins) {
  const Move small_move = make_move(SQ_53, SQ_52, B_PAWN);
  const Move large_move = make_move(SQ_54, SQ_53, B_PAWN);

  for (const StoreFn store : {StoreRegular, StoreProvenUnprotected, StoreProvenProtected}) {
    for (Entry& entry : entries_) {
      entry.SetNull();
    }
    store(context_, MakeCandidate(context_.hand, {MateLen{7}, 0, small_move}));
    store(context_, MakeCandidate(context_.hand, {MateLen{7}, 1, large_move}));
    const Entry& entry = entries_[0];
    ASSERT_TRUE(entry.IsFor(context_.board_key, context_.hand));
    EXPECT_EQ(entry.ProvenLen(), MateLen{7});
    EXPECT_EQ(entry.Unused(), 0);
    EXPECT_EQ(entry.PvMove16(), Move16{large_move});
  }
}

// 通常保存・PV用の未保護保存・PV用の保護保存を混在させ、全順列で次を確認する。
// - 同一proof handの最良候補（len、unused の最小）がどこかの entry に残る。
// - 保護保存が1回でもあれば、保存の途中経過を通じて保護 entry が失われず、最終的に保護 entry が残る。
// 保護保存の len が既存の未保護 proof より長いときの昇格（replace_unprotected）は、候補順位とは別の明示的な例外
// なので、ここでは保護保存の len を最良の len 以下にして除く。
TEST_F(AccessStrategyTest, SameHandProofCandidatesMixedStoreKindsKeepBestAndProtectionInAllOrders) {
  const Move small_move = make_move(SQ_53, SQ_52, B_PAWN);
  const Move large_move = make_move(SQ_54, SQ_53, B_PAWN);
  struct Step {
    StoreFn store;
    StoredTuple tuple;
    bool stores_protected;
  };
  const std::vector<Step> steps{
      {StoreRegular, {MateLen{9}, 0, small_move}, false},
      {StoreProvenProtected, {MateLen{7}, 1, large_move}, true},
      {StoreProvenUnprotected, {MateLen{7}, 0, large_move}, false},
      {StoreRegular, {MateLen{7}, 0, small_move}, false},
      {StoreProvenProtected, {MateLen{7}, 2, MOVE_NONE}, true},
  };

  const auto count_protected = [&] {
    std::size_t n = 0;
    for (const Entry& entry : entries_) {
      n += entry.IsFor(context_.board_key, context_.hand) && entry.IsProtected(context_.protection_generation);
    }
    return n;
  };

  std::vector<std::size_t> order(steps.size());
  std::iota(order.begin(), order.end(), 0);
  do {
    for (Entry& entry : entries_) {
      entry.SetNull();
    }
    bool protected_stored = false;
    for (const std::size_t i : order) {
      steps[i].store(context_, MakeCandidate(context_.hand, steps[i].tuple));
      protected_stored = protected_stored || steps[i].stores_protected;
      if (protected_stored) {
        EXPECT_GE(count_protected(), 1U);
      }
    }

    MateLen best_len = MateLen::MaxLen();
    PieceCount best_not_used = 0;
    for (const Entry& entry : entries_) {
      if (!entry.IsFor(context_.board_key, context_.hand) || !entry.IsProven()) {
        continue;
      }
      if (entry.ProvenLen() < best_len || (entry.ProvenLen() == best_len && entry.Unused() < best_not_used)) {
        best_len = entry.ProvenLen();
        best_not_used = entry.Unused();
      }
    }
    EXPECT_EQ(best_len, MateLen{7});
    EXPECT_EQ(best_not_used, 0);
  } while (std::next_permutation(order.begin(), order.end()));
}

// 例外の明示: 保護保存（replace_unprotected）は未保護の短い proof を長い proof で置換するため、この場合だけ
// len と unused が保存順に依存する。保護 entry は構築済み PV の参照先であることを優先する。
TEST_F(AccessStrategyTest, ProtectedPromotionExceptionReplacesShorterUnprotectedProof) {
  const Move move = make_move(SQ_53, SQ_52, B_PAWN);

  AccessStrategy::StoreProtected(context_, MakeCandidate(context_.hand, {MateLen{9}, 0, move}));
  StoreRegular(context_, MakeCandidate(context_.hand, {MateLen{7}, 0, move}));
  StoreProvenUnprotected(context_, MakeCandidate(context_.hand, {MateLen{7}, 0, move}));
  EXPECT_TRUE(entries_[0].IsProtected(context_.protection_generation));
  EXPECT_EQ(entries_[0].ProvenLen(), MateLen{7});

  for (Entry& entry : entries_) {
    entry.SetNull();
  }
  StoreProvenUnprotected(context_, MakeCandidate(context_.hand, {MateLen{7}, 0, move}));
  AccessStrategy::StoreProtected(context_, MakeCandidate(context_.hand, {MateLen{9}, 0, move}));
  EXPECT_TRUE(entries_[0].IsProtected(context_.protection_generation));
  EXPECT_EQ(entries_[0].ProvenLen(), MateLen{9});
}

// 複数threadが異なる候補を同時に保存しても、到着順によらず最良の len と unused に収束する。
TEST_F(AccessStrategyTest, SameHandProofCandidatesConvergeLenAndNotUsedUnderConcurrentArrivals) {
  const Move small_move = make_move(SQ_53, SQ_52, B_PAWN);
  const Move large_move = make_move(SQ_54, SQ_53, B_PAWN);
  const std::vector<StoredTuple> candidates{
      {MateLen{9}, 0, small_move}, {MateLen{7}, 1, large_move}, {MateLen{7}, 0, large_move},
      {MateLen{7}, 0, small_move}, {MateLen{7}, 0, MOVE_NONE},  {MateLen{7}, 2, small_move},
  };
  const StoredTuple best = candidates[3];

  // 保護entryは詰み探索の保存から変更されない（既存仕様）ため、保護なし同士と保護あり同士を別々に検証する。
  const std::vector<std::vector<StoreFn>> store_sets{{StoreRegular, StoreProvenUnprotected}, {StoreProvenProtected}};
  constexpr int kRounds = 200;
  for (int round = 0; round < kRounds * static_cast<int>(store_sets.size()); ++round) {
    const std::vector<StoreFn>& stores = store_sets[static_cast<std::size_t>(round) % store_sets.size()];
    for (Entry& entry : entries_) {
      entry.SetNull();
    }
    std::atomic<std::size_t> ready{0};
    std::atomic<bool> start{false};
    std::vector<std::thread> threads;
    for (std::size_t i = 0; i < candidates.size(); ++i) {
      threads.emplace_back([&, i] {
        ready.fetch_add(1);
        while (!start.load()) {
          std::this_thread::yield();
        }
        stores[i % stores.size()](context_, MakeCandidate(context_.hand, candidates[i]));
      });
    }
    while (ready.load() != candidates.size()) {
      std::this_thread::yield();
    }
    start.store(true);
    for (std::thread& thread : threads) {
      thread.join();
    }

    const Entry& entry = entries_[0];
    ASSERT_TRUE(entry.IsFor(context_.board_key, context_.hand)) << "round=" << round;
    EXPECT_EQ(entry.ProvenLen(), best.len) << "round=" << round;
    EXPECT_EQ(entry.Unused(), best.unused) << "round=" << round;
  }
}

TEST_F(AccessStrategyTest, StoreUnknownPreservesProtectedProof) {
  const auto repetition_store = [](Key, Depth) { FAIL() << "repetition table should not be updated"; };
  entries_[0].Init(context_.board_key, context_.hand, context_.depth);
  entries_[0].UpdateProtectedProven(MateLen{7}, 0, MOVE_NONE, true);

  AccessStrategy::Store(context_, SearchResult::MakeUnknown(2, 3), repetition_store);

  EXPECT_TRUE(entries_[0].IsProtected(context_.protection_generation));
  EXPECT_TRUE(entries_[0].IsProven());
  EXPECT_EQ(entries_[0].ProvenLen(), MateLen{7});
  ASSERT_TRUE(entries_[1].IsFor(context_.board_key, context_.hand));
  EXPECT_FALSE(entries_[1].IsProtected(context_.protection_generation));
  EXPECT_EQ(entries_[1].Pn(), 2);
  EXPECT_EQ(entries_[1].Dn(), 3);
}

TEST_F(AccessStrategyTest, StoreProvenForPvUpdatesSameHandToShorterLen) {
  const auto repetition_store = [](Key, Depth) { FAIL() << "repetition table should not be updated"; };

  AccessStrategy::Store(context_, SearchResult::MakeProven(context_.hand, MateLen{9}, 0, MOVE_NONE), repetition_store);
  AccessStrategy::StoreProvenForPv(context_, SearchResult::MakeProven(context_.hand, MateLen{7}, 0, MOVE_NONE), false);

  bool found_short = false;
  bool found_long = false;
  std::size_t found_entries = 0;
  for (const Entry& entry : entries_) {
    if (!entry.IsNull() && entry.IsFor(context_.board_key, context_.hand)) {
      ++found_entries;
      if (entry.SearchedLen() == MateLen{7}) {
        found_short = true;
      }
      if (entry.SearchedLen() == MateLen{9}) {
        found_long = true;
      }
    }
  }

  EXPECT_TRUE(found_short);
  EXPECT_FALSE(found_long);
  EXPECT_EQ(found_entries, 1);
}

TEST_F(AccessStrategyTest, StoreResolveMateStoresZeroLenTerminalAsProtected) {
  AccessStrategy::StoreProtected(context_, SearchResult::MakeProven(context_.hand, MateLen::Zero(), 2, MOVE_NONE),
                                 /*pv_chain_complete=*/true);

  bool found = false;
  for (const Entry& entry : entries_) {
    if (!entry.IsNull() && entry.IsFor(context_.board_key, context_.hand)) {
      found = true;
      EXPECT_TRUE(entry.IsProven());
      EXPECT_TRUE(entry.IsProtected(context_.protection_generation));
      EXPECT_TRUE(entry.IsPvChainComplete());
      EXPECT_EQ(entry.ProvenLen(), MateLen::Zero());
      EXPECT_EQ(entry.Unused(), 2);
    }
  }

  EXPECT_TRUE(found);
}

TEST_F(AccessStrategyTest, StoreResolveMateReusesExistingTombstoneAtHighLoad) {
  for (std::size_t i = 0; i < entries_.size(); ++i) {
    entries_[i].Init(0x1000 + i, HAND_ZERO, context_.depth);
  }
  entries_[3].InvalidateBoardKey();

  AccessStrategy::StoreProtected(context_, SearchResult::MakeProven(context_.hand, MateLen{7}, 0));

  EXPECT_TRUE(entries_[3].IsFor(context_.board_key, context_.hand));
  EXPECT_TRUE(entries_[3].IsProtected(context_.protection_generation));
  EXPECT_EQ(entries_[3].ProvenLen(), MateLen{7});
}

TEST_F(AccessStrategyTest, StoreProvenForPvReusesExistingTombstoneAtHighLoad) {
  const Hand proof_hand = MakeHand<PAWN>();
  for (std::size_t i = 0; i < entries_.size(); ++i) {
    entries_[i].Init(0x1000 + i, HAND_ZERO, context_.depth);
  }
  entries_[3].InvalidateBoardKey();

  AccessStrategy::StoreProvenForPv(context_, SearchResult::MakeProven(proof_hand, MateLen{7}, 0), false);

  EXPECT_TRUE(entries_[3].IsFor(context_.board_key, proof_hand));
  EXPECT_FALSE(entries_[3].IsProtected(context_.protection_generation));
  EXPECT_EQ(entries_[3].ProvenLen(), MateLen{7});
}

TEST_F(AccessStrategyTest, StoreResolveMateUpdatesSameHandAfterExistingTombstone) {
  for (std::size_t i = 0; i < entries_.size(); ++i) {
    entries_[i].Init(0x1000 + i, HAND_ZERO, context_.depth);
  }
  entries_[1].InvalidateBoardKey();
  entries_[6].Init(context_.board_key, context_.hand, context_.depth);
  entries_[6].UpdateProven(MateLen{9}, 0);

  AccessStrategy::StoreProtected(context_, SearchResult::MakeProven(context_.hand, MateLen{7}, 0));

  std::size_t found_entries = 0;
  for (const Entry& entry : entries_) {
    if (entry.IsFor(context_.board_key, context_.hand)) {
      ++found_entries;
    }
  }
  EXPECT_EQ(found_entries, 1);
  EXPECT_TRUE(entries_[1].IsFor(kInvalidKey));
  EXPECT_TRUE(entries_[6].IsProtected(context_.protection_generation));
  EXPECT_EQ(entries_[6].ProvenLen(), MateLen{7});
}

TEST_F(AccessStrategyTest, StoreResolveMateReusesExistingTombstoneAcrossWrapAround) {
  for (std::size_t i = 0; i < entries_.size(); ++i) {
    entries_[i].Init(0x1000 + i, HAND_ZERO, context_.depth);
  }
  entries_[1].InvalidateBoardKey();
  context_.range_begin = {entries_.data() + 8, entries_.data(), entries_.data() + entries_.size()};

  AccessStrategy::StoreProtected(context_, SearchResult::MakeProven(context_.hand, MateLen{7}, 0));

  EXPECT_TRUE(entries_[1].IsFor(context_.board_key, context_.hand));
  EXPECT_TRUE(entries_[1].IsProtected(context_.protection_generation));
  EXPECT_EQ(entries_[1].ProvenLen(), MateLen{7});
}

TEST_F(AccessStrategyTest, StoreProtectedResolveMateRestartsWhenReusedCandidateChanges) {
  const Hand proof_hand = MakeHand<PAWN>();
  entries_[0].Init(context_.board_key, context_.hand, context_.depth);
  entries_[0].UpdateUnknown(context_.depth, 2, 3, MateLen::Zero());
  for (std::size_t i = 1; i < entries_.size(); ++i) {
    entries_[i].Init(0x1000 + i, HAND_ZERO, context_.depth);
  }
  entries_[1].InvalidateBoardKey();

  std::atomic<bool> started{false};
  entries_[1].lock();
  std::thread store_thread{[&] {
    started.store(true, std::memory_order_release);
    AccessStrategy::StoreProvenForPv(context_, SearchResult::MakeProven(proof_hand, MateLen{7}, 0), true);
  }};
  while (!started.load(std::memory_order_acquire)) {
  }

  bool candidate_invalidated = false;
  for (std::size_t retry = 0; retry < 1000000 && !candidate_invalidated; ++retry) {
    {
      const std::lock_guard lock{entries_[0]};
      candidate_invalidated = entries_[0].IsFor(kInvalidKey);
    }
    std::this_thread::yield();
  }
  if (!candidate_invalidated) {
    entries_[1].unlock();
    store_thread.join();
    FAIL() << "ResolveMate store did not reach the blocked probe entry";
    return;
  }

  constexpr Key kReusedKey = 0x2000;
  {
    const std::lock_guard lock{entries_[0]};
    entries_[0].Init(kReusedKey, HAND_ZERO, context_.depth);
  }
  entries_[1].unlock();
  store_thread.join();

  EXPECT_TRUE(entries_[0].IsFor(kReusedKey, HAND_ZERO));
  EXPECT_TRUE(entries_[1].IsFor(context_.board_key, proof_hand));
}

TEST_F(AccessStrategyTest, StoreProvenForPvInvalidatesCurrentHandEntryWhenProofHandExists) {
  const Hand proof_hand = MakeHand<PAWN>();
  entries_[0].Init(context_.board_key, context_.hand, context_.depth);
  entries_[0].UpdateUnknown(context_.depth, 5, 6, MateLen{9});
  entries_[1].Init(context_.board_key, proof_hand, context_.depth);
  entries_[1].UpdateProven(MateLen{9}, 0);

  AccessStrategy::StoreProvenForPv(context_, SearchResult::MakeProven(proof_hand, MateLen{7}, 0), false);

  EXPECT_FALSE(entries_[0].IsNull());
  EXPECT_EQ(entries_[0].GetHand(), context_.hand);
  EXPECT_FALSE(entries_[0].IsFor(context_.board_key));
  EXPECT_TRUE(entries_[1].IsFor(context_.board_key, proof_hand));
  EXPECT_EQ(entries_[1].ProvenLen(), MateLen{7});
}

TEST_F(AccessStrategyTest, StoreProvenForPvPreservesShorterSpecificProofHand) {
  const Hand specific_hand = MakeHand<PAWN, LANCE>();
  const Hand general_hand = MakeHand<PAWN>();
  entries_[0].Init(context_.board_key, specific_hand, context_.depth);
  entries_[0].UpdateProven(MateLen{7}, 0);
  entries_[1].Init(context_.board_key, general_hand, context_.depth);
  entries_[1].UpdateProven(MateLen{11}, 0);

  AccessStrategy::StoreProvenForPv(context_, SearchResult::MakeProven(general_hand, MateLen{9}, 0), false);

  EXPECT_FALSE(entries_[0].IsNull());
  EXPECT_EQ(entries_[0].GetHand(), specific_hand);
  EXPECT_TRUE(entries_[0].IsFor(context_.board_key));
  EXPECT_EQ(entries_[0].ProvenLen(), MateLen{7});
  EXPECT_TRUE(entries_[1].IsFor(context_.board_key, general_hand));
  EXPECT_EQ(entries_[1].ProvenLen(), MateLen{9});
}

TEST_F(AccessStrategyTest, StoreProvenForPvDoesNotReplaceProtectedWithLongerUnprotectedProof) {
  const Hand proof_hand = MakeHand<PAWN>();
  entries_[0].Init(context_.board_key, context_.hand, context_.depth);
  entries_[0].UpdateProtectedProven(MateLen{1}, 0, MOVE_NONE, true);

  AccessStrategy::StoreProvenForPv(context_, SearchResult::MakeProven(proof_hand, MateLen{3}, 0), false);

  EXPECT_TRUE(entries_[0].IsFor(context_.board_key, context_.hand));
  EXPECT_TRUE(entries_[0].IsProtected(context_.protection_generation));
  EXPECT_EQ(entries_[0].ProvenLen(), MateLen{1});
}

TEST_F(AccessStrategyTest, StoreProvenForPvReplacesProtectedWithShorterProtectedProof) {
  const Hand proof_hand = MakeHand<PAWN>();
  entries_[0].Init(context_.board_key, context_.hand, context_.depth);
  entries_[0].UpdateProtectedProven(MateLen{5}, 0, MOVE_NONE, true);

  AccessStrategy::StoreProvenForPv(context_, SearchResult::MakeProven(proof_hand, MateLen{3}, 0), true);

  EXPECT_TRUE(entries_[0].IsFor(context_.board_key, proof_hand));
  EXPECT_TRUE(entries_[0].IsProtected(context_.protection_generation));
  EXPECT_EQ(entries_[0].ProvenLen(), MateLen{3});
}

TEST_F(AccessStrategyTest, StoreProvenForPvReplacesProtectedSameLenWhenEffectiveUnusedImproves) {
  const Hand specific_hand = MakeHand<PAWN, LANCE>();
  const Hand general_hand = MakeHand<PAWN>();
  entries_[0].Init(context_.board_key, specific_hand, context_.depth);
  entries_[0].UpdateProtectedProven(MateLen{5}, 2, MOVE_NONE, true);

  AccessStrategy::StoreProvenForPv(context_, SearchResult::MakeProven(general_hand, MateLen{5}, 0), true);

  EXPECT_TRUE(entries_[0].IsFor(context_.board_key, general_hand));
  EXPECT_TRUE(entries_[0].IsProtected(context_.protection_generation));
  EXPECT_EQ(entries_[0].ProvenLen(), MateLen{5});
  EXPECT_EQ(entries_[0].Unused(), 0);
}

TEST_F(AccessStrategyTest, StoreProvenForPvUpdatesUnusedForSameLen) {
  const Move pv_move = make_move(SQ_53, SQ_52, B_PAWN);
  entries_[0].Init(context_.board_key, context_.hand, context_.depth);
  entries_[0].UpdateProven(MateLen{7}, 3);

  AccessStrategy::StoreProvenForPv(context_, SearchResult::MakeProven(context_.hand, MateLen{7}, 1, pv_move), false);

  EXPECT_TRUE(entries_[0].IsFor(context_.board_key, context_.hand));
  EXPECT_EQ(entries_[0].ProvenLen(), MateLen{7});
  EXPECT_EQ(entries_[0].Unused(), 1);
  EXPECT_EQ(entries_[0].PvMove16(), Move16{pv_move});
}

TEST_F(AccessStrategyTest, UnprotectedProofRecordsKeepHandLengthFrontierInBothInsertionOrders) {
  const Hand general = MakeHand<PAWN>();
  const Hand specific = MakeHand<PAWN, LANCE>();
  const Hand incomparable = MakeHand<SILVER>();
  context_.hand = MakeHand<PAWN, LANCE, SILVER>();
  const auto repetition_store = [](Key, Depth) { FAIL() << "unexpected repetition write"; };
  struct Case {
    Hand first_hand;
    unsigned first_len;
    Hand second_hand;
    unsigned second_len;
    std::size_t count;
    PieceCount first_unused{0};
    PieceCount second_unused{0};
  };
  const std::array<Case, 11> cases{{
      {general, 7, specific, 11, 1},
      {general, 7, specific, 7, 2},
      {general, 11, specific, 7, 2},
      {general, 11, specific, 11, 2},
      {general, 7, incomparable, 7, 2},
      {general, 7, incomparable, 11, 2},
      {general, 11, incomparable, 7, 2},
      {general, 7, general, 11, 1},
      {general, 7, general, 7, 1},
      {general, 7, specific, 7, 1, 0, 1},
      {general, 7, specific, 7, 2, 1, 0},
  }};
  for (bool resolve_mate : {false, true}) {
    for (bool reverse : {false, true}) {
      for (const auto& test : cases) {
        SCOPED_TRACE(::testing::Message{} << "resolve_mate=" << resolve_mate << " reverse=" << reverse
                                          << " first=" << test.first_hand << '/' << test.first_len
                                          << " second=" << test.second_hand << '/' << test.second_len);
        for (auto& entry : entries_) {
          entry.SetNull();
        }
        const auto store = [&](Hand hand, unsigned len, PieceCount unused) {
          const auto result = SearchResult::MakeProven(hand, MateLen{len}, unused);
          if (resolve_mate) {
            AccessStrategy::StoreProvenForPv(context_, result, false);
          } else {
            AccessStrategy::Store(context_, result, repetition_store);
          }
        };
        store(reverse ? test.second_hand : test.first_hand, reverse ? test.second_len : test.first_len,
              reverse ? test.second_unused : test.first_unused);
        store(reverse ? test.first_hand : test.second_hand, reverse ? test.first_len : test.second_len,
              reverse ? test.first_unused : test.second_unused);
        std::size_t count = 0;
        for (const auto& entry : entries_) {
          count += !entry.IsNull() && entry.IsFor(context_.board_key);
        }
        EXPECT_EQ(count, test.count);
        const auto lookup = AccessStrategy::Retrieve<LookupMode::kExactLen>(
            context_, [](Key) { return std::optional<Depth>{}; }, [] { return std::pair<PnDn, PnDn>{1, 1}; });
        ASSERT_EQ(lookup.result.Pn(), 0);
        EXPECT_EQ(lookup.result.GetProvenData().len, MateLen{std::min(test.first_len, test.second_len)});
      }
    }
  }
}

TEST_F(AccessStrategyTest, UnknownSearchedLengthCannotDominateProvenRecord) {
  const Hand general = MakeHand<PAWN>();
  const Hand specific = MakeHand<PAWN, LANCE>();
  entries_[0].Init(context_.board_key, general, context_.depth);
  entries_[0].UpdateUnknown(context_.depth, 2, 3, MateLen{1});
  AccessStrategy::Store(context_, SearchResult::MakeProven(specific, MateLen{7}, 0), [](Key, Depth) {});
  ASSERT_TRUE(entries_[1].IsFor(context_.board_key, specific));
  EXPECT_EQ(entries_[1].ProvenLen(), MateLen{7});
}

TEST_F(AccessStrategyTest, ProtectedPvPromotionReplacesShorterUnprotectedSpecificProof) {
  const Hand specific = MakeHand<PAWN, LANCE>();
  const Hand general = MakeHand<PAWN>();
  const Move move = make_move(SQ_53, SQ_52, B_PAWN);
  entries_[0].Init(context_.board_key, specific, context_.depth);
  entries_[0].UpdateProven(MateLen{7}, 0);

  AccessStrategy::StoreProtected(context_, SearchResult::MakeProven(general, MateLen{9}, 0, move), true);

  ASSERT_TRUE(entries_[0].IsFor(context_.board_key, general));
  EXPECT_EQ(entries_[0].ProvenLen(), MateLen{9});
  EXPECT_TRUE(entries_[0].IsProtected(context_.protection_generation));
  EXPECT_TRUE(entries_[0].IsPvChainComplete());
  EXPECT_EQ(entries_[0].PvMove16(), Move16{move});
  // 短い数値上界より完成PV tupleを優先する従来の昇格規則。
  EXPECT_TRUE(entries_[1].IsNull());
}

TEST_F(AccessStrategyTest, ProtectedNewPvRecordIsKeptBesideNumericallyDominatingProof) {
  const Hand general = MakeHand<PAWN>();
  const Hand specific = MakeHand<PAWN, LANCE>();
  const Move move = make_move(SQ_53, SQ_52, B_PAWN);
  entries_[0].Init(context_.board_key, general, context_.depth);
  entries_[0].UpdateProven(MateLen{3}, 0);
  AccessStrategy::StoreProtected(context_, SearchResult::MakeProven(specific, MateLen{7}, 0, move), true);
  ASSERT_TRUE(entries_[1].IsFor(context_.board_key, specific));
  EXPECT_TRUE(entries_[1].IsProtected(context_.protection_generation));
  EXPECT_TRUE(entries_[1].IsPvChainComplete());
  EXPECT_EQ(entries_[1].ProvenLen(), MateLen{7});
  EXPECT_EQ(entries_[1].PvMove16(), Move16{move});
  EXPECT_EQ(entries_[0].ProvenLen(), MateLen{3});
}

TEST_F(AccessStrategyTest, UnprotectedDominanceScanDoesNotInvalidateReusedEntry) {
  const Hand proof_hand = MakeHand<PAWN>();
  entries_[0].Init(context_.board_key, context_.hand, context_.depth);
  entries_[0].UpdateUnknown(context_.depth, 2, 3);
  entries_[1].Init(0x1001, HAND_ZERO, context_.depth);
  entries_[1].InvalidateBoardKey();
  entries_[1].lock();
  std::atomic<bool> started{false};
  std::thread worker{[&] {
    started.store(true, std::memory_order_release);
    AccessStrategy::StoreProvenForPv(context_, SearchResult::MakeProven(proof_hand, MateLen{7}, 0), false);
  }};
  while (!started.load(std::memory_order_acquire)) {
  }
  {
    const std::lock_guard lock{entries_[0]};
    entries_[0].Init(0x2000, HAND_ZERO, context_.depth);
  }
  entries_[1].unlock();
  worker.join();
  EXPECT_TRUE(entries_[0].IsFor(0x2000, HAND_ZERO));
  EXPECT_TRUE(entries_[1].IsFor(context_.board_key, proof_hand));
}

TEST_F(AccessStrategyTest, SameLengthGeneralizationKeepsUnusedQualityForStrongerFutureQueries) {
  const Hand general = MakeHand<PAWN>();
  const Hand specific = MakeHand<PAWN, LANCE>();
  const auto store = [&](Hand hand) {
    context_.hand = hand;
    AccessStrategy::Store(context_, SearchResult::MakeProven(hand, MateLen{7}, 0), [](Key, Depth) {});
  };
  for (bool reverse : {false, true}) {
    for (auto& entry : entries_) {
      entry.SetNull();
    }
    store(reverse ? general : specific);
    store(reverse ? specific : general);
    context_.hand = specific;
    const auto lookup = AccessStrategy::Retrieve<LookupMode::kExactLen>(
        context_, [](Key) { return std::optional<Depth>{}; }, [] { return std::pair<PnDn, PnDn>{1, 1}; });
    ASSERT_EQ(lookup.result.Pn(), 0);
    EXPECT_EQ(lookup.result.GetProvenData().len, MateLen{7});
    EXPECT_EQ(lookup.result.GetProvenData().unused, 0);
    std::size_t count = 0;
    for (const auto& entry : entries_) {
      count += !entry.IsNull() && entry.IsFor(context_.board_key);
    }
    EXPECT_EQ(count, 2);
  }
}

}  // namespace komori::tt
