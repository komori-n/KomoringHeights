#include "komori/search/pv/certificate/completed_owner.hpp"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "komori/search/pv/budget/work_budget.hpp"
#include "komori/search/pv/certificate/proof_certificate_factory.hpp"
#include "komori/search/pv/types/witness_helpers.hpp"

namespace komori::search {

PvCompletedOwnerReceipt::PvCompletedOwnerReceipt(const Node& n,
                                                 PvCompletedOwnerSession session,
                                                 PvProofCertificate actual,
                                                 std::shared_ptr<const PvRuleProofNode> rule,
                                                 std::vector<std::shared_ptr<const PvCompletedOwnerReceipt>> children)
    : session_(std::move(session)),
      node_owner_(n.ReceiptOwnerIdentity()),
      context_(WitnessContext(n)),
      sfen_(n.Pos().sfen()),
      prefix_(n.MovesFromStart().begin(), n.MovesFromStart().end()),
      repetition_modes_(n.RepetitionModesFromStart()),
      repetitions_(n.RepetitionSnapshot()),
      actual_(std::move(actual)),
      rule_(std::move(rule)),
      children_(std::move(children)),
      max_depth_(n.GetDepth() + actual_.resolution.update.len.Len()) {}

std::uint64_t PvCompletedOwnerReceipt::EstimatedBytes() const {
  return sizeof(*this) + 96 + sfen_.capacity() + prefix_.capacity() * sizeof(Move) + repetition_modes_.capacity() +
         children_.capacity() * sizeof(children_.front());
}

bool PvCompletedOwnerReceipt::Matches(const Node& n, const PvCompletedOwnerSession& session) const {
  return session && session_ == session && node_owner_ == n.ReceiptOwnerIdentity() && n.HasReceiptSupportedHistory() &&
         !PvRuleReplayActivity::Active() && !n.RepetitionStartOrInferior() && actual_.root &&
         actual_.root->Context() == context_ && context_ == WitnessContext(n) && sfen_ == n.Pos().sfen() &&
         std::equal(prefix_.begin(), prefix_.end(), n.MovesFromStart().begin(), n.MovesFromStart().end()) &&
         repetition_modes_ == n.RepetitionModesFromStart() && n.HasRepetitionSnapshot(repetitions_) && rule_ &&
         rule_->actual_root == actual_.root && rule_->projection;
}

std::shared_ptr<const PvCompletedOwnerReceipt> ReadCompletedOwnerProof(
    Node& n,
    const PvCompletedOwnerSession& session,
    MateLen cap,
    const std::function<std::optional<Move>(const Node&)>& guide,
    const std::function<bool()>& consume,
    PvCompletedOwnerStatus& status,
    std::uint64_t node_limit,
    Depth depth_limit) {
  status = {};
  PvWorkBudget::FreshHScope fresh_reservation{node_limit, status.fresh_h_nodes};
  const auto entry_context = WitnessContext(n);
  const auto entry_sfen = n.Pos().sfen();
  const auto entry_prefix = std::vector<Move>{n.MovesFromStart().begin(), n.MovesFromStart().end()};
  const auto entry_repetitions = n.RepetitionSnapshot();
  const auto entry_modes = n.RepetitionModesFromStart();
  const auto restored = [&] {
    return entry_context == WitnessContext(n) && entry_sfen == n.Pos().sfen() && n.HasReceiptSupportedHistory() &&
           std::equal(entry_prefix.begin(), entry_prefix.end(), n.MovesFromStart().begin(), n.MovesFromStart().end()) &&
           entry_modes == n.RepetitionModesFromStart() && n.HasRepetitionSnapshot(entry_repetitions);
  };
  if (PvWorkBudget::ReadScope::Stopped() || !consume()) {
    status.reason = "stop";
    return nullptr;
  }
  if (!session || !n.HasReceiptSupportedHistory() || PvRuleReplayActivity::Active() || n.RepetitionStartOrInferior()) {
    status.reason = "unsupported_owner_history";
    return nullptr;
  }
  PvProofCertificateReadStatus actual_status;
  // raw certified_reuse/on_completedを渡さず、全実辺を内部const factoryから生成する。
  PvProofCertificateReadDiagnostics allocation;
  allocation.fresh_node_limit = PvWorkBudget::FreshHScope::Remaining();
  auto actual = ReadBoundedPvProofCertificate(n, cap, guide, consume, std::nullopt, &actual_status, &allocation,
                                              node_limit, depth_limit);
  status.fresh_child_reads = actual_status.reads;
  if (!actual) {
    status.reason = actual_status.reason;
    return nullptr;
  }
  status.completed_h = *actual;
  const auto pool_limit = PvWorkBudget::ReadCapacity();
  const auto rule_limit = actual_status.reads >= pool_limit ? 0 : pool_limit - actual_status.reads;
  PvRuleCompositionCoverage coverage;
  PvInterpositionVerificationStatus rule_status;
  const auto produced = ReadComposedPvRuleProof(n, actual->root, consume, coverage, rule_status, rule_limit, {}, {},
                                                actual->resolution.update.len, {}, depth_limit, true);
  status.fresh_child_reads += rule_status.reads;
  if (!produced) {
    status.reason = rule_status.reason;
    return nullptr;
  }
  if (!coverage.complete || produced->kind != PvRuleProofKind::kActual || !produced->projection) {
    status.reason = "rule_incomplete";
    return nullptr;
  }
  if (PvWorkBudget::ReadScope::Stopped() || !consume()) {
    status.reason = "stop";
    return nullptr;
  }
  // 内部producerが作ったkActualは外部子/仮想依存を持たない。const storageへ移しmutable aliasを残さない。
  auto rule = MakePvMemoryOwned<const PvRuleProofNode>(sizeof(PvRuleProofNode) + 96, *produced);
  if (!rule) {
    status.reason = "memory_cap";
    return nullptr;
  }
  if (!restored() || !HasCompletedPvProofRootContract(n, *actual, cap, std::nullopt, node_limit)) {
    status.reason = "owner_context_changed";
    return nullptr;
  }
  PvCompletedOwnerReceipt value{n, session, std::move(*actual), std::move(rule)};
  const auto bytes = value.EstimatedBytes();
  auto receipt = MakePvMemoryOwned<const PvCompletedOwnerReceipt>(bytes, std::move(value));
  if (!receipt || PvWorkBudget::ReadScope::Stopped() || !consume()) {
    status.reason = receipt ? "stop" : "memory_cap";
    return nullptr;
  }
  if (!restored() || !receipt->Matches(n, session)) {
    status.reason = "owner_context_changed";
    return nullptr;
  }
  status.reason = "completed_owner";
  return receipt;
}

// p99 しきい値導入時点で超過している既存関数 (statements=189, params=10)。分割は行わない。
// NOLINTNEXTLINE(readability-function-size)
std::shared_ptr<const PvCompletedOwnerReceipt> ComposeCompletedOwnerOneStep(
    Node& n,
    const PvCompletedOwnerSession& session,
    MateLen actual_cap,
    const std::function<std::optional<Move>(const Node&)>& guide,
    const PvCompletedOwnerProvider& child_provider,
    const std::function<bool()>& consume,
    PvCompletedOwnerStatus& status,
    std::uint64_t node_limit,
    Depth depth_limit,
    std::optional<Move> forced) {
  status = {};
  node_limit = std::min(node_limit, PvWorkBudget::ReadCapacity());
  const auto entry_context = WitnessContext(n);
  const auto entry_sfen = n.Pos().sfen();
  const auto entry_prefix = std::vector<Move>{n.MovesFromStart().begin(), n.MovesFromStart().end()};
  const auto entry_repetitions = n.RepetitionSnapshot();
  const auto entry_modes = n.RepetitionModesFromStart();
  const auto restored = [&] {
    return entry_context == WitnessContext(n) && entry_sfen == n.Pos().sfen() && n.HasReceiptSupportedHistory() &&
           std::equal(entry_prefix.begin(), entry_prefix.end(), n.MovesFromStart().begin(), n.MovesFromStart().end()) &&
           entry_modes == n.RepetitionModesFromStart() && n.HasRepetitionSnapshot(entry_repetitions);
  };
  const auto fail = [&](const char* reason) -> std::shared_ptr<const PvCompletedOwnerReceipt> {
    status.reason = PvMemoryBudget::LimitHit() ? "memory_cap" : reason;
    return nullptr;
  };
  const auto step = [&] {
    if (PvMemoryBudget::LimitHit()) {
      status.reason = "memory_cap";
      return false;
    }
    if (PvWorkBudget::ReadScope::Stopped()) {
      status.reason = "shared_read_cap";
      return false;
    }
    if (!consume()) {
      status.reason = "stop";
      return false;
    }
    return true;
  };
  if (!step()) {
    return nullptr;
  }
  if (!session || !n.HasReceiptSupportedHistory() || PvRuleReplayActivity::Active()) {
    return fail("unsupported_owner_history");
  }
  if (n.RepetitionStartOrInferior()) {
    return fail("history");
  }
  if (!node_limit) {
    return fail("node_cap");
  }
  if (depth_limit < 2 || n.GetDepth() >= kMaxDepthFromRoot) {
    return fail("depth_cap");
  }
  if (actual_cap <= MateLen::Zero()) {
    return fail("upper_cap");
  }
  const auto legal = std::make_unique<const MoveList<LEGAL_ALL>>(n.Pos());
  std::vector<Move> moves;
  const bool is_and = n.GetNodeType() == NodeType::kAndNode;
  if (is_and) {
    if (!n.Pos().in_check()) {
      return fail("unchecked_and");
    }
    if (forced) {
      return fail("forced_and");
    }
    for (const auto move : *legal) {
      moves.push_back(move);
    }
  } else {
    const auto selected = forced ? forced : guide(n);
    if (!selected || !legal->contains(*selected) || !n.Pos().gives_check(*selected)) {
      return fail("or_move");
    }
    moves.push_back(*selected);
  }
  if (moves.empty()) {
    return fail("terminal_requires_reader");
  }
  if (!PvWorkBudget::ReadScope::Consume()) {
    return fail("shared_read_cap");
  }
  ++status.new_parent_reads;
  std::vector<std::shared_ptr<const PvCompletedOwnerReceipt>> owners;
  std::vector<std::pair<Move, MateResolution>> h_children, r_children;
  PvProofCertificateFactory::Children actual_children{n.GetNodeType()};
  std::uint64_t count = 1;
  MateLen h{MateLen::Zero()}, r{MateLen::Zero()};
  const auto parent_depth = n.GetDepth();
  for (const Move move : moves) {
    if (!step()) {
      return nullptr;
    }
    if (n.RepetitionStartOrInferiorAfter(move)) {
      return fail("history");
    }
    const auto scope = n.DoMoveScoped(move);
    const auto child = child_provider(n, actual_cap - 1);
    if (!child || !child->Matches(n, session)) {
      return fail("child_owner_history");
    }
    const auto& actual = child->Actual();
    if (!HasCompletedPvProofRootContract(n, actual, actual_cap - 1, std::nullopt, node_limit) ||
        child->Rule()->actual_root != actual.root || !child->Rule()->projection) {
      return fail("child_contract");
    }
    if (child->MaxDepth() >= kMaxDepthFromRoot || child->MaxDepth() - parent_depth >= depth_limit) {
      return fail("depth_cap");
    }
    if (actual.root->NodeCount() > node_limit - count) {
      return fail("node_cap");
    }
    count += actual.root->NodeCount();
    status.reused_logical_nodes += actual.root->NodeCount();
    h = std::max(h, actual.resolution.update.len + 1);
    r = std::max(r, child->Rule()->rule_upper + 1);
    h_children.emplace_back(move, actual.resolution);
    r_children.emplace_back(move, *child->Rule()->projection);
    if (!actual_children.Add({move, actual.root})) {
      return fail("or_coverage");
    }
    owners.push_back(child);  // H索引更新より先に子Rとreceiptを取得/強所有する。
  }
  if (!step()) {
    return nullptr;
  }
  if (!restored()) {
    return fail("owner_context_changed");
  }
  const auto actual_tree = ComposePvRuleProjection(n, h, h_children, false);
  if (!actual_tree) {
    return fail("parent_projection");
  }
  const auto selected = actual_tree->witness ? actual_tree->witness->GetMove() : MOVE_NONE;
  const auto packed_actual = PvCompletedState::TryPack(WitnessContext(n), actual_tree->update, selected);
  if (!packed_actual) {
    return fail("actual_update");
  }
  if (!PvWorkBudget::FreshHScope::ReserveOne()) {
    return fail("fresh_node_cap");
  }
  ++status.fresh_h_nodes;  // 保持/最終R/memory factoryの成功に依存させない。
  auto root = PvProofCertificateFactory::Build(*packed_actual, std::move(actual_children), actual_tree->witness, count);
  if (!root) {
    return fail(PvMemoryBudget::LimitHit() ? "memory_cap" : "actual_update");
  }
  PvProofCertificate actual{*actual_tree, status.new_parent_reads, root};
  if (!HasCompletedPvProofRootContract(n, actual, actual_cap, forced, node_limit)) {
    return fail("root_contract");
  }
  // 全Hの独立した成功出口。R側の停止/容量拒否で完成Hを捨てない。
  if (!step()) {
    return nullptr;
  }
  if (!restored()) {
    return fail("owner_context_changed");
  }
  status.completed_h = actual;
  if (!step()) {
    return nullptr;
  }
  PvRuleProofNode rule;
  rule.actual_root = root;
  rule.rule_upper = r;
  rule.kind = is_and ? PvRuleProofKind::kAndAll : PvRuleProofKind::kOr;
  std::optional<Move> preferred;
  if (is_and) {
    for (const auto& child : owners) {
      if (!rule.and_children.push_back(child->Rule())) {
        return fail("memory_cap");
      }
    }
    preferred = SelectTighterActualPvTie(root, rule.and_children);
    if (preferred && !step()) {
      return nullptr;
    }
  } else {
    rule.or_child = owners.front()->Rule();
  }
  const auto projection = ComposePvRuleProjection(n, r, r_children, false, preferred);
  if (!projection) {
    return fail("parent_projection");
  }
  rule.projection = projection;
  auto rule_root = MakePvMemoryOwned<const PvRuleProofNode>(sizeof(PvRuleProofNode) + 96, std::move(rule));
  if (!rule_root) {
    return fail("memory_cap");
  }
  PvCompletedOwnerReceipt value{n, session, std::move(actual), std::move(rule_root), std::move(owners)};
  const auto bytes = value.EstimatedBytes();
  auto receipt = MakePvMemoryOwned<const PvCompletedOwnerReceipt>(bytes, std::move(value));
  if (!receipt) {
    return fail("memory_cap");
  }
  if (!step()) {
    return nullptr;
  }
  if (!restored() || !receipt->Matches(n, session)) {
    return fail("owner_context_changed");
  }
  status.reason = "completed_owner";
  return receipt;
}

}  // namespace komori::search
