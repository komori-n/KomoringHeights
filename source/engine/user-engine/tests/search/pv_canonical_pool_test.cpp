#include <atomic>
#include <memory>
#include <thread>
#include <type_traits>
#include <vector>

#include <gtest/gtest.h>

#include "komori/search/core/search_core.hpp"
#include "komori/search/pv/certificate/proof_certificate_reader.hpp"
#include "komori/search/pv/types/canonical_pool.hpp"
#include "search/pv_completed_state_test_helper.hpp"
#include "test_lib.hpp"
#include "usi.h"

namespace komori::search {
namespace {
using H = PvProofCertificateNode;
using W = PvWitnessNode;
using HPtr = PvNodePtr<const H>;
using WPtr = PvNodePtr<const W>;

class PvCanonicalPoolTest : public ::testing::Test {
 protected:
  TestNode node_{"3pkp3/3p1p3/5G3/9/9/9/9/9/4K4 b G 1", NodeType::kOrNode};
  static std::optional<Move> Guide(const Node& node) { return USI::to_move(node.Pos(), "G*5b"); }
  HPtr Leaf() {
    const auto move = node_->DoMoveScoped(*Guide(*node_));
    auto proof = ReadBoundedPvProofCertificate(*node_, MateLen::Zero(), {}, kAlwaysTrue);
    EXPECT_TRUE(proof);
    return proof ? std::move(proof->root) : HPtr{};
  }
  HPtr Parent(const HPtr& child = {}) {
    PvProofCertificateReadDiagnostics diagnostics;
    diagnostics.certified_reuse = [&](const Node&, MateLen) { return child; };
    auto proof = ReadBoundedPvProofCertificate(*node_, MateLen{1}, Guide, kAlwaysTrue, std::nullopt, nullptr,
                                               child ? &diagnostics : nullptr);
    EXPECT_TRUE(proof);
    return proof ? std::move(proof->root) : HPtr{};
  }
};

TEST_F(PvCanonicalPoolTest, SharedChildSurvivesEitherParentAndIsReturnedAfterTheLastOwner) {
  const auto budget = std::make_shared<PvMemoryBudget>();
  {
    const PvMemoryBudgetScope memory{budget, 0};
    const PvCanonicalPoolScope pool;
    ASSERT_TRUE(pool.Ready());
    auto child = Leaf();
    auto left = Parent(child);
    auto right = Parent(child);
    ASSERT_TRUE(child && left && right);
    ASSERT_TRUE(child.IsPooled() && left.IsPooled() && right.IsPooled());
    EXPECT_EQ(left->Children().front().second, child);
    EXPECT_EQ(right->Children().front().second, child);
    EXPECT_EQ(left->NodeCount(), 2U);
    EXPECT_EQ(right->NodeCount(), 2U);
    const PvTestWeakNodePtr<const H> weak = child;
    child.reset();
    left.reset();
    EXPECT_FALSE(weak.expired());
    auto retained = weak.lock();
    ASSERT_TRUE(retained);
    EXPECT_EQ(right->Children().front().second, retained);
    retained.reset();
    right.reset();
    EXPECT_TRUE(weak.expired());
    const auto empty = PvCurrentCanonicalPoolMetrics();
    EXPECT_EQ(empty.live_nodes, 0U);
    EXPECT_EQ(empty.retiring_nodes, 0U);
    EXPECT_EQ(empty.external_handles, 0U);
    EXPECT_EQ(empty.chunks, 0U);
  }
  EXPECT_EQ(budget->Used(), 0U);
  EXPECT_EQ(budget->PoolPacked(), 0U);
}

TEST_F(PvCanonicalPoolTest, BorrowedPayloadGettersDoNotAcquireReferenceOrLookupLocks) {
  const PvMemoryBudgetScope memory{std::make_shared<PvMemoryBudget>(), 0};
  const PvCanonicalPoolScope pool;
  auto parent = Parent();
  ASSERT_TRUE(parent && parent.IsPooled());
  const auto witness = parent->Witness();
  const auto before = PvCurrentCanonicalPoolMetrics();
  for (unsigned i = 0; i < 100; ++i) {
    EXPECT_EQ(parent->Context(), witness->Context());
    EXPECT_EQ(parent->Update().len, witness->Update().len);
    EXPECT_EQ(parent->Selected(), witness->GetMove());
    EXPECT_EQ(parent->NodeCount(), 2U);
  }
  auto current = PvCurrentCanonicalPoolMetrics();
  EXPECT_EQ(current.lookup_locks, before.lookup_locks);
  EXPECT_EQ(current.retain_locks, before.retain_locks);
  EXPECT_EQ(current.release_locks, before.release_locks);
  const auto child = parent->Children().front().second;
  current = PvCurrentCanonicalPoolMetrics();
  EXPECT_EQ(current.lookup_locks, before.lookup_locks + 1);
  const auto after_lookup = current;
  for (unsigned i = 0; i < 100; ++i) {
    EXPECT_EQ(child->Update().len, MateLen::Zero());
  }
  HPtr owned = child;
  current = PvCurrentCanonicalPoolMetrics();
  EXPECT_EQ(current.lookup_locks, after_lookup.lookup_locks);
  EXPECT_EQ(current.retain_locks, after_lookup.retain_locks + 1);
  HPtr moved = std::move(owned);
  EXPECT_EQ(PvCurrentCanonicalPoolMetrics().retain_locks, current.retain_locks);
  moved.reset();
  EXPECT_EQ(PvCurrentCanonicalPoolMetrics().release_locks, current.release_locks + 1);
}

TEST_F(PvCanonicalPoolTest, EmptyChunkReturnsBeforeSessionEndAndStaleGenerationCannotRelock) {
  const auto budget = std::make_shared<PvMemoryBudget>();
  {
    const PvMemoryBudgetScope memory{budget, 0};
    const PvCanonicalPoolScope pool;
    std::vector<HPtr> leaves;
    leaves.reserve(1025);
    for (unsigned i = 0; i < 1025; ++i) {
      leaves.push_back(Leaf());
    }
    ASSERT_TRUE(leaves.front() && leaves.back());
    const auto old_ticket = leaves.front().Ticket();
    const auto old_id = leaves.front().InternalId();
    const PvTestWeakNodePtr<const H> stale = leaves.front();
    const auto full = PvCurrentCanonicalPoolMetrics();
    ASSERT_EQ(full.chunks, 2U);
    ASSERT_EQ(full.live_nodes, 1025U);
    for (unsigned i = 0; i < 1024; ++i) {
      leaves[i].reset();
    }
    const auto partial = PvCurrentCanonicalPoolMetrics();
    EXPECT_EQ(partial.live_nodes, 1U);
    EXPECT_EQ(partial.chunks, 1U);
    EXPECT_EQ(partial.returned_chunks, full.returned_chunks + 1);
    EXPECT_LT(partial.reserved_bytes, full.reserved_bytes);
    EXPECT_FALSE(stale.lock());
    // 残るchunkの未使用slotを先に使い切る。空chunkの再確保はその後に起こる。
    for (unsigned i = 1; i < 1024; ++i) {
      leaves.push_back(Leaf());
    }
    auto replacement = Leaf();
    ASSERT_TRUE(replacement);
    EXPECT_EQ(replacement.InternalId(), old_id);
    EXPECT_NE(replacement.Ticket(), old_ticket);
    EXPECT_FALSE(stale.lock());
    leaves.clear();
    replacement.reset();
    EXPECT_EQ(PvCurrentCanonicalPoolMetrics().chunks, 0U);
    EXPECT_EQ(PvCurrentCanonicalPoolMetrics().external_handles, 0U);
  }
  EXPECT_EQ(budget->Used(), 0U);
}

TEST_F(PvCanonicalPoolTest, WitnessKeepsItsIndependentStateAfterTheEntireHOwnerIsDestroyed) {
  const auto budget = std::make_shared<PvMemoryBudget>();
  WPtr independent;
  PvTestWeakNodePtr<const H> weak_h;
  PvWitnessContext context{};
  PvCompletedUpdate update{};
  Move move{MOVE_NONE};
  {
    const PvMemoryBudgetScope memory{budget, 0};
    const PvCanonicalPoolScope pool;
    auto parent = Parent();
    ASSERT_TRUE(parent);
    weak_h = parent;
    independent = parent->Witness();
    ASSERT_TRUE(independent && independent.IsPooled());
    context = independent->Context();
    update = independent->Update();
    move = independent->GetMove();
  }
  EXPECT_TRUE(weak_h.expired());
  EXPECT_EQ(independent->Context(), context);
  EXPECT_EQ(independent->Update().len, update.len);
  EXPECT_EQ(independent->GetMove(), move);
  EXPECT_FALSE(independent->Next());
  EXPECT_GT(budget->Used(), 0U);
  EXPECT_EQ(budget->PoolPacked() >> 32, 1U);
  independent.reset();
  EXPECT_EQ(budget->Used(), 0U);
  EXPECT_EQ(budget->PoolPacked(), 0U);
}

TEST_F(PvCanonicalPoolTest, ForeignFinalReleaseUsesCapturedBudgetWithNoThreadLocalScope) {
  const auto budget = std::make_shared<PvMemoryBudget>();
  HPtr parent;
  {
    const PvMemoryBudgetScope memory{budget, 0};
    const PvCanonicalPoolScope pool;
    parent = Parent();
    ASSERT_TRUE(parent && parent.IsPooled());
  }
  ASSERT_GT(budget->Used(), 0U);
  std::thread destroy{[held = std::move(parent)]() mutable {
    EXPECT_FALSE(PvMemoryBudget::Current());
    held.reset();
    EXPECT_FALSE(PvMemoryBudget::Current());
  }};
  destroy.join();
  EXPECT_EQ(budget->Used(), 0U);
  EXPECT_EQ(budget->PoolPacked(), 0U);
}

TEST_F(PvCanonicalPoolTest, RepairDestructorCanReenterOwnerAndRetiringSlotIsNotReused) {
  const auto budget = std::make_shared<PvMemoryBudget>();
  {
    const PvMemoryBudgetScope memory{budget, 0};
    const PvCanonicalPoolScope pool;
    auto source = Parent();
    ASSERT_TRUE(source);
    const auto state = source->Witness()->state;
    source.reset();
    WPtr replacement;
    PvTestWeakNodePtr<const W> stale;
    std::uint32_t retired_id{};
    bool callback{};
    auto repair = std::shared_ptr<const PvSelectionRepair>{
        new PvSelectionRepair{}, [&](const auto* value) {
          callback = true;
          const auto during = PvCurrentCanonicalPoolMetrics();  // 同ownerのmutexへ再入しても停止しない。
          EXPECT_GE(during.retiring_nodes, 2U);                 // Wとrepairのslotはまだ再利用できない。
          EXPECT_GT(during.chunks, 0U);
          EXPECT_FALSE(stale.lock());
          replacement = MakePvCanonicalWitness(state, {}, std::make_shared<const PvSelectionRepair>());
          EXPECT_TRUE(replacement);
          EXPECT_NE(replacement.InternalId(), retired_id);
          delete value;
        }};
    auto witness = MakePvCanonicalWitness(state, {}, repair);
    ASSERT_TRUE(witness && witness.IsPooled());
    retired_id = witness.InternalId();
    stale = witness;
    repair.reset();
    witness.reset();
    EXPECT_TRUE(callback);
    EXPECT_TRUE(replacement);
    auto reused = MakePvCanonicalWitness(state, {});
    ASSERT_TRUE(reused);
    EXPECT_EQ(reused.InternalId(), retired_id);  // callback完了後は空いたslotを利用できる。
    EXPECT_FALSE(stale.lock());
    replacement.reset();
    reused.reset();
    const auto empty = PvCurrentCanonicalPoolMetrics();
    EXPECT_EQ(empty.live_nodes, 0U);
    EXPECT_EQ(empty.retiring_nodes, 0U);
    EXPECT_EQ(empty.chunks, 0U);
  }
  EXPECT_EQ(budget->Used(), 0U);
}

TEST_F(PvCanonicalPoolTest, ChunkReservationFailurePreservesEveryPreviouslyPublishedNode) {
  constexpr auto limit = 2ULL * 1024 * 1024;
  const auto budget = std::make_shared<PvMemoryBudget>(limit);
  {
    const PvMemoryBudgetScope memory{budget, 0};
    const PvCanonicalPoolScope pool;
    std::vector<HPtr> leaves;
    for (unsigned i = 0; i < 1024; ++i) {
      leaves.push_back(Leaf());
    }
    ASSERT_TRUE(leaves.front());
    const auto context = leaves.front()->Context();
    const auto ticket = leaves.front().Ticket();
    const auto before = PvCurrentCanonicalPoolMetrics();
    const auto filler = limit - budget->Used();
    ASSERT_TRUE(budget->Reserve(filler));
    const auto move = node_->DoMoveScoped(*Guide(*node_));
    PvProofCertificateReadStatus status;
    EXPECT_FALSE(ReadBoundedPvProofCertificate(*node_, MateLen::Zero(), {}, kAlwaysTrue, std::nullopt, &status));
    EXPECT_TRUE(budget->Hit());
    EXPECT_STREQ(status.reason, "memory_cap");
    EXPECT_EQ(leaves.front()->Context(), context);
    EXPECT_EQ(leaves.front().Ticket(), ticket);
    const auto after = PvCurrentCanonicalPoolMetrics();
    EXPECT_EQ(after.live_nodes, before.live_nodes);
    EXPECT_EQ(after.chunks, before.chunks);
    EXPECT_EQ(after.external_handles, before.external_handles);
    EXPECT_EQ(budget->Used(), limit);
    budget->Release(filler);
  }
  EXPECT_EQ(budget->Used(), 0U);
}

TEST_F(PvCanonicalPoolTest, RejectedForeignRawAdoptionDoesNotChangeItsSuppliedState) {
  auto foreign = Leaf();
  ASSERT_TRUE(foreign && !foreign.IsPooled());
  const auto context = foreign->Context();
  const auto count = foreign->NodeCount();
  const auto budget = std::make_shared<PvMemoryBudget>(1);
  {
    const PvMemoryBudgetScope memory{budget, 0};
    EXPECT_FALSE(foreign->PvMemoryReady());
    EXPECT_TRUE(budget->Hit());
    EXPECT_EQ(foreign->Context(), context);
    EXPECT_EQ(foreign->NodeCount(), count);
    EXPECT_EQ(budget->Used(), 0U);
  }
  EXPECT_TRUE(foreign->PvMemoryReady());
  EXPECT_EQ(foreign->Context(), context);
}

TEST_F(PvCanonicalPoolTest, ForeignOwnerAndRawChildrenKeepFallbackOwnership) {
  const auto first_budget = std::make_shared<PvMemoryBudget>();
  HPtr foreign;
  {
    const PvMemoryBudgetScope memory{first_budget, 0};
    const PvCanonicalPoolScope pool;
    foreign = Leaf();
  }
  auto raw = Leaf();
  const auto second_budget = std::make_shared<PvMemoryBudget>();
  {
    const PvMemoryBudgetScope memory{second_budget, 0};
    const PvCanonicalPoolScope pool;
    for (const auto& child : {foreign, raw}) {
      auto parent = Parent(child);
      ASSERT_TRUE(parent);
      EXPECT_FALSE(parent.IsPooled());
      EXPECT_EQ(parent->Children().front().second, child);
      EXPECT_EQ(parent->NodeCount(), 2U);
    }
  }
  foreign.reset();
  EXPECT_EQ(first_budget->Used(), 0U);
  EXPECT_GT(second_budget->Used(), 0U);  // 採用した外部Raw入力はまだ保持される。
  raw.reset();
  EXPECT_EQ(second_budget->Used(), 0U);
}

static_assert(sizeof(HPtr) == (sizeof(void*) == 8 ? 32 : (alignof(std::uint64_t) == 8 ? 24 : 20)));
static_assert(sizeof(PvNodeBorrow<const H>) == (sizeof(void*) == 8 ? 24 : 16));
static_assert(!std::is_constructible_v<PvNodeBorrow<const H>, HPtr&&>);
}  // namespace
}  // namespace komori::search
