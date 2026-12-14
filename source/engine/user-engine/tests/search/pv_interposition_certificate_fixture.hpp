#pragma once

#include <algorithm>
#include <atomic>
#include <functional>
#include <iostream>
#include <limits>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "komori/search/engine/pv_fixture.hpp"
#include "komori/search/pv/budget/work_budget.hpp"
#include "komori/search/pv/certificate/completed_owner.hpp"
#include "komori/search/pv/certificate/interposition_certificate.hpp"
#include "komori/search/pv/certificate/proof_certificate_reader.hpp"
#include "komori/search/pv/certificate/virtual_proof_ledger.hpp"
#include "komori/search/pv/rule/validation.hpp"
#include "komori/search/report/search_info_reporter.hpp"
#include "search/pv_completed_state_test_helper.hpp"
#include "test_lib.hpp"
#include "usi.h"

namespace komori::search {

// production の VerifyPvRuleProof へ渡す規則証明を、実長木から組み立てる test 用の builder。
namespace detail {
/// 既存実長木への規則注釈を提案する。成功後も独立Verifyが必要であり、TTは読まない。
template <typename Consume>
class PvRuleProofRecorder {
 public:
  PvRuleProofRecorder(Node& n, const Consume& consume, PvInterpositionVerificationStatus& status, std::uint64_t limit)
      : n_(n), consume_(consume), status_(status), limit_(limit), root_depth_(n.GetDepth()) {}

  std::shared_ptr<const PvRuleProofNode> Record(const PvNodePtr<const PvProofCertificateNode>& actual) {
    if (!Checkpoint() || !ReserveRead()) {
      return nullptr;
    }
    if (!PvWorkBudget::ReadScope::Consume()) {
      return Fail("shared_read_cap");
    }
    ++status_.reads;
    if (n_.GetDepth() - root_depth_ >= 64 || n_.GetDepth() >= kMaxDepthFromRoot) {
      return Fail("depth_cap");
    }
    if (std::find(active_.begin(), active_.end(), actual.get()) != active_.end()) {
      return Fail("proof_cycle");
    }
    if (!actual || actual->Context() != InterpositionProofContext(n_)) {
      return Fail("proof_context");
    }
    if (n_.RepetitionStartOrInferior()) {
      return Fail("history");
    }
    active_.push_back(actual.get());
    const auto forget = Defer([&] { active_.pop_back(); });
    const bool is_and = n_.GetNodeType() == NodeType::kAndNode;
    const auto legal = std::make_unique<const MoveList<LEGAL_ALL>>(n_.Pos());
    if ((is_and && actual->Children().size() != legal->size()) || (!is_and && actual->Children().size() != 1)) {
      return Fail("coverage");
    }
    auto result = MakePvMemoryOwned<PvRuleProofNode>(PvRuleMemoryEstimate(n_, actual->Children().size()));
    if (!result) {
      return Fail("memory_cap");
    }
    result->actual_root = actual;
    std::vector<std::shared_ptr<const PvRuleProofNode>> children;
    for (const auto& edge : actual->Children()) {
      if (!Checkpoint()) {
        return nullptr;
      }
      if (!legal->contains(edge.first) || (!is_and && !n_.Pos().gives_check(edge.first)) ||
          n_.RepetitionStartOrInferiorAfter(edge.first)) {
        return Fail("legal_or_history");
      }
      const auto scope = n_.DoMoveScoped(edge.first);
      const auto child = Record(edge.second);
      if (!child) {
        return nullptr;
      }
      children.push_back(child);
    }
    if (!is_and) {
      result->kind = PvRuleProofKind::kOr;
      result->or_child = children.front();
      result->rule_upper = result->or_child->rule_upper + 1;
    } else if (!children.empty()) {
      auto batch = RecordPvInterpositionBatch(n_, actual, [&](Move drop) { return CaptureV0(drop); });
      if (!batch) {
        return Fail(PvMemoryBudget::LimitHit() ? "memory_cap" : "candidate_reference");
      }
      for (std::size_t i = 0; i < batch->candidates.size(); ++i) {
        auto& row = batch->candidates[i];
        if (NeedsInterpositionVirtualProof(row) && !row.virtual_capture) {
          return Fail("missing_virtual_proof");
        }
        row.child_rule_proof = children[i];
        row.child_rule_upper = children[i]->rule_upper;
      }
      ComposeInterpositionBatch(*batch);
      result->kind = PvRuleProofKind::kInterpositions;
      result->rule_upper = batch->rule_upper;
      result->batch = std::move(batch);
    }
    if (!Checkpoint()) {
      return nullptr;
    }
    return result;
  }

 private:
  bool Checkpoint() {
    if (std::string_view{status_.reason} != "unknown") {
      return false;
    }
    if (PvMemoryBudget::LimitHit()) {
      return Fail("memory_cap"), false;
    }
    ++status_.checks;
    if (consume_()) {
      return true;
    }
    Fail("stop");
    return false;
  }
  bool ReserveRead() {
    if (status_.reads < limit_) {
      return true;
    }
    Fail("node_cap");
    return false;
  }
  std::shared_ptr<const PvRuleProofNode> Fail(const char* reason) {
    if (std::string_view{status_.reason} == "unknown") {
      status_.reason = PvMemoryBudget::LimitHit() ? "memory_cap" : reason;
    }
    return nullptr;
  }
  PvNodePtr<const PvProofCertificateNode> Terminal() {
    if (!ReserveRead()) {
      return nullptr;
    }
    PvProofCertificateReadStatus status;
    const auto proof = ReadBoundedPvProofCertificate(
        n_, MateLen::Zero(), [](const Node&) -> std::optional<Move> { return std::nullopt; },
        [&] { return Checkpoint(); }, std::nullopt, &status, nullptr, 1);
    status_.reads += status.reads;
    if (status.stop_hit) {
      Fail("stop");
    }
    return proof ? proof->root : nullptr;
  }
  std::optional<PvVirtualCaptureEvidence> CaptureV0(Move drop) {
    if (!Checkpoint() || n_.RepetitionStartOrInferiorAfter(drop)) {
      return std::nullopt;
    }
    const auto drop_scope = n_.DoMoveScoped(drop);
    for (const Move capture : MoveList<LEGAL_ALL>{n_.Pos()}) {
      if (!Checkpoint()) {
        return std::nullopt;
      }
      if (is_drop(capture) || to_sq(capture) != to_sq(drop) || !n_.Pos().gives_check(capture) ||
          n_.RepetitionStartOrInferiorAfter(capture)) {
        continue;
      }
      const auto capture_scope = n_.DoMoveScoped(capture);
      const auto native = Terminal();
      if (!native) {
        continue;
      }
      const PieceType piece = move_dropped_piece(drop);
      n_.Pos().steal_hand(piece);
      const auto restore = Defer([&] { n_.Pos().give_hand(piece); });
      const auto adjusted = Terminal();
      if (adjusted) {
        return PvVirtualCaptureEvidence{capture, native, adjusted, MateLen::Zero()};
      }
    }
    return std::nullopt;  // 非終端Vの数値推定やTT参照はしない。
  }
  Node& n_;
  const Consume& consume_;
  PvInterpositionVerificationStatus& status_;
  std::uint64_t limit_;
  Depth root_depth_;
  std::vector<const PvProofCertificateNode*> active_;
};
}  // namespace detail

template <typename Consume>
inline std::shared_ptr<const PvRuleProofNode> RecordPvRuleProof(
    Node& n,
    const PvNodePtr<const PvProofCertificateNode>& actual,
    const Consume& consume,
    PvInterpositionVerificationStatus* output_status = nullptr,
    std::uint64_t node_limit = 2 * kPvProofCertificateNodeLimit) {
  PvInterpositionVerificationStatus local;
  auto& status = output_status ? *output_status : local;
  status = {};
  detail::PvRuleProofRecorder recorder{n, consume, status, std::min(node_limit, 2 * kPvProofCertificateNodeLimit)};
  const auto result = recorder.Record(actual);
  if (result) {
    status.reason = "recorded";
  }
  return result;
}

struct VirtualProofCapturingOutput : EngineOutputInterface {
  std::vector<std::string> messages;
  void operator()(const SearchState&, const MultiPVInfo&) override {}
  void operator()(const SearchState&, std::string_view message) override { messages.emplace_back(message); }
  void OutputResult(const SearchState&, MovesFromRootView) override {}
  void SetMateSearch(bool) override {}
};

class PvInterpositionCertificateTest : public testing::Test {
 protected:
  explicit PvInterpositionCertificateTest(const char* sfen = "3pkp3/3p1p3/5G3/9/4r3R/9/9/9/4K4 b g 1")
      : monitor_{Span<std::atomic_uint64_t*>{counters_},    &stop_, 1, 1000, std::numeric_limits<TimePoint>::max(),
                 std::numeric_limits<std::uint64_t>::max(), 1},
        core_{monitor_, tt_, moves_, 0, false, false, 1, true},
        n_{sfen, NodeType::kOrNode} {
    tt_.Resize(16);
  }

  void SetUp() override {
    const auto pv = core_.ConstructPv(*n_, {MateLen{1}});
    ASSERT_TRUE(pv);
    const auto guide = [&](const Node& node) -> std::optional<Move> {
      const auto value = tt_.Retrieve<LookupMode::kExactLen>(node).result;
      return value.Pn() == 0 ? std::optional<Move>{value.GetProvenData().pv_move} : std::nullopt;
    };
    const auto proof = ReadBoundedPvProofCertificate(*n_, MateLen{3}, guide, kAlwaysTrue);
    ASSERT_TRUE(proof);
    ASSERT_EQ(proof->root->Update().len, MateLen{3});
    parent_actual_ = proof->root;
    n_->DoMove(parent_actual_->Selected());
    const auto and_root = parent_actual_->Children().front().second;
    const auto batch =
        RecordPvInterpositionBatch(*n_, and_root, [&](Move drop) -> std::optional<PvVirtualCaptureEvidence> {
          const auto child = std::find_if(and_root->Children().begin(), and_root->Children().end(),
                                          [&](const auto& edge) { return edge.first == drop; });
          if (child == and_root->Children().end() || child->second->Children().size() != 1) {
            return std::nullopt;
          }
          const auto drop_scope = n_->DoMoveScoped(drop);
          const Move capture = child->second->Selected();
          const auto capture_scope = n_->DoMoveScoped(capture);
          const auto native = child->second->Children().front().second;
          const PieceType piece = move_dropped_piece(drop);
          n_.Pos().steal_hand(piece);
          const auto restore = Defer([&] { n_.Pos().give_hand(piece); });
          const auto adjusted = ReadBoundedPvProofCertificate(
              *n_, MateLen::Zero(), [](const Node&) -> std::optional<Move> { return std::nullopt; }, kAlwaysTrue);
          if (!adjusted) {
            return std::nullopt;
          }
          return PvVirtualCaptureEvidence{capture, native, adjusted->root, adjusted->resolution.update.len};
        });
    ASSERT_TRUE(batch);
    evidence_ = *batch;
    ASSERT_GT(evidence_.candidates.size(), 1U);
    ASSERT_NE(VirtualRow(), evidence_.candidates.end());
    tt_.Clear();  // 以下の検証は完成証明の辺だけを使う。TTの数値は与えない。
  }

  std::optional<Move> CompletedOwnerGuide(const Node& n) const {
    std::vector<PvNodePtr<const PvProofCertificateNode>> pending{parent_actual_};
    while (!pending.empty()) {
      const auto proof = pending.back();
      pending.pop_back();
      if (proof->Context() == detail::InterpositionProofContext(n)) {
        return proof->Selected() == MOVE_NONE ? std::nullopt : std::optional{proof->Selected()};
      }
      for (const auto& edge : proof->Children()) {
        pending.push_back(edge.second);
      }
    }
    return std::nullopt;
  }
  std::shared_ptr<const PvCompletedOwnerReceipt> ReadOwner(CertifiedRepairState& state,
                                                           MateLen cap,
                                                           PvCompletedOwnerStatus& status) {
    return ReadCompletedOwnerProof(
        *n_, state.receipt_session, cap, [&](const Node& n) { return CompletedOwnerGuide(n); }, kAlwaysTrue, status,
        256);
  }
  void WalkToOwnerLeaf() {
    auto proof = evidence_.actual_root;
    while (!proof->Children().empty()) {
      const auto move = proof->Selected();
      const auto edge = std::find_if(proof->Children().begin(), proof->Children().end(),
                                     [&](const auto& item) { return item.first == move; });
      ASSERT_NE(edge, proof->Children().end());
      n_->DoMove(move);
      proof = edge->second;
    }
    ASSERT_EQ(n_->GetNodeType(), NodeType::kAndNode);
    ASSERT_EQ(MoveList<LEGAL_ALL>{n_->Pos()}.size(), 0U);
  }

  PvOwnedCapacity<PvInterpositionCandidateEvidence>::iterator VirtualRow() {
    return std::find_if(evidence_.candidates.begin(), evidence_.candidates.end(),
                        [](const auto& row) { return row.virtual_capture.has_value(); });
  }

  template <typename Consume>
  static std::optional<MateLen> VerifyBatchViaRuleProof(Node& n,
                                                        const PvInterpositionBatchEvidence& evidence,
                                                        const Consume& consume,
                                                        PvInterpositionVerificationStatus* status = nullptr,
                                                        std::uint64_t node_limit = 2 * kPvProofCertificateNodeLimit) {
    auto proof = std::make_shared<PvRuleProofNode>();
    proof->actual_root = evidence.actual_root;
    proof->kind = PvRuleProofKind::kInterpositions;
    proof->rule_upper = evidence.rule_upper;
    proof->batch = evidence;
    return VerifyPvRuleProof(n, proof, consume, status, node_limit);
  }

  static std::optional<MateLen> VerifyActualViaRuleProof(Node& n,
                                                         const PvNodePtr<const PvProofCertificateNode>& actual_root) {
    auto proof = std::make_shared<PvRuleProofNode>();
    proof->actual_root = actual_root;
    proof->kind = PvRuleProofKind::kActual;
    proof->rule_upper = actual_root ? actual_root->Update().len : MateLen::Zero();
    return VerifyPvRuleProof(n, proof, kAlwaysTrue);
  }

  void ExpectUnknown(const PvInterpositionBatchEvidence& evidence,
                     const char* reason,
                     std::uint64_t limit = 2 * kPvProofCertificateNodeLimit,
                     const std::function<bool()>& consume = kAlwaysTrue) {
    const auto before = n_.Pos().sfen();
    const auto path = n_->GetPathKey();
    const auto move_count = n_->MovesFromStart().size();
    PvInterpositionVerificationStatus status;
    EXPECT_FALSE(VerifyBatchViaRuleProof(*n_, evidence, consume, &status, limit));
    EXPECT_STREQ(status.reason, reason);
    EXPECT_EQ(n_.Pos().sfen(), before);
    EXPECT_EQ(n_->GetPathKey(), path);
    EXPECT_EQ(n_->MovesFromStart().size(), move_count);
  }

  std::atomic_uint64_t& nodes_{ResetSearchNodes()};
  NodeCounters counters_{&nodes_};
  std::atomic_bool stop_{false};
  tt::TranspositionTable tt_;
  RootMoves moves_;
  SearchMonitor monitor_;
  SearchCore core_;
  TestNode n_;
  PvNodePtr<const PvProofCertificateNode> parent_actual_;
  PvInterpositionBatchEvidence evidence_;
};

class PvShortInterpositionCertificateTest : public PvInterpositionCertificateTest {
 protected:
  PvShortInterpositionCertificateTest() : PvInterpositionCertificateTest{"3pkp3/3p1p3/5G3/8R/9/9/9/9/4K4 b g 1"} {}
};

// 選択用の未信頼比較だけを作る。全合法証明の代用品としてvalidatorへ渡さない。
inline PvInterpositionBatchEvidence MakeSupportSelectionDraft() {
  PvInterpositionBatchEvidence batch;
  auto root = std::make_shared<PvProofCertificateNode>();
  MutatePvCompletedUpdateForTest(*root, [&](auto& value) { value.len = MateLen{8}; });
  batch.actual_root = root;
  PvInterpositionCandidateEvidence baseline;
  baseline.move = make_move(SQ_51, SQ_41, W_KING);
  baseline.child_rule_upper = MateLen{1};  // 不変の非合駒応手C2。
  batch.candidates.push_back(baseline);
  for (const auto piece : {GOLD, SILVER}) {
    PvInterpositionCandidateEvidence row;
    row.move = make_move_drop(piece, SQ_52, WHITE);
    row.distance = 1;
    row.child_rule_upper = MateLen{3};
    batch.candidates.push_back(row);
  }
  detail::ComposeInterpositionBatch(batch);
  return batch;
}

}  // namespace komori::search
