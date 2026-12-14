#include <array>
#include <atomic>
#include <limits>
#include <thread>
#include <type_traits>
#include <vector>

#include <gtest/gtest.h>

#include "komori/search/core/search_core.hpp"
#include "search/pv_completed_state_test_helper.hpp"

namespace komori::search {
namespace {
void ExpectExactUpdate(const NodeValue& a, const NodeValue& b) {
  EXPECT_EQ(a.hand, b.hand);
  EXPECT_EQ(a.len, b.len);
  EXPECT_EQ(a.unused, b.unused);
  EXPECT_EQ(a.effective_unused, b.effective_unused);
  EXPECT_EQ(a.pn, b.pn);
  EXPECT_EQ(a.dn, b.dn);
  EXPECT_EQ(a.repetition_start, b.repetition_start);
}
}  // namespace

TEST(PvCompletedStateTest, PreservesNativeFieldsAndLegacyContextRepresentation) {
  std::size_t count = 0;
  const std::array<std::pair<PieceCount, PieceCount>, 3> spare{
      {{0, 0},
       {7, 8},
       {std::numeric_limits<PieceCount>::max(), static_cast<PieceCount>(std::numeric_limits<PieceCount>::max() - 1)}}};
  for (const auto len : {0U, 1U, 3999U}) {
    for (const Depth depth : {0, 1, 4000}) {
      for (const auto type : {NodeType::kOrNode, NodeType::kAndNode}) {
        for (const Key key : std::array<Key, 3>{0, 1ULL << 63, ~0ULL}) {
          for (const auto hand : std::array<Hand, 2>{HAND_ZERO, static_cast<Hand>(0xffffffffU)}) {
            for (const auto& counts : spare) {
              for (const auto move : std::array<Move, 2>{MOVE_NONE, static_cast<Move>(0x12345678U)}) {
                const PvWitnessContext context{key,   ~key, hand, static_cast<Hand>(~static_cast<std::uint32_t>(hand)),
                                               depth, type};
                const NodeValue update{hand, MateLen{len}, counts.first, counts.second};
                const auto state = PvCompletedState::TryPack(context, update, move);
                ASSERT_TRUE(state);
                EXPECT_EQ(state->Context().ToArray(), context.ToArray());
                ExpectExactUpdate(state->Update(), update);
                EXPECT_EQ(state->GetMove(), move);
                ++count;
              }
            }
          }
        }
      }
    }
  }
  EXPECT_EQ(count, 648U);
  EXPECT_EQ(sizeof(PvCompletedState), 40U);
  EXPECT_EQ(sizeof(PvProofCertificateNode), 8U);
  EXPECT_EQ(sizeof(PvWitnessNode), 56U);
  static_assert(std::is_same_v<decltype(std::declval<const PvProofCertificateNode&>().NodeCount()), std::uint64_t>);
  PvProofCertificateNode proof;
  SetPvNodeCountForTest(proof, std::numeric_limits<std::uint64_t>::max());
  EXPECT_EQ(proof.NodeCount(), std::numeric_limits<std::uint64_t>::max());
}

TEST(PvCompletedStateTest, RejectsOutOfRangeDepthAndLengthWithoutChangingTheOldState) {
  const PvWitnessContext context{1, 2, HAND_ZERO, HAND_ZERO, 0, NodeType::kOrNode};
  NodeValue update{};
  update.len = MateLen{1};
  auto state = PvCompletedState::TryPack(context, update, MOVE_NONE);
  ASSERT_TRUE(state);
  for (const Depth depth : {-1, 4001, 65535, 65536}) {
    auto bad = context;
    bad.depth = depth;
    EXPECT_FALSE(PvCompletedState::TryPack(bad, update, MOVE_NONE));
    EXPECT_FALSE(TrySetPvContextForTest(*state, bad));
    EXPECT_EQ(state->Context(), context);
  }
  for (const auto len : {MateLen::Min(), MateLen::Minus1(), MateLen::MaxLen(), MateLen::Infinite()}) {
    auto bad = update;
    bad.len = len;
    EXPECT_FALSE(TrySetPvUpdateForTest(*state, bad));
    ExpectExactUpdate(state->Update(), update);
    EXPECT_EQ(bad.len, len);
  }
  auto bad = update;
  bad.pn = 1;
  EXPECT_FALSE(TrySetPvUpdateForTest(*state, bad));
  bad = update;
  bad.dn = 0;
  EXPECT_FALSE(TrySetPvUpdateForTest(*state, bad));
  bad = update;
  bad.repetition_start = 0;
  EXPECT_FALSE(TrySetPvUpdateForTest(*state, bad));
  ExpectExactUpdate(state->Update(), update);
}

TEST(PvCompletedStateTest, WitnessOwnsItsCompleteStateAfterCertificateRelease) {
  const PvWitnessContext context{~Key{0}, Key{1} << 63, Hand{0x1234}, Hand{0x5678}, 4000, NodeType::kAndNode};
  const NodeValue update{Hand{0x9abc}, MateLen{3999}, 7, 8};
  const auto state = PvCompletedState::TryPack(context, update, static_cast<Move>(0x12345678U));
  ASSERT_TRUE(state);
  auto witness = std::make_shared<PvWitnessNode>();
  witness->state = *state;
  {
    auto certificate = std::make_shared<PvProofCertificateNode>();
    EXPECT_TRUE(TrySetPvStateForTest(*certificate, *state));
    EXPECT_TRUE(TrySetPvWitnessForTest(*certificate, witness));
    EXPECT_EQ(certificate->Witness().get(), witness.get());
  }
  EXPECT_EQ(witness->Context().ToArray(), context.ToArray());
  ExpectExactUpdate(witness->Update(), update);
  EXPECT_EQ(witness->GetMove(), static_cast<Move>(0x12345678U));
}

TEST(PvCompletedStateTest, ForeignMutableWitnessAliasCannotChangeTheHStateSnapshot) {
  const PvWitnessContext context{1, 2, HAND_ZERO, HAND_ZERO, 1, NodeType::kOrNode};
  const NodeValue update{HAND_ZERO, MateLen{1}, 7, 8};
  const auto state = PvCompletedState::TryPack(context, update, static_cast<Move>(0x12345678U));
  ASSERT_TRUE(state);
  auto mutable_witness = std::make_shared<PvWitnessNode>();
  mutable_witness->state = *state;
  auto leaf = std::make_shared<PvProofCertificateNode>();
  PvProofCertificateNode original{*state, {{static_cast<Move>(0x12345678U), leaf}}, mutable_witness, 2};
  EXPECT_FALSE(IsPvCompactForTest(original));
  auto copy = original;
  auto changed = context;
  changed.path_key ^= 1;
  ASSERT_TRUE(TrySetPvContextForTest(*mutable_witness, changed));
  EXPECT_EQ(original.Context(), context);
  EXPECT_EQ(copy.Context(), context);
  ASSERT_TRUE(TrySetPvContextForTest(copy, changed));
  auto new_update = update;
  new_update.unused = 3;
  ASSERT_TRUE(TrySetPvUpdateForTest(copy, new_update));
  ASSERT_TRUE(SetPvSelectedForTest(copy, MOVE_NONE));
  EXPECT_EQ(original.Context(), context);
  ExpectExactUpdate(original.Update(), update);
  EXPECT_EQ(original.Selected(), static_cast<Move>(0x12345678U));
  EXPECT_EQ(mutable_witness->Context(), changed);
  ExpectExactUpdate(mutable_witness->Update(), update);
  EXPECT_EQ(mutable_witness->GetMove(), static_cast<Move>(0x12345678U));
}

TEST(PvCompletedStateTest, ClearingChildrenPreservesStateWhenUniqueRawSnapshotBecomesTerminal) {
  const PvWitnessContext context{~Key{0}, Key{1} << 63, Hand{0x1234}, Hand{0x5678}, 4000, NodeType::kAndNode};
  const NodeValue update{Hand{0x9abc}, MateLen::Zero(), 7, 8};
  const auto state = PvCompletedState::TryPack(context, update, MOVE_NONE);
  ASSERT_TRUE(state);
  PvProofCertificateNode input{
      *state, {{static_cast<Move>(0x12345678U), std::make_shared<PvProofCertificateNode>()}}, nullptr, 1};
  ASSERT_FALSE(IsPvCompactForTest(input));
  ASSERT_EQ(input.Children().size(), 1U);

  ASSERT_TRUE(TrySetPvChildrenForTest(input, {}));

  EXPECT_TRUE(IsPvCompactForTest(input));
  EXPECT_EQ(input.Context().ToArray(), context.ToArray());
  ExpectExactUpdate(input.Update(), update);
  EXPECT_EQ(input.Selected(), MOVE_NONE);
  EXPECT_TRUE(input.Children().empty());
  EXPECT_FALSE(input.Witness());
  EXPECT_EQ(input.NodeCount(), 1U);
}

TEST(PvCompletedStateTest, ClearingWitnessPreservesStateWhenUniqueRawSnapshotBecomesTerminal) {
  const PvWitnessContext context{~Key{0}, Key{1} << 63, Hand{0x1234}, Hand{0x5678}, 4000, NodeType::kAndNode};
  const NodeValue update{Hand{0x9abc}, MateLen::Zero(), 7, 8};
  const auto state = PvCompletedState::TryPack(context, update, MOVE_NONE);
  ASSERT_TRUE(state);
  auto witness = std::make_shared<PvWitnessNode>();
  witness->state = *state;
  PvProofCertificateNode input{*state, {}, std::move(witness), 1};
  ASSERT_FALSE(IsPvCompactForTest(input));
  ASSERT_TRUE(input.Witness());

  ASSERT_TRUE(TrySetPvWitnessForTest(input, nullptr));

  EXPECT_TRUE(IsPvCompactForTest(input));
  EXPECT_EQ(input.Context().ToArray(), context.ToArray());
  ExpectExactUpdate(input.Update(), update);
  EXPECT_EQ(input.Selected(), MOVE_NONE);
  EXPECT_TRUE(input.Children().empty());
  EXPECT_FALSE(input.Witness());
  EXPECT_EQ(input.NodeCount(), 1U);
}

TEST(PvCompletedStateTest, RawSnapshotCapacityFailureDoesNotBecomeAnEmptyTerminal) {
  const auto state = PvCompletedState::TryPack(PvWitnessContext{1, 2, HAND_ZERO, HAND_ZERO, 0, NodeType::kOrNode},
                                               NodeValue{HAND_ZERO, MateLen{1}}, MOVE_NONE);
  ASSERT_TRUE(state);
  const auto budget = std::make_shared<PvMemoryBudget>(1);
  const PvMemoryBudgetScope scope{budget, 0};
  PvProofCertificateNode input{*state, {}, nullptr, 2};
  EXPECT_FALSE(input.PvMemoryReady());
  EXPECT_LT(input.Context().depth, 0);
  EXPECT_EQ(input.NodeCount(), 2U);
  EXPECT_TRUE(budget->Hit());
  EXPECT_EQ(budget->Used(), 0U);
}

TEST(PvCompletedStateTest, ForeignSharedSnapshotAdoptsOnceAndReturnsAfterItsLastOwner) {
  const auto state = PvCompletedState::TryPack(PvWitnessContext{}, NodeValue{HAND_ZERO, MateLen{1}}, MOVE_NONE);
  ASSERT_TRUE(state);
  auto input =
      std::make_unique<PvProofCertificateNode>(*state, std::vector<PvProofCertificateNode::Edge>{}, nullptr, 2);
  EXPECT_FALSE(IsPvCompactForTest(*input));
  const auto budget = std::make_shared<PvMemoryBudget>(4096);
  const PvMemoryBudgetScope scope{budget, 0};
  const auto bytes = input->RetainedBytes();
  auto first = MakePvMemoryOwned<PvProofCertificateNode>(bytes, *input);
  ASSERT_TRUE(first);
  const auto first_cost = budget->Used();
  EXPECT_GT(first_cost, bytes);
  auto second = MakePvMemoryOwned<PvProofCertificateNode>(bytes, *input);
  ASSERT_TRUE(second);
  EXPECT_EQ(budget->Used(), first_cost + bytes);
  first.reset();
  second.reset();
  EXPECT_EQ(budget->Used(), first_cost - bytes);
  input.reset();
  EXPECT_EQ(budget->Used(), 0U);
}

TEST(PvCompletedStateTest, PreparedRawSnapshotReadyAndStateGettersAreConcurrentReadOnly) {
  const PvWitnessContext context{11, 22, HAND_ZERO, HAND_ZERO, 7, NodeType::kOrNode};
  const NodeValue update{HAND_ZERO, MateLen{3}, 1, 2};
  const auto state = PvCompletedState::TryPack(context, update, MOVE_NONE);
  ASSERT_TRUE(state);
  const auto budget = std::make_shared<PvMemoryBudget>(4096);
  std::shared_ptr<const PvProofCertificateNode> input;
  {
    const PvMemoryBudgetScope scope{budget, 0};
    input =
        std::make_shared<const PvProofCertificateNode>(*state, std::vector<PvProofCertificateNode::Edge>{}, nullptr, 2);
    ASSERT_TRUE(input->PvMemoryReady());
  }
  const auto charged = budget->Used();
  ASSERT_GT(charged, 0U);
  std::atomic<bool> start{false}, valid{true};
  std::vector<std::thread> readers;
  for (unsigned worker = 0; worker < 4; ++worker) {
    readers.emplace_back([&, worker] {
      while (!start.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      for (unsigned i = 0; i < 20000; ++i) {
        if (worker < 2 && !input->PvMemoryReady()) {
          valid.store(false, std::memory_order_relaxed);
        }
        const auto got = input->Update();
        if (input->Context() != context || input->NodeCount() != 2 || input->Selected() != MOVE_NONE ||
            got.hand != update.hand || got.len != update.len || got.unused != update.unused ||
            got.effective_unused != update.effective_unused || got.pn != update.pn || got.dn != update.dn ||
            got.repetition_start != update.repetition_start) {
          valid.store(false, std::memory_order_relaxed);
        }
      }
    });
  }
  start.store(true, std::memory_order_release);
  for (auto& reader : readers) {
    reader.join();
  }
  EXPECT_TRUE(valid.load());
  EXPECT_EQ(budget->Used(), charged);
  input.reset();
  EXPECT_EQ(budget->Used(), 0U);
}

TEST(PvCompletedStateTest, ConcurrentFirstRawAdoptionChargesExactlyOneOwnerAndPreservesGetters) {
  const PvWitnessContext context{31, 42, HAND_ZERO, HAND_ZERO, 4, NodeType::kOrNode};
  const NodeValue update{HAND_ZERO, MateLen{5}, 2, 3};
  const auto state = PvCompletedState::TryPack(context, update, MOVE_NONE);
  ASSERT_TRUE(state);
  auto input =
      std::make_shared<const PvProofCertificateNode>(*state, std::vector<PvProofCertificateNode::Edge>{}, nullptr, 2);
  std::array<std::shared_ptr<PvMemoryBudget>, 4> budgets;
  for (auto& budget : budgets) {
    budget = std::make_shared<PvMemoryBudget>(4096);
  }
  std::atomic<bool> start{false}, valid{true};
  std::vector<std::thread> readers;
  for (unsigned worker = 0; worker < budgets.size(); ++worker) {
    readers.emplace_back([&, worker] {
      // Reserve/BeginはそれぞれのPV threadが独立budgetへ行う。共有snapshotのadoptionだけを競合させる。
      const PvMemoryBudgetScope scope{budgets[worker], 0};
      while (!start.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      for (unsigned i = 0; i < 10000; ++i) {
        if (!input->PvMemoryReady() || input->Context() != context || input->Update().len != update.len ||
            input->Update().effective_unused != update.effective_unused || input->NodeCount() != 2) {
          valid.store(false, std::memory_order_relaxed);
        }
      }
    });
  }
  start.store(true, std::memory_order_release);
  for (auto& reader : readers) {
    reader.join();
  }
  EXPECT_TRUE(valid.load());
  std::size_t charged_owners{};
  for (const auto& budget : budgets) {
    charged_owners += budget->Used() > 0;
    EXPECT_FALSE(budget->Hit());
  }
  EXPECT_EQ(charged_owners, 1U);
  EXPECT_EQ(input->Context(), context);
  ExpectExactUpdate(input->Update(), update);
  input.reset();
  for (const auto& budget : budgets) {
    EXPECT_EQ(budget->Used(), 0U);
  }
}

}  // namespace komori::search
