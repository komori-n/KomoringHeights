#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>
#include <usi.h>

#include "komori/common/defer.hpp"
#include "komori/search/core/search_core.hpp"
#include "komori/search/pv/certificate/proof_certificate_reader.hpp"
#include "komori/search/pv/certificate/selection_compare.hpp"
#include "komori/search/pv/repair/defense_audit.hpp"
#include "komori/search/report/search_info_reporter.hpp"
#include "search/pv_completed_state_test_helper.hpp"
#include "search/pv_witness_context_test_helper.hpp"
#include "test_lib.hpp"

namespace komori::search {
namespace {
PvWitnessNode MakeTestPvWitnessNode(Move move,
                                    PvNodePtr<const PvWitnessNode> next,
                                    const NodeValue& update,
                                    const PvWitnessContext& context,
                                    std::shared_ptr<const PvSelectionRepair> repair) {
  const auto packed = PvCompletedState::TryPack(context, update, move);
  EXPECT_TRUE(packed);
  return PvWitnessNode{packed.value_or(PvCompletedState{}), std::move(next), std::move(repair)};
}
}  // namespace

namespace {

struct TtDumpCapturingOutput : EngineOutputInterface {
  std::vector<std::string> messages;

  void operator()(const SearchState&, const MultiPVInfo&) override {}
  void operator()(const SearchState&, std::string_view message) override { messages.emplace_back(message); }
  void OutputResult(const SearchState&, MovesFromRootView) override {}
  void SetMateSearch(bool) override {}
};

class SearchCorePvMate1Test : public testing::Test {
 protected:
  SearchCorePvMate1Test()
      : monitor_{Span<std::atomic_uint64_t*>{node_counters_},
                 &stop_,
                 /*tt_capacity=*/1,
                 /*pv_interval_ms=*/1000,
                 /*time_limit_ms=*/std::numeric_limits<TimePoint>::max(),
                 std::numeric_limits<std::uint64_t>::max(),
                 /*num_threads=*/1},
        core_{monitor_, tt_, root_moves_, 0, false, false, 1, false} {
    tt_.Resize(16);
  }

  std::atomic_uint64_t& nodes_{ResetSearchNodes()};
  NodeCounters node_counters_{&nodes_};
  std::atomic_bool stop_{false};
  tt::TranspositionTable tt_{};
  RootMoves root_moves_{};
  SearchMonitor monitor_;
  SearchCore core_;
};

TEST_F(SearchCorePvMate1Test, ConstructsShortcutWitnessInResolveMate) {
  ::TestNode n{"8k/8p/7G+P/7r1/9/9/9/9/9 b Gr2b2g4s4n4l16p 1", NodeType::kOrNode};
  const Move expected_move = Mate::mate_1ply_for_pv(n->Pos());
  ASSERT_NE(expected_move, MOVE_NONE);

  const auto pv = core_.ConstructPv(*n, {MateLen{1}});

  ASSERT_TRUE(pv.has_value());
  ASSERT_EQ(pv->size(), 1);
  EXPECT_EQ((*pv)[0], expected_move);
}

TEST_F(SearchCorePvMate1Test, TtDumpSelectsProvenChildWithoutParentEntry) {
  ::TestNode n{"8k/8p/7G+P/7r1/9/9/9/9/9 b Gr2b2g4s4n4l16p 1", NodeType::kOrNode};
  const Move expected_move = Mate::mate_1ply_for_pv(n->Pos());
  ASSERT_NE(expected_move, MOVE_NONE);
  {
    const auto move_scope = n->DoMoveScoped(expected_move);
    tt_.StoreProtected(*n, tt::SearchResult::MakeProven(n->OrHand(), MateLen::Zero(), 0));
  }

  LocalExpansion root_expansion{ExactLenTag{}, {}, tt_, *n, VisitState::kFirstVisit, MateLen::MaxLen()};
  EngineOption option{};
  option.diag.debug_output = true;  // 内部診断のメッセージを検査する。
  TtDumpCapturingOutput output;
  SearchInfoReporter reporter{output,
                              monitor_,
                              tt_,
                              root_expansion,
                              option,
                              root_moves_,
                              ScoreMaker{option.score_calculation, n->GetNodeType()}};
  core_.SetReporter(&reporter);

  ASSERT_TRUE(core_.OutputTtDump(*n));

  const std::string move_key = "move=" + USI::move(expected_move);
  const auto parent = std::find_if(output.messages.begin(), output.messages.end(), [](const std::string& message) {
    return message.find("tt_dump parent") != std::string::npos;
  });
  ASSERT_NE(parent, output.messages.end());
  EXPECT_NE(parent->find("selected=" + USI::move(expected_move)), std::string::npos);
  EXPECT_NE(parent->find("selection_source=candidate_order"), std::string::npos);

  const auto selected = std::find_if(output.messages.begin(), output.messages.end(), [&](const std::string& message) {
    return message.find("tt_dump child") != std::string::npos && message.find(move_key) != std::string::npos;
  });
  ASSERT_NE(selected, output.messages.end());
  EXPECT_NE(selected->find("selected=1"), std::string::npos);
  EXPECT_NE(selected->find("pv_rank=0"), std::string::npos);
  EXPECT_NE(selected->find("pv_pn=0"), std::string::npos);
  EXPECT_NE(selected->find("pv_resolved=1"), std::string::npos);
}

TEST_F(SearchCorePvMate1Test, DoesNotInvokeValidatorWithRepairOff) {
  // 追加修復を無効にした従来比較経路の契約を検証する。
  core_.SetPvQualitySettings({false});
  ::TestNode n{"8k/8p/7G+P/7r1/9/9/9/9/9 b Gr2b2g4s4n4l16p 1", NodeType::kOrNode};
  std::uint32_t validation_count = 0;
  LocalExpansion root_expansion{ExactLenTag{}, {}, tt_, *n, VisitState::kFirstVisit, MateLen::MaxLen()};
  EngineOption option{};
  option.diag.debug_output = true;  // 内部診断のメッセージを検査する。
  TtDumpCapturingOutput output;
  SearchInfoReporter reporter{output,
                              monitor_,
                              tt_,
                              root_expansion,
                              option,
                              root_moves_,
                              ScoreMaker{option.score_calculation, n->GetNodeType()}};
  core_.SetReporter(&reporter);

  const auto pv = core_.ConstructPv(*n, {MateLen{1}, [&validation_count](const MovesFromRoot&) {
                                           ++validation_count;
                                           return false;
                                         }});

  ASSERT_TRUE(pv.has_value());
  EXPECT_EQ(validation_count, 0U);
  const bool trace_enabled = false;  // diag_pv_trace はこのテストでは指定しない。
  const auto selection_trace = std::find_if(
      output.messages.begin(), output.messages.end(),
      [](const std::string& message) { return message.find("pv selection phase=initial") != std::string::npos; });
  EXPECT_EQ(selection_trace != output.messages.end(), trace_enabled);
  if (selection_trace != output.messages.end()) {
    EXPECT_NE(selection_trace->find("update_len=1 actual_len=1"), std::string::npos);
    EXPECT_NE(selection_trace->find("valid=1 accepted=1"), std::string::npos);
  }
  EXPECT_NE(
      std::find_if(output.messages.begin(), output.messages.end(),
                   [](const std::string& message) {
                     return message.find("pv construction converged: iteration=0 reason=unchanged_selection len=1") !=
                            std::string::npos;
                   }),
      output.messages.end());
  EXPECT_EQ(std::find_if(output.messages.begin(), output.messages.end(),
                         [](const std::string& message) {
                           return message.find("pv construction stage: name=resolve_mate iteration=1") !=
                                  std::string::npos;
                         }),
            output.messages.end());
}

TEST_F(SearchCorePvMate1Test, ReconstructsAfterFailedConstruction) {
  ::TestNode n{"8k/8p/7G+P/7r1/9/9/9/9/9 b Gr2b2g4s4n4l16p 1", NodeType::kOrNode};

  EXPECT_FALSE(core_.ConstructPv(*n, {MateLen::Zero()}).has_value());

  const auto pv = core_.ConstructPv(*n, {MateLen{1}});
  ASSERT_TRUE(pv.has_value());
  ASSERT_EQ(pv->size(), 1U);
  EXPECT_EQ((*pv)[0], Mate::mate_1ply_for_pv(n->Pos()));
}

TEST(PvGenerationSelection, AcceptsCompletedShorteningAndQualityTie) {
  MateResolution candidate{NodeValue{}, nullptr, true};
  candidate.update.len = MateLen{8};
  NodeValue current;
  current.len = MateLen{12};
  EXPECT_TRUE(ShouldSelectImprovedPv(candidate, 8, true, false, current));
  EXPECT_TRUE(ShouldSelectImprovedPv(candidate, 8, true, false, std::nullopt));
  current.len = MateLen{8};
  current.effective_unused = 2;
  EXPECT_TRUE(ShouldSelectImprovedPv(candidate, 8, true, false, current));
  current.effective_unused = 0;
  EXPECT_FALSE(ShouldSelectImprovedPv(candidate, 8, true, false, current));
  current.len = MateLen{6};
  EXPECT_FALSE(ShouldSelectImprovedPv(candidate, 8, true, false, current));
}

TEST(PvGenerationSelection, ShorteningWinsOverUnusedPiecesButEqualLengthTiesCannotIncreaseThem) {
  MateResolution candidate{NodeValue{}, nullptr, true};
  candidate.update.len = MateLen{8};
  candidate.update.effective_unused = 1;
  NodeValue current;
  current.len = MateLen{12};
  current.effective_unused = 0;
  // 短縮は余りが増えても採用する。
  EXPECT_TRUE(ShouldSelectImprovedPv(candidate, 8, true, false, current));
  // 同長では、余りが増える候補を監査済みtieや終端tieで採用しない。
  current.len = MateLen{8};
  EXPECT_FALSE(ShouldSelectImprovedPv(candidate, 8, true, false, current));
  EXPECT_FALSE(ShouldSelectImprovedPv(candidate, 8, true, false, current, true));
  EXPECT_FALSE(ShouldSelectImprovedPv(candidate, 8, true, false, current, false, PvTerminalTieQuality::kUpgrade));
  current.effective_unused = 1;
  EXPECT_TRUE(ShouldSelectImprovedPv(candidate, 8, true, false, current, true));
  current.len = MateLen{12};
  EXPECT_TRUE(ShouldSelectImprovedPv(candidate, 8, true, false, current));
}

TEST(PvGenerationSelection, PromotionTieBreaksOnlyEqualLengthAndUnused) {
  const auto promote = make_move_promote(SQ_91, SQ_93, B_ROOK);
  const auto unpromote = make_move(SQ_91, SQ_93, B_ROOK);
  const auto other = make_move(SQ_72, SQ_73, B_GOLD);
  MovesFromRoot candidate;
  candidate.Push(other);
  candidate.Push(promote);
  MovesFromRoot previous;
  previous.Push(other);
  previous.Push(unpromote);
  EXPECT_TRUE(PrefersPromotionAtFirstDifference(candidate, previous));
  EXPECT_FALSE(PrefersPromotionAtFirstDifference(previous, candidate));
  EXPECT_FALSE(PrefersPromotionAtFirstDifference(candidate, candidate));

  // 手数が違う、最初の違いが成・不成ではない、のときは優先しない。
  MovesFromRoot longer = previous;
  longer.Push(other);
  EXPECT_FALSE(PrefersPromotionAtFirstDifference(candidate, longer));
  MovesFromRoot different_to;
  different_to.Push(make_move(SQ_91, SQ_92, B_ROOK));
  different_to.Push(promote);
  EXPECT_FALSE(PrefersPromotionAtFirstDifference(different_to, previous));
  EXPECT_FALSE(PrefersPromotionAtFirstDifference(previous, different_to));

  MateResolution result{NodeValue{}, nullptr, true};
  result.update.len = MateLen{8};
  result.update.effective_unused = 1;
  NodeValue current;
  current.len = MateLen{8};
  current.effective_unused = 1;
  // 手数と駒余りが同じなら成を選ぶ。promotion_tie がなければ従来どおり据え置く。
  EXPECT_FALSE(ShouldSelectImprovedPv(result, 8, true, false, current));
  EXPECT_TRUE(ShouldSelectImprovedPv(result, 8, true, false, current, false, PvTerminalTieQuality::kUnverified, true));
  EXPECT_TRUE(ShouldSelectImprovedPv(result, 8, true, false, current, false, PvTerminalTieQuality::kEqual, true));
  EXPECT_FALSE(ShouldSelectImprovedPv(result, 8, true, false, current, false, PvTerminalTieQuality::kDowngrade, true));
  // 手数や駒余りが悪化する候補は、成でも選ばない。
  current.len = MateLen{6};
  EXPECT_FALSE(ShouldSelectImprovedPv(result, 8, true, false, current, false, PvTerminalTieQuality::kEqual, true));
  current.len = MateLen{8};
  current.effective_unused = 0;
  EXPECT_FALSE(ShouldSelectImprovedPv(result, 8, true, false, current, false, PvTerminalTieQuality::kEqual, true));
  // 駒余りが少ない候補は従来どおり選ぶ。
  current.effective_unused = 2;
  EXPECT_TRUE(ShouldSelectImprovedPv(result, 8, true, false, current));
}

TEST(PvGenerationSelection, KeepsPreviousWhenIncompleteInvalidOrInterrupted) {
  MateResolution candidate{NodeValue{}, nullptr, true};
  candidate.update.len = MateLen{8};
  NodeValue current;
  current.len = MateLen{12};
  EXPECT_FALSE(ShouldSelectImprovedPv(candidate, 7, true, false, current));
  EXPECT_FALSE(ShouldSelectImprovedPv(candidate, 8, false, false, current));
  EXPECT_FALSE(ShouldSelectImprovedPv(candidate, 8, true, true, current));
  candidate.has_witness = false;
  EXPECT_FALSE(ShouldSelectImprovedPv(candidate, 8, true, false, current));
  candidate.has_witness = true;
  candidate.update.pn = 1;
  EXPECT_FALSE(ShouldSelectImprovedPv(candidate, 8, true, false, current));
  candidate.update.pn = 0;
  candidate.update.repetition_start = kMaxDepthFromRoot - 1;
  EXPECT_FALSE(ShouldSelectImprovedPv(candidate, 8, true, false, current));
}

TEST(ResolveMateRepeatSelection, KeepsShortenedWitnessAcrossRepeats) {
  MateResolution longer{NodeValue{}, nullptr, true};
  longer.update.len = MateLen{12};
  std::optional<MateResolution> saved = longer;
  MateResolution shorter = longer;
  shorter.update.len = MateLen{8};
  ASSERT_TRUE(ShouldSelectResolveMateRepeat(shorter, 8, false, saved));
  saved = shorter;
  EXPECT_FALSE(ShouldSelectResolveMateRepeat(longer, 12, false, saved));
  EXPECT_FALSE(ShouldSelectResolveMateRepeat(shorter, 8, false, saved));
  saved->update.effective_unused = 2;
  EXPECT_TRUE(ShouldSelectResolveMateRepeat(shorter, 8, false, saved));
  EXPECT_FALSE(ShouldSelectResolveMateRepeat(shorter, 7, false, saved));
  EXPECT_FALSE(ShouldSelectResolveMateRepeat(shorter, 8, true, saved));
  shorter.update.pn = 1;
  EXPECT_FALSE(ShouldSelectResolveMateRepeat(shorter, 8, false, saved));
}

namespace {

struct AuditedTieFixture {
  PvWitnessContext root{1, 2, Hand{3}, Hand{4}, 1, NodeType::kAndNode};
  NodeValue update;
  std::shared_ptr<const PvRepairScope> scope;
  MateResolution old;
  MateResolution next;

  AuditedTieFixture() {
    update.len = MateLen{1};
    scope = std::make_shared<PvRepairScope>(PvRepairScope{root, MateLen{1}, 7, "improvement_resolve_mate"});
    auto old_scope = std::make_shared<PvRepairScope>(PvRepairScope{root, MateLen{3}, 6, "initial_resolve_mate"});
    const Move old_move = static_cast<Move>(1);
    const Move new_move = static_cast<Move>(2);
    auto repair =
        std::make_shared<PvSelectionRepair>(PvSelectionRepair{scope, root, update, update, old_move, new_move});
    old = MateResolution{
        update, std::make_shared<PvWitnessNode>(MakeTestPvWitnessNode(old_move, nullptr, update, root, nullptr)), true,
        old_scope};
    next = MateResolution{
        update, std::make_shared<PvWitnessNode>(MakeTestPvWitnessNode(new_move, nullptr, update, root, repair)), true,
        scope};
  }
};

}  // namespace

namespace {
// 認証済みledgerの入口metadataを模す境界fixture。全AND認証自体は既存reader testsで検証する。
struct CertifiedReselectionFixture {
  ::TestNode node{"4k4/9/9/9/9/9/4R4/9/K8 w rl 1", NodeType::kAndNode};
  MateResolution old;
  MateResolution next;
  PvProofCertificate proof;
  bool stop{false};
  bool available{true};
  bool selection{true};
  bool stop_in_lookup{false};
  bool stop_in_selection{false};
  int lookups{0};
  int selections{0};
  int stop_at_poll{0};
  int polls{0};

  static PvWitnessContext Context(const Node& n) {
    return {n.BoardKey(), n.GetPathKey(), n.OrHand(), n.AndHand(), n.GetDepth(), n.GetNodeType()};
  }
  CertifiedReselectionFixture() {
    NodeValue root_update;
    root_update.len = MateLen{6};
    const auto root = Context(*node);
    const auto make_line = [&](const char* move) {
      const Move defense = USI::to_move(node->Pos(), move);
      EXPECT_TRUE(MoveList<LEGAL_ALL>{node->Pos()}.contains(defense));
      const auto scope = node->DoMoveScoped(defense);
      NodeValue suffix;
      suffix.len = MateLen{5};
      const Move attack = USI::to_move(node->Pos(), "5g5d");
      auto child =
          std::make_shared<PvWitnessNode>(MakeTestPvWitnessNode(attack, nullptr, suffix, Context(*node), nullptr));
      return std::make_shared<PvWitnessNode>(MakeTestPvWitnessNode(defense, child, root_update, root, nullptr));
    };
    old = {root_update, make_line("L*5d"), true,
           std::make_shared<PvRepairScope>(PvRepairScope{root, MateLen{8}, 1, "initial_resolve_mate"})};
    next = {root_update, make_line("R*5d"), true,
            std::make_shared<PvRepairScope>(PvRepairScope{root, MateLen{6}, 2, "current_certificate_resolve_mate"})};
    auto witness = std::make_shared<PvWitnessNode>(*old.witness->Next());
    MutatePvCompletedUpdateForTest(*witness, [&](auto& value) { value.len = MateLen{3}; });
    proof.resolution = {witness->Update(), witness, true, nullptr};
    proof.root = std::make_shared<PvProofCertificateNode>(PvProofCertificateNode{witness->state, {}, witness, 3});
  }
  bool Audit() {
    return AuditCertifiedPvReselection(
        *node, next, old,
        [&](const Node&, MateLen) -> std::optional<PvProofCertificate> {
          ++lookups;
          stop = stop || stop_in_lookup;
          return available ? std::optional<PvProofCertificate>{proof} : std::nullopt;
        },
        [&](Node&, Move chosen, MateLen length, Move previous_move, const PvProofCertificate& completed) {
          EXPECT_EQ(previous_move, old.witness->GetMove());
          EXPECT_EQ(completed.root, proof.root);  // 同履歴で検証した完成Hそのものを確認側へ渡す。
          ++selections;
          stop = stop || stop_in_selection;
          return selection && chosen == next.witness->GetMove() && length == next.witness->Next()->Update().len;
        },
        [&] { return stop || (stop_at_poll && ++polls >= stop_at_poll); });
  }
  void UpdateProof(const std::function<void(PvProofCertificateNode&)>& mutate) {
    auto root = std::make_shared<PvProofCertificateNode>(*proof.root);
    mutate(*root);
    auto witness = std::make_shared<PvWitnessNode>(*root->Witness());
    EXPECT_TRUE(TrySetPvContextForTest(*witness, root->Context()));
    EXPECT_TRUE(TrySetPvUpdateForTest(*witness, root->Update()));
    EXPECT_TRUE(TrySetPvWitnessForTest(*root, witness));
    proof.root = root;
    proof.resolution = {root->Update(), witness, true, nullptr};
  }
};
}  // namespace

TEST(CertifiedSameLineCompletion, CompletedChildOnlyRequestsRecomparisonAndRestoresHistory) {
  CertifiedReselectionFixture f;
  f.next = f.old;
  const auto original = f.next.witness;
  const auto sfen = f.node->Pos().sfen();
  const auto path = f.node->GetPathKey();
  unsigned reads = 0;
  ASSERT_TRUE(CompleteSamePvSelectedDefenses(
      *f.node, f.next, f.old,
      [&](const Node& current, MateLen limit) -> std::optional<PvProofCertificate> {
        ++reads;
        EXPECT_EQ(current.GetPathKey(), f.proof.root->Context()[1]);
        EXPECT_EQ(limit, MateLen{5});
        return f.proof;
      },
      kAlwaysFalse));
  EXPECT_EQ(reads, 1U);
  EXPECT_EQ(f.next.witness, original);
  EXPECT_FALSE(f.next.witness->Repair());
  EXPECT_FALSE(HasAuditedPvTie(f.next, f.old));
  EXPECT_EQ(f.node->Pos().sfen(), sfen);
  EXPECT_EQ(f.node->GetPathKey(), path);
}

TEST(CertifiedSameLineCompletion, LegalAlternativeDefenseIsIndependentOfTt) {
  for (const bool has_rook : {false, true}) {
    ::TestNode node{has_rook ? "4k4/9/9/9/9/9/4R4/9/K8 w rl 1" : "4k4/9/9/9/9/9/4R4/9/K8 w l 1", NodeType::kAndNode};
    const auto before = node->Pos().sfen();
    const auto path = node->GetPathKey();
    const auto lance = USI::to_move(node->Pos(), "L*5d");
    ASSERT_TRUE(MoveList<LEGAL_ALL>{node->Pos()}.contains(lance));
    EXPECT_EQ(HasOtherLegalDefenseToSquare(*node, lance), has_rook);
    EXPECT_FALSE(HasOtherLegalDefenseToSquare(*node, MOVE_NONE));
    EXPECT_EQ(node->Pos().sfen(), before);
    EXPECT_EQ(node->GetPathKey(), path);
  }
}

TEST(CertifiedSameLineCompletion, BoardMoveAndDropOnSameSquareAreAlternatives) {
  ::TestNode node{"4k4/9/5s3/9/9/9/4R4/9/K8 w l 1", NodeType::kAndNode};
  const auto before = node->Pos().sfen();
  const auto path = node->GetPathKey();
  const auto board_move = USI::to_move(node->Pos(), "4c5d");
  const auto drop = USI::to_move(node->Pos(), "L*5d");
  ASSERT_TRUE(MoveList<LEGAL_ALL>{node->Pos()}.contains(board_move));
  ASSERT_TRUE(MoveList<LEGAL_ALL>{node->Pos()}.contains(drop));
  EXPECT_TRUE(HasOtherLegalDefenseToSquare(*node, board_move));
  EXPECT_TRUE(HasOtherLegalDefenseToSquare(*node, drop));
  EXPECT_EQ(node->Pos().sfen(), before);
  EXPECT_EQ(node->GetPathKey(), path);
}

TEST(CertifiedSameLineCompletion, DivergentLineAndDifferentScopeDoNotStartReader) {
  for (unsigned variant = 0; variant < 2; ++variant) {
    CertifiedReselectionFixture f;
    if (variant == 1) {
      f.next = f.old;
      auto scope = std::make_shared<PvRepairScope>(*f.next.repair_scope);
      ++scope->root.path_key;
      f.next.repair_scope = scope;
    }
    unsigned reads = 0;
    EXPECT_FALSE(CompleteSamePvSelectedDefenses(
        *f.node, f.next, f.old,
        [&](const Node&, MateLen) -> std::optional<PvProofCertificate> {
          ++reads;
          return f.proof;
        },
        kAlwaysFalse));
    EXPECT_EQ(reads, 0U);
  }
}

TEST(CertifiedSameLineCompletion, OnlyCommonVerifiedPrefixCanRequestCompletedDefense) {
  for (unsigned variant = 0; variant < 3; ++variant) {
    CertifiedReselectionFixture f;
    PvNodePtr<const PvWitnessNode> old_tail;
    PvNodePtr<const PvWitnessNode> next_tail;
    {
      const auto defense_scope = f.node->DoMoveScoped(f.old.witness->GetMove());
      const auto attack_scope = f.node->DoMoveScoped(f.old.witness->Next()->GetMove());
      const MoveList<LEGAL_ALL> legal{f.node->Pos()};
      ASSERT_GE(legal.size(), 2U);
      NodeValue tail_update;
      tail_update.len = MateLen{4};
      auto old_node = std::make_shared<PvWitnessNode>(
          MakeTestPvWitnessNode(legal.begin()->move, nullptr, tail_update, f.Context(*f.node), nullptr));
      auto next_node = std::make_shared<PvWitnessNode>(
          MakeTestPvWitnessNode((legal.begin() + 1)->move, nullptr, tail_update, f.Context(*f.node), nullptr));
      if (variant == 1) {
        MutatePvCompletedContextForTest(*next_node, [](auto& value) { ++value.path_key; });
      }
      if (variant == 2) {
        MutatePvCompletedUpdateForTest(*next_node, [](auto& value) { value.len = MateLen{3}; });
      }
      old_tail = std::move(old_node);
      next_tail = std::move(next_node);
    }
    auto old_child = std::make_shared<PvWitnessNode>(*f.old.witness->Next());
    auto next_child = std::make_shared<PvWitnessNode>(*f.old.witness->Next());
    ASSERT_TRUE(old_child->SetNext(old_tail));
    ASSERT_TRUE(next_child->SetNext(next_tail));
    auto old_root = std::make_shared<PvWitnessNode>(*f.old.witness);
    auto next_root = std::make_shared<PvWitnessNode>(*f.old.witness);
    ASSERT_TRUE(old_root->SetNext(old_child));
    ASSERT_TRUE(next_root->SetNext(next_child));
    f.old.witness = old_root;
    f.next = f.old;
    f.next.witness = next_root;
    const auto before_sfen = f.node->Pos().sfen();
    const auto before_path = f.node->GetPathKey();
    unsigned reads = 0;
    const bool completed = CompleteSamePvSelectedDefenses(
        *f.node, f.next, f.old,
        [&](const Node&, MateLen) -> std::optional<PvProofCertificate> {
          ++reads;
          return f.proof;
        },
        kAlwaysFalse);
    EXPECT_EQ(completed, variant == 0);
    EXPECT_EQ(reads, variant == 0 ? 1U : 0U);
    EXPECT_EQ(f.node->Pos().sfen(), before_sfen);
    EXPECT_EQ(f.node->GetPathKey(), before_path);
  }
}

TEST(CertifiedSameLineCompletion, MissingWrongContextAndStoppedCompletionKeepOldLine) {
  for (unsigned variant = 0; variant < 3; ++variant) {
    CertifiedReselectionFixture f;
    f.next = f.old;
    const auto sfen = f.node->Pos().sfen();
    const auto path = f.node->GetPathKey();
    if (variant == 1) {
      f.UpdateProof([](auto& proof) { MutatePvCompletedContextForTest(proof, [](auto& value) { ++value.path_key; }); });
    }
    EXPECT_FALSE(CompleteSamePvSelectedDefenses(
        *f.node, f.next, f.old,
        [&](const Node&, MateLen) -> std::optional<PvProofCertificate> {
          f.stop = variant == 2;
          return variant == 0 ? std::nullopt : std::optional{f.proof};
        },
        [&] { return f.stop; }));
    EXPECT_EQ(f.next.witness, f.old.witness);
    EXPECT_EQ(f.node->Pos().sfen(), sfen);
    EXPECT_EQ(f.node->GetPathKey(), path);
  }
}

TEST(CertifiedSameLineCompletion, BoundedMatchingPrefixIsNotCompleteLine) {
  CertifiedReselectionFixture f;
  PvNodePtr<const PvWitnessNode> chain;
  for (unsigned i = 0; i < 129; ++i) {
    auto item = std::make_shared<PvWitnessNode>(*f.old.witness);
    ASSERT_TRUE(item->SetNext(chain));
    chain = item;
  }
  f.old.witness = chain;
  f.next = f.old;
  unsigned reads = 0;
  EXPECT_FALSE(CompleteSamePvSelectedDefenses(
      *f.node, f.next, f.old,
      [&](const Node&, MateLen) -> std::optional<PvProofCertificate> {
        ++reads;
        return f.proof;
      },
      kAlwaysFalse));
  EXPECT_EQ(reads, 0U);
}

TEST(CertifiedSameLineCompletion, InvalidSharedChildHistoryCannotStartAncestorReader) {
  CertifiedReselectionFixture f;
  auto child = std::make_shared<PvWitnessNode>(*f.old.witness->Next());
  MutatePvCompletedContextForTest(*child, [](auto& value) { ++value.path_key; });
  auto root = std::make_shared<PvWitnessNode>(*f.old.witness);
  ASSERT_TRUE(root->SetNext(child));
  f.old.witness = root;
  f.next = f.old;
  unsigned reads = 0;
  const auto sfen = f.node->Pos().sfen();
  const auto path = f.node->GetPathKey();
  EXPECT_FALSE(CompleteSamePvSelectedDefenses(
      *f.node, f.next, f.old,
      [&](const Node&, MateLen) -> std::optional<PvProofCertificate> {
        ++reads;
        return f.proof;
      },
      kAlwaysFalse));
  EXPECT_EQ(reads, 0U);
  EXPECT_EQ(f.node->Pos().sfen(), sfen);
  EXPECT_EQ(f.node->GetPathKey(), path);
}

TEST(CertifiedSavedWitnessAudit, RequiresCompletedShorteningAndConfirmedAndReselection) {
  CertifiedReselectionFixture f;
  const auto old = f.old.witness;
  const auto completed = f.proof.root;
  const auto candidate = f.next.witness;
  const auto sfen = f.node->Pos().sfen();
  const auto path = f.node->GetPathKey();
  ASSERT_TRUE(f.Audit());
  EXPECT_TRUE(HasAuditedPvTie(f.next, f.old));
  EXPECT_NE(f.next.witness, candidate);
  EXPECT_EQ(f.old.witness, old);
  EXPECT_EQ(f.proof.root, completed);
  EXPECT_FALSE(old->Repair());
  EXPECT_EQ(f.node->Pos().sfen(), sfen);
  EXPECT_EQ(f.node->GetPathKey(), path);
  EXPECT_EQ(f.selections, 1);
}

TEST(CertifiedSavedWitnessAudit, RejectsMissingUnshortenedAndUnconfirmedProof) {
  for (int variant = 0; variant < 4; ++variant) {
    CertifiedReselectionFixture f;
    if (variant == 0) {
      f.available = false;
    }
    if (variant == 1) {
      f.UpdateProof(
          [](auto& proof) { MutatePvCompletedUpdateForTest(proof, [&](auto& value) { value.len = MateLen{5}; }); });
    }
    if (variant == 2) {
      f.selection = false;
    }
    if (variant == 3) {
      f.proof.resolution.has_witness = false;
    }
    const auto original = f.next.witness;
    EXPECT_FALSE(f.Audit()) << variant;
    EXPECT_EQ(f.next.witness, original);
    EXPECT_FALSE(HasAuditedPvTie(f.next, f.old));
  }
}

TEST(CertifiedSavedWitnessAudit, UnannotatedImprovementNeedsCompletedAuditBeforeEqualLengthAdmission) {
  CertifiedReselectionFixture f;
  auto scope = std::make_shared<PvRepairScope>(*f.next.repair_scope);
  scope->stage = "improvement_resolve_mate";
  f.next.repair_scope = scope;
  EXPECT_FALSE(HasAuditedPvTie(f.next, f.old));
  EXPECT_FALSE(ShouldSelectImprovedPv(f.next, 6, true, false, f.old.update, false, PvTerminalTieQuality::kEqual));
  ASSERT_TRUE(f.Audit());
  EXPECT_TRUE(HasAuditedPvTie(f.next, f.old));
  EXPECT_TRUE(ShouldSelectImprovedPv(f.next, 6, true, false, f.old.update, true, PvTerminalTieQuality::kEqual));
}

TEST(CertifiedSavedWitnessAudit, ShorteningOldDefenseStillRequiresItBelowNewDefense) {
  CertifiedReselectionFixture f;
  auto child = std::make_shared<PvWitnessNode>(*f.next.witness->Next());
  MutatePvCompletedUpdateForTest(*child, [&](auto& value) { value.len = MateLen{3}; });
  auto candidate = std::make_shared<PvWitnessNode>(*f.next.witness);
  candidate->SetNext(child);
  f.next.witness = candidate;
  f.UpdateProof(
      [](auto& proof) { MutatePvCompletedUpdateForTest(proof, [&](auto& value) { value.len = MateLen{4}; }); });
  // 旧応手5の完成H4だけでは新応手3への変更を認証できない。
  EXPECT_FALSE(f.Audit());
  EXPECT_EQ(f.selections, 0);
  EXPECT_EQ(f.next.witness, candidate);
  EXPECT_FALSE(HasAuditedPvTie(f.next, f.old));
}

TEST(CertifiedSavedWitnessAudit, LargeCompletedHUsesTheSameOptInCapacity) {
  for (const auto count : {16384ULL, 16385ULL, 2097152ULL, 2097153ULL}) {
    for (const bool enabled : {false, true}) {
      const PvWorkBudget::SessionScope repair{{enabled}};
      CertifiedReselectionFixture f;  // 認証済みledgerのmetadata境界であり、全AND検証の代用ではない。
      f.UpdateProof([count](auto& proof) { SetPvNodeCountForTest(proof, count); });
      const bool admitted = count <= (enabled ? 2097152ULL : 16384ULL);
      EXPECT_EQ(f.Audit(), admitted);
      EXPECT_EQ(HasAuditedPvTie(f.next, f.old), admitted);
    }
  }
}

TEST(CertifiedSavedWitnessAudit, RejectsHistoryHandsAndQueryMismatch) {
  for (std::size_t field = 0; field < 6; ++field) {
    CertifiedReselectionFixture f;
    f.UpdateProof([&](auto& proof) {
      MutatePvCompletedContextForTest(proof, [&](auto& value) { FlipPvWitnessContextFieldForTest(value, field); });
    });
    EXPECT_FALSE(f.Audit()) << field;
    EXPECT_EQ(f.selections, 0);
  }
  CertifiedReselectionFixture hand;
  hand.UpdateProof(
      [](auto& proof) { MutatePvCompletedUpdateForTest(proof, [&](auto& value) { add_hand(value.hand, PAWN); }); });
  EXPECT_FALSE(hand.Audit());
  CertifiedReselectionFixture query;
  query.UpdateProof(
      [](auto& proof) { MutatePvCompletedUpdateForTest(proof, [&](auto& value) { value.len = MateLen{6}; }); });
  EXPECT_FALSE(query.Audit());
  CertifiedReselectionFixture scope_query;
  auto scope = std::make_shared<PvRepairScope>(*scope_query.next.repair_scope);
  scope->max_len = MateLen{5};
  scope_query.next.repair_scope = scope;
  EXPECT_FALSE(scope_query.Audit());
  EXPECT_EQ(scope_query.lookups, 0);
}

TEST(CertifiedSavedWitnessAudit, RejectsNoDivergenceAndWrongPreviousContext) {
  CertifiedReselectionFixture same;
  same.next.witness = same.old.witness;
  EXPECT_FALSE(same.Audit());
  EXPECT_EQ(same.lookups, 0);
  CertifiedReselectionFixture changed;
  auto old = std::make_shared<PvWitnessNode>(*changed.old.witness);
  MutatePvCompletedContextForTest(*old, [&](auto& value) { ++value.path_key; });
  changed.old.witness = old;
  EXPECT_FALSE(changed.Audit());
  EXPECT_EQ(changed.lookups, 0);
}

TEST(CertifiedSavedWitnessAudit, StopAtEntryLookupSelectionOrPublicationKeepsOriginal) {
  for (int stage = 0; stage < 4; ++stage) {
    CertifiedReselectionFixture f;
    f.stop = stage == 0;
    f.stop_in_lookup = stage == 1;
    f.stop_in_selection = stage == 2;
    f.stop_at_poll = stage == 3 ? 6 : 0;
    const auto candidate = f.next.witness;
    const auto old = f.old.witness;
    const auto completed = f.proof.root;
    const auto sfen = f.node->Pos().sfen();
    EXPECT_FALSE(f.Audit()) << stage;
    EXPECT_EQ(f.next.witness, candidate);
    EXPECT_EQ(f.old.witness, old);
    EXPECT_EQ(f.proof.root, completed);
    EXPECT_EQ(f.node->Pos().sfen(), sfen);
    EXPECT_FALSE(HasAuditedPvTie(f.next, f.old));
  }
}

TEST(AuditedPvTie, RequiresSuccessfulRepairForExactPreviousCandidate) {
  AuditedTieFixture f;
  ASSERT_TRUE(HasAuditedPvTie(f.next, f.old));
  EXPECT_TRUE(ShouldSelectImprovedPv(f.next, 1, true, false, f.old.update, HasAuditedPvTie(f.next, f.old)));
  EXPECT_TRUE(ShouldSelectResolveMateRepeat(f.next, 1, false, f.old, HasAuditedPvTie(f.next, f.old)));
  EXPECT_FALSE(ShouldSelectImprovedPv(f.next, 1, true, false, f.old.update));
  EXPECT_FALSE(ShouldSelectResolveMateRepeat(f.next, 1, false, f.old));
  auto witness = std::make_shared<PvWitnessNode>(*f.next.witness);
  EXPECT_TRUE(witness->SetRepair(nullptr));
  f.next.witness = witness;
  EXPECT_FALSE(HasAuditedPvTie(f.next, f.old));
}

TEST(AuditedPvTie, RejectsOtherHistoryHandsAndProofTuple) {
  for (std::size_t field = 0; field < 6; ++field) {
    AuditedTieFixture f;
    auto witness = std::make_shared<PvWitnessNode>(*f.old.witness);
    MutatePvCompletedContextForTest(*witness, [&](auto& value) { FlipPvWitnessContextFieldForTest(value, field); });
    f.old.witness = witness;
    EXPECT_FALSE(HasAuditedPvTie(f.next, f.old)) << field;
  }
  AuditedTieFixture f;
  auto old = std::make_shared<PvWitnessNode>(*f.old.witness);
  MutatePvCompletedUpdateForTest(*old, [&](auto& value) { ++value.unused; });
  f.old.witness = old;
  EXPECT_FALSE(HasAuditedPvTie(f.next, f.old));
}

TEST(AuditedPvTie, RejectsMarksFromOtherInvocationQueryStageAndGeneration) {
  for (int variant = 0; variant < 4; ++variant) {
    AuditedTieFixture f;
    auto scope = std::make_shared<PvRepairScope>(*f.scope);
    if (variant == 1) {
      scope->max_len = MateLen{3};
    }
    if (variant == 2) {
      scope->stage = "other_stage";
    }
    if (variant == 3) {
      ++scope->generation;
    }
    f.next.repair_scope = scope;
    EXPECT_FALSE(HasAuditedPvTie(f.next, f.old)) << variant;
  }
  AuditedTieFixture f;
  auto witness = std::make_shared<PvWitnessNode>(*f.next.witness);
  auto repair = std::make_shared<PvSelectionRepair>(*witness->Repair());
  ++repair->context.board_key;
  EXPECT_TRUE(witness->SetRepair(repair));
  f.next.witness = witness;
  EXPECT_FALSE(HasAuditedPvTie(f.next, f.old));
}

TEST(AuditedPvTie, RejectsDifferentPrefixAndUnrelatedOldMove) {
  AuditedTieFixture f;
  auto witness = std::make_shared<PvWitnessNode>(*f.old.witness);
  witness->SetMove(static_cast<Move>(3));
  f.old.witness = witness;
  EXPECT_FALSE(HasAuditedPvTie(f.next, f.old));

  AuditedTieFixture g;
  auto old_prefix = std::make_shared<PvWitnessNode>(
      MakeTestPvWitnessNode(static_cast<Move>(4), g.old.witness, g.update, g.root, nullptr));
  auto next_prefix = std::make_shared<PvWitnessNode>(
      MakeTestPvWitnessNode(static_cast<Move>(5), g.next.witness, g.update, g.root, nullptr));
  g.old.witness = old_prefix;
  g.next.witness = next_prefix;
  EXPECT_FALSE(HasAuditedPvTie(g.next, g.old));
}

TEST(AuditedPvTie, RequiresRealValidatorAndChecksStopAfterValidation) {
  AuditedTieFixture f;
  ASSERT_TRUE(HasAuditedPvTie(f.next, f.old));
  EXPECT_FALSE(ValidateAuditedPvTie(f.next, f.old, {}));
  EXPECT_FALSE(ValidateAuditedPvTie(f.next, f.old, kAlwaysFalse));
  int calls = 0;
  EXPECT_TRUE(ValidateAuditedPvTie(f.next, f.old, [&](const MovesFromRoot& pv) {
    ++calls;
    EXPECT_EQ(pv.size(), 1U);
    EXPECT_EQ(pv.front(), f.next.witness->GetMove());
    return true;
  }));
  EXPECT_EQ(calls, 1);
  bool stopped = false;
  const bool tie_valid = ValidateAuditedPvTie(f.next, f.old, [&](const MovesFromRoot&) {
    stopped = true;
    return true;
  });
  ASSERT_TRUE(tie_valid);
  EXPECT_FALSE(ShouldSelectImprovedPv(f.next, 1, true, stopped, f.old.update, tie_valid));
  EXPECT_FALSE(ShouldSelectResolveMateRepeat(f.next, 1, stopped, f.old, tie_valid));
}

TEST(AuditedPvTie, KeepsPreviousOnValidationFailureStopOrIncompleteResult) {
  AuditedTieFixture f;
  ASSERT_TRUE(HasAuditedPvTie(f.next, f.old));
  EXPECT_FALSE(ShouldSelectImprovedPv(f.next, 1, false, false, f.old.update, true));
  EXPECT_FALSE(ShouldSelectImprovedPv(f.next, 1, true, true, f.old.update, true));
  EXPECT_FALSE(ShouldSelectResolveMateRepeat(f.next, 1, true, f.old, true));
  EXPECT_FALSE(ShouldSelectImprovedPv(f.next, 0, true, false, f.old.update, true));
  f.next.has_witness = false;
  EXPECT_FALSE(HasAuditedPvTie(f.next, f.old));
  EXPECT_FALSE(ShouldSelectImprovedPv(f.next, 1, true, false, f.old.update, true));
}

TEST(AuditedPvTie, RootReselectionRequiresTheExactValidatedBaseline) {
  AuditedTieFixture f;
  const std::vector<Move> baseline{f.old.witness->GetMove()};
  const auto valid = kAlwaysTrue;
  ASSERT_TRUE(IsAuditedRootReselection(f.next, f.old, baseline, valid));
  EXPECT_FALSE(IsAuditedRootReselection(f.next, f.old, {}, valid));
  EXPECT_FALSE(IsAuditedRootReselection(f.next, f.old, {f.next.witness->GetMove()}, valid));
  EXPECT_FALSE(IsAuditedRootReselection(f.next, f.old, baseline, {}));
  EXPECT_FALSE(IsAuditedRootReselection(
      f.next, f.old, baseline, [&](const MovesFromRoot& pv) { return pv.front() != f.old.witness->GetMove(); }));
  f.next.has_witness = false;
  EXPECT_FALSE(IsAuditedRootReselection(f.next, f.old, baseline, valid));
}

TEST(CertifiedRepairIndex, FindsOnlyTheSameHistoryAndHonorsInterruptedLookup) {
  CertifiedReselectionFixture f;
  CertifiedRepairState state;
  ASSERT_TRUE(state.Retain(f.proof));
  auto other_root = std::make_shared<PvProofCertificateNode>(*f.proof.root);
  MutatePvCompletedContextForTest(*other_root, [](auto& value) { ++value.path_key; });
  auto other = f.proof;
  other.root = other_root;
  ASSERT_TRUE(state.Retain(other));
  bool stopped = false;
  const auto* found = state.FindIndexedProof(f.proof.root->Context(), kAlwaysTrue, stopped);
  ASSERT_NE(found, nullptr);
  EXPECT_EQ(found->root->Context(), f.proof.root->Context());
  const auto* second = state.FindIndexedProof(other.root->Context(), kAlwaysTrue, stopped);
  ASSERT_NE(second, nullptr);
  EXPECT_EQ(second->root->Context(), other.root->Context());
  auto missing = f.proof.root->Context();
  missing.depth += 1;
  EXPECT_EQ(state.FindIndexedProof(missing, kAlwaysTrue, stopped), nullptr);
  EXPECT_EQ(state.FindIndexedProof(f.proof.root->Context(), kAlwaysFalse, stopped), nullptr);
  EXPECT_TRUE(stopped);
}

TEST(ResolveMateRepeatSelection, PreservesNonWitnessRecoveryWithoutReplacingCompletedPv) {
  MateResolution recovery{NodeValue{}, nullptr, false};
  recovery.update.len = MateLen{12};
  EXPECT_TRUE(ShouldSelectResolveMateRepeat(recovery, 0, false, std::nullopt));
  EXPECT_TRUE(ShouldSelectResolveMateRepeat(recovery, 0, false, recovery));
  MateResolution completed = recovery;
  completed.has_witness = true;
  completed.update.len = MateLen{8};
  EXPECT_TRUE(ShouldSelectResolveMateRepeat(completed, 8, false, recovery));
  EXPECT_FALSE(ShouldSelectResolveMateRepeat(completed, 7, false, recovery));
  EXPECT_FALSE(ShouldSelectResolveMateRepeat(recovery, 0, false, completed));
  EXPECT_FALSE(ShouldSelectResolveMateRepeat(recovery, 0, true, recovery));
}

TEST(PvConstructionIterationState, SuppressesSameSemanticRootState) {
  const NodeValue root_update{MakeHand<PAWN>(), MateLen{70}, 1, 2, 0, kInfinitePnDn, kMaxDepthFromRoot};
  const std::vector<PvConstructionIterationState> states{
      {MateLen{70}, root_update, MateLen{54}, MateLen{62}, 7},
  };

  const PvConstructionIterationState* repeated = FindPreviousPvConstructionIteration(states, MateLen{70}, root_update);
  ASSERT_NE(repeated, nullptr);
  EXPECT_EQ(repeated->shorten_len, MateLen{54});
  EXPECT_EQ(repeated->resolve_mate_len, MateLen{62});
  EXPECT_EQ(repeated->root_generation, 7);
}

TEST(PvConstructionIterationState, DistinguishesDifferentFrontierHistoryAtSameRootProof) {
  const NodeValue update{MakeHand<PAWN>(), MateLen{70}, 1, 2, 0, kInfinitePnDn, kMaxDepthFromRoot};
  const std::vector<Move> first{static_cast<Move>(1), static_cast<Move>(2)};
  const std::vector<Move> changed{static_cast<Move>(1), static_cast<Move>(3)};
  const std::vector<PvConstructionIterationState> states{
      {MateLen{70}, update, MateLen{70}, MateLen{70}, 0, first},
  };
  EXPECT_NE(FindPreviousPvConstructionIteration(states, MateLen{70}, update, first), nullptr);
  EXPECT_EQ(FindPreviousPvConstructionIteration(states, MateLen{70}, update, changed), nullptr);
  EXPECT_EQ(FindPreviousPvConstructionIteration(states, MateLen{70}, update, {}), nullptr);
  auto quality_only = update;
  quality_only.effective_unused = 3;
  EXPECT_NE(FindPreviousPvConstructionIteration(states, MateLen{70}, quality_only, first), nullptr);
}

TEST(PvConstructionIterationState, RemembersCompletedIterationRegardlessOfAcceptance) {
  PvConstructionIterationState state{MateLen{70}, NodeValue{}, MateLen{54}, MateLen{62}, 7};
  EXPECT_TRUE(IsCompletedPvConstructionIteration(state, true));
  EXPECT_FALSE(IsCompletedPvConstructionIteration(state, false));

  state.shorten_len.reset();
  EXPECT_FALSE(IsCompletedPvConstructionIteration(state, true));
  state.shorten_len = MateLen{54};
  state.resolve_mate_len.reset();
  EXPECT_FALSE(IsCompletedPvConstructionIteration(state, true));
}

TEST(PvConstructionIterationState, SuppressesWhenOnlyPvQualityFieldsChange) {
  const NodeValue root_update{MakeHand<PAWN>(), MateLen{70}, 1, 2, 0, kInfinitePnDn, kMaxDepthFromRoot};
  const std::vector<PvConstructionIterationState> states{
      {MateLen{70}, root_update, MateLen{54}, MateLen{62}, 7},
  };

  const auto expect_same_frontier = [&](const char* field, auto mutate) {
    SCOPED_TRACE(field);
    NodeValue changed = root_update;
    mutate(changed);
    const PvConstructionIterationState* repeated = FindPreviousPvConstructionIteration(states, MateLen{70}, changed);
    ASSERT_NE(repeated, nullptr);
    EXPECT_EQ(repeated->root_generation, 7);
  };
  expect_same_frontier("unused", [](NodeValue& update) { update.unused = 3; });
  expect_same_frontier("effective_unused", [](NodeValue& update) { update.effective_unused = 4; });
  expect_same_frontier("unused_and_effective_unused", [](NodeValue& update) {
    update.unused = 3;
    update.effective_unused = 4;
  });
}

TEST(PvConstructionIterationState, RetriesWhenSearchFrontierFieldChanges) {
  const NodeValue root_update{MakeHand<PAWN>(), MateLen{70}, 1, 2, 0, kInfinitePnDn, kMaxDepthFromRoot};
  const std::vector<PvConstructionIterationState> states{
      {MateLen{70}, root_update, MateLen{54}, MateLen{62}, 7},
  };

  const auto expect_retry = [&](const char* field, auto mutate) {
    SCOPED_TRACE(field);
    NodeValue changed = root_update;
    mutate(changed);
    EXPECT_EQ(FindPreviousPvConstructionIteration(states, MateLen{70}, changed), nullptr);
  };
  expect_retry("hand", [](NodeValue& update) { update.hand = MakeHand<LANCE>(); });
  expect_retry("len", [](NodeValue& update) { update.len = MateLen{72}; });
  expect_retry("has_spare", [](NodeValue& update) { update.effective_unused = 0; });
  expect_retry("pn", [](NodeValue& update) { update.pn = 1; });
  expect_retry("dn", [](NodeValue& update) { update.dn = 4; });
  expect_retry("repetition_start", [](NodeValue& update) { update.repetition_start = kMaxDepthFromRoot - 1; });
  EXPECT_EQ(FindPreviousPvConstructionIteration(states, MateLen{68}, root_update), nullptr);
}

TEST_F(SearchCorePvMate1Test, FallsBackWhenFastMateIsNotFound) {
  ::TestNode n{"8k/7pp/9/9/9/9/9/9/6+R1R b 2B4G4S4N4LP15p 1", NodeType::kOrNode};
  const Move expected_move = USI::to_move(n->Pos(), "3i3a");
  ASSERT_NE(expected_move, MOVE_NONE);
  ASSERT_EQ(Mate::mate_1ply_for_pv(n->Pos()), MOVE_NONE);

  const auto pv = core_.ConstructPv(*n, {MateLen{1}});

  ASSERT_TRUE(pv.has_value());
  ASSERT_EQ(pv->size(), 1);
  EXPECT_EQ((*pv)[0], expected_move);
}

TEST_F(SearchCorePvMate1Test, HandlesLiteralMateWhileEvadingCheck) {
  ::TestNode n{"3pkp3/3p1p3/9/9/4r3R/9/9/9/4K4 b - 1", NodeType::kOrNode};
  ASSERT_TRUE(n->Pos().in_check());

  const auto pv = core_.ConstructPv(*n, {MateLen{1}});

  ASSERT_TRUE(pv.has_value());
  ASSERT_EQ(pv->size(), 1);
  ASSERT_TRUE(MoveList<LEGAL_ALL>(n->Pos()).contains((*pv)[0]));
  ASSERT_TRUE(n->Pos().gives_check((*pv)[0]));
  const auto move_scope = n->DoMoveScoped((*pv)[0]);
  EXPECT_TRUE(n->Pos().is_mated());
}

TEST_F(SearchCorePvMate1Test, TreatsOnlyRedundantDropsAsOnePlyWhileEvadingCheck) {
  auto redundant_interposition_core =
      std::make_unique<SearchCore>(monitor_, tt_, root_moves_, 0, false, false, 1, true);
  ::TestNode n{"3pkp3/3p1p3/5G3/9/4r3R/9/9/9/4K4 b g 1", NodeType::kOrNode};
  ASSERT_TRUE(n->Pos().in_check());

  const auto pv = redundant_interposition_core->ConstructPv(*n, {MateLen{1}});

  ASSERT_TRUE(pv.has_value());
  ASSERT_EQ(pv->size(), 1);
  ASSERT_TRUE(MoveList<LEGAL_ALL>(n->Pos()).contains((*pv)[0]));
  ASSERT_TRUE(n->Pos().gives_check((*pv)[0]));
  const auto move_scope = n->DoMoveScoped((*pv)[0]);
  EXPECT_FALSE(n->Pos().is_mated());
  const MoveList<LEGAL_ALL> evasions{n->Pos()};
  ASSERT_GT(evasions.size(), 0U);
  for (const ExtMove evasion : evasions) {
    EXPECT_TRUE(is_drop(evasion.move));
    EXPECT_TRUE(IsInterposition(*n, evasion.move));
  }
}

TEST_F(SearchCorePvMate1Test, RedundantOnePlyBoundIsNotAnAllLegalOnePlyCertificate) {
  auto redundant_core = std::make_unique<SearchCore>(monitor_, tt_, root_moves_, 0, false, false, 1, true);
  ::TestNode n{"3pkp3/3p1p3/5G3/9/4r3R/9/9/9/4K4 b g 1", NodeType::kOrNode};
  const auto before = n->Pos().sfen();
  const auto path = n->GetPathKey();
  const auto pv = redundant_core->ConstructPv(*n, {MateLen{1}});
  ASSERT_TRUE(pv);
  ASSERT_EQ(pv->size(), 1U);
  const auto result = tt_.Retrieve<LookupMode::kExactLen>(*n).result;
  ASSERT_EQ(result.Pn(), 0U);
  ASSERT_EQ(result.SearchedLen(), MateLen{1});
  const auto guide = [&](const Node& node) -> std::optional<Move> {
    const auto value = tt_.Retrieve<LookupMode::kExactLen>(node).result;
    return value.Pn() == 0 ? std::optional<Move>{value.GetProvenData().pv_move} : std::nullopt;
  };
  PvProofCertificateReadStatus status;
  EXPECT_FALSE(ReadBoundedPvProofCertificate(*n, MateLen{1}, guide, kAlwaysTrue, std::nullopt, &status));
  EXPECT_STREQ(status.reason, "upper_cap");
  EXPECT_FALSE(status.stops.Has(PvStopReason::kCertificateReads));
  EXPECT_FALSE(status.stops.Has(PvStopReason::kCertificateLogical));
  EXPECT_FALSE(status.stop_hit);
  const auto actual = ReadBoundedPvProofCertificate(*n, MateLen{3}, guide, kAlwaysTrue);
  ASSERT_TRUE(actual);
  EXPECT_EQ(actual->resolution.update.len, MateLen{3});
  EXPECT_TRUE(HasCompletedPvProofRootContract(*n, *actual, MateLen{3}, std::nullopt, kPvProofCertificateNodeLimit));
  EXPECT_FALSE(HasCompletedPvProofRootContract(*n, *actual, MateLen{1}, std::nullopt, kPvProofCertificateNodeLimit));
  EXPECT_EQ(n->Pos().sfen(), before);
  EXPECT_EQ(n->GetPathKey(), path);
  const auto move_scope = n->DoMoveScoped((*pv)[0]);
  EXPECT_FALSE(n->Pos().is_mated());
  EXPECT_GT(MoveList<LEGAL_ALL>{n->Pos()}.size(), 0U);
}

}  // namespace
class SearchCoreGetEvasionTest : public testing::Test {
 protected:
  SearchCoreGetEvasionTest()
      : monitor_{Span<std::atomic_uint64_t*>{node_counters_},
                 &stop_,
                 /*tt_capacity=*/1,
                 /*pv_interval_ms=*/1000,
                 /*time_limit_ms=*/std::numeric_limits<TimePoint>::max(),
                 std::numeric_limits<std::uint64_t>::max(),
                 /*num_threads=*/1},
        core_{monitor_, tt_, root_moves_, 0, false, false, 1, false} {
    tt_.Resize(16);
  }

  void SetNodeEnd(std::optional<std::uint64_t> node_end) { core_.pv_node_end_ = node_end; }

  std::atomic_uint64_t& nodes_{ResetSearchNodes()};
  NodeCounters node_counters_{&nodes_};
  std::atomic_bool stop_{false};
  tt::TranspositionTable tt_{};
  RootMoves root_moves_{};
  SearchMonitor monitor_;
  SearchCore core_;
};

// 玉が金を取って逃れられる不詰のAND根。
TEST_F(SearchCoreGetEvasionTest, ReturnsNulloptAtNodeLimitAndMoveWhenDisproven) {
  ::TestNode n{"4k4/4G4/9/9/9/9/9/9/9 w - 1", NodeType::kAndNode};

  SetNodeEnd(monitor_.NodeCount());
  EXPECT_FALSE(core_.GetEvasion(*n));
  SetNodeEnd(std::nullopt);

  const auto evasion = core_.GetEvasion(*n);
  ASSERT_TRUE(evasion);
  EXPECT_TRUE(n->Pos().legal(*evasion));
}

}  // namespace komori::search
