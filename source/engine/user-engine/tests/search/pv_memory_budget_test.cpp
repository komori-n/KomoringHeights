#include <memory>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "komori/search/pv/budget/memory_budget.hpp"
#include "komori/search/pv/certificate/interposition_certificate.hpp"
#include "komori/search/pv/certificate/proof_certificate_reader.hpp"
#include "komori/search/pv/certificate/virtual_proof_ledger.hpp"
#include "test_lib.hpp"
#include "usi.h"

namespace komori::search {
namespace {

TEST(PvMemoryBudgetTest, SharedOwnersCopiesAndFinalReleaseUseCurrentStorage) {
  const auto budget = std::make_shared<PvMemoryBudget>(500);
  const PvMemoryBudgetScope scope{budget, 0};
  auto first = MakePvMemoryOwned<PvWitnessNode>(200);
  ASSERT_TRUE(first);
  auto shared = first;
  EXPECT_EQ(budget->Used(), 200U);
  auto copy = MakePvMemoryOwned<PvWitnessNode>(200, *first);
  ASSERT_TRUE(copy);
  EXPECT_EQ(budget->Used(), 400U);
  EXPECT_FALSE(MakePvMemoryOwned<PvWitnessNode>(200));
  EXPECT_TRUE(budget->Hit());
  first.reset();
  EXPECT_EQ(budget->Used(), 400U);
  EXPECT_EQ(shared.use_count(), 1);
  shared.reset();
  EXPECT_EQ(shared.use_count(), 0);  // 最後の強参照を手放した時点でpayload解放分が戻る。
  EXPECT_EQ(budget->Used(), 200U);
  copy.reset();
  EXPECT_EQ(budget->Used(), 0U);  // 失敗した試行や既解放分をliveへ累積しない。
  EXPECT_EQ(budget->Peak(), 400U);
}

TEST(PvMemoryBudgetTest, ConcurrentReservationSharesTheLimitWithoutTouchingHitOrPeak) {
  PvMemoryBudget budget{500};
  ASSERT_TRUE(budget.ReserveConcurrent(300));
  EXPECT_FALSE(budget.ReserveConcurrent(201));
  EXPECT_FALSE(budget.Hit());
  EXPECT_EQ(budget.Peak(), 0U);

  // PV thread は別 thread の予約を除いた残りだけを使える。
  EXPECT_TRUE(budget.Reserve(200));
  EXPECT_FALSE(budget.Reserve(1));
  EXPECT_TRUE(budget.Hit());
  budget.Release(300);
  budget.Release(200);
  EXPECT_EQ(budget.Used(), 0U);
}

TEST(PvMemoryBudgetTest, OtherThreadFinalReleaseReturnsTheAtomicPayloadCharge) {
  const auto budget = std::make_shared<PvMemoryBudget>(500);
  const PvMemoryBudgetScope scope{budget, 0};
  auto payload = MakePvMemoryOwned<PvWitnessNode>(200);
  ASSERT_TRUE(payload);
  EXPECT_EQ(payload.use_count(), 1);
  std::thread release{[held = std::move(payload)]() mutable { held.reset(); }};
  release.join();
  EXPECT_EQ(budget->Used(), 0U);
  EXPECT_TRUE(MakePvMemoryOwned<PvWitnessNode>(500));
  EXPECT_FALSE(budget->Hit());
}

TEST(PvMemoryBudgetTest, LaterAndNestedScopesKeepTheSameHeldOwner) {
  const auto budget = std::make_shared<PvMemoryBudget>(1000);
  PvNodePtr<PvWitnessNode> held;
  {
    const PvMemoryBudgetScope outer{budget, 50};
    held = MakePvMemoryOwned<PvWitnessNode>(200);
    ASSERT_TRUE(held);
    {
      const PvMemoryBudgetScope nested{std::make_shared<PvMemoryBudget>(1), 75};
      EXPECT_TRUE(nested.Ready());
      EXPECT_EQ(PvMemoryBudget::Current(), budget);
      EXPECT_EQ(budget->Used(), 325U);
    }
    EXPECT_EQ(budget->Used(), 250U);
    EXPECT_FALSE(budget->Reserve(1000));
  }
  EXPECT_EQ(budget->Used(), 200U);
  EXPECT_FALSE(PvMemoryBudget::Current());
  {
    const PvMemoryBudgetScope later{budget, 50};
    EXPECT_TRUE(later.Ready());
    EXPECT_FALSE(budget->Hit());
    EXPECT_EQ(budget->Used(), 250U);
    held.reset();
    EXPECT_EQ(budget->Used(), 50U);
  }
  EXPECT_EQ(budget->Used(), 0U);
}

TEST(PvMemoryBudgetTest, TwoLedgerCapacitiesShareTheGlobalEstimate) {
  const auto budget = std::make_shared<PvMemoryBudget>(2 * PvVirtualProofLedger::kByteLimit);
  const PvMemoryBudgetScope scope{budget, 0};
  auto old_ledger = MakePvMemoryOwned<PvVirtualProofLedger>(PvVirtualProofLedger::kByteLimit);
  auto new_ledger = MakePvMemoryOwned<PvVirtualProofLedger>(PvVirtualProofLedger::kByteLimit);
  ASSERT_TRUE(old_ledger);
  ASSERT_TRUE(new_ledger);
  EXPECT_EQ(budget->Used(), 192ULL * 1024 * 1024);
  EXPECT_FALSE(MakePvMemoryOwned<PvVirtualProofLedger>(PvVirtualProofLedger::kByteLimit));
  old_ledger.reset();
  EXPECT_EQ(budget->Used(), 96ULL * 1024 * 1024);
  new_ledger.reset();
  EXPECT_EQ(budget->Used(), 0U);
  EXPECT_EQ(PvMemoryBudget::kLimit, 512ULL * 1024 * 1024);
}

TEST(PvMemoryBudgetTest, LedgerChargesOnlyOwnedMetadataAndReturnsItAfterTheLastOwner) {
  TestNode n{"4k4/4G4/3RPR3/9/9/9/9/9/4K4 w - 1", NodeType::kAndNode};
  const auto budget = std::make_shared<PvMemoryBudget>(4 * 1024 * 1024);
  const PvMemoryBudgetScope scope{budget, 0};
  const auto base = sizeof(PvVirtualProofLedger) + 96;
  auto ledger = MakePvMemoryOwned<PvVirtualProofLedger>(base);
  ASSERT_TRUE(ledger);
  EXPECT_EQ(budget->Used(), base);
  EXPECT_EQ(ledger->LiveMetadataBytes(), 0U);
  auto actual = MakePvMemoryOwned<const PvProofCertificateNode>(
      256, PvProofCertificateNode{
               *PvCompletedState::TryPack(detail::InterpositionProofContext(*n), {}, MOVE_NONE), {}, nullptr, 1});
  ASSERT_TRUE(actual);
  const auto actual_bytes = budget->Used() - base;  // Raw snapshotの別領域も含む。
  ASSERT_TRUE(ledger->Observe(*n, actual, kAlwaysTrue));
  const auto source_cost = PvVirtualProofLedger::SourceMetadataBytes();
  EXPECT_EQ(ledger->sources.size(), 1U);
  EXPECT_EQ(ledger->LiveMetadataBytes(), source_cost);
  const auto held = base + actual_bytes + source_cost;
  EXPECT_EQ(budget->Used(), held);
  const auto local = ledger->bytes;
  ASSERT_TRUE(ledger->Observe(*n, actual, kAlwaysTrue));
  EXPECT_EQ(ledger->bytes, local);
  EXPECT_EQ(budget->Used(), held);
  ASSERT_TRUE(ledger->Charge(4096));
  EXPECT_EQ(ledger->bytes, local + 4096);
  EXPECT_EQ(budget->Used(), held);  // proof workは減らさず、既課金のpayloadへ二重課金しない。
  auto second = ledger;
  ledger.reset();
  actual.reset();
  EXPECT_EQ(budget->Used(), held);
  second.reset();
  EXPECT_EQ(budget->Used(), 0U);
  EXPECT_FALSE(budget->Hit());
}

TEST(PvMemoryBudgetTest, LedgerMetadataGlobalFailureDoesNotInsertOrLeakAReservation) {
  TestNode n{"4k4/4G4/3RPR3/9/9/9/9/9/4K4 w - 1", NodeType::kAndNode};
  const auto base = sizeof(PvVirtualProofLedger) + 96;
  const auto source_cost = PvVirtualProofLedger::SourceMetadataBytes();
  std::uint64_t actual_bytes{};
  {
    const auto sizing = std::make_shared<PvMemoryBudget>();
    const PvMemoryBudgetScope sizing_scope{sizing, 0};
    const auto actual = MakePvMemoryOwned<const PvProofCertificateNode>(
        256, PvProofCertificateNode{
                 *PvCompletedState::TryPack(detail::InterpositionProofContext(*n), {}, MOVE_NONE), {}, nullptr, 1});
    ASSERT_TRUE(actual);
    actual_bytes = sizing->Used();
  }
  const auto budget = std::make_shared<PvMemoryBudget>(base + actual_bytes + source_cost - 1);
  const PvMemoryBudgetScope scope{budget, 0};
  auto ledger = MakePvMemoryOwned<PvVirtualProofLedger>(base);
  auto actual = MakePvMemoryOwned<const PvProofCertificateNode>(
      256, PvProofCertificateNode{
               *PvCompletedState::TryPack(detail::InterpositionProofContext(*n), {}, MOVE_NONE), {}, nullptr, 1});
  ASSERT_TRUE(ledger);
  ASSERT_TRUE(actual);
  const auto local = ledger->bytes;
  EXPECT_TRUE(ledger->Observe(*n, actual, kAlwaysTrue));
  EXPECT_TRUE(budget->Hit());
  EXPECT_STREQ(ledger->reason, "memory_cap");
  EXPECT_TRUE(ledger->sources.empty());
  EXPECT_EQ(ledger->bytes, local);
  EXPECT_EQ(ledger->LiveMetadataBytes(), 0U);
  EXPECT_EQ(budget->Used(), base + actual_bytes);
  ledger.reset();
  actual.reset();
  EXPECT_EQ(budget->Used(), 0U);
}

TEST(PvMemoryBudgetTest, WitnessAndParentCapacityFailuresCannotPublishPartialActualProof) {
  TestNode n{"3pkp3/3p1p3/5G3/9/9/9/9/9/4K4 b G 1", NodeType::kOrNode};
  const auto before = n.Pos().sfen();
  const auto path = n->GetPathKey();
  const auto guide = [](const Node& current) -> std::optional<Move> { return USI::to_move(current.Pos(), "G*5b"); };
  std::uint64_t terminal{};
  {
    const auto move_scope = n->DoMoveScoped(USI::to_move(n.Pos(), "G*5b"));
    const auto sizing = std::make_shared<PvMemoryBudget>();
    const PvMemoryBudgetScope sizing_scope{sizing, 0};
    const auto leaf = ReadBoundedPvProofCertificate(*n, MateLen::Zero(), {}, kAlwaysTrue);
    ASSERT_TRUE(leaf);
    terminal = sizing->Used();
  }
  for (const auto limit : {terminal, terminal + sizeof(PvWitnessNode) + 96}) {
    const auto budget = std::make_shared<PvMemoryBudget>(limit);
    const PvMemoryBudgetScope scope{budget, 0};
    PvProofCertificateReadStatus status;
    EXPECT_FALSE(ReadBoundedPvProofCertificate(*n, MateLen{1}, guide, kAlwaysTrue, std::nullopt, &status));
    EXPECT_STREQ(status.reason, "memory_cap");
    EXPECT_STREQ(status.capacity_reason, "memory_cap");
    EXPECT_FALSE(status.stop_hit);
    EXPECT_TRUE(budget->Hit());
    EXPECT_EQ(budget->Used(), 0U);
    EXPECT_EQ(n.Pos().sfen(), before);
    EXPECT_EQ(n->GetPathKey(), path);
  }
  const auto move_scope = n->DoMoveScoped(USI::to_move(n.Pos(), "G*5b"));
  const auto budget = std::make_shared<PvMemoryBudget>(terminal);
  const PvMemoryBudgetScope scope{budget, 0};
  const auto leaf = ReadBoundedPvProofCertificate(*n, MateLen::Zero(), {}, kAlwaysTrue);
  ASSERT_TRUE(leaf);
  EXPECT_TRUE(leaf->resolution.has_witness);  // 実終端H0だけは空witnessで完成してよい。
  EXPECT_FALSE(leaf->resolution.witness);
}

TEST(PvMemoryBudgetTest, ReuseAfterGuideCannotCertifyOnceMemoryCapacityIsHit) {
  TestNode n{"3pkp3/3p1p3/5G3/9/9/9/9/9/4K4 b G 1", NodeType::kOrNode};
  const auto guide = [](const Node& current) -> std::optional<Move> { return USI::to_move(current.Pos(), "G*5b"); };
  const auto source = ReadBoundedPvProofCertificate(*n, MateLen{1}, guide, kAlwaysTrue);
  ASSERT_TRUE(source);
  const auto before = n.Pos().sfen();
  const auto path = n->GetPathKey();
  PvProofCertificateReadDiagnostics diagnostics;
  diagnostics.compare_reuse_after_guide = true;
  diagnostics.certified_reuse = [&](const Node&, MateLen) { return source->root; };
  const auto budget = std::make_shared<PvMemoryBudget>(sizeof(PvProofCertificateNode) + 96);
  const PvMemoryBudgetScope scope{budget, 0};
  PvProofCertificateReadStatus status;
  EXPECT_FALSE(ReadBoundedPvProofCertificate(*n, MateLen{1}, guide, kAlwaysTrue, std::nullopt, &status, &diagnostics));
  EXPECT_STREQ(status.reason, "memory_cap");
  EXPECT_STREQ(status.capacity_reason, "memory_cap");
  EXPECT_EQ(diagnostics.reused_logical_nodes, 0U);
  EXPECT_EQ(source->root->Update().len, MateLen{1});
  EXPECT_EQ(n.Pos().sfen(), before);
  EXPECT_EQ(n->GetPathKey(), path);
}

TEST(PvMemoryBudgetTest, MissingProjectionWitnessCannotPublishRuleOrHandAdjusted) {
  TestNode n{"3pkp3/3p1p3/5G3/9/9/9/9/9/4K4 b G 1", NodeType::kOrNode};
  const auto actual = ReadBoundedPvProofCertificate(
      *n, MateLen{1}, [](const Node& current) -> std::optional<Move> { return USI::to_move(current.Pos(), "G*5b"); },
      kAlwaysTrue);
  ASSERT_TRUE(actual);
  {
    const auto budget = std::make_shared<PvMemoryBudget>(0);
    const PvMemoryBudgetScope scope{budget, 0};
    const auto child = actual->root->Children().front();
    EXPECT_FALSE(ComposePvRuleProjection(
        *n, MateLen{1}, {{child.first, MateResolution{child.second->Update(), nullptr, true, nullptr}}}, false));
    EXPECT_TRUE(budget->Hit());
  }
  {
    const auto budget = std::make_shared<PvMemoryBudget>(sizeof(PvRuleProofNode) + 96);
    const PvMemoryBudgetScope scope{budget, 0};
    PvRuleCompositionCoverage coverage;
    PvInterpositionVerificationStatus status;
    EXPECT_FALSE(ReadComposedPvRuleProof(*n, actual->root, kAlwaysTrue, coverage, status));
    EXPECT_STREQ(status.reason, "memory_cap");
    EXPECT_FALSE(coverage.complete);
    EXPECT_EQ(actual->root->Update().len, MateLen{1});
  }
  TestNode native{"9/9/9/7Rk/6NN1/4GNN2/6GG1/6N2/4K4 w 2Gs 3", NodeType::kAndNode};
  const auto before = native.Pos().sfen();
  const auto source = ReadBoundedPvProofCertificate(
      *native, MateLen{2},
      [&](const Node& current) -> std::optional<Move> {
        for (const Move move : MoveList<LEGAL_ALL>{current.Pos()}) {
          if (!current.Pos().gives_check(move)) {
            continue;
          }
          const auto move_scope = native->DoMoveScoped(move);
          if (MoveList<LEGAL_ALL>{native.Pos()}.size() == 0) {
            return move;
          }
        }
        return std::nullopt;
      },
      kAlwaysTrue);
  ASSERT_TRUE(source);
  PvActualHandAdjustedStatus hand_adjusted_status;
  ASSERT_TRUE(RecordPvHandAdjustedActualProof(*native, source->root, GOLD, MateLen{2}, kAlwaysTrue,
                                              hand_adjusted_status, 10000));
  const auto budget = std::make_shared<PvMemoryBudget>(0);
  const PvMemoryBudgetScope scope{budget, 0};
  EXPECT_FALSE(RecordPvHandAdjustedActualProof(*native, source->root, GOLD, MateLen{2}, kAlwaysTrue,
                                               hand_adjusted_status, 10000));
  EXPECT_STREQ(hand_adjusted_status.reason, "memory_cap");
  EXPECT_EQ(native.Pos().sfen(), before);
  EXPECT_EQ(source->root->Update().len, MateLen{2});
}

}  // namespace
}  // namespace komori::search
