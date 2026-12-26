#include "komori/tt/transposition_table.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_set>
#include <vector>

#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <types.h>

#include "komori/shogi/typedefs.hpp"
#include "komori/tt/accessor.hpp"
#include "test_lib.hpp"

namespace komori::tt {
using testing::Return;

namespace {
struct RegularTableMock {
  MOCK_METHOD(void, Resize, (std::size_t));
  MOCK_METHOD(void, Clear, ());
  MOCK_METHOD(void, AdvanceProtectionGeneration, ());
  MOCK_METHOD(ProtectionGeneration, CurrentProtectionGeneration, (), (const));
  MOCK_METHOD(CandidateRange, Candidates, (), (const));
  MOCK_METHOD(double, CalculateHashRate, (), (const));
};

struct RepetitionTableMock {
  MOCK_METHOD(void, Resize, (std::uint32_t));
  MOCK_METHOD(void, Clear, ());
  MOCK_METHOD(void, NewSearch, ());
  MOCK_METHOD(void, Insert, (Key, Depth));
  MOCK_METHOD((std::optional<Depth>), Contains, (Key), (const));
  MOCK_METHOD(double, CalculateHashRate, (), (const));
};

struct AccessStrategyMock {
  MOCK_METHOD(RetrieveResult,
              RetrieveMock,
              (const Context&,
               LookupMode,
               (std::function<std::optional<Depth>(Key)>),
               (std::function<std::pair<PnDn, PnDn>()>)));
  MOCK_METHOD(RetrieveResult,
              RetrieveLenMock,
              (const Context&,
               LookupMode,
               MateLen,
               (std::function<std::optional<Depth>(Key)>),
               (std::function<std::pair<PnDn, PnDn>()>)));
  MOCK_METHOD(std::optional<MateLen>, JudgeIfProvenWithoutMock, (const Context&, PieceType));
  MOCK_METHOD(void, StoreMock, (const Context&, const SearchResult&, (std::function<void(Key, Depth)>)));
  MOCK_METHOD(void, StoreProtectedMock, (const Context&, const SearchResult&, bool, bool));
  MOCK_METHOD(void, StoreProvenForPvMock, (const Context&, const SearchResult&, bool));

  template <LookupMode S>
  static RetrieveResult Retrieve(const Context& context,
                                 std::function<std::optional<Depth>(Key)> repetition_judge,
                                 std::function<std::pair<PnDn, PnDn>()> eval_func) {
    return instance_->RetrieveMock(context, S, std::move(repetition_judge), std::move(eval_func));
  }
  template <LookupMode S>
  static RetrieveResult Retrieve(const Context& context,
                                 MateLen len,
                                 std::function<std::optional<Depth>(Key)> repetition_judge,
                                 std::function<std::pair<PnDn, PnDn>()> eval_func) {
    return instance_->RetrieveLenMock(context, S, len, std::move(repetition_judge), std::move(eval_func));
  }
  static std::optional<MateLen> JudgeIfProvenWithout(const Context& context, PieceType pr) {
    return instance_->JudgeIfProvenWithoutMock(context, pr);
  }
  static void Store(const Context& context,
                    const SearchResult& result,
                    std::function<void(Key, Depth)> repetition_store) {
    instance_->StoreMock(context, result, std::move(repetition_store));
  }
  static void StoreProtected(const Context& context,
                             const SearchResult& result,
                             bool pv_chain_complete,
                             bool replace_complete) {
    instance_->StoreProtectedMock(context, result, pv_chain_complete, replace_complete);
  }
  static void StoreProvenForPv(const Context& context, const SearchResult& result, bool is_protected) {
    instance_->StoreProvenForPvMock(context, result, is_protected);
  }

  static std::optional<AccessStrategyMock> instance_;
};
std::optional<AccessStrategyMock> AccessStrategyMock::instance_{};

class TranspositionTableTest : public testing::Test {
 protected:
  void SetUp() override {
    AccessStrategyMock::instance_.emplace();
    ON_CALL(tt_.GetRegularTable(), CurrentProtectionGeneration).WillByDefault(Return(kInitialProtectionGeneration));
  }

  void TearDown() override { AccessStrategyMock::instance_.reset(); }

  detail::TranspositionTableImpl<AccessStrategyMock,
                                 testing::NiceMock<RegularTableMock>,
                                 testing::NiceMock<RepetitionTableMock> >
      tt_;
  ::TestNode test_node_{"4k4/9/4G4/9/9/9/9/9/9 b P2r2b3g4s4n4l17p 1", NodeType::kOrNode};
  Move move_{make_move_drop(PAWN, SQ_52, BLACK)};
};
}  // namespace

TEST_F(TranspositionTableTest, Resize) {
  const std::uint32_t usi_hash_mb = 334;

  std::size_t n = 1;
  std::size_t m = 1;
  EXPECT_CALL(tt_.GetRegularTable(), Resize).WillOnce([&](std::size_t a) { n = a; });
  EXPECT_CALL(tt_.GetRepetitionTable(), Resize).WillOnce([&](std::uint32_t b) { m = b; });
  tt_.Resize(usi_hash_mb);

  EXPECT_NEAR((n + m), usi_hash_mb * 1024 * 1024, 100);
  EXPECT_NEAR((n + m) * detail::kRegularRepetitionRatio, n, 100);
}

TEST_F(TranspositionTableTest, NewSearch) {
  EXPECT_CALL(tt_.GetRegularTable(), Clear).Times(0);
  EXPECT_CALL(tt_.GetRepetitionTable(), NewSearch).Times(1);
  tt_.NewSearch();
}

TEST_F(TranspositionTableTest, NewSearchClearsPvIntegrityFailureOnlyAfterWorkersStop) {
  tt_.MarkPvIntegrityFailure();
  ASSERT_TRUE(tt_.PvIntegrityFailed());
  EXPECT_CALL(tt_.GetRegularTable(), Clear).Times(1);
  EXPECT_CALL(tt_.GetRepetitionTable(), Clear).Times(1);
  EXPECT_CALL(tt_.GetRepetitionTable(), NewSearch).Times(1);
  tt_.NewSearch();
  EXPECT_FALSE(tt_.PvIntegrityFailed());
}

TEST_F(TranspositionTableTest, Clear) {
  EXPECT_CALL(tt_.GetRegularTable(), Clear).Times(1);
  EXPECT_CALL(tt_.GetRepetitionTable(), Clear).Times(1);
  tt_.Clear();
}

TEST_F(TranspositionTableTest, MemoDefinitionProofsRemainUntilClear) {
  EXPECT_FALSE(tt_.MemoDefinitionProofsMayRemain());
  tt_.MarkMemoDefinitionProofs();
  EXPECT_CALL(tt_.GetRepetitionTable(), NewSearch).Times(1);
  tt_.NewSearch();
  EXPECT_TRUE(tt_.MemoDefinitionProofsMayRemain());
  EXPECT_CALL(tt_.GetRegularTable(), Clear).Times(1);
  EXPECT_CALL(tt_.GetRepetitionTable(), Clear).Times(1);
  tt_.Clear();
  EXPECT_FALSE(tt_.MemoDefinitionProofsMayRemain());
}

TEST_F(TranspositionTableTest, AdvanceProtectionGeneration) {
  EXPECT_CALL(tt_.GetRegularTable(), AdvanceProtectionGeneration).Times(1);
  tt_.AdvanceProtectionGeneration();
}

TEST_F(TranspositionTableTest, Retrieve) {
  testing::MockFunction<std::pair<PnDn, PnDn>()> eval_func;
  constexpr ProtectionGeneration kGeneration = 42;

  Context context_in;
  LookupMode strategy_in;

  EXPECT_CALL(tt_.GetRegularTable(), CurrentProtectionGeneration).WillOnce(Return(kGeneration));
  EXPECT_CALL(eval_func, Call()).WillOnce(Return(std::make_pair(PnDn{1}, PnDn{1})));
  EXPECT_CALL(tt_.GetRepetitionTable(), Contains(0x334)).WillOnce(Return(std::nullopt));
  EXPECT_CALL(*AccessStrategyMock::instance_, RetrieveMock)
      .WillOnce(
          testing::Invoke([&](const Context& context, LookupMode strategy, auto repetition_judge, auto eval_func) {
            context_in = context;
            strategy_in = strategy;
            repetition_judge(0x334);
            eval_func();
            return RetrieveResult{};
          }));
  tt_.Retrieve<LookupMode::kExactLen>(*test_node_, eval_func.AsStdFunction());
  testing::Mock::VerifyAndClearExpectations(&*AccessStrategyMock::instance_);

  EXPECT_EQ(context_in.board_key, test_node_->BoardKey());
  EXPECT_EQ(context_in.path_key, test_node_->GetPathKey());
  EXPECT_EQ(context_in.hand, test_node_->OrHand());
  EXPECT_EQ(context_in.depth, test_node_->GetDepth());
  EXPECT_EQ(context_in.protection_generation, kGeneration);
  EXPECT_EQ(strategy_in, LookupMode::kExactLen);
}

TEST_F(TranspositionTableTest, RetrieveAfter) {
  Context context_in;

  EXPECT_CALL(*AccessStrategyMock::instance_, RetrieveMock)
      .WillOnce(testing::Invoke([&](const Context& context, auto, auto, auto) {
        context_in = context;
        return RetrieveResult{};
      }));
  tt_.RetrieveAfter<LookupMode::kRelaxed>(*test_node_, move_);
  testing::Mock::VerifyAndClearExpectations(&*AccessStrategyMock::instance_);

  EXPECT_EQ(context_in.board_key, test_node_->BoardKeyAfter(move_));
  EXPECT_EQ(context_in.path_key, test_node_->PathKeyAfter(move_));
  EXPECT_EQ(context_in.hand, test_node_->OrHandAfter(move_));
  EXPECT_EQ(context_in.depth, test_node_->GetDepth() + 1);
}

TEST_F(TranspositionTableTest, RetrieveAfterWithCachedChildState) {
  constexpr ProtectionGeneration kGeneration = 42;
  Context context_in;
  const Key board_key = test_node_->BoardKeyAfter(move_);
  const Hand hand = test_node_->OrHandAfter(move_);
  const MateLen len{9};
  EXPECT_CALL(tt_.GetRegularTable(), CurrentProtectionGeneration).WillOnce(Return(kGeneration));
  EXPECT_CALL(tt_.GetRegularTable(), Candidates()).Times(1);
  EXPECT_CALL(*AccessStrategyMock::instance_, RetrieveLenMock)
      .WillOnce(testing::Invoke([&](const Context& context, LookupMode strategy, MateLen child_len, auto, auto) {
        context_in = context;
        EXPECT_EQ(strategy, LookupMode::kExactLen);
        EXPECT_EQ(child_len, len - 1);
        return RetrieveResult{};
      }));
  tt_.RetrieveAfter<LookupMode::kExactLen>(*test_node_, move_, len, board_key, hand,
                                           [] { return std::make_pair(PnDn{1}, PnDn{1}); });

  EXPECT_EQ(context_in.board_key, board_key);
  EXPECT_EQ(context_in.path_key, test_node_->PathKeyAfter(move_));
  EXPECT_EQ(context_in.hand, hand);
  EXPECT_EQ(context_in.depth, test_node_->GetDepth() + 1);
  EXPECT_EQ(context_in.protection_generation, kGeneration);
}

TEST_F(TranspositionTableTest, JudgeIfProvenWithout) {
  Context context_in;
  PieceType pr_in;

  EXPECT_CALL(*AccessStrategyMock::instance_, JudgeIfProvenWithoutMock)
      .WillOnce(testing::Invoke([&](const Context& context, PieceType pr) {
        context_in = context;
        pr_in = pr;
        return MateLen{334};
      }));
  tt_.JudgeIfProvenWithout(*test_node_, PAWN);
  testing::Mock::VerifyAndClearExpectations(&*AccessStrategyMock::instance_);

  EXPECT_EQ(context_in.board_key, test_node_->BoardKey());
  EXPECT_EQ(context_in.path_key, test_node_->GetPathKey());
  EXPECT_EQ(context_in.hand, test_node_->OrHand());
  EXPECT_EQ(context_in.depth, test_node_->GetDepth());
  EXPECT_EQ(pr_in, PAWN);
}

TEST_F(TranspositionTableTest, Store) {
  SearchResult result{SearchResult::MakeProven(test_node_->OrHand(), MateLen{334}, 0, move_)};

  Context context_in;
  SearchResult result_in;

  EXPECT_CALL(tt_.GetRepetitionTable(), Insert(0x334, Depth{1})).WillOnce(Return());
  EXPECT_CALL(*AccessStrategyMock::instance_, StoreMock)
      .WillOnce(testing::Invoke([&](const Context& context, const SearchResult& result, auto repetition_store) {
        context_in = context;
        result_in = result;
        repetition_store(0x334, Depth{1});
      }));
  tt_.Store(*test_node_, result);
  testing::Mock::VerifyAndClearExpectations(&*AccessStrategyMock::instance_);

  EXPECT_EQ(context_in.board_key, test_node_->BoardKey());
  EXPECT_EQ(context_in.path_key, test_node_->GetPathKey());
  EXPECT_EQ(context_in.hand, test_node_->OrHand());
  EXPECT_EQ(context_in.depth, test_node_->GetDepth());
  EXPECT_EQ(result_in.GetProvenData().len, MateLen{334});
  EXPECT_EQ(result_in.GetProvenData().pv_move, move_);
}

TEST_F(TranspositionTableTest, StoreAfter) {
  SearchResult result{SearchResult::MakeProven(test_node_->OrHandAfter(move_), MateLen{334}, 0, move_)};

  Context context_in;
  SearchResult result_in;

  EXPECT_CALL(tt_.GetRepetitionTable(), Insert(0x334, Depth{1})).WillOnce(Return());
  EXPECT_CALL(*AccessStrategyMock::instance_, StoreMock)
      .WillOnce(testing::Invoke([&](const Context& context, const SearchResult& result, auto repetition_store) {
        context_in = context;
        result_in = result;
        repetition_store(0x334, Depth{1});
      }));
  tt_.StoreAfter(*test_node_, move_, result);
  testing::Mock::VerifyAndClearExpectations(&*AccessStrategyMock::instance_);

  EXPECT_EQ(context_in.board_key, test_node_->BoardKeyAfter(move_));
  EXPECT_EQ(context_in.path_key, test_node_->PathKeyAfter(move_));
  EXPECT_EQ(context_in.hand, test_node_->OrHandAfter(move_));
  EXPECT_EQ(context_in.depth, test_node_->GetDepth() + 1);
  EXPECT_EQ(result_in.GetProvenData().len, MateLen{334});
  EXPECT_EQ(result_in.GetProvenData().pv_move, move_);
}

TEST_F(TranspositionTableTest, StoreAfterWithCachedChildKey) {
  constexpr ProtectionGeneration kGeneration = 42;
  const Key board_key = test_node_->BoardKeyAfter(move_);
  const Hand hand = test_node_->OrHandAfter(move_);
  const auto result = SearchResult::MakeProven(hand, MateLen{7}, 0, move_);
  Context context_in;
  EXPECT_CALL(tt_.GetRegularTable(), CurrentProtectionGeneration).WillOnce(Return(kGeneration));
  EXPECT_CALL(tt_.GetRegularTable(), Candidates()).Times(1);
  EXPECT_CALL(tt_.GetRepetitionTable(), Insert(0x334, Depth{1})).WillOnce(Return());
  EXPECT_CALL(*AccessStrategyMock::instance_, StoreMock)
      .WillOnce(testing::Invoke([&](const Context& context, const SearchResult& stored, auto repetition_store) {
        context_in = context;
        EXPECT_EQ(stored.GetProvenData().len, MateLen{7});
        repetition_store(0x334, Depth{1});
      }));
  tt_.StoreAfter(*test_node_, move_, result, board_key);
  EXPECT_EQ(context_in.board_key, board_key);
  EXPECT_EQ(context_in.path_key, test_node_->PathKeyAfter(move_));
  EXPECT_EQ(context_in.hand, hand);
  EXPECT_EQ(context_in.depth, test_node_->GetDepth() + 1);
  EXPECT_EQ(context_in.protection_generation, kGeneration);
}

#ifndef NDEBUG
TEST_F(TranspositionTableTest, StoreAfterRejectsMismatchedChildKey) {
  const auto result = SearchResult::MakeProven(test_node_->OrHandAfter(move_), MateLen{7}, 0);
  const Key wrong_key = test_node_->BoardKeyAfter(move_) ^ Key { 1 };
  EXPECT_DEATH_IF_SUPPORTED(tt_.StoreAfter(*test_node_, move_, result, wrong_key), "board_key");
}
#endif

TEST_F(TranspositionTableTest, StoreProtected) {
  SearchResult result{SearchResult::MakeProven(test_node_->OrHand(), MateLen{334}, 0, move_)};

  Context context_in;
  SearchResult result_in;

  EXPECT_CALL(tt_.GetRepetitionTable(), Insert).Times(0);
  EXPECT_CALL(*AccessStrategyMock::instance_, StoreProtectedMock)
      .WillOnce(testing::Invoke(
          [&](const Context& context, const SearchResult& result, bool pv_chain_complete, bool replace_complete) {
            context_in = context;
            result_in = result;
            EXPECT_FALSE(pv_chain_complete);
            EXPECT_FALSE(replace_complete);
          }));
  tt_.StoreProtected(*test_node_, result);
  testing::Mock::VerifyAndClearExpectations(&*AccessStrategyMock::instance_);

  EXPECT_EQ(context_in.board_key, test_node_->BoardKey());
  EXPECT_EQ(context_in.path_key, test_node_->GetPathKey());
  EXPECT_EQ(context_in.hand, test_node_->OrHand());
  EXPECT_EQ(context_in.depth, test_node_->GetDepth());
  EXPECT_EQ(result_in.GetProvenData().len, MateLen{334});
  EXPECT_EQ(result_in.GetProvenData().pv_move, move_);
}

TEST_F(TranspositionTableTest, StoreProvenForPv) {
  SearchResult result{SearchResult::MakeProven(test_node_->OrHand(), MateLen{334}, 0, move_)};

  Context context_in;
  SearchResult result_in;
  bool is_protected_in = true;

  EXPECT_CALL(tt_.GetRepetitionTable(), Insert).Times(0);
  EXPECT_CALL(*AccessStrategyMock::instance_, StoreProvenForPvMock)
      .WillOnce(testing::Invoke([&](const Context& context, const SearchResult& result, bool is_protected) {
        context_in = context;
        result_in = result;
        is_protected_in = is_protected;
      }));
  tt_.StoreProvenForPv(*test_node_, result, false);
  testing::Mock::VerifyAndClearExpectations(&*AccessStrategyMock::instance_);

  EXPECT_EQ(context_in.board_key, test_node_->BoardKey());
  EXPECT_EQ(context_in.path_key, test_node_->GetPathKey());
  EXPECT_EQ(context_in.hand, test_node_->OrHand());
  EXPECT_EQ(context_in.depth, test_node_->GetDepth());
  EXPECT_FALSE(is_protected_in);
  EXPECT_EQ(result_in.GetProvenData().len, MateLen{334});
  EXPECT_EQ(result_in.GetProvenData().pv_move, move_);
}

TEST(TranspositionTableRealTest, StoreRetrieveRestoresNonDropPvMove) {
  TestNode n{"2p1k1g2/1s3p1s1/4PP3/2R1L1R2/9/9/9/9/9 b L2b3g2s4n2l14p 1", NodeType::kOrNode};
  const Move pv_move = make_move(SQ_53, SQ_52, B_PAWN);
  TranspositionTable tt;
  tt.Resize(16);

  tt.Store(*n, SearchResult::MakeProven(n->OrHand(), MateLen{7}, 0, pv_move));
  const auto result = tt.Retrieve<LookupMode::kExactLen>(*n).result;

  ASSERT_EQ(result.Pn(), 0);
  EXPECT_EQ(result.GetProvenData().len, MateLen{7});
  EXPECT_EQ(result.GetProvenData().pv_move, pv_move);
}

TEST(TranspositionTableRealTest, ForEachEntryAfterUsesChildContextWithoutAdvancingNode) {
  TestNode n{"2p1k1g2/1s3p1s1/4PP3/2R1L1R2/9/9/9/9/9 b L2b3g2s4n2l14p 1", NodeType::kOrNode};
  const Move move = make_move(SQ_53, SQ_52, B_PAWN);
  const Depth parent_depth = n->GetDepth();
  const Key parent_board_key = n->BoardKey();
  const Key child_board_key = n->BoardKeyAfter(move);
  const Key child_path_key = n->PathKeyAfter(move);
  const Hand child_hand = n->OrHandAfter(move);
  TranspositionTable tt;
  tt.Resize(16);
  tt.StoreAfter(*n, move, SearchResult::MakeProven(child_hand, MateLen{7}, 0));

  bool found = false;
  tt.ForEachEntryAfter(*n, move, [&](const Context& context, const EntrySnapshot& entry, std::size_t) {
    if (!entry.IsFor(child_board_key, child_hand)) {
      return;
    }
    found = true;
    EXPECT_EQ(context.board_key, child_board_key);
    EXPECT_EQ(context.path_key, child_path_key);
    EXPECT_EQ(context.hand, child_hand);
    EXPECT_EQ(context.depth, parent_depth + 1);
    EXPECT_TRUE(entry.IsProven());
  });
  EXPECT_TRUE(found);
  EXPECT_EQ(n->GetDepth(), parent_depth);
  EXPECT_EQ(n->BoardKey(), parent_board_key);
}

TEST(TranspositionTableRealTest, ImmutableCacheChargesLookupAndEntryAndReusesNoPhysicalReads) {
  TestNode n{"4k4/9/9/9/9/9/9/9/4K4 b L 1", NodeType::kOrNode};
  TranspositionTable tt;
  tt.Resize(1);
  tt.StoreProtected(*n, SearchResult::MakeProven(n->OrHand(), MateLen{7}, 0));
  ImmutableDebugSnapshotCache cache;
  std::uint64_t consumed = 0;
  std::uint64_t physical = 0;
  auto consume = [&] {
    ++consumed;
    return true;
  };
  auto observe = [&](const Entry*) { ++physical; };
  auto select = [](const Context&, const EntrySnapshot&) { return true; };
  ASSERT_TRUE(tt.ForEachImmutableEntryBudgeted(*n, cache, consume, select, observe));
  ASSERT_GT(physical, 0U);
  EXPECT_EQ(consumed, physical + 1);
  consumed = 0;
  physical = 0;
  ASSERT_TRUE(tt.ForEachImmutableEntryBudgeted(*n, cache, consume, select, observe));
  EXPECT_EQ(physical, 0U);
  EXPECT_EQ(cache.hits, 1U);
  EXPECT_EQ(cache.cached_entry_reads, 1U);
  EXPECT_EQ(consumed, 2U);
  std::uint64_t evaluated = 0;
  consumed = 0;
  EXPECT_FALSE(tt.ForEachImmutableEntryBudgeted(
      *n, cache, [&] { return ++consumed <= 1; },
      [&](const Context&, const EntrySnapshot&) {
        ++evaluated;
        return true;
      },
      observe));
  EXPECT_EQ(evaluated, 0U);  // cache hitでも実entry評価の予算停止を守る。
}

TEST(TranspositionTableRealTest, ImmutableCacheSelectsFreshCurrentHandFromRawSnapshots) {
  TestNode one{"4k4/9/9/9/9/9/9/9/4K4 b L 1", NodeType::kOrNode};
  TestNode two{"4k4/9/9/9/9/9/9/9/4K4 b 2L 1", NodeType::kOrNode};
  ASSERT_EQ(one->Pos().state()->board_key(), two->Pos().state()->board_key());
  TranspositionTable tt;
  tt.Resize(1);
  tt.StoreProtected(*one, SearchResult::MakeProven(one->OrHand(), MateLen{7}, 0));
  tt.StoreProtected(*two, SearchResult::MakeProven(two->OrHand(), MateLen{3}, 0));
  ImmutableDebugSnapshotCache cache;
  auto choose = [&](Node& node) {
    detail::StrictProvenFinalSelection selection;
    EXPECT_TRUE(tt.ForEachImmutableEntryBudgeted(
        node, cache, kAlwaysTrue,
        [&](const Context& context, const EntrySnapshot& entry) {
          EXPECT_EQ(context.hand, node.OrHand());
          EXPECT_EQ(context.path_key, node.GetPathKey());
          EXPECT_EQ(context.position, &node.Pos());
          detail::SelectStrictProvenFinal(context, entry, selection);
          return true;
        },
        [](const Entry*) {}));
    EXPECT_TRUE(selection.selected);
    return selection.selected->len;
  };
  EXPECT_EQ(choose(*one), MateLen{7});
  EXPECT_EQ(choose(*two), MateLen{3});
  EXPECT_EQ(cache.hits, 1U);
}

TEST(TranspositionTableRealTest, ImmutableCacheRejectsPartialScanAndHonorsCapacity) {
  TestNode n{"4k4/9/9/9/9/9/9/9/4K4 b L 1", NodeType::kOrNode};
  TranspositionTable tt;
  tt.Resize(1);
  tt.StoreProtected(*n, SearchResult::MakeProven(n->OrHand(), MateLen{7}, 0));
  ImmutableDebugSnapshotCache cache;
  std::uint64_t calls = 0;
  auto select = [](const Context&, const EntrySnapshot&) { return true; };
  EXPECT_FALSE(tt.ForEachImmutableEntryBudgeted(*n, cache, [&] { return ++calls <= 2; }, select, [](const Entry*) {}));
  EXPECT_TRUE(cache.snapshots.empty());
  EXPECT_EQ(cache.reserved_entry_capacity, 0U);  // 1 entry読取後の中断も容量を公開しない。
  EXPECT_TRUE(tt.ForEachImmutableEntryBudgeted(
      *n, cache, kAlwaysTrue, [](const Context&, const EntrySnapshot&) { return false; }, [](const Entry*) {}));
  EXPECT_TRUE(cache.snapshots.empty());  // callback終了も完全走査ではない。
  cache.board_limit = 0;
  ASSERT_TRUE(tt.ForEachImmutableEntryBudgeted(*n, cache, kAlwaysTrue, select, [](const Entry*) {}));
  EXPECT_TRUE(cache.snapshots.empty());
  cache.board_limit = 1;
  ASSERT_TRUE(tt.ForEachImmutableEntryBudgeted(*n, cache, kAlwaysTrue, select, [](const Entry*) {}));
  EXPECT_EQ(cache.snapshots.size(), 1U);
}

TEST(TranspositionTableRealTest, ImmutableCacheEntryCapacityFallsBackWithoutPartialSelection) {
  TestNode one{"4k4/9/9/9/9/9/9/9/4K4 b L 1", NodeType::kOrNode};
  TestNode two{"4k4/9/9/9/9/9/9/9/4K4 b 2L 1", NodeType::kOrNode};
  TranspositionTable tt;
  tt.Resize(1);
  tt.StoreProtected(*one, SearchResult::MakeProven(one->OrHand(), MateLen{7}, 0));
  tt.StoreProtected(*two, SearchResult::MakeProven(two->OrHand(), MateLen{3}, 0));
  ImmutableDebugSnapshotCache cache;
  cache.entry_capacity_limit = 1;
  std::uint64_t physical = 0;
  auto choose = [&] {
    detail::StrictProvenFinalSelection selection;
    EXPECT_TRUE(tt.ForEachImmutableEntryBudgeted(
        *two, cache, kAlwaysTrue,
        [&](const Context& context, const EntrySnapshot& entry) {
          detail::SelectStrictProvenFinal(context, entry, selection);
          return true;
        },
        [&](const Entry*) { ++physical; }));
    EXPECT_TRUE(selection.selected);
    return selection.selected->len;
  };
  EXPECT_EQ(choose(), MateLen{3});
  EXPECT_TRUE(cache.snapshots.empty());  // 最初のentryだけで7手を完成扱いしない。
  EXPECT_EQ(cache.reserved_entry_capacity, 0U);
  EXPECT_EQ(cache.peak_entry_capacity, 1U);
  EXPECT_EQ(cache.entry_capacity_fallbacks, 1U);
  physical = 0;
  EXPECT_EQ(choose(), MateLen{3});
  EXPECT_GT(physical, 0U);
  cache.entry_capacity_limit = 0;
  EXPECT_EQ(choose(), MateLen{3});
  EXPECT_TRUE(cache.snapshots.empty());
  EXPECT_EQ(cache.entry_capacity_fallbacks, 3U);
}

TEST(TranspositionTableRealTest, ImmutableCacheAccountsAllBoardsAndResetsOwnerCapacity) {
  TestNode first{"4k4/9/9/9/9/9/9/9/4K4 b L 1", NodeType::kOrNode};
  TestNode other{"3k5/9/9/9/9/9/9/9/4K4 b L 1", NodeType::kOrNode};
  TranspositionTable tt;
  TranspositionTable next;
  tt.Resize(1);
  next.Resize(1);
  tt.StoreProtected(*first, SearchResult::MakeProven(first->OrHand(), MateLen{7}, 0));
  tt.StoreProtected(*other, SearchResult::MakeProven(other->OrHand(), MateLen{5}, 0));
  next.StoreProtected(*other, SearchResult::MakeProven(other->OrHand(), MateLen{3}, 0));
  ImmutableDebugSnapshotCache cache;
  cache.entry_capacity_limit = 1;
  auto choose = [&](TranspositionTable& table, Node& node) {
    detail::StrictProvenFinalSelection selection;
    EXPECT_TRUE(table.ForEachImmutableEntryBudgeted(
        node, cache, kAlwaysTrue,
        [&](const Context& context, const EntrySnapshot& entry) {
          detail::SelectStrictProvenFinal(context, entry, selection);
          return true;
        },
        [](const Entry*) {}));
    EXPECT_TRUE(selection.selected);
    return selection.selected->len;
  };
  EXPECT_EQ(choose(tt, *first), MateLen{7});
  EXPECT_EQ(cache.reserved_entry_capacity, 1U);
  EXPECT_EQ(choose(tt, *other), MateLen{5});  // 全体上限後も通常読取は継続。
  EXPECT_EQ(cache.snapshots.size(), 1U);
  EXPECT_EQ(cache.reserved_entry_capacity, 1U);
  EXPECT_EQ(choose(next, *other), MateLen{3});
  EXPECT_EQ(cache.snapshots.size(), 1U);
  EXPECT_EQ(cache.reserved_entry_capacity, 1U);
  EXPECT_EQ(cache.hits, 0U);  // 別ownerの値を流用しない。
}

TEST(TranspositionTableRealTest, ImmutableCacheGrowthAndFinalCapacityStayWithinTotalLimit) {
  TestNode one{"4k4/9/9/9/9/9/9/9/4K4 b L 1", NodeType::kOrNode};
  TestNode two{"4k4/9/9/9/9/9/9/9/4K4 b 2L 1", NodeType::kOrNode};
  TestNode three{"4k4/9/9/9/9/9/9/9/4K4 b 3L 1", NodeType::kOrNode};
  TestNode other{"3k5/9/9/9/9/9/9/9/4K4 b L 1", NodeType::kOrNode};
  TranspositionTable tt;
  tt.Resize(1);
  tt.StoreProtected(*one, SearchResult::MakeProven(one->OrHand(), MateLen{7}, 0));
  tt.StoreProtected(*two, SearchResult::MakeProven(two->OrHand(), MateLen{5}, 0));
  tt.StoreProtected(*three, SearchResult::MakeProven(three->OrHand(), MateLen{3}, 0));
  tt.StoreProtected(*other, SearchResult::MakeProven(other->OrHand(), MateLen{9}, 0));
  ImmutableDebugSnapshotCache cache;
  cache.entry_capacity_limit = 3;
  auto read = [&](Node& node) {
    return tt.ForEachImmutableEntryBudgeted(
        node, cache, kAlwaysTrue, [](const Context&, const EntrySnapshot&) { return true; }, [](const Entry*) {});
  };
  auto check_capacity = [&] {
    std::size_t capacity = 0;
    for (const auto& board : cache.snapshots) {
      capacity += board.second.capacity();
    }
    EXPECT_EQ(capacity, cache.reserved_entry_capacity);
    EXPECT_LE(capacity, cache.entry_capacity_limit);
  };
  ASSERT_TRUE(read(*three));
  ASSERT_EQ(cache.snapshots.size(), 1U);
  EXPECT_EQ(cache.snapshots.begin()->second.size(), 3U);
  EXPECT_EQ(cache.reserved_entry_capacity, 3U);  // 1→2→3で最後の増分を切り詰める。
  check_capacity();
  ASSERT_TRUE(read(*other));
  EXPECT_EQ(cache.snapshots.size(), 1U);
  check_capacity();
  cache.entry_capacity_limit = 4;
  ASSERT_TRUE(read(*other));
  EXPECT_EQ(cache.snapshots.size(), 2U);
  EXPECT_EQ(cache.reserved_entry_capacity, 4U);
  check_capacity();
}

TEST(TranspositionTableRealTest, ImmutableCacheCanRetainEmptyScanAtZeroEntryCapacity) {
  TestNode n{"4k4/9/9/9/9/9/9/9/4K4 b L 1", NodeType::kOrNode};
  TranspositionTable tt;
  tt.Resize(1);
  ImmutableDebugSnapshotCache cache;
  cache.entry_capacity_limit = 0;
  std::uint64_t physical = 0;
  auto read = [&] {
    return tt.ForEachImmutableEntryBudgeted(
        *n, cache, kAlwaysTrue,
        [](const Context&, const EntrySnapshot&) {
          ADD_FAILURE();  // 空TTを完成証明へ昇格するcallbackはない。
          return true;
        },
        [&](const Entry*) { ++physical; });
  };
  ASSERT_TRUE(read());
  EXPECT_GT(physical, 0U);
  EXPECT_EQ(cache.snapshots.size(), 1U);
  EXPECT_EQ(cache.reserved_entry_capacity, 0U);
  physical = 0;
  ASSERT_TRUE(read());
  EXPECT_EQ(physical, 0U);
  EXPECT_EQ(cache.hits, 1U);
}

TEST(TranspositionTableRealTest, ImmutableCacheNewScopeReadsMutationAndCannotCrossTableOwner) {
  TestNode n{"4k4/9/9/9/9/9/9/9/4K4 b L 1", NodeType::kOrNode};
  TranspositionTable first;
  TranspositionTable second;
  first.Resize(1);
  second.Resize(1);
  first.StoreProtected(*n, SearchResult::MakeProven(n->OrHand(), MateLen{7}, 0));
  second.StoreProtected(*n, SearchResult::MakeProven(n->OrHand(), MateLen{3}, 0));
  auto choose = [&](TranspositionTable& table, ImmutableDebugSnapshotCache& cache) {
    detail::StrictProvenFinalSelection selection;
    EXPECT_TRUE(table.ForEachImmutableEntryBudgeted(
        *n, cache, kAlwaysTrue,
        [&](const Context& context, const EntrySnapshot& entry) {
          detail::SelectStrictProvenFinal(context, entry, selection);
          return true;
        },
        [](const Entry*) {}));
    EXPECT_TRUE(selection.selected);
    return selection.selected->len;
  };
  {
    ImmutableDebugSnapshotCache cache;
    EXPECT_EQ(choose(first, cache), MateLen{7});
    EXPECT_EQ(choose(second, cache), MateLen{3});
    EXPECT_EQ(cache.hits, 0U);
  }
  second.StoreProtected(*n, SearchResult::MakeProven(n->OrHand(), MateLen{1}, 0));
  ImmutableDebugSnapshotCache next_scope;
  EXPECT_EQ(choose(second, next_scope), MateLen{1});
}

TEST(TranspositionTableRealTest, StoreResolveMateWritesProtectedRegularEntry) {
  TestNode n{"2p1k1g2/1s3p1s1/4PP3/2R1L1R2/9/9/9/9/9 b L2b3g2s4n2l14p 1", NodeType::kOrNode};
  const Move pv_move = make_move(SQ_53, SQ_52, B_PAWN);
  TranspositionTable tt;
  tt.Resize(16);

  tt.StoreProtected(*n, SearchResult::MakeProven(n->OrHand(), MateLen{7}, 0, pv_move));

  bool found = false;
  tt.ForEachEntry(*n, [&](const Context& context, const EntrySnapshot& entry, std::size_t) {
    if (!entry.IsFor(n->BoardKey(), n->OrHand())) {
      return;
    }
    found = true;
    EXPECT_TRUE(entry.IsProven());
    EXPECT_TRUE(entry.IsProtected(context.protection_generation));
    EXPECT_EQ(entry.ProvenLen(), MateLen{7});
    EXPECT_EQ(entry.SearchedLen(), MateLen{7});
    EXPECT_EQ(n->Pos().to_move(entry.PvMove16()), pv_move);
  });
  EXPECT_TRUE(found);

  const auto result = tt.Retrieve<LookupMode::kExactLen>(*n, MateLen{7}).result;
  ASSERT_EQ(result.Pn(), 0);
  EXPECT_EQ(result.GetProvenData().len, MateLen{7});
  EXPECT_EQ(result.GetProvenData().pv_move, pv_move);

  tt.AdvanceProtectionGeneration();
  tt.ForEachEntry(*n, [&](const Context& context, const EntrySnapshot& entry, std::size_t) {
    if (!entry.IsFor(n->BoardKey(), n->OrHand())) {
      return;
    }
    EXPECT_FALSE(entry.IsProtected(context.protection_generation));
  });
}

TEST(TranspositionTableRealTest, StoreResolveMateWritesProtectedZeroLenTerminalEntry) {
  TestNode n{"2p1k1g2/1s3p1s1/4PP3/2R1L1R2/9/9/9/9/9 b L2b3g2s4n2l14p 1", NodeType::kOrNode};
  TranspositionTable tt;
  tt.Resize(16);

  tt.StoreProtected(*n, SearchResult::MakeProven(n->OrHand(), MateLen::Zero(), 2),
                    /*pv_chain_complete=*/true);

  bool found = false;
  tt.ForEachEntry(*n, [&](const Context& context, const EntrySnapshot& entry, std::size_t) {
    if (!entry.IsFor(n->BoardKey(), n->OrHand())) {
      return;
    }
    found = true;
    EXPECT_TRUE(entry.IsProven());
    EXPECT_TRUE(entry.IsProtected(context.protection_generation));
    EXPECT_TRUE(entry.IsPvChainComplete());
    EXPECT_EQ(entry.ProvenLen(), MateLen::Zero());
    EXPECT_EQ(entry.Unused(), 2);
  });
  EXPECT_TRUE(found);
}

TEST(TranspositionTableRealTest, StoreResolveMatePromotesSameHandRegularProofToProtectedProof) {
  TestNode n{"2p1k1g2/1s3p1s1/4PP3/2R1L1R2/9/9/9/9/9 b L2b3g2s4n2l14p 1", NodeType::kOrNode};
  const Move pv_move = make_move(SQ_53, SQ_52, B_PAWN);
  TranspositionTable tt;
  tt.Resize(16);

  tt.Store(*n, SearchResult::MakeProven(n->OrHand(), MateLen{7}, 0, pv_move));
  tt.StoreProtected(*n, SearchResult::MakeProven(n->OrHand(), MateLen{9}, 0, pv_move));

  bool found_protected_proof = false;
  std::size_t found_entries = 0;
  tt.ForEachEntry(*n, [&](const Context& context, const EntrySnapshot& entry, std::size_t) {
    if (!entry.IsFor(n->BoardKey(), n->OrHand()) || !entry.IsProven()) {
      return;
    }

    ++found_entries;
    if (entry.SearchedLen() == MateLen{9}) {
      found_protected_proof = true;
      EXPECT_TRUE(entry.IsProtected(context.protection_generation));
      EXPECT_EQ(n->Pos().to_move(entry.PvMove16()), pv_move);
    }
  });

  EXPECT_TRUE(found_protected_proof);
  EXPECT_EQ(found_entries, 1);
}

TEST(TranspositionTableRealTest, StoreProvenForPvUpdatesSameHandToShorterLen) {
  TestNode n{"2p1k1g2/1s3p1s1/4PP3/2R1L1R2/9/9/9/9/9 b L2b3g2s4n2l14p 1", NodeType::kOrNode};
  const Move pv_move = make_move(SQ_53, SQ_52, B_PAWN);
  TranspositionTable tt;
  tt.Resize(16);

  tt.StoreProvenForPv(*n, SearchResult::MakeProven(n->OrHand(), MateLen{7}, 0, pv_move), true);
  tt.StoreProvenForPv(*n, SearchResult::MakeProven(n->OrHand(), MateLen{9}, 0, pv_move), true);

  bool found_short = false;
  bool found_long = false;
  std::size_t found_entries = 0;
  tt.ForEachEntry(*n, [&](const Context&, const EntrySnapshot& entry, std::size_t) {
    if (!entry.IsFor(n->BoardKey(), n->OrHand()) || !entry.IsProven()) {
      return;
    }

    ++found_entries;
    if (entry.SearchedLen() == MateLen{7}) {
      found_short = true;
    }
    if (entry.SearchedLen() == MateLen{9}) {
      found_long = true;
    }
  });

  EXPECT_TRUE(found_short);
  EXPECT_FALSE(found_long);
  EXPECT_EQ(found_entries, 1);
}

TEST(TranspositionTableRealTest, StoreProvenForPvCanBeUnprotectedRegularEntry) {
  TestNode n{"2p1k1g2/1s3p1s1/4PP3/2R1L1R2/9/9/9/9/9 b L2b3g2s4n2l14p 1", NodeType::kOrNode};
  const Move pv_move = make_move(SQ_53, SQ_52, B_PAWN);
  TranspositionTable tt;
  tt.Resize(16);

  tt.StoreProvenForPv(*n, SearchResult::MakeProven(n->OrHand(), MateLen{7}, 0, pv_move), false);

  bool found = false;
  tt.ForEachEntry(*n, [&](const Context& context, const EntrySnapshot& entry, std::size_t) {
    if (!entry.IsFor(n->BoardKey(), n->OrHand())) {
      return;
    }
    found = true;
    EXPECT_TRUE(entry.IsProven());
    EXPECT_FALSE(entry.IsProtected(context.protection_generation));
    EXPECT_EQ(entry.ProvenLen(), MateLen{7});
    EXPECT_EQ(entry.SearchedLen(), MateLen{7});
    EXPECT_EQ(n->Pos().to_move(entry.PvMove16()), pv_move);
  });
  EXPECT_TRUE(found);
}

TEST(TranspositionTableRealTest, StrictRetrieveFillsSameLenPvMoveFromLaterEntry) {
  TestNode n{"2p1k1g2/1s3p1s1/4PP3/2R1L1R2/9/9/9/9/9 b L2b3g2s4n2l14p 1", NodeType::kOrNode};
  const Move pv_move = make_move(SQ_53, SQ_52, B_PAWN);
  TranspositionTable tt;
  tt.Resize(16);

  tt.Store(*n, SearchResult::MakeProven(HAND_ZERO, MateLen{7}, 0));
  tt.Store(*n, SearchResult::MakeProven(n->OrHand(), MateLen{7}, 0, pv_move));
  const auto result = tt.Retrieve<LookupMode::kExactLen>(*n, MateLen{7}).result;

  ASSERT_EQ(result.Pn(), 0);
  EXPECT_EQ(result.GetProvenData().len, MateLen{7});
  EXPECT_EQ(result.GetProvenData().pv_move, pv_move);
}

/// 5一玉だけの盤面で、攻方の持駒が `hand` の局面。
TestNode LoneKingNode(const std::string& hand) {
  return {"4k4/9/9/9/9/9/9/9/9 b " + hand + " 1", NodeType::kOrNode};
}

TranspositionTable::Facts FindLoneKingFacts(const TranspositionTable& tt, const std::string& hand) {
  TestNode n = LoneKingNode(hand);
  return tt.FindFacts(n->BoardKey(), n->OrHand());
}

TEST(TranspositionTableRealTest, FindFactsUsesHandDominance) {
  TranspositionTable tt;
  tt.Resize(1);
  const auto store = [&tt](const std::string& hand, const auto& make_result) {
    TestNode n = LoneKingNode(hand);
    tt.Store(*n, make_result(n->OrHand()));
  };
  store("GP", [](Hand hand) { return SearchResult::MakeProven(hand, MateLen{7}, 0); });
  store("GPN", [](Hand hand) { return SearchResult::MakeProven(hand, MateLen{5}, 0); });
  store("SP", [](Hand hand) { return SearchResult::MakeDisproven(hand); });

  EXPECT_EQ(FindLoneKingFacts(tt, "GP").proven_len, MateLen{7});
  EXPECT_EQ(FindLoneKingFacts(tt, "GN2P").proven_len, MateLen{5});
  EXPECT_FALSE(FindLoneKingFacts(tt, "GP").disproven);
  EXPECT_EQ(FindLoneKingFacts(tt, "G").proven_len, MateLen::Infinite());
  EXPECT_TRUE(FindLoneKingFacts(tt, "S").disproven);
  EXPECT_FALSE(FindLoneKingFacts(tt, "S2P").disproven);

  // メモ定義で縮めた証明が混ざりうる間は、証明を答えに使わない。
  tt.MarkMemoDefinitionProofs();
  EXPECT_EQ(FindLoneKingFacts(tt, "GP").proven_len, MateLen::Infinite());
  EXPECT_TRUE(FindLoneKingFacts(tt, "S").disproven);
}

// 手数の上限つきの不詰は、長い詰みを否定しない。
TEST(TranspositionTableRealTest, FindFactsIgnoresBoundedDisproof) {
  TranspositionTable tt;
  tt.Resize(1);
  TestNode n = LoneKingNode("GP");
  tt.Store(*n, SearchResult::MakeDisproven(n->OrHand(), MateLen{5}));
  EXPECT_FALSE(FindLoneKingFacts(tt, "GP").disproven);
}

TEST_F(TranspositionTableTest, CalculateHashRate) {
  EXPECT_CALL(tt_.GetRegularTable(), CalculateHashRate).WillOnce(Return(0.2));
  EXPECT_CALL(tt_.GetRepetitionTable(), CalculateHashRate).WillOnce(Return(0.8));

  const double expected = 0.2 * detail::kRegularRepetitionRatio + 0.8 * (1 - detail::kRegularRepetitionRatio);
  EXPECT_NEAR(tt_.CalculateHashRate(), expected, 1e-6);
}

TEST(TranspositionTableDefaultTest, DefaultIsEmpty) {
  TranspositionTable tt;
  EXPECT_EQ(tt.GetRegularTable().Capacity(), 0U);
  EXPECT_EQ(tt.GetRepetitionTable().Capacity(), 0U);
  EXPECT_EQ(tt.CalculateHashRate(), 0.0);
  tt.Clear();
  tt.NewSearch();
  EXPECT_EQ(tt.GetRegularTable().Capacity(), 0U);
  EXPECT_EQ(tt.GetRepetitionTable().Capacity(), 0U);

  tt.Resize(1);
  EXPECT_GT(tt.GetRegularTable().Capacity(), 0U);
  EXPECT_GT(tt.GetRepetitionTable().Capacity(), 0U);
}

TEST(TranspositionTableWriteUndoTest, RollbackToMarkRestoresSlotsWrittenBeforeAndAfterMark) {
  TranspositionTable tt;
  tt.Resize(1);
  auto p = tt.GetRegularTable().Candidates().First(0);
  p->Init(0x1234, HAND_ZERO, 0);
  p->UpdateProven(MateLen{9}, 0);

  tt.BeginWriteUndo();
  for (std::uint32_t len : {7U, 5U}) {
    std::lock_guard lock(*p);
    p->UpdateProven(MateLen{len}, 0);
  }
  ASSERT_EQ(tt.WriteUndoRecords(), 1U);
  const auto mark = tt.MarkWriteUndo();
  for (std::uint32_t len : {3U, 1U}) {
    std::lock_guard lock(*p);
    p->UpdateProven(MateLen{len}, 0);
  }
  EXPECT_EQ(tt.WriteUndoRecords(), 2U);

  tt.RollbackWriteUndoTo(mark);
  EXPECT_EQ(p->ProvenLen(), MateLen{5});
  EXPECT_EQ(tt.WriteUndoRecords(), 1U);
  {
    std::lock_guard lock(*p);
    p->UpdateProven(MateLen{3}, 0);
  }
  EXPECT_EQ(tt.WriteUndoRecords(), 1U);

  tt.RollbackWriteUndo();
  EXPECT_EQ(p->ProvenLen(), MateLen{9});
}

// 印を閉じると、外側で記録済みの slot の記録を捨て、内側で初めて書いた slot の記録は外側へ移す。どちらの slot も
// 外側の印への巻戻しで元に戻り、閉じた後に同じ slot へ書いても記録は増えない。
TEST(TranspositionTableWriteUndoTest, CommitToMarkDropsRecordsOfSlotsRecordedOutside) {
  TranspositionTable tt;
  tt.Resize(1);
  auto a = tt.GetRegularTable().Candidates().First(0);
  auto b = a;
  ++b;
  a->Init(0x1234, HAND_ZERO, 0);
  a->UpdateProven(MateLen{9}, 0);

  tt.BeginWriteUndo();
  {
    std::lock_guard lock(*a);
    a->UpdateProven(MateLen{7}, 0);
  }
  const auto outer = tt.MarkWriteUndo();
  {
    std::lock_guard lock(*a);
    a->UpdateProven(MateLen{5}, 0);
  }
  ASSERT_EQ(tt.WriteUndoRecords(), 2U);
  const auto inner = tt.MarkWriteUndo();
  {
    std::lock_guard lock(*a);
    a->UpdateProven(MateLen{3}, 0);
  }
  {
    std::lock_guard lock(*b);
    b->Init(0x5678, HAND_ZERO, 0);
  }
  ASSERT_EQ(tt.WriteUndoRecords(), 4U);

  tt.CommitWriteUndoTo(inner);
  EXPECT_EQ(tt.WriteUndoRecords(), 3U);
  EXPECT_EQ(a->ProvenLen(), MateLen{3});
  for (auto p : {a, b}) {
    std::lock_guard lock(*p);
    p->UpdateProven(MateLen{1}, 0);
  }
  EXPECT_EQ(tt.WriteUndoRecords(), 3U);

  tt.RollbackWriteUndoTo(outer);
  EXPECT_EQ(a->ProvenLen(), MateLen{7});
  EXPECT_TRUE(b->IsNull());
  EXPECT_EQ(tt.WriteUndoRecords(), 1U);

  tt.RollbackWriteUndo();
  EXPECT_EQ(a->ProvenLen(), MateLen{9});
}

// 取消しの領域は記録の件数で決まり、TT の容量に比例しない。
TEST(TranspositionTableWriteUndoTest, UndoBytesDoNotDependOnTableSize) {
  constexpr std::size_t kRecords = 1000;
  std::vector<std::uint64_t> bytes;
  for (const std::uint64_t hash_mb : {1U, 64U}) {
    TranspositionTable tt;
    tt.Resize(hash_mb);
    tt.BeginWriteUndo();
    EXPECT_EQ(tt.WriteUndoBytes(), 0U);
    auto p = tt.GetRegularTable().Candidates().First(0);
    for (std::size_t i = 0; i < kRecords; ++i, ++p) {
      std::lock_guard lock(*p);
      p->Init(static_cast<Key>(i + 1) * 0x9e37'79b9'7f4a'7c15ULL, HAND_ZERO, 0);
    }
    ASSERT_EQ(tt.WriteUndoRecords(), kRecords);
    bytes.push_back(tt.WriteUndoBytes());
    tt.RollbackWriteUndo();
    EXPECT_EQ(tt.WriteUndoBytes(), 0U);
  }
  EXPECT_EQ(bytes[0], bytes[1]);
  // 未使用の slot の記録は 1 語で済む。
  EXPECT_GE(bytes[0], kRecords * sizeof(std::uint64_t));
  EXPECT_LE(bytes[0], kRecords * 40);
}

// 空の slot が古い word を持っていても、巻戻しで未使用の slot と同じ内容の空へ戻す。
TEST(TranspositionTableWriteUndoTest, RollbackRestoresNullSlotsAsBlank) {
  TranspositionTable tt;
  tt.Resize(1);
  auto blank = tt.GetRegularTable().Candidates().First(0);
  auto stale = blank;
  ++stale;
  stale->Init(0x1234, HAND_ZERO, 0);
  stale->UpdateProven(MateLen{9}, 0);
  stale->SetNull();
  const auto words = [](const Entry& entry) {
    std::array<std::uint64_t, 4> w{};
    std::memcpy(w.data(), static_cast<const void*>(&entry), sizeof(w));
    w[0] &= (std::uint64_t{1} << 52) - 1;
    return w;
  };
  const auto blank_before = words(*blank);
  ASSERT_NE(words(*stale)[1], 0U);

  tt.BeginWriteUndo();
  for (auto p : {blank, stale}) {
    std::lock_guard lock(*p);
    p->Init(0x5678, HAND_ZERO, 0);
    p->UpdateProven(MateLen{3}, 0);
  }
  ASSERT_EQ(tt.WriteUndoRecords(), 2U);
  tt.RollbackWriteUndo();

  EXPECT_EQ(words(*blank), blank_before);
  EXPECT_EQ(words(*stale), blank_before);
  EXPECT_TRUE(stale->IsNull());
}

// 先読みした最大は、通常TTと千日手表の記録をその件数まで積む間の領域を下回らない。
TEST(TranspositionTableWriteUndoTest, PeakBytesAfterCoversRegularAndRepetitionRecords) {
  TranspositionTable tt;
  tt.Resize(1);
  tt.BeginWriteUndo();
  auto p = tt.GetRegularTable().Candidates().First(0);
  Key path_key = 1;
  // 千日手表の記録（1 件 24 byte）も数える。
  for (int i = 0; i < 100; ++i) {
    tt.GetRepetitionTable().Insert(path_key++, 3);
  }
  EXPECT_GE(tt.WriteUndoBytes(), 100U * 24);
  for (const std::uint64_t more : {1U, 300U, 40U, 3000U}) {
    const std::uint64_t peak = tt.WriteUndoPeakBytesAfter(more);
    for (std::uint64_t i = 0; i < more; ++i, ++p) {
      {
        std::lock_guard lock(*p);
        p->Init(path_key * 0x9e37'79b9'7f4a'7c15ULL, HAND_ZERO, 0);
      }
      tt.GetRepetitionTable().Insert(path_key++, 3);
      ASSERT_LE(tt.WriteUndoBytes(), peak);
    }
  }
  tt.RollbackWriteUndo();
  EXPECT_EQ(tt.WriteUndoBytes(), 0U);
}

}  // namespace komori::tt
