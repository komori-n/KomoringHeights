/// SearchCore の状態には依存しない。
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>

#include "komori/search/pv/certificate/completed_owner.hpp"
#include "komori/search/pv/rule/validation.hpp"
#include "komori/search/pv/types/certificate.hpp"
#include "komori/search/pv/types/repair_state.hpp"
#include "komori/search/pv/types/request_and_value.hpp"
#include "komori/search/pv/types/witness_helpers.hpp"

namespace komori::search {

namespace {
// Rの射影が実H(kActual)の線形witnessだけを持つこと。
bool HasActualWitnessOnly(const MateResolution& projection) {
  return projection.has_witness && (!projection.witness || !projection.witness->Repair());
}
}  // namespace

std::shared_ptr<const PvCompletedOwnerReceipt> CertifiedRepairState::FindCompletedOwner(const Node& n,
                                                                                        MateLen actual_cap) const {
  for (const auto& owned : rule_proofs) {
    if (owned.completed_owner && owned.completed_owner->Matches(n, receipt_session) &&
        owned.completed_owner->Actual().resolution.update.len <= actual_cap &&
        owned.completed_owner->Rule() == owned.root) {
      return owned.completed_owner;
    }
  }
  return nullptr;
}

bool CertifiedRepairState::RetainCompletedOwner(Node& n,
                                                const std::shared_ptr<const PvCompletedOwnerReceipt>& receipt,
                                                const std::function<bool()>& consume) {
  if (!receipt || !receipt->Matches(n, receipt_session) || PvWorkBudget::ReadScope::Stopped() || !consume()) {
    return false;
  }
  // 完成Hと後続R停止を分離する。子Rはreceiptが索引更新前から強所有している。
  if (!Retain(receipt->Actual()) || !RetainRule(n, receipt->Rule(), consume)) {
    return false;
  }
  for (auto& owned : rule_proofs) {
    if (owned.root == receipt->Rule()) {
      owned.completed_owner = receipt;
      return true;
    }
  }
  return false;
}

bool CertifiedRepairState::HasExactProofHistory(const Node& node, const PvProofCertificate& proof) const {
  return proof.root && std::any_of(rule_proofs.begin(), rule_proofs.end(), [&](const auto& owned) {
           return owned.root && owned.root->actual_root == proof.root && owned.exact_history &&
                  owned.exact_history->Matches(node);
         });
}

const PvProofCertificate* CertifiedRepairState::FindIndexedProofForHistory(const Node& node,
                                                                           const std::function<bool()>& consume,
                                                                           bool& stopped) const {
  const auto* proof = FindIndexedProof(WitnessContext(node), consume, stopped);
  return proof && HasExactProofHistory(node, *proof) ? proof : nullptr;
}

bool CertifiedRepairState::CommitCompletedH(const Node& n,
                                            const std::optional<PvProofCertificate>& proof,
                                            const PvProofCertificateReadStatus& status,
                                            MateLen max_len,
                                            std::uint64_t logical_node_limit) {
  // readerの最終consume/root検査まで完了した同じ結果に限定する。
  // この入口のmetadataだけで、線形PVや未信頼graphを全AND証明へ昇格させない。
  if (!proof || std::string_view{status.reason} != "certified" || status.stop_hit ||
      !HasCompletedPvProofRootContract(n, *proof, max_len, std::nullopt, logical_node_limit)) {
    return false;
  }
  return Retain(*proof);
}

std::shared_ptr<const PvProofCertificate> CertifiedRepairState::FindSearchSeed(const Node& n,
                                                                               MateLen search_boundary) const {
  if (search_boundary <= MateLen::Zero()) {
    return nullptr;
  }
  for (const auto& proof : proofs) {
    if (HasCompletedPvProofRootContract(n, proof, search_boundary - 1, std::nullopt, PvWorkBudget::ReadCapacity())) {
      // callback内の索引更新にも耐える所有snapshot。履歴/境界のlookup契約は変えない。
      return MakePvMemoryOwned<PvProofCertificate>(sizeof(PvProofCertificate) + 96, proof);
    }
  }
  return nullptr;
}

bool CertifiedRepairState::MakeIndexRoom(const PvNodePtr<const PvProofCertificateNode>& parent) {
  if (proofs.size() + rule_proofs.size() < kCapacity) {
    return true;
  }
  if (!parent || parent->Children().size() > kMaxMovesPerNode) {
    return false;
  }
  // contextの同値や同盤面ではなく、完成親の直接辺による同じimmutable実graphのshared所有だけを使う。
  const auto owned_child = [&](const PvNodePtr<const PvProofCertificateNode>& child) {
    return child && child->Context()[4] == parent->Context()[4] + 1 &&
           std::any_of(parent->Children().begin(), parent->Children().end(),
                       [&](const auto& edge) { return edge.second == child; });
  };
  for (auto it = proofs.begin(); it != proofs.end(); ++it) {
    if (owned_child(it->root)) {
      proofs.erase(it);  // 親が実graphを所有する。lookup missは既存readerで再認証し、数値から再生しない。
      RebuildProofIndex();
      return true;
    }
  }
  for (auto it = rule_proofs.begin(); it != rule_proofs.end(); ++it) {
    if (it->root && owned_child(it->root->actual_root)) {
      // R索引もcacheだけ。取得済みsnapshotがR/projectionを所有し、親は子の実証明を所有する。
      rule_proofs.erase(it);
      return true;
    }
  }
  return false;  // 無関係な履歴/graphを追い出さず、128件上限も維持する。
}

bool CertifiedRepairState::RetainRule(Node& n,
                                      const std::shared_ptr<const PvRuleProofNode>& rule,
                                      const std::function<bool()>& consume) {
  // 完成readerからの入口契約。未信頼の提案を全AND認証へ昇格する関数ではない。
  // 復元Rは最終表示専用。汎用seed/親ResolveMate/ordinary exportを経てTTへ戻さない。
  if (!consume || !consume() || !rule || rule->restoring_history || HasPvRestoringLoopDependency(*rule) ||
      !rule->actual_root || !rule->projection || rule->actual_root->Context() != WitnessContext(n) ||
      rule->actual_root->NodeCount() == 0 || rule->actual_root->NodeCount() > PvWorkBudget::ReadCapacity() ||
      rule->projection->update.pn != 0 || rule->projection->update.dn != kInfinitePnDn ||
      rule->projection->update.repetition_start != kMaxDepthFromRoot || !HasActualWitnessOnly(*rule->projection) ||
      rule->rule_upper > rule->actual_root->Update().len || rule->projection->update.len != rule->rule_upper ||
      !hand_is_equal_or_superior(n.OrHand(), rule->projection->update.hand)) {
    return false;
  }
  for (const auto& item : rule_proofs) {
    if (item.root == rule && item.exact_history && item.exact_history->Matches(n)) {
      return consume();
    }
  }
  // path hashだけでは反復登録modeや実履歴を同一視できない。完成Rの所有と同じ枠へ課金する。
  auto exact_history = CapturePvRestoringLoopHistory(n);
  if (!exact_history || !exact_history->Matches(n) || !consume()) {
    return false;
  }
  OwnedPvRuleProof owned;
  owned.root = rule;
  owned.exact_history = std::move(exact_history);
  owned.sfen = n.Pos().sfen();
  owned.history.assign(n.MovesFromStart().begin(), n.MovesFromStart().end());
  MovesFromRoot line;
  // 表示は残り深さで有限化し、128手を超える完成Rも同じ停止・合法性・終端検査へ通す。
  const auto display_limit = static_cast<std::size_t>(kMaxDepthFromRoot - n.GetDepth());
  for (auto witness = rule->projection->witness; witness; witness = witness->Next()) {
    if (!consume() || line.size() >= display_limit) {
      return false;
    }
    line.Push(witness->GetMove());
  }
  owned.display_len = line.size();
  if (!consume()) {
    return false;
  }
  owned.line_verified = ValidatePvSuffix(n, line, nullptr);
  if (owned.line_verified) {
    owned.strict = IsStrictPvTerminal(n, line);
    const auto scope = RollForwardScoped(n, Span<const Move>{line.empty() ? nullptr : &line[0], line.size()});
    owned.actual_unused = Count(n.OrHand());
    owned.line_verified = owned.actual_unused == rule->projection->update.effective_unused;
  }
  // strict終端とは別に、同じ実履歴の終端全合駒を既存の即取り詰み認証へ通す。
  owned.capture_terminal = owned.line_verified && !owned.strict && HasCertifiedCaptureMateTerminal(n, line, consume);
  owned.quality_admitted = owned.line_verified && (owned.strict || owned.capture_terminal);
  if (!consume() || !MakeIndexRoom(rule->actual_root)) {
    return false;
  }
  rule_proofs.push_back(std::move(owned));  // 未認証のsoft証拠も保持し、表示lookupでは認証済みだけを使う。
  return true;
}

std::shared_ptr<const OwnedPvRuleProof> CertifiedRepairState::FindRule(const Node& n,
                                                                       MateLen max_len,
                                                                       const MateResolution* projection,
                                                                       bool require_strict_zero) const {
  const OwnedPvRuleProof* best = nullptr;
  for (const auto& owned : rule_proofs) {
    if ((require_strict_zero && (!owned.strict || owned.actual_unused != 0)) ||
        !CanAdoptOwnedPvRuleProof(owned, max_len) || owned.root->actual_root->Context() != WitnessContext(n) ||
        owned.root->restoring_history || owned.root->kind == PvRuleProofKind::kRestoringLoops ||
        owned.sfen != n.Pos().sfen() || !owned.exact_history || !owned.exact_history->Matches(n) ||
        owned.history.size() != n.MovesFromStart().size() ||
        !std::equal(owned.history.begin(), owned.history.end(), n.MovesFromStart().begin()) ||
        !hand_is_equal_or_superior(n.OrHand(), owned.root->projection->update.hand) ||
        (projection && !SamePvRuleProjection(*projection, *owned.root->projection))) {
      continue;
    }
    if (!best || owned.root->rule_upper < best->root->rule_upper ||
        (owned.root->rule_upper == best->root->rule_upper &&
         ((owned.strict && !best->strict) ||
          (owned.strict == best->strict && owned.actual_unused < best->actual_unused)))) {
      best = &owned;
    }
  }
  // vectorのerase/reallocation後もR、表示と実履歴の所有を保つ。live補助メモリへ課金する。
  return best ? MakePvMemoryOwned<OwnedPvRuleProof>(
                    sizeof(OwnedPvRuleProof) + 96 + 512 + best->history.size() * sizeof(Move), *best)
              : nullptr;
}

}  // namespace komori::search
