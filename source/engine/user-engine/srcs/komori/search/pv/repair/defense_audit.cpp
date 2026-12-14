#include "komori/search/pv/repair/defense_audit.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>

#include "komori/search/pv/certificate/virtual_proof_ledger.hpp"
#include "komori/search/pv/resolve/resolve_mate_lookup.hpp"
#include "komori/search/pv/types/witness_helpers.hpp"

namespace komori::search {

// 一致した有限witnessの子を深い順に再読する。完成Hは再比較hintだけで、Repair印は付けない。
bool HasOtherLegalDefenseToSquare(const Node& node, Move chosen) {
  if (node.GetNodeType() != NodeType::kAndNode || chosen == MOVE_NONE) {
    return false;
  }
  for (const auto candidate : MoveList<LEGAL_ALL>{node.Pos()}) {
    if (candidate.move != chosen && to_sq(candidate.move) == to_sq(chosen)) {
      return true;
    }
  }
  return false;
}

bool CompleteSamePvSelectedDefenses(
    Node& n,
    const MateResolution& candidate,
    const MateResolution& previous,
    const std::function<std::optional<PvProofCertificate>(const Node&, MateLen)>& completed_lookup,
    const std::function<bool()>& should_stop) {
  if (!completed_lookup || !should_stop || should_stop() || !candidate.has_witness || !previous.has_witness ||
      !candidate.repair_scope || !previous.repair_scope ||
      candidate.repair_scope->root != previous.repair_scope->root ||
      candidate.update.len > candidate.repair_scope->max_len || previous.update.len > previous.repair_scope->max_len ||
      !SamePvProof(candidate.update, previous.update)) {
    return false;
  }
  auto next = candidate.witness;
  auto old = previous.witness;
  unsigned steps = 0;
  bool diverged = false;
  while (next && old && steps < 128 && !should_stop()) {
    // 文脈や証明値の不一致は同じ履歴での比較を保証できない。
    if (next->Context() != old->Context() || !SamePvProof(next->Update(), old->Update())) {
      return false;
    }
    if (next->GetMove() != old->GetMove()) {
      diverged = true;
      break;
    }
    ++steps;
    next = next->Next();
    old = old->Next();
  }
  if (steps == 0 || should_stop() || (!diverged && (next || old))) {
    return false;  // 終端不一致と128手上限は完成prefixと見なさない。
  }
  bool invalid_history = false;
  const auto walk = [&](auto&& self, const PvNodePtr<const PvWitnessNode>& witness, unsigned index) -> bool {
    if (!witness || index >= steps) {
      return false;
    }
    if (should_stop() || witness->Context() != WitnessContext(n) || !IsUsablePvMove(n, witness->GetMove()) ||
        n.RepetitionStartOrInferiorAfter(witness->GetMove())) {
      invalid_history = true;
      return false;
    }
    const bool defense = n.GetNodeType() == NodeType::kAndNode;
    // 分岐後の子を共有証拠として扱わない。一致部分の子だけ監査する。
    const bool child_in_common = !diverged || index + 1 < steps;
    const bool probe = child_in_common;
    if (should_stop()) {
      invalid_history = true;
      return false;
    }
    const auto scope = n.DoMoveScoped(witness->GetMove());
    if (self(self, witness->Next(), index + 1)) {
      return true;
    }
    if (invalid_history || !defense || !probe || !witness->Next() || should_stop()) {
      return false;
    }
    const auto limit = witness->Next()->Update().len;
    if (limit <= MateLen::Zero() || limit >= MateLen::MaxLen()) {
      return false;
    }
    const auto proof = completed_lookup(n, limit);
    return !should_stop() && proof && proof->resolution.update.len < limit &&
           HasCompletedPvProofRootContract(n, *proof, limit - 1, std::nullopt, PvWorkBudget::ReadCapacity());
  };
  return walk(walk, candidate.witness, 0);
}

// 再比較hintは探索の入口だけ。旧防御の完成H上界を確認中の長いTT表示で隠さない。
// 同じ実履歴の全Hから全updateを復元し、長さだけの合成やTT書戻しは行わない。
bool ApplyCompletedPvDefenseUpperBound(Node& parent,
                                       Move defense,
                                       LookupEntry& lookup,
                                       const PvProofCertificate& completed,
                                       MateLen chosen_len,
                                       const std::function<bool()>& consume) {
  if (!consume || !consume() || parent.GetNodeType() != NodeType::kAndNode || chosen_len <= MateLen::Zero() ||
      lookup.pn != 0 || lookup.len <= completed.resolution.update.len || !IsUsablePvMove(parent, defense) ||
      parent.RepetitionStartOrInferiorAfter(defense)) {
    return false;
  }
  const auto scope = parent.DoMoveScoped(defense);
  if (!HasCompletedPvProofRootContract(parent, completed, chosen_len - 1, std::nullopt, PvWorkBudget::ReadCapacity()) ||
      !consume()) {
    return false;
  }
  static_cast<NodeValue&>(lookup) = completed.resolution.update;
  lookup.resolved = true;
  return true;
}

// TTの既存鎖ではなく、実際に保存した返却witnessとの最初の分岐を監査する。
bool AuditCertifiedPvReselection(
    Node& n,
    MateResolution& candidate,
    const MateResolution& previous,
    const std::function<std::optional<PvProofCertificate>(const Node&, MateLen)>& completed_lookup,
    const std::function<bool(Node&, Move, MateLen, Move, const PvProofCertificate&)>& confirm_selection,
    const std::function<bool()>& should_stop) {
  if (!should_stop || should_stop() || !completed_lookup || !confirm_selection || !candidate.repair_scope ||
      !previous.repair_scope || candidate.repair_scope->root != previous.repair_scope->root ||
      candidate.update.len > candidate.repair_scope->max_len || previous.update.len > previous.repair_scope->max_len ||
      !SamePvProof(candidate.update, previous.update)) {
    return false;
  }
  bool audited = false;
  const auto walk = [&](auto&& self, const auto& next, const auto& old,
                        std::size_t steps) -> PvNodePtr<const PvWitnessNode> {
    if (!next || !old || steps >= 128 || should_stop() || next->Context() != WitnessContext(n) ||
        old->Context() != next->Context()) {
      return next;
    }
    if (next->GetMove() == old->GetMove()) {
      if (!IsUsablePvMove(n, next->GetMove()) || n.RepetitionStartOrInferiorAfter(next->GetMove())) {
        return next;
      }
      const auto scope = n.DoMoveScoped(next->GetMove());
      const auto child = self(self, next->Next(), old->Next(), steps + 1);
      if (child == next->Next()) {
        return next;
      }
      auto copied = MakePvMemoryOwned<PvWitnessNode>(sizeof(PvWitnessNode) + 96, *next);
      if (!copied) {
        return next;
      }
      if (!copied->SetNext(child)) {
        return next;
      }
      return copied;
    }
    if (n.GetNodeType() != NodeType::kAndNode || !next->Next() || !old->Next() ||
        !SamePvProof(next->Update(), old->Update()) || !IsUsablePvMove(n, old->GetMove()) ||
        n.RepetitionStartOrInferiorAfter(old->GetMove())) {
      return next;
    }
    std::optional<PvProofCertificate> shortened;
    {
      const auto scope = n.DoMoveScoped(old->GetMove());
      shortened = completed_lookup(n, old->Next()->Update().len);
      if (!shortened || should_stop() ||
          !HasCompletedPvProofRootContract(n, *shortened, old->Next()->Update().len, std::nullopt,
                                           PvWorkBudget::ReadCapacity())) {
        return next;
      }
    }
    if (shortened->resolution.update.len >= old->Next()->Update().len ||
        shortened->resolution.update.len >= next->Next()->Update().len || should_stop() ||
        !confirm_selection(n, next->GetMove(), next->Next()->Update().len, old->GetMove(), *shortened) ||
        should_stop()) {
      return next;
    }
    auto repaired = MakePvMemoryOwned<PvWitnessNode>(sizeof(PvWitnessNode) + 96, *next);
    if (!repaired) {
      return next;
    }
    if (!repaired->SetRepair(MakePvMemoryOwned<PvSelectionRepair>(
            sizeof(PvSelectionRepair) + 96, PvSelectionRepair{candidate.repair_scope, WitnessContext(n), old->Update(),
                                                              next->Update(), old->GetMove(), next->GetMove()}))) {
      return next;
    }
    if (!repaired->Repair()) {
      return next;
    }
    audited = true;
    return repaired;
  };
  const auto witness = walk(walk, candidate.witness, previous.witness, 0);
  if (!audited || should_stop() || PvMemoryBudget::LimitHit()) {
    return false;
  }
  candidate.witness = witness;
  return true;
}

bool HasShortenedPvSelectedDefense(
    Node& n,
    const MateResolution& retained,
    const std::function<std::optional<PvProofCertificate>(const Node&, MateLen)>& completed_lookup,
    const std::function<bool()>& consume,
    const std::function<bool(const Node&, MateLen)>& completed_rule_lookup,
    const std::function<bool(const Node&, MateLen)>& shortened_hint) {
  // 旧線は再比較hintだけ。選択・表示採用は既存の全監査に戻す。
  if (!consume || !completed_lookup) {
    return false;
  }
  bool stopped = false;
  const auto bounded = [&] {
    if (stopped) {
      return false;
    }
    stopped = !consume();
    return !stopped;
  };
  // OR親でも同contextの新Hが旧規則seedに隠れないよう、根の実長短縮をhintにする。
  if (retained.update.len > MateLen::Zero() && bounded()) {
    if (completed_rule_lookup && completed_rule_lookup(n, retained.update.len - 1) && bounded()) {
      return true;
    }
    if (shortened_hint && shortened_hint(n, retained.update.len - 1) && bounded()) {
      return true;
    }
    const auto shorter = completed_lookup(n, retained.update.len - 1);
    if (shorter &&
        HasCompletedPvProofRootContract(n, *shorter, retained.update.len - 1, std::nullopt,
                                        PvWorkBudget::ReadCapacity()) &&
        bounded()) {
      return true;
    }
  }
  const auto walk = [&](auto&& self, const PvNodePtr<const PvWitnessNode>& witness, unsigned steps) -> bool {
    if (!witness || steps >= 128 || !bounded() || witness->Context() != WitnessContext(n) ||
        !IsUsablePvMove(n, witness->GetMove()) || n.RepetitionStartOrInferiorAfter(witness->GetMove())) {
      return false;
    }
    const bool defense = n.GetNodeType() == NodeType::kAndNode;
    const auto scope = n.DoMoveScoped(witness->GetMove());
    if (defense && witness->Next() && witness->Next()->Context() == WitnessContext(n)) {
      const auto max_len = witness->Next()->Update().len - 1;
      if (max_len >= MateLen::Zero()) {
        // 実Hが旧PVより長くても、同実履歴の完成R短縮を再比較の入口にする。
        if (completed_rule_lookup && completed_rule_lookup(n, max_len) && bounded()) {
          return true;
        }
        if (shortened_hint && shortened_hint(n, max_len) && bounded()) {
          return true;
        }
        const auto shorter = completed_lookup(n, max_len);
        if (shorter &&
            HasCompletedPvProofRootContract(n, *shorter, max_len, std::nullopt, PvWorkBudget::ReadCapacity()) &&
            bounded()) {
          return true;
        }
      }
    }
    return self(self, witness->Next(), steps + 1);
  };
  return walk(walk, retained.witness, 0);
}

}  // namespace komori::search
