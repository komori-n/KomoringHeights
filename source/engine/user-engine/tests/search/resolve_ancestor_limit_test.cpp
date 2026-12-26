#include <atomic>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "komori/search/construct/port/pv_construction_session.hpp"
#include "komori/search/core/search_core.hpp"
#include "komori/search/pv/budget/work_budget.hpp"
#include "komori/search/pv/resolve/resolve_mate_candidates.hpp"
#include "komori/search/pv/rule/redundant_interposition.hpp"
#include "test_lib.hpp"

namespace komori::search {
namespace {
/// 識別用の番号 `id` の応手。詰みの手数は `child_len`。
ResolveCandidate MakeReply(int id, int child_len, bool resolved = false) {
  ResolveCandidate reply{};
  reply.move = static_cast<Move>(id);
  reply.lookup.len = MateLen{static_cast<std::uint32_t>(child_len)};
  reply.lookup.resolved = resolved;
  return reply;
}

constexpr int kAndDepth = 10;

TEST(AncestorLimitTest, ReplyEndCountsPliesFromRoot) {
  EXPECT_EQ(EndPlyFromRoot(kAndDepth, MakeReply(1, 5)), 16);
}

TEST(AncestorLimitTest, UnprovenOrRepetitionReplyNeverFitsLimit) {
  ResolveCandidate unproven = MakeReply(2, 1);
  unproven.lookup.pn = 1;
  ResolveCandidate repetition = MakeReply(3, 1);
  repetition.lookup.repetition_start = 0;

  EXPECT_TRUE(AllRepliesEndWithinPly(kAndDepth, {MakeReply(1, 5)}, 16));
  EXPECT_FALSE(AllRepliesEndWithinPly(kAndDepth, {MakeReply(1, 5)}, 15));
  EXPECT_FALSE(AllRepliesEndWithinPly(kAndDepth, {MakeReply(1, 5)}, 0));
  EXPECT_FALSE(AllRepliesEndWithinPly(kAndDepth, {MakeReply(1, 5), unproven}, 16));
  EXPECT_FALSE(AllRepliesEndWithinPly(kAndDepth, {MakeReply(1, 5), repetition}, 16));
}

// 残る応手が最短より長いと、無駄合を除く基準も長くなる。上限を超える合駒を除いたなら、基準が縮んで残る応手に戻っても
// 上限を超えないだけの短さを求める。
TEST(AncestorLimitTest, RemovedDropBeyondLimitTightensKeptReplies) {
  const ResolveCandidate kept = MakeReply(1, 5);
  const ResolveCandidate drop_within = MakeReply(2, 9);
  const ResolveCandidate drop_beyond = MakeReply(3, 11);
  ResolveCandidate unread_drop = MakeReply(4, 1);
  unread_drop.lookup.pn = 1;
  const int limit = EndPlyFromRoot(kAndDepth, drop_within);

  EXPECT_EQ(KeptRepliesLimitEndPly(kAndDepth, {kept, drop_within}, {kept}, limit), limit);
  EXPECT_EQ(KeptRepliesLimitEndPly(kAndDepth, {kept, drop_beyond}, {kept, drop_beyond}, limit), limit);
  EXPECT_EQ(KeptRepliesLimitEndPly(kAndDepth, {kept, drop_beyond}, {kept}, limit),
            limit - (kRedundantInterpositionLengthSlack - 1));
  EXPECT_EQ(KeptRepliesLimitEndPly(kAndDepth, {kept, unread_drop}, {kept}, limit),
            limit - (kRedundantInterpositionLengthSlack - 1));
  EXPECT_EQ(KeptRepliesLimitEndPly(kAndDepth, {kept, drop_beyond}, {kept}, 0), 0);
}

// 値を決めないと言えるのは、最短と確かめた応手より短い応手だけである。同じ手数の応手は駒余りで選ばれうる。
TEST(AncestorLimitTest, NegligibleEndUsesOnlyResolvedReplies) {
  const int resolved_end = EndPlyFromRoot(kAndDepth, MakeReply(1, 7));
  const std::vector<ResolveCandidate> unresolved{MakeReply(1, 7), MakeReply(2, 9)};
  const std::vector<ResolveCandidate> shorter_resolved{MakeReply(1, 7, true), MakeReply(2, 9)};
  EXPECT_EQ(NegligibleReplyEndPly(kAndDepth, unresolved, unresolved, 0), 0);
  EXPECT_EQ(NegligibleReplyEndPly(kAndDepth, shorter_resolved, shorter_resolved, 0), resolved_end - 1);
  EXPECT_EQ(NegligibleReplyEndPly(kAndDepth, shorter_resolved, shorter_resolved, resolved_end + 4), resolved_end + 4);
}
}  // namespace

// 祖先の AND の値を変えない応手を、ResolveMate が最短まで解決せずに止めることを確かめる。
class ResolveAncestorLimitTest : public testing::Test {
 protected:
  /// TT を分けて同じ局面を解決するための一式。大きいのでスタックに置かない。
  struct Resolver {
    explicit Resolver(std::atomic_uint64_t& nodes)
        : node_counters{&nodes},
          monitor{Span<std::atomic_uint64_t*>{node_counters},
                  &stop,
                  /*pv_interval_ms=*/1000,
                  /*time_limit_ms=*/std::numeric_limits<TimePoint>::max(),
                  std::numeric_limits<std::uint64_t>::max(),
                  /*num_threads=*/1},
          core{monitor, tt, root_moves, 0, false, 1, false} {
      tt.Resize(16);
    }

    void Prove(Node& n) {
      core.PushExpansion(n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
      const auto proof = core.IterativeDeepeningSearch(n, {});
      core.PopExpansion();
      ASSERT_EQ(proof.Pn(), 0U);
      tt.Store(n, proof);
    }
    std::optional<MateResolution> ResolveOr(Node& n, MateLen max_len, int limit, bool require_witness = false) {
      return core.resolve_.ResolveMateOr(n, max_len, session, require_witness, limit);
    }
    std::optional<MateResolution> ResolveAnd(Node& n, MateLen max_len, int limit) {
      return core.resolve_.ResolveMateAnd(n, max_len, session, /*require_witness=*/false, limit);
    }
    std::optional<MateResolution> Resolve(Node& n, MateLen max_len) {
      return core.resolve_.ResolveMate(n, max_len, session);
    }
    std::optional<MateResolution> ResolveWithinBudget(Node& n, MateLen max_len) {
      return core.refine_.ResolveMateWithinBudget(n, max_len, session);
    }
    void StoreProof(const Node& n, MateLen len, Move move = MOVE_NONE) {
      tt.StoreProvenForPv(n, tt::SearchResult::MakeProven(n.OrHand(), len, 0, move), /*is_protected=*/false);
    }
    bool IsProtectedAfter(const Node& n, Move move) { return core.PvTt().HasExactProtectedProofAfter(n, move); }

    NodeCounters node_counters;
    std::atomic_bool stop{false};
    tt::TranspositionTable tt{};
    RootMoves root_moves{};
    SearchMonitor monitor;
    SearchCore core;
    PvConstructionSession session{core};
  };

  ResolveAncestorLimitTest() {
    n_.Pos().set_nodes(&nodes_);
    loose_.session.resolve.budget_retry = true;
  }

  Move Reply(const char* usi) { return USI::to_move(n_.Pos(), usi); }
  int EndAfter(Move reply, MateLen child_len) {
    ResolveCandidate candidate{};
    candidate.move = reply;
    candidate.lookup.len = child_len;
    return EndPlyFromRoot(n_->GetDepth(), candidate);
  }
  /// 全ての応手の後の局面に実際より長い詰みの手数を置く。詰む王手の後の局面には実際の手数を置く。
  void StoreLooseProofs(Resolver& resolver) {
    StoreLooseProofAfter(resolver, longest_, MateLen{7}, MateLen{13}, MateLen{6});
    StoreLooseProofAfter(resolver, middle_, MateLen{5}, MateLen{11}, MateLen{4});
    StoreLooseProofAfter(resolver, shortest_, MateLen{1}, MateLen{3}, MateLen{0});
  }
  /// `reply` の後の局面に詰みの手数 `len` を、そこから詰む王手の後の局面に `len_after_check` を置く。
  void StoreLooseProofAfter(Resolver& resolver, Move reply, MateLen exact_len, MateLen len, MateLen len_after_check) {
    const auto reply_scope = n_->DoMoveScoped(reply);
    exact_.Prove(*n_);
    const auto exact = exact_.ResolveOr(*n_, MateLen::MaxLen(), /*limit=*/0, /*require_witness=*/true);
    ASSERT_TRUE(exact && exact->witness);
    ASSERT_EQ(exact->update.len, exact_len);
    resolver.StoreProof(*n_, len);
    const auto check_scope = n_->DoMoveScoped(exact->witness->GetMove());
    resolver.StoreProof(*n_, len_after_check);
  }

  std::atomic_uint64_t& nodes_{ResetSearchNodes()};
  Resolver exact_{nodes_};
  Resolver loose_{nodes_};
  // 玉方の応手は 4b3a、4b3b、4b4a の3つで、その後の詰みは7手、5手、1手である。
  ::TestNode n_{"6B2/5k3/4R4/9/9/9/9/9/K8 w G 1", NodeType::kAndNode};
  const Move longest_{Reply("4b3a")};
  const Move middle_{Reply("4b3b")};
  const Move shortest_{Reply("4b4a")};
};

// 最短と確かめた応手より早く終わる応手は、AND の値を決めない。祖先から上限を渡されなくても最短まで解決しない。
TEST_F(ResolveAncestorLimitTest, ResolvesOnlyReplyThatDecidesValue) {
  StoreLooseProofs(loose_);

  const auto result = loose_.ResolveAnd(*n_, MateLen::MaxLen(), /*limit=*/0);
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->update.len, MateLen{8});
  EXPECT_FALSE(result->stopped_by_ancestor_limit);
  EXPECT_TRUE(loose_.IsProtectedAfter(*n_, longest_));
  EXPECT_FALSE(loose_.IsProtectedAfter(*n_, middle_));
  EXPECT_FALSE(loose_.IsProtectedAfter(*n_, shortest_));
}

// 通常の組み直しでは、値を決めない応手も最短まで解決する。その証明を共有する局面の手数も縮むためである。
TEST_F(ResolveAncestorLimitTest, ResolvesEveryReplyByDefault) {
  StoreLooseProofs(loose_);
  loose_.session.resolve.budget_retry = false;

  const auto result = loose_.ResolveAnd(*n_, MateLen::MaxLen(), /*limit=*/0);
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->update.len, MateLen{8});
  EXPECT_TRUE(loose_.IsProtectedAfter(*n_, longest_));
  EXPECT_TRUE(loose_.IsProtectedAfter(*n_, middle_));
  EXPECT_TRUE(loose_.IsProtectedAfter(*n_, shortest_));
}

// AND 自身の証明があるときの近道でも同じである。
TEST_F(ResolveAncestorLimitTest, ResolvesOnlyDecidingReplyFromParentProof) {
  StoreLooseProofs(loose_);
  loose_.StoreProof(*n_, MateLen{14}, longest_);

  const auto result = loose_.ResolveAnd(*n_, MateLen{14}, /*limit=*/0);
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->update.len, MateLen{8});
  EXPECT_FALSE(result->stopped_by_ancestor_limit);
  EXPECT_TRUE(loose_.IsProtectedAfter(*n_, longest_));
  EXPECT_FALSE(loose_.IsProtectedAfter(*n_, middle_));
}

// 全ての応手が上限までに終わる AND は、応手を解決せずに止める。
TEST_F(ResolveAncestorLimitTest, AndStopsWhenAllRepliesEndWithinLimit) {
  StoreLooseProofs(loose_);

  const auto stopped = loose_.ResolveAnd(*n_, MateLen::MaxLen(), EndAfter(longest_, MateLen{13}));
  ASSERT_TRUE(stopped.has_value());
  EXPECT_EQ(stopped->update.len, MateLen{14});
  EXPECT_TRUE(stopped->stopped_by_ancestor_limit);
  EXPECT_EQ(loose_.session.stats.and_descents, 0U);
}

// 上限で止めた値は最短とは限らない。保護すると、後で親の AND を解決するときに最短とみなされる。
TEST_F(ResolveAncestorLimitTest, StoppedValueIsNotTakenAsShortest) {
  StoreLooseProofAfter(loose_, longest_, MateLen{7}, MateLen{13}, MateLen{12});
  {
    const int limit = EndAfter(longest_, MateLen{13});
    const auto reply_scope = n_->DoMoveScoped(longest_);
    const auto stopped = loose_.ResolveOr(*n_, MateLen{13}, limit);
    ASSERT_TRUE(stopped.has_value());
    EXPECT_EQ(stopped->update.len, MateLen{13});
    EXPECT_TRUE(stopped->stopped_by_ancestor_limit);
  }

  const auto exact = loose_.ResolveAnd(*n_, MateLen::MaxLen(), /*limit=*/0);
  ASSERT_TRUE(exact.has_value());
  EXPECT_EQ(exact->update.len, MateLen{8});
  EXPECT_FALSE(exact->stopped_by_ancestor_limit);
}

// OR は、上限までに終わる詰みがあれば witness を求められていても止める。上限までに終わらなければ最短まで解決する。
TEST_F(ResolveAncestorLimitTest, OrStopsOnlyWhenMateEndsWithinLimit) {
  StoreLooseProofAfter(loose_, longest_, MateLen{7}, MateLen{13}, MateLen{6});
  const int exact_end = EndAfter(longest_, MateLen{7});
  const auto reply_scope = n_->DoMoveScoped(longest_);

  const auto stopped = loose_.ResolveOr(*n_, MateLen{13}, exact_end, /*require_witness=*/true);
  ASSERT_TRUE(stopped.has_value());
  EXPECT_EQ(stopped->update.len, MateLen{7});
  EXPECT_TRUE(stopped->stopped_by_ancestor_limit);
  EXPECT_FALSE(stopped->has_witness);
  EXPECT_EQ(loose_.session.stats.and_calls, 0U);

  const auto exact = loose_.ResolveOr(*n_, MateLen{13}, exact_end - 1, /*require_witness=*/true);
  ASSERT_TRUE(exact.has_value());
  EXPECT_EQ(exact->update.len, MateLen{7});
  EXPECT_FALSE(exact->stopped_by_ancestor_limit);
  EXPECT_TRUE(exact->has_witness);
}

// 王手の後の証明が TT に無ければ探し、上限までに終わる詰みを見つけた時点で止める。
TEST_F(ResolveAncestorLimitTest, OrStopsAfterFindingMateWithinLimit) {
  const int limit = EndAfter(longest_, MateLen{13});
  const auto reply_scope = n_->DoMoveScoped(longest_);
  loose_.StoreProof(*n_, MateLen{13});

  const auto stopped = loose_.ResolveOr(*n_, MateLen{13}, limit);
  ASSERT_TRUE(stopped.has_value());
  EXPECT_LE(stopped->update.len, MateLen{13});
  EXPECT_TRUE(stopped->stopped_by_ancestor_limit);
  EXPECT_EQ(loose_.session.stats.and_calls, 0U);
}

// 要求の手数より長い証明を縮め直すと、縮まらないまま残りの枠を使い切ることがある。枠切れのやり直しでは縮め直さない。
TEST_F(ResolveAncestorLimitTest, BudgetRetryDoesNotShortenProvenChecks) {
  // S*2b 1a1b N*2d の3手詰みで、玉方の応手は1つしかない。祖先上限は働かず、node 数の差は縮め直しの分だけになる。
  ::TestNode mate{"8k/9/7n1/6N2/9/9/9/9/K8 b NS 1", NodeType::kOrNode};
  mate.Pos().set_nodes(&nodes_);
  const auto count_nodes = [&](bool budget_retry) {
    const auto resolver = std::make_unique<Resolver>(nodes_);
    resolver->Prove(*mate);
    resolver->session.resolve.budget_retry = budget_retry;
    const std::uint64_t start_nodes = nodes_.load();
    const auto result = resolver->ResolveOr(*mate, MateLen{1}, /*limit=*/0);
    EXPECT_TRUE(result && result->update.len == MateLen{3});
    return nodes_.load() - start_nodes;
  };
  EXPECT_LT(count_nodes(/*budget_retry=*/true), count_nodes(/*budget_retry=*/false));
}

// 枠が足りる間は最短まで解決する。足りなければ、値を決める応手だけの組み直しへ切り替えて手順を返す。
TEST_F(ResolveAncestorLimitTest, SwitchesToLimitBeforeBudgetRunsOut) {
  const auto unbounded = std::make_unique<Resolver>(nodes_);
  StoreLooseProofs(*unbounded);
  const std::uint64_t start_nodes = nodes_.load();
  const auto full = unbounded->ResolveWithinBudget(*n_, MateLen{14});
  const std::string budget = "pv_nodes=" + std::to_string((nodes_.load() - start_nodes) / 2);
  ASSERT_TRUE(full && full->has_witness);
  EXPECT_TRUE(unbounded->IsProtectedAfter(*n_, middle_));
  EXPECT_TRUE(unbounded->IsProtectedAfter(*n_, shortest_));

  const auto plain = std::make_unique<Resolver>(nodes_);
  StoreLooseProofs(*plain);
  {
    const PvWorkBudget::Scope scope{nodes_.load(), budget};
    const auto cut = plain->Resolve(*n_, MateLen{14});
    EXPECT_FALSE(cut && cut->has_witness);
  }

  StoreLooseProofs(loose_);
  loose_.session.resolve.budget_retry = false;
  const PvWorkBudget::Scope scope{nodes_.load(), budget};
  const auto result = loose_.ResolveWithinBudget(*n_, MateLen{14});
  ASSERT_TRUE(result && result->has_witness);
  EXPECT_EQ(result->update.len, MateLen{8});
  EXPECT_FALSE(loose_.session.resolve.budget_retry);
}
}  // namespace komori::search
