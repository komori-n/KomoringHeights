#include <algorithm>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "komori/search/construct/certified/certified_stage.hpp"
#include "komori/search/construct/port/pv_construction_session.hpp"
#include "komori/search/construct/port/pv_diagnostics.hpp"
#include "komori/search/pv/budget/memory_budget.hpp"
#include "komori/search/pv/budget/work_budget.hpp"
#include "komori/search/pv/certificate/completed_owner.hpp"
#include "komori/search/pv/certificate/interposition_certificate.hpp"
#include "komori/search/pv/certificate/virtual_proof_ledger.hpp"
#include "komori/search/pv/certificate/witness_traversal.hpp"
#include "komori/search/pv/repair/defense_audit.hpp"
#include "komori/search/pv/resolve/guided_or_schedule.hpp"
#include "komori/search/pv/resolve/resolve_mate_candidates.hpp"
#include "komori/search/pv/resolve/resolve_mate_lookup.hpp"
#include "komori/shogi/mate_len.hpp"
#include "komori/shogi/move_picker.hpp"
#include "komori/shogi/moves.hpp"

namespace komori::search {

// p99 しきい値導入時点で超過している既存関数 (nest=6)。分割は行わない。
// NOLINTNEXTLINE(readability-function-size)
std::optional<PvProofCertificate> CertifiedStage::LookupCompletedPvDefense(const Node& current,
                                                                           MateLen limit,
                                                                           PvConstructionSession& session,
                                                                           bool allow_unhinted) {
  const auto has_budget_room = [&](std::uint64_t spent, std::uint64_t added, std::uint64_t node_limit) {
    return !core_.ShouldStop() && !PvMemoryBudget::LimitHit() && !session.TtWitnessReadsExhausted() &&
           session.certified_repair_calls < session.certified_repair_call_limit &&
           PvWorkBudget::HasNodeRoom(spent, added, node_limit) &&
           core_.RemainingPvWork() > session.certified_repair_witness_reserve;
  };
  if (allow_unhinted &&
      (!session.root_work_owner || !PvWorkBudget::Active() ||
       !has_budget_room(session.finalization_audit_read_nodes, 0, PvWorkBudget::Get(PvLimit::kFinalizationNodes)))) {
    return std::nullopt;
  }
  for (const auto& proof : core_.PvTt().CertifiedRepair().proofs) {
    if (proof.root->Context() == WitnessContext(current) && proof.resolution.update.len < limit) {
      return proof;
    }
  }
  // TT短縮値は取得hintだけ。旧防御の同じ実履歴を全AND readerで完成してから監査へ渡す。
  if (limit <= MateLen::Zero() || limit >= MateLen::MaxLen()) {
    return std::nullopt;
  }
  const auto hint = allow_unhinted ? std::optional<LookupEntry>{} : core_.PvTt().LookupBestEntry(current, false);
  if (!allow_unhinted &&
      (!hint || hint->pn != 0 || hint->repetition_start != kMaxDepthFromRoot || hint->len >= limit)) {
    return std::nullopt;
  }
  Node& mutable_current = const_cast<Node&>(current);  // NOLINT(cppcoreguidelines-pro-type-const-cast)
  const auto started_time = core_.Monitor().ElapsedMs();
  const auto started_nodes = core_.Monitor().NodeCount();
  const bool finalization = session.root_work_owner && PvWorkBudget::Active();
  auto& read_nodes = finalization ? session.finalization_audit_read_nodes : session.certified_repair_nodes;
  const auto read_limit =
      finalization ? PvWorkBudget::Get(PvLimit::kFinalizationNodes) : session.certified_repair_node_limit;
  std::uint64_t separated_cold_nodes = 0;
  std::optional<std::uint64_t> cold_started;
  const auto audit_nodes = [&] {
    const auto now = core_.Monitor().NodeCount();
    const auto elapsed = now - started_nodes;
    const auto cold = PvWorkBudget::End(separated_cold_nodes, cold_started ? now - *cold_started : 0);
    return elapsed - std::min(elapsed, cold);
  };
  const auto consume = [&] {
    if (!has_budget_room(read_nodes, audit_nodes(), read_limit)) {
      return false;
    }
    ++session.certified_repair_calls;
    if (finalization) {
      ++session.finalization_audit_read_calls;
    }
    ++session.stats.tt_witness_read_calls;
    return true;
  };
  const auto account = Defer([&] {
    session.certified_repair_ms += core_.Monitor().ElapsedMs() - started_time;
    read_nodes = PvWorkBudget::End(read_nodes, audit_nodes());
  });
  const auto guide = [&](const Node& node) -> std::optional<Move> {
    const auto value = core_.Tt().Retrieve<LookupMode::kExactLen>(node).result;
    return value.Pn() == 0 ? std::optional{value.GetProvenData().pv_move} : std::nullopt;
  };
  const auto capacity = PvWorkBudget::ProofCapacity(current.GetDepth(), session.certified_repair_proof_bytes,
                                                    session.certified_repair_certificate_limit);
  PvProofCertificateReadStatus status;
  PvProofCertificateReadDiagnostics diagnostics;
  diagnostics.collect_duplicate_context_reads = false;
  // 同じroot walkの8回枠を引き継ぐ。失敗・停止しても各応手で補充しない。
  if (allow_unhinted) {
    diagnostics.alternative_attempts = session.repair.finalization_audit_alternative_attempts;
  }
  const auto account_alternatives = Defer([&] {
    if (allow_unhinted) {
      session.repair.finalization_audit_alternative_attempts = diagnostics.alternative_attempts;
    }
  });
  diagnostics.certified_reuse = [this](const Node& node, MateLen remaining) {
    return core_.PvTt().CertifiedRepair().FindActualRoot(WitnessContext(node), remaining);
  };
  std::uint64_t fresh_nodes = 0;
  PvWorkBudget::FreshHScope reservation{capacity, fresh_nodes};
  diagnostics.fresh_node_limit = capacity;
  auto proof = (allow_unhinted ? ReadCurrentTtPvProofCertificate(mutable_current, core_.Tt(), limit - 1, consume,
                                                                 status, diagnostics, capacity)
                               : ReadShortenedPvDefenseProof(mutable_current, limit, hint, guide, consume, &status,
                                                             &diagnostics, capacity));
  if (!proof && finalization && !allow_unhinted && CanRetryShortenedDefense(status, diagnostics) && consume()) {
    constexpr std::uint64_t kPrivateBytes = 176ULL * 1024 * 1024;
    const auto memory = PvMemoryBudget::Current();
    const auto attempt_key = std::make_pair(WitnessContext(current), MOVE_NONE);
    const auto cold_limit = PvWorkBudget::EqualDefenseAttemptLimit(PvWorkBudget::Get(PvLimit::kEqualDefenseNodes),
                                                                   session.repair.spent_equal_defense_nodes);
    if (memory && cold_limit && session.repair.equal_defense_attempts.size() < 8 &&
        std::find(session.repair.equal_defense_attempts.begin(), session.repair.equal_defense_attempts.end(),
                  attempt_key) == session.repair.equal_defense_attempts.end() &&
        memory->CanReserve(kPrivateBytes)) {
      PvMemoryBudgetScope private_memory{memory, kPrivateBytes};
      if (private_memory.Ready()) {
        session.repair.equal_defense_attempts.push_back(attempt_key);
        cold_started = core_.Monitor().NodeCount();
        const auto account_cold = Defer([&] {
          const auto spent = core_.Monitor().NodeCount() - *cold_started;
          separated_cold_nodes = PvWorkBudget::End(separated_cold_nodes, spent);
          session.repair.spent_equal_defense_nodes = PvWorkBudget::End(session.repair.spent_equal_defense_nodes, spent);
          cold_started.reset();
        });
        const auto cold_consume = [&] { return core_.Monitor().NodeCount() - *cold_started < cold_limit && consume(); };
        const PvHistoryQuery original_history{current};
        PvPrivateHistory history;
        if (history.Initialize(current, core_.Monitor().ThreadCounter(core_.ThreadId()), cold_consume)) {
          const auto spent = core_.Monitor().NodeCount() - *cold_started;
          const auto remaining = cold_limit - std::min(cold_limit, spent);
          const auto used_bytes =
              PvWorkBudget::End(session.certified_repair_proof_bytes, fresh_nodes * PvWorkBudget::kBytesPerActualNode);
          const auto private_capacity =
              PvWorkBudget::ProofCapacity(current.GetDepth(), used_bytes, session.certified_repair_certificate_limit);
          CertifiedRepairProbeContext direct_request;
          direct_request.max_len = limit - 1;
          direct_request.hash_mb = 128;
          direct_request.node_limit = remaining;
          direct_request.unseeded_node_limit = remaining;
          direct_request.certificate_node_limit = private_capacity;
          direct_request.actual_cap_override = limit - 1;
          direct_request.unbounded_search = true;
          auto candidate = ProbeCertifiedRepair(history.Get(), direct_request, cold_consume);
          if (!candidate.context_restored || !original_history.Matches(current)) {
            core_.StopForPvHistoryFailure();
          } else if (candidate.certificate && !candidate.certificate_stop_hit && !core_.ShouldStop() &&
                     std::string_view{candidate.certificate_reason} == "certified" &&
                     HasCompletedPvProofRootContract(current, *candidate.certificate, limit - 1, std::nullopt,
                                                     capacity)) {
            proof = std::move(candidate.certificate);
            status.reason = "certified";
          }
        }
      }
    }
  }
  session.certified_repair_proof_bytes += fresh_nodes * PvWorkBudget::kBytesPerActualNode;
  const bool retained = core_.PvTt().CertifiedRepair().CommitCompletedH(current, proof, status, limit - 1, capacity);
  if (!retained || !consume()) {
    return std::nullopt;
  }
  return proof;
}

bool CertifiedStage::ConfirmCertifiedDefenseSelection(Node& current,
                                                      Move chosen,
                                                      MateLen length,
                                                      Move previous_move,
                                                      const PvProofCertificate& completed_previous,
                                                      PvConstructionSession& session) {
  // 表示再構築と同じ完成H短縮の再比較を監査にも適用する。旧R seedで短縮Hを隠さない。
  // 同じstageのread枠・停止を消費し、終了時に元hookを戻す。表示採用条件は緩めない。
  auto old_seed_consume = std::move(core_.PvTt().CertifiedSeedRecompareConsume());
  core_.PvTt().CertifiedSeedRecompareConsume() = [&] {
    if (core_.ShouldStop() || session.TtWitnessReadsExhausted()) {
      session.stops.SetIf(PvStopReason::kTtWitnessReads, session.TtWitnessReadsExhausted());
      return false;
    }
    ++session.stats.tt_witness_read_calls;
    return true;
  };
  const auto restore_seed_consume =
      Defer([&] { core_.PvTt().CertifiedSeedRecompareConsume() = std::move(old_seed_consume); });
  std::vector<ResolveCandidate> defenses = ResolveCandidates(current, session.scratch);
  core_.PvTt().LookupResolveCandidatesFromTt(current, defenses, session);
  // reader完成Hを明示handoffして、この監査の旧応手だけへ上界を保つ。
  // 新しいTT候補の探索入口・通常の再構築・選択規則は従来どおり続ける。
  const auto previous_defense =
      std::find_if(defenses.begin(), defenses.end(), [&](const auto& item) { return item.move == previous_move; });
  if (previous_defense != defenses.end()) {
    ApplyCompletedPvDefenseUpperBound(current, previous_move, previous_defense->lookup, completed_previous, length,
                                      core_.PvTt().CertifiedSeedRecompareConsume());
  }
  interposition_.ClassifyAndResponses(current, defenses, session);
  const auto selected =
      std::find_if(defenses.begin(), defenses.end(), [](const auto& item) { return item.lookup.pn == 0; });
  return selected != defenses.end() && selected->move == chosen && selected->lookup.len == length &&
         !session.ResolveLimitHit();
}

bool CertifiedStage::AuditCertifiedReselection(Node& n,
                                               MateResolution& candidate,
                                               const MateResolution& previous,
                                               PvConstructionSession& session) {
  MateLen certified_len{MateLen::Zero()};
  const auto completed = [&](const Node& current, MateLen limit) {
    auto proof = LookupCompletedPvDefense(current, limit, session, false);
    if (proof) {
      certified_len = proof->resolution.update.len;
    }
    return proof;
  };
  const auto confirm = [&](Node& current, Move chosen, MateLen length, Move previous_move,
                           const PvProofCertificate& completed_previous) {
    return ConfirmCertifiedDefenseSelection(current, chosen, length, previous_move, completed_previous, session);
  };
  const bool audited =
      AuditCertifiedPvReselection(n, candidate, previous, completed, confirm, [this] { return core_.ShouldStop(); });
  return audited;
}

// p99 しきい値導入時点で超過している既存関数 (複雑度=176, lines=308, statements=254)。分割は行わない。
// NOLINTNEXTLINE(readability-function-cognitive-complexity,readability-function-size)
std::optional<MateResolution> CertifiedStage::RepairSelectedOrCandidates(Node& n, PvConstructionSession& session) {
  const auto selected = session.certified_frontier.selected;
  if (!PvWorkBudget::NormalEnabled() || !session.quality_config.requested || !core_.IsMainThread() ||
      core_.ThreadId() != 0 || !session.witness_reconstruct_ready || !selected ||
      session.repair.guided_or_scanned == selected || core_.ShouldStop()) {
    return std::nullopt;
  }
  session.repair.guided_or_scanned = selected;
  const auto root_depth = n.GetDepth();
  const auto started_ms = core_.Monitor().ElapsedMs();
  const auto started_nodes = core_.Monitor().NodeCount();
  const auto started_calls = session.certified_repair_calls;
  const auto remaining_nodes = session.certified_repair_node_limit -
                               std::min(session.certified_repair_nodes, session.certified_repair_node_limit);
  const auto remaining_calls =
      session.certified_repair_call_limit - std::min(started_calls, session.certified_repair_call_limit);
  const auto started_proof_bytes = session.certified_repair_proof_bytes;
  const auto acquisition = PvWorkBudget::Share::FromRemaining(
      remaining_nodes, remaining_calls,
      PvWorkBudget::ProofBytes() - std::min(started_proof_bytes, PvWorkBudget::ProofBytes()));
  // 先行取得は小さいwork/累積H枠へ限定。完成後の親伝播だけ総残枠を使う。
  bool acquiring = true, succeeded = false;
  std::uint64_t attempted = 0, composed = 0;
  const auto consume = [&] {
    const auto nodes = core_.Monitor().NodeCount() - started_nodes;
    const auto calls = session.certified_repair_calls - started_calls;
    if (core_.ShouldStop() || PvMemoryBudget::LimitHit() ||
        core_.RemainingPvWork() <= session.certified_repair_witness_reserve || nodes >= remaining_nodes ||
        calls >= remaining_calls ||
        (acquiring && !acquisition.HasRoom(nodes, calls, session.certified_repair_proof_bytes - started_proof_bytes))) {
      return false;
    }
    ++session.certified_repair_calls;
    return true;
  };
  const auto finish = Defer([&] {
    while (n.GetDepth() > root_depth) {
      n.UndoMove();
    }
    session.certified_repair_ms += core_.Monitor().ElapsedMs() - started_ms;
    session.certified_repair_nodes += core_.Monitor().NodeCount() - started_nodes;
  });
  std::vector<const PvWitnessNode*> owners;
  std::vector<PvGuidedOrCandidate> candidates;
  std::map<std::string, std::uint64_t> qualification;
  const auto restore_root = [&] {
    while (n.GetDepth() > root_depth) {
      n.UndoMove();
    }
  };
  for (auto owner = selected; owner && consume(); owner = owner->Next()) {
    if (owner->Context() != WitnessContext(n)) {
      return std::nullopt;
    }
    const auto offset = owners.size();
    owners.push_back(owner.get());
    if (n.GetNodeType() == NodeType::kOrNode && owner->Update().len > MateLen{1}) {
      const MovePicker attacks{n};
      for (const auto item : attacks) {
        if (item.move == owner->GetMove()) {
          ++qualification["selected"];
          continue;
        }
        const auto observed_lookup = [&](const Node& child) -> std::optional<MateLen> {
          const auto value = core_.Tt().Retrieve<LookupMode::kExactLen>(child).result;
          return value.Pn() == 0 ? std::optional{value.GetProvenData().len} : std::nullopt;
        };
        PvOrGuideStatus status;
        const auto hint = PeekPvOrGuide(n, item.move, observed_lookup, consume, &status, owner->Update().len);
        const bool eligible = CanAcquirePvOrGuide(status);
        const bool hinted_improvement = hint && *hint < owner->Update().len;
        const char* reason = eligible ? (hinted_improvement ? "accepted_short_hint"
                                         : hint             ? "accepted_coarse_upper"
                                                            : "accepted_unknown")
                                      : status.reason;
        ++qualification[reason];
        if (eligible) {
          PushBoundedPvGuidedOrCandidate(
              candidates,
              {owner.get(), offset, item.move, hint.value_or(owner->Update().len), hinted_improvement, status.bridge},
              kMaxDepthFromRoot);
        }
      }
    }
    if (!owner->Next() || !IsUsablePvMove(n, owner->GetMove())) {
      break;
    }
    n.DoMove(owner->GetMove());
  }
  restore_root();

  const auto read = [&](const PvWitnessNode& owner, MateLen max_len, std::optional<Move> forced,
                        const auto& read_consume, bool parent,
                        const std::optional<PvOrGuideBridge>& bridge = std::nullopt, bool reconnect_short = false) {
    const auto cap = CalcShortenSearchLen(owner.Update().len);
    const auto read_depth = std::min<Depth>(kMaxDepthFromRoot - n.GetDepth(), cap.Len() + 3);
    const auto bytes_per_node = PvWorkBudget::kBytesPerActualNode;
    auto capacity = PvWorkBudget::ProofCapacity(n.GetDepth(), session.certified_repair_proof_bytes,
                                                session.certified_repair_certificate_limit, read_depth);
    if (!parent) {
      capacity = std::min(capacity, acquisition.ProofCapacity(
                                        session.certified_repair_proof_bytes - started_proof_bytes, bytes_per_node));
    }
    const auto nodes = core_.Monitor().NodeCount() - started_nodes;
    CertifiedRepairProbe probe;
    bool h_completed = false;  // 内部producerが完成Hを返した。R失敗でもHは保持する。
    const bool fresh_alternative =
        parent && forced && n.GetNodeType() == NodeType::kOrNode && *forced != owner.GetMove();
    if (parent && !fresh_alternative) {
      CertifiedRepairProbeContext guide_request;
      guide_request.max_len = max_len;
      guide_request.hash_mb = session.repair.certified_repair_hash_mb;
      guide_request.node_limit = remaining_nodes - std::min(nodes, remaining_nodes);
      guide_request.unseeded_node_limit = guide_request.node_limit;
      guide_request.certificate_node_limit = capacity;
      guide_request.guide_table = &core_.Tt();
      guide_request.guide_actual_cap = cap;
      guide_request.forced_root_move = forced;
      probe = ProbeCertifiedRepair(n, guide_request, read_consume);
    } else {
      // 初回と親の追加比較はraw graph reuseやfiner/coldへ進まず、内部fresh H/R producerだけを使う。
      const auto before = WitnessContext(n);
      const auto validation_started = core_.Monitor().NodeCount();
      const auto guide = [&](const Node& node) -> std::optional<Move> {
        if (WitnessContext(node) == before) {
          return forced;
        }
        if (const auto move = LookupPvOrBridgeGuide(node, bridge)) {
          return move;
        }
        // readerは同じNodeをscoped moveで辿る。短い候補をguideに使い、未知ORだけ有限TT照会で接続する。
        if (&node != &n) {
          return std::nullopt;
        }
        const auto value = core_.Tt().Retrieve<LookupMode::kExactLen>(node).result;
        const auto known = value.Pn() == 0 ? std::optional{value.GetProvenData().pv_move} : std::nullopt;
        if (!reconnect_short) {
          return known;  // coarse/unknownは元の安い読取を維持し、後続の従来H取得を飢餓にしない。
        }
        return LookupPvOrAcquisitionGuide(
            n, known,
            [&](const Node& child) -> std::optional<MateLen> {
              const auto bound = core_.Tt().Retrieve<LookupMode::kExactLen>(child).result;
              return bound.Pn() == 0 ? std::optional{bound.GetProvenData().len} : std::nullopt;
            },
            read_consume, &candidates);
      };
      PvCompletedOwnerStatus status;
      const auto receipt = ReadCompletedOwnerProof(n, core_.PvTt().CertifiedRepair().receipt_session, cap, guide,
                                                   read_consume, status, capacity, read_depth);
      probe.certificate_fresh_nodes = status.fresh_h_nodes;
      if (status.completed_h) {
        probe.certificate = status.completed_h;
        h_completed = true;
      }
      if (receipt) {
        probe.certificate = receipt->Actual();
        probe.rule_certificate = receipt->Rule();
        probe.completed_owner = receipt;
        core_.PvTt().CertifiedRepair().RetainCompletedOwner(n, receipt, read_consume);
      }
      probe.context_restored = before == WitnessContext(n);
      probe.certificate_reason = receipt ? "certified" : status.reason;
      probe.validation_nodes = core_.Monitor().NodeCount() - validation_started;
    }
    session.certified_repair_proof_bytes += probe.certificate_fresh_nodes * bytes_per_node;
    PvProofCertificateReadStatus status;
    status.reason = probe.certificate_reason;
    status.stop_hit = probe.certificate_stop_hit;
    const bool commit_ok = probe.context_restored && probe.certificate &&
                           HasCompletedPvProofRootContract(n, *probe.certificate, cap, forced,
                                                           session.certified_repair_certificate_limit) &&
                           std::string_view{status.reason} == "certified" && !status.stop_hit &&
                           HasCompletedPvProofRootContract(n, *probe.certificate, cap, std::nullopt,
                                                           session.certified_repair_certificate_limit);
    // Hの保持入口はここだけ。
    const bool h_retained =
        probe.certificate && (h_completed || commit_ok) && core_.PvTt().CertifiedRepair().Retain(*probe.certificate);
    const bool r_retained = commit_ok && h_retained && probe.rule_certificate && probe.rule_certificate->projection &&
                            probe.rule_certificate->actual_root == probe.certificate->root && read_consume() &&
                            core_.PvTt().CertifiedRepair().RetainRule(n, probe.rule_certificate, read_consume);
    const auto owned = r_retained ? core_.PvTt().CertifiedRepair().FindRule(n, max_len) : nullptr;
    const bool accepted =
        owned && owned->root == probe.rule_certificate && CanAdoptOwnedPvRuleProof(*owned, max_len) && read_consume();
    return accepted && probe.completed_owner ? std::optional{owned->root->rule_upper} : std::nullopt;
  };
  std::optional<MateResolution> completed;
  std::optional<std::size_t> earliest_short;
  for (const auto& candidate : candidates) {
    if (!consume()) {
      return std::nullopt;
    }
    if (candidate.hinted_improvement && (!earliest_short || candidate.offset < *earliest_short)) {
      earliest_short = candidate.offset;
    }
  }
  RunPvGuidedOrCandidates(
      candidates, [&] { return !consume(); },
      [&](const auto& candidate, std::size_t pending) {
        restore_root();
        for (std::size_t i = 0; i < candidate.offset; ++i) {
          if (!consume() || !IsUsablePvMove(n, owners[i]->GetMove())) {
            return false;
          }
          n.DoMove(owners[i]->GetMove());
        }
        if (candidate.owner->Context() != WitnessContext(n)) {
          return false;
        }
        const auto spent_nodes = core_.Monitor().NodeCount() - started_nodes;
        const auto spent_calls = session.certified_repair_calls - started_calls;
        const auto work = PvWorkBudget::Share::Split(acquisition.nodes - std::min(acquisition.nodes, spent_nodes),
                                                     acquisition.calls - std::min(acquisition.calls, spent_calls),
                                                     candidate.hinted_improvement ? 1 : pending);
        const auto probe_nodes = core_.Monitor().NodeCount();
        const auto probe_calls = session.certified_repair_calls;
        const auto candidate_consume = [&] {
          return work.HasRoom(core_.Monitor().NodeCount() - probe_nodes,
                              session.certified_repair_calls - probe_calls) &&
                 consume();
        };
        ++attempted;
        const auto acquired = read(*candidate.owner, candidate.owner->Update().len - 1, candidate.move,
                                   candidate_consume, false, candidate.bridge, candidate.hinted_improvement);
        if (!acquired) {
          return false;
        }
        const auto child =
            core_.PvTt().CertifiedRepair().FindCompletedOwner(n, CalcShortenSearchLen(candidate.owner->Update().len));
        if (!child) {
          return false;
        }
        auto improvement = candidate.owner->Update().len - acquired->Len();
        acquiring = false;
        auto parent_offset = candidate.offset;
        if (candidate.hinted_improvement && earliest_short && *earliest_short < candidate.offset) {
          // 独立した追加比較は、旧親索引を積む前に完成させる。128索引の所有/退避契約は変えない。
          for (std::size_t i = candidate.offset; i > *earliest_short; --i) {
            if (!consume()) {
              return true;
            }
            n.UndoMove();
          }
          const auto& owner = *owners[*earliest_short];
          if (owner.Context() != WitnessContext(n) || n.GetNodeType() != NodeType::kOrNode) {
            return true;
          }
          const auto forced = LookupPvOrAcquisitionGuide(
              n, owner.GetMove(), [](const Node&) -> std::optional<MateLen> { return std::nullopt; }, consume,
              &candidates);
          if (!forced || *forced == owner.GetMove()) {
            return true;
          }
          const auto ancestor =
              read(owner, owner.Update().len - improvement.Len(), forced, consume, true, std::nullopt, true);
          if (!ancestor) {
            return true;
          }
          improvement = std::max(improvement, owner.Update().len - ancestor->Len());
          parent_offset = *earliest_short;
        }
        for (std::size_t i = parent_offset; i > 0; --i) {
          n.UndoMove();
          const auto& owner = *owners[i - 1];
          if (owner.Context() != WitnessContext(n)) {
            return true;  // 完成した局所証明は保持するが、別履歴の祖先比較へは進まない。
          }
          const auto forced = n.GetNodeType() == NodeType::kOrNode ? std::optional{owner.GetMove()} : std::nullopt;
          const auto parent = read(owner, owner.Update().len - improvement.Len(), forced, consume, true);
          if (!parent) {
            return true;  // 未完成の祖先を採用せず、保持済み局所証明を通常最終化へ渡す。
          }
          improvement = std::max(improvement, owner.Update().len - parent->Len());
          ++composed;
        }
        const auto owned = core_.PvTt().CertifiedRepair().FindRule(n, selected->Update().len - improvement.Len());
        if (owned && CanAdoptOwnedPvRuleProof(*owned, selected->Update().len - improvement.Len())) {
          completed = *owned->root->projection;
          session.finalization_ready = session.certified_frontier_stage_completed = succeeded = true;
        }
        return true;
      });
  return completed;
}

bool CertifiedStage::RepairDeferredOrProposals(Node& n, PvConstructionSession& session) {
  if (!session.certified_frontier.selected || session.certified_frontier.or_proposals.empty()) {
    return false;
  }
  // 長いselectedを再帰frameに保持せず、子から親へ従来順で修復する。
  const auto should_stop = [&] {
    return core_.ShouldStop() || core_.RemainingPvWork() <= session.certified_repair_witness_reserve;
  };
  // 実長のsnapshotを走査全体で再利用し、固定長4000手のlocalをstackに置かない。
  std::vector<Move> history;
  std::optional<MateLen> improvement;
  const auto remaining_work = [&](std::size_t pending) {
    return PvWorkBudget::Share::Split(session.certified_repair_node_limit -
                                          std::min(session.certified_repair_nodes, session.certified_repair_node_limit),
                                      session.certified_repair_call_limit -
                                          std::min(session.certified_repair_calls, session.certified_repair_call_limit),
                                      pending);
  };
  const auto repair = [&](const PvWitnessNode* expected) -> bool {
    if (improvement) {
      return !PropagateCertifiedImprovement(n, session, expected, remaining_work(1), *improvement);
    }
    if (n.GetNodeType() == NodeType::kOrNode) {
      // repair中の着手に影響されないsnapshotだけを一つ保持する。
      const auto& moves = n.MovesFromStart();
      history.assign(moves.begin(), moves.end());
      for (const auto& proposal : session.certified_frontier.or_proposals) {
        if (!session.certified_frontier.MatchesOrProposal(proposal, expected, Span<const Move>{history}) ||
            !IsUsablePvMove(n, proposal.move)) {
          continue;
        }
        if (core_.Reporter()) {
          core_.DiagStream() << "pv deferred or proposal depth=" << n.GetDepth() << " target=" << proposal.max_len
                             << " move=" << proposal.move << " owner_len=" << expected->Update().len;
        }
        const auto old_work = session.repair.certified_proposal_work;
        session.repair.certified_proposal_work = remaining_work(session.certified_frontier.or_proposals.size());
        const auto restore_work = Defer([&] { session.repair.certified_proposal_work = old_work; });
        if (const auto admitted =
                TryCertifiedAndRepair(n, proposal.max_len, session, expected, proposal.move).admitted_rule) {
          improvement = expected->Update().len - admitted->len.Len();
          return false;
        }
      }
    }
    return false;
  };
  return VisitSelectedPvWitnessChildFirst(n, session.certified_frontier.selected.get(), should_stop, repair) ||
         improvement.has_value();
}

bool CertifiedStage::RepairSelectedDeepOrNodes(Node& n, PvConstructionSession& session) {
  const auto& selected = session.certified_frontier.selected;
  if (!selected) {
    return false;
  }
  // 浅い節点の修復は1件で総枠を使い切ることがある。その前に、採用witnessの後半にあるOR節点を
  // 子から親へ修復する。この段は残り総枠の1/4までとし、浅い節点の分を残す。
  // 前半の節点は1件の取得が重く、通常の比較依存の修復と重なるので対象にしない。
  const auto root_len = selected->Update().len.Len();
  const auto is_deep = [&](const PvWitnessNode& item) {
    return item.Context().type == NodeType::kOrNode && item.Update().len > MateLen{1} &&
           2 * item.Update().len.Len() <= root_len;
  };
  const auto remaining_nodes = session.certified_repair_node_limit -
                               std::min(session.certified_repair_nodes, session.certified_repair_node_limit);
  const auto remaining_calls = session.certified_repair_call_limit -
                               std::min(session.certified_repair_calls, session.certified_repair_call_limit);
  const PvWorkBudget::Share stage{remaining_nodes / 4, remaining_calls / 4};
  const auto started_nodes = session.certified_repair_nodes;
  const auto started_calls = session.certified_repair_calls;
  std::size_t pending = 0;
  for (const PvWitnessNode* item = selected.get(); item; item = item->Next().get()) {
    pending += is_deep(*item) ? 1 : 0;
  }
  if (pending == 0) {
    return false;
  }
  const auto should_stop = [&] {
    return core_.ShouldStop() || core_.RemainingPvWork() <= session.certified_repair_witness_reserve;
  };
  std::optional<MateLen> improvement;
  const auto stage_work = [&](std::size_t share) {
    const auto spent_nodes = session.certified_repair_nodes - started_nodes;
    const auto spent_calls = session.certified_repair_calls - started_calls;
    return PvWorkBudget::Share::Split(stage.nodes - std::min(stage.nodes, spent_nodes),
                                      stage.calls - std::min(stage.calls, spent_calls), share);
  };
  const auto repair = [&](const PvWitnessNode* expected) -> bool {
    if (improvement) {
      return !PropagateCertifiedImprovement(n, session, expected, stage_work(1), *improvement);
    }
    if (n.GetNodeType() != NodeType::kOrNode || !is_deep(*expected)) {
      return false;
    }
    const auto work = stage_work(pending);
    --pending;
    if (work.nodes == 0 || work.calls == 0) {
      return false;
    }
    const auto old_work = session.repair.certified_proposal_work;
    session.repair.certified_proposal_work = work;
    session.repair.certified_deep_or_stage = true;
    const auto restore_work = Defer([&] {
      session.repair.certified_proposal_work = old_work;
      session.repair.certified_deep_or_stage = false;
    });
    if (const auto admitted = TryCertifiedAndRepair(n, expected->Update().len - 1, session, expected).admitted_rule) {
      improvement = expected->Update().len - admitted->len.Len();
    }
    return false;
  };
  return VisitSelectedPvWitnessChildFirst(n, selected.get(), should_stop, repair) || improvement.has_value();
}

bool CertifiedStage::PropagateCertifiedImprovement(Node& n,
                                                   PvConstructionSession& session,
                                                   const PvWitnessNode* expected,
                                                   const PvWorkBudget::Share& work,
                                                   MateLen& improvement) {
  // 子で採ったRだけでは親の比較が変わらない。親を同じ短縮量の目標で取り直し、受けか攻めを選び直させる。
  if (expected->Update().len.Len() <= improvement.Len() + 1 || work.nodes == 0 || work.calls == 0) {
    return false;
  }
  const auto max_len = expected->Update().len - improvement.Len();
  if (core_.Reporter()) {
    core_.DiagStream() << "pv certified propagate depth=" << n.GetDepth() << " target=" << max_len
                       << " owner_len=" << expected->Update().len << " quota_nodes=" << work.nodes
                       << " quota_calls=" << work.calls;
  }
  const auto old_work = session.repair.certified_proposal_work;
  const auto old_stage = session.repair.certified_deep_or_stage;
  session.repair.certified_proposal_work = work;
  session.repair.certified_deep_or_stage = true;
  const auto restore_work = Defer([&] {
    session.repair.certified_proposal_work = old_work;
    session.repair.certified_deep_or_stage = old_stage;
  });
  auto outcome = TryCertifiedAndRepair(n, max_len, session, expected);
  // ANDで目標を超える受けが残れば、その受けの子を目標で取り直してからANDを再取得する。
  // 選択witness外の子なので、frontierの照合をこの子だけ外す。
  // 受けの選び直しごとに子とANDを再取得するので、回数を小さく抑える。
  for (std::uint32_t retry = 0;
       !outcome.admitted_rule && n.GetNodeType() == NodeType::kAndNode && retry < kPvSmallRetryLimit; ++retry) {
    const auto rule = outcome.retained_rule;
    if (!rule || !rule->projection) {
      break;
    }
    const auto& projection = *rule->projection;
    if (!projection.witness || !projection.witness->Next() || !IsUsablePvMove(n, projection.witness->GetMove())) {
      break;
    }
    const auto defense = projection.witness->GetMove();
    const auto child = projection.witness->Next();
    bool child_admitted = false;
    {
      const auto scope = n.DoMoveScoped(defense);
      if (child->Context() != WitnessContext(n) || child->Update().len.Len() + 1 <= max_len.Len()) {
        break;
      }
      session.repair.certified_propagation_child = child.get();
      const auto restore_child = Defer([&] { session.repair.certified_propagation_child = nullptr; });
      const auto child_rule = TryCertifiedAndRepair(n, max_len - 1, session, child.get()).admitted_rule;
      child_admitted = child_rule && child_rule->len.Len() + 1 <= max_len.Len();
    }
    if (!child_admitted) {
      break;
    }
    core_.PvTt().CertifiedRepair().ForgetAttempt(WitnessContext(n), max_len);
    outcome = TryCertifiedAndRepair(n, max_len, session, expected);
  }
  if (!outcome.admitted_rule) {
    return false;
  }
  improvement = expected->Update().len - outcome.admitted_rule->len.Len();
  return true;
}

std::optional<MateShortening> CertifiedStage::CertifiedBoundForParent(const Node& n,
                                                                      const CertifiedRepairOutcome& outcome,
                                                                      MateLen max_len,
                                                                      std::uint64_t logical_node_limit,
                                                                      std::optional<Move> forced) {
  if (core_.ShouldStop()) {
    return std::nullopt;
  }
  if (outcome.admitted_rule) {
    return MateShortening{*outcome.admitted_rule, MateShorteningKind::kAdmittedRule};
  }
  if (!outcome.completed_actual ||
      !HasCompletedPvProofRootContract(n, *outcome.completed_actual, max_len, forced, logical_node_limit)) {
    return std::nullopt;
  }
  LookupEntry actual;
  static_cast<NodeValue&>(actual) = outcome.completed_actual->resolution.update;
  actual.resolved = true;
  return MateShortening{actual, MateShorteningKind::kActualProgress};
}

// p99 しきい値導入時点で超過している既存関数 (複雑度=199, lines=479, statements=294)。分割は行わない。
// NOLINTNEXTLINE(readability-function-cognitive-complexity,readability-function-size)
CertifiedRepairOutcome CertifiedStage::TryCertifiedAndRepair(Node& n,
                                                             MateLen max_len,
                                                             PvConstructionSession& session,
                                                             const PvWitnessNode* expected_witness,
                                                             std::optional<Move> forced_root_move) {
  // 小さい通常ShortenMate sliceで完成証明の試行台帳を消費しない。後続の通常枠へ延期する。
  if (session.shorten_slice || PvWorkBudget::ExtraShorten::LimitHit(core_.Monitor().NodeCount()) ||
      IsLocalSliceStopped(session) || !session.quality_config.requested || !core_.IsMainThread() ||
      core_.ThreadId() != 0 || !session.shorten_budget_active || !expected_witness ||
      expected_witness->Context() != WitnessContext(n) || max_len <= MateLen::Zero() ||
      max_len >= expected_witness->Update().len || max_len >= MateLen::MaxLen() ||
      !PvWorkBudget::HasNodeRoom(session.certified_repair_nodes, 0, session.certified_repair_node_limit) ||
      session.certified_repair_calls >= session.certified_repair_call_limit || core_.ShouldStop()) {
    return {};
  }
  // 初回の通常比較で捨てられる履歴へ追加枠を使わず、採用witnessの依存位置だけを対象にする。
  const bool was_deferred = session.certified_frontier.deferred;
  if (expected_witness != session.repair.certified_propagation_child &&
      !session.certified_frontier.Allows(expected_witness)) {
    if (core_.Reporter() && !was_deferred && session.certified_frontier.deferred) {
      core_.DiagStream() << "pv repair frontier deferred depth=" << n.GetDepth() << " board=" << n.BoardKey()
                         << " path=" << n.GetPathKey() << " target=" << max_len;
    }
    return {};
  }
  const bool normal_rule = PvWorkBudget::NormalEnabled();
  PvInterpositionCandidateEvidence comparison;
  comparison.move = expected_witness->GetMove();
  detail::ObserveInterpositionGeometry(n, comparison);
  const bool current_comparison =
      normal_rule && ((n.GetNodeType() == NodeType::kAndNode && detail::NeedsInterpositionVirtualProof(comparison)) ||
                      (n.GetNodeType() == NodeType::kOrNode && forced_root_move));
  const bool comparison_child_dependency =
      normal_rule && !current_comparison &&
      (session.native_capture_repair || expected_witness->Update().effective_unused == 0) &&
      IsPvInterpositionChildDependency(n.GetNodeType(), n.MovesFromStart(),
                                       expected_witness->Update().effective_unused);
  // strict・実余0表示の選択後は任意 private H 取得を省く。合駒/forced比較とその子依存、
  // 通常ShortenMate/ResolveMateは継続する。
  // 新しいH/Rや境界は返さず、既存の証明・TT・取得台帳・予算も変更しない。
  if (normal_rule && !current_comparison && !comparison_child_dependency && session.strict_zero_selected &&
      !session.repair.certified_deep_or_stage && expected_witness->Update().effective_unused == 0) {
    return {};
  }
  // 専有ANDでは同偶奇の二段先を有限取得目標にする。採用上限は元witnessからの改善条件を保つ。
  // 取得目標未達でも完成H/Rだけを評価し、中断・unknownは採用しない。
  const MateLen acquisition_max_len = normal_rule && !current_comparison && n.GetNodeType() == NodeType::kAndNode &&
                                              max_len > MateLen{4} && max_len == expected_witness->Update().len - 1
                                          ? max_len - 4
                                          : max_len;
  // 未確定子を祖先から再取得する探索・同じ子へのforced guideだけを現frontierで控える。
  // RegisterAttempt前なので試行台帳を消費せず、別のforced攻め・AND合駒比較・通常ShortenMateは止めない。
  const bool same_unresolved_child =
      n.GetNodeType() == NodeType::kOrNode && forced_root_move &&
      session.certified_frontier.DeferForcedAncestor(n.MovesFromStart(), *forced_root_move);
  if (normal_rule && session.certified_frontier.DeferPrivateAncestor(n.MovesFromStart()) &&
      (!current_comparison || same_unresolved_child)) {
    return {};
  }
  // 駒余りのある合駒比較では、実捕獲後の子Hを先に取得して親の全応手読取へ渡す。
  // 子のH/Rは現在履歴で独立に完成させる。未完成値やRをHとして親へ移さない。
  if (session.native_capture_repair && normal_rule && current_comparison && n.GetNodeType() == NodeType::kAndNode &&
      expected_witness->Update().effective_unused > 0 && is_drop(expected_witness->GetMove()) &&
      expected_witness->Next() && expected_witness->Next()->Next()) {
    const auto attack = expected_witness->Next();
    const auto child = attack->Next();
    if (to_sq(attack->GetMove()) == to_sq(expected_witness->GetMove()) &&
        IsUsablePvMove(n, expected_witness->GetMove())) {
      const auto drop_scope = n.DoMoveScoped(expected_witness->GetMove());
      if (attack->Context() == WitnessContext(n) && IsUsablePvMove(n, attack->GetMove()) &&
          !n.RepetitionStartOrInferiorAfter(attack->GetMove())) {
        const auto capture_scope = n.DoMoveScoped(attack->GetMove());
        if (child->Context() == WitnessContext(n) && child->Update().len > MateLen{1}) {
          TryCertifiedAndRepair(n, child->Update().len - 1, session, child.get());
        }
      }
    }
  }
  const auto global_remaining = core_.Monitor().RemainingMs(core_.ThreadId());
  const auto effective_remaining = core_.RemainingPvTimeMs();
  const auto work_remaining = core_.RemainingPvWork();
  const auto available = work_remaining - std::min(work_remaining, session.certified_repair_witness_reserve);
  if (session.certified_repair_witness_reserve && available <= 0) {
    session.finalization_due = session.finalization_ready;
    return {};
  }
  if (!core_.PvTt().CertifiedRepair().RegisterAttempt(WitnessContext(n), max_len,
                                                      forced_root_move.value_or(MOVE_NONE))) {
    return {};
  }
  if (core_.Reporter()) {
    auto stream = core_.DiagStream();
    stream << "pv certified and repair selected board=" << n.BoardKey() << " path=" << n.GetPathKey()
           << " hand=" << n.OrHand() << " depth=" << n.GetDepth() << " target=" << max_len
           << " witness_move=" << expected_witness->GetMove() << " sfen=" << n.Pos().sfen() << " moves=";
    for (const auto move : n.MovesFromStart()) {
      stream << move << ",";
    }
  }
  const auto started_ms = core_.Monitor().ElapsedMs();
  const auto started_nodes = core_.Monitor().NodeCount();
  const auto started_calls = session.certified_repair_calls;
  // この取得の既存node/call/reader/共有停止枠を維持し、post_adoption_extra_shortenだけH/R保持の出口へ遅延する。
  const PvWorkBudget::ExtraShorten::Completion post_adoption_extra_shorten_completion{started_nodes};
  std::uint64_t local_node_limit = session.certified_repair_node_limit - session.certified_repair_nodes;
  if (PvWorkBudget::Active() && session.repair.certified_proposal_work) {
    local_node_limit = std::min(local_node_limit, PvWorkBudget::Get(PvLimit::kPrivateNodes));
  }
  const auto finish = Defer([&] {
    session.certified_repair_ms += core_.Monitor().ElapsedMs() - started_ms;
    session.certified_repair_nodes += core_.Monitor().NodeCount() - started_nodes;
  });
  const char* consume_reason = "none";
  bool consume_stopped = false;
  // 取得中に数千万回呼ばれる。文字列比較を避け、NodeCountは1回だけ読む。
  const auto consume = [&] {
    const char* reason = nullptr;  // nullptr = 継続
    const auto spent_nodes = core_.Monitor().NodeCount() - started_nodes;
    if (IsLocalSliceStopped(session)) {
      reason = "restored_branch_slice";
    } else if (session.repair.certified_proposal_work &&
               !session.repair.certified_proposal_work->HasRoom(spent_nodes,
                                                                session.certified_repair_calls - started_calls)) {
      reason = "proposal_work";
    } else if (session.certified_repair_witness_reserve &&
               core_.RemainingPvWork() <= session.certified_repair_witness_reserve) {
      session.finalization_due = session.finalization_ready;
      reason = "witness_reserve";
    } else if (PvWorkBudget::Active() && spent_nodes >= local_node_limit) {
      reason = "local_node_slice";
    } else if (!PvWorkBudget::HasNodeRoom(session.certified_repair_nodes, spent_nodes,
                                          session.certified_repair_node_limit)) {
      reason = "repair_nodes";
    } else if (session.certified_repair_calls >= session.certified_repair_call_limit) {
      reason = "repair_calls";
    } else if (core_.ShouldStop()) {
      reason = "core_stop";
    } else {
      ++session.certified_repair_calls;
    }
    if (reason && !consume_stopped) {
      consume_stopped = true;
      consume_reason = reason;
    }
    return !reason;
  };
  // Observeの合法手列挙などk回分の課金。k回全てが `consume` で成功する場合だけ1回で済ませ、
  // どれか1つでも停止し得る場合は `consume` をk回呼ぶ。課金量（certified_repair_calls）と停止理由は逐次と同じ。
  // 列挙中はnodeが進まないため、k回目の時点の条件だけで全回の成否が決まる。
  const std::function<bool(std::size_t)> consume_many = [&](std::size_t count) {
    const std::uint64_t calls = session.certified_repair_calls;
    const auto spent_nodes = core_.Monitor().NodeCount() - started_nodes;
    // consume と同じ順序で、k回目（最後の呼出し）の時点の各停止条件だけを見る。
    const std::uint64_t last_calls = calls + count - 1;
    const bool proposal_room = !session.repair.certified_proposal_work ||
                               session.repair.certified_proposal_work->HasRoom(spent_nodes, last_calls - started_calls);
    const bool witness_room =
        !session.certified_repair_witness_reserve || core_.RemainingPvWork() > session.certified_repair_witness_reserve;
    const bool local_node_room = !PvWorkBudget::Active() || spent_nodes < local_node_limit;
    const bool all_pass =
        count > 1 && !IsLocalSliceStopped(session) && proposal_room && witness_room && local_node_room &&
        PvWorkBudget::HasNodeRoom(session.certified_repair_nodes, spent_nodes, session.certified_repair_node_limit) &&
        last_calls < session.certified_repair_call_limit && core_.TryShouldNotStopBatch(count);
    if (all_pass) {
      session.certified_repair_calls = calls + count;
      return true;
    }
    for (std::size_t i = 0; i < count; ++i) {
      if (!consume()) {
        return false;
      }
    }
    return true;
  };
  // 1件のunknown専有取得に残枠全てを使わず、後続の比較依存へ総枠を残す。
  // 局所期限後の部分H/Rは既存readerが拒否する。全体予算・witness予約は維持する。
  if (PvWorkBudget::Active() && normal_rule && !current_comparison) {
    local_node_limit =
        std::min(local_node_limit,
                 PvWorkBudget::Get(comparison_child_dependency ? PvLimit::kDependencyNodes : PvLimit::kPrivateNodes));
  }
  // witnessの規則上界RをH上限とは見なさず、既存の有限探索余裕内でHとRを別に取得する。
  const MateLen current_h_cap = CalcShortenSearchLen(expected_witness->Update().len);
  const auto private_h_cap = comparison_child_dependency && expected_witness->Update().effective_unused > 0
                                 ? std::optional{current_h_cap}
                                 : std::nullopt;
  const Depth read_depth_limit = current_comparison || private_h_cap
                                     ? std::min<Depth>(kMaxDepthFromRoot - n.GetDepth(), current_h_cap.Len() + 3)
                                     : kPvProofReadDepthLimit;
  // 合駒の比較依存の取得で reader が読むのは相対深さ read_depth_limit までで、その先は完成済みの R の再利用でしか
  // 閉じない。目標がこの深さを超える長い子では専有探索が局所枠を使い切って終わり、構築の枠を削る
  // (microcosmos1525 の 1500 手級の子で各 300 万 node を使い、短縮が pv_nodes で止まる)。
  if (normal_rule && comparison_child_dependency && !private_h_cap &&
      acquisition_max_len.Len() > static_cast<std::uint32_t>(read_depth_limit)) {
    return {};
  }
  const auto bytes_per_node = PvWorkBudget::kBytesPerActualNode;
  // 通常の子repairが全枠を使い切らず、短いOR提案を全AND認証する親枠を残す。
  const auto parent_reserve = normal_rule && !forced_root_move ? PvWorkBudget::ProofBytes() / 4 : 0;
  auto proof_capacity = normal_rule ? PvWorkBudget::ProofCapacity(n.GetDepth(), session.certified_repair_proof_bytes,
                                                                  session.certified_repair_certificate_limit,
                                                                  read_depth_limit, parent_reserve)
                                    : session.certified_repair_certificate_limit;
  if (current_comparison && session.certified_frontier.selected &&
      session.certified_frontier.selected->Update().effective_unused > 0) {
    std::size_t pending = 0;
    for (auto owner = session.certified_frontier.selected; owner; owner = owner->Next()) {
      if (owner->Context().type == NodeType::kAndNode && is_drop(owner->GetMove())) {
        ++pending;
      }
    }
    proof_capacity = PvWorkBudget::Share::Split(proof_capacity, 0, pending).nodes;
  }
  const auto& native_history = n.MovesFromStart();
  const bool ordinary_capture = normal_rule && comparison_child_dependency &&
                                expected_witness->Update().effective_unused > 0 && native_history.size() >= 2 &&
                                is_drop(native_history[native_history.size() - 2]) &&
                                to_sq(native_history.back()) == to_sq(native_history[native_history.size() - 2]);
  if (proof_capacity == 0 && !ordinary_capture) {
    return {};
  }
  // 残りの証明枠で読めない大きさの証明は使えない。枠が小さいときに、そうした証明を探し続けない。
  if (PvWorkBudget::Active() && normal_rule && !current_comparison && comparison_child_dependency &&
      !ordinary_capture) {
    local_node_limit = std::min(local_node_limit, PvWorkBudget::DependencySearchNodes(proof_capacity));
  }
  // 同じ位置のより長い目標が局所node枠を使い切って未完成なら、同じ枠での再取得は結果を変えない。
  if (normal_rule && core_.PvTt().CertifiedRepair().IsDominatedByExhaustedAttempt(
                         WitnessContext(n), max_len, forced_root_move.value_or(MOVE_NONE), local_node_limit)) {
    return {};
  }
  const std::uint64_t seed_reserve_nodes = PvWorkBudget::Get(PvLimit::kSeedReserveNodes);
  const auto remaining_nodes = session.certified_repair_node_limit - session.certified_repair_nodes;
  const auto unseeded_total = session.certified_repair_node_limit > seed_reserve_nodes
                                  ? session.certified_repair_node_limit - seed_reserve_nodes
                                  : 0;
  const auto unseeded_remaining =
      (core_.PvTt().CertifiedRepair().proofs.empty() || session.repair.certified_search_seed_capacity_blocked)
          ? remaining_nodes
      : session.certified_repair_nodes < unseeded_total ? unseeded_total - session.certified_repair_nodes
                                                        : 0;
  // 採用済みwitnessの合駒依存では、現TTの指し手候補を全AND readerで先に再検証する。
  // 現在のCから範囲を導出し、参照解やTT上界を下界・完成証明として扱わない。
  // 完成した駒余り0の専有証明から、同じhistoryの直近AND祖先だけへヒントを渡す。
  // 長い駒余り証明や別分岐のfinalを持ち込んで、cold取得より弱い証明で止めない。
  const auto& current_history = n.MovesFromStart();
  const auto& private_history = session.repair.certified_repair_private_history;
  const bool direct_ancestor_history =
      n.GetNodeType() == NodeType::kAndNode && private_history.size() == current_history.size() + 2 &&
      std::equal(current_history.begin(), current_history.end(), private_history.begin());
  const bool private_hint_reset = !current_comparison && session.repair.certified_repair_private_table &&
                                  (!direct_ancestor_history || CalcShortenSearchLen(acquisition_max_len) <
                                                                   session.repair.certified_repair_private_search_len);
  if (private_hint_reset) {
    session.repair.certified_repair_private_table.reset();
  }
  const bool private_tt_reused =
      !current_comparison && static_cast<bool>(session.repair.certified_repair_private_table);
  CertifiedRepairProbeContext acquire_request;
  acquire_request.hash_mb = session.repair.certified_repair_hash_mb;
  acquire_request.node_limit = local_node_limit;
  acquire_request.unseeded_node_limit = unseeded_remaining;
  acquire_request.certificate_node_limit = proof_capacity;
  std::unique_ptr<tt::TranspositionTable> acquire_private_table;
  if (current_comparison) {
    acquire_request.max_len = max_len;
    acquire_request.guide_table = &core_.Tt();
    acquire_request.guide_actual_cap = current_h_cap;
    acquire_request.forced_root_move = forced_root_move;
  } else {
    acquire_request.max_len = acquisition_max_len;
    acquire_request.guide_actual_cap = private_h_cap;
    acquire_request.comparison_child_dependency = comparison_child_dependency;
    acquire_request.refinement_max_len = max_len;
    acquire_request.native_capture_dependency = ordinary_capture;
    acquire_private_table = std::move(session.repair.certified_repair_private_table);
  }
  acquire_request.consume_many_input = &consume_many;
  auto probe = ProbeCertifiedRepair(n, acquire_request, consume, std::move(acquire_private_table));
  const auto reserve_proof = [&](CertifiedRepairProbe& acquired) {
    if (!normal_rule) {
      return;
    }
    // 失敗したguideのfresh予約も戻さず、次の取得には残容量だけを渡す。
    acquired.proof_reserved_bytes = acquired.certificate_fresh_nodes * bytes_per_node;
    session.certified_repair_proof_bytes += acquired.proof_reserved_bytes;
  };
  reserve_proof(probe);
  session.native_capture_tt_fallback = session.native_capture_tt_fallback || probe.native_capture_tt_store_attempted;
  const bool weak_current_rule =
      current_comparison && n.GetNodeType() == NodeType::kOrNode && forced_root_move && probe.context_restored &&
      probe.certificate && !probe.certificate_stop_hit && !probe.stops.Has(PvStopReason::kCertificateReads) &&
      !probe.stops.Has(PvStopReason::kCertificateLogical) && probe.rule_certificate &&
      probe.rule_certificate->projection && probe.rule_certificate->actual_root == probe.certificate->root &&
      probe.rule_certificate->rule_upper > max_len;
  // 通常TTの完成strategyは最短証明ではない。弱いRなら同じ総枠内で専有取得を一度だけ試す。
  // max_len・forced攻め・元historyは維持し、未完了/中断結果の採用条件は変えない。
  bool current_cold_fallback = false;
  std::uint64_t guide_validation_nodes = 0;
  const auto existing_rule = weak_current_rule ? core_.PvTt().CertifiedRepair().FindRule(n, max_len) : nullptr;
  if (weak_current_rule && !PvWorkBudget::ExtraShorten::LimitHit(core_.Monitor().NodeCount()) &&
      !(existing_rule && CanAdoptOwnedPvRuleProof(*existing_rule, max_len)) && consume()) {
    const auto spent_nodes = core_.Monitor().NodeCount() - started_nodes;
    const auto cold_nodes =
        std::min(remaining_nodes - std::min(remaining_nodes, spent_nodes), PvWorkBudget::Get(PvLimit::kColdNodes));
    const auto cold_capacity =
        PvWorkBudget::ProofCapacity(n.GetDepth(), session.certified_repair_proof_bytes,
                                    session.certified_repair_certificate_limit, kPvProofReadDepthLimit, parent_reserve);
    if (cold_nodes && cold_capacity &&
        PvWorkBudget::HasNodeRoom(session.certified_repair_nodes, spent_nodes, session.certified_repair_node_limit)) {
      guide_validation_nodes = probe.validation_nodes;
      // coldの表示品質が後段で拒否されても、元の完成Hを課金済み所有graphとして保全する。
      PvProofCertificateReadStatus guide_status;
      guide_status.reason = probe.certificate_reason;
      guide_status.stop_hit = probe.certificate_stop_hit;
      static_cast<void>(core_.PvTt().CertifiedRepair().CommitCompletedH(n, probe.certificate, guide_status,
                                                                        probe.actual_certificate_cap,
                                                                        session.certified_repair_certificate_limit));
      // 探索だけでなくH/R readerにも同じcold node枠を課し、親の総枠も同時に消費する。
      const auto cold_started_nodes = core_.Monitor().NodeCount();
      const auto cold_consume = [&] {
        return core_.Monitor().NodeCount() - cold_started_nodes < cold_nodes && consume();
      };
      CertifiedRepairProbeContext cold_request;
      cold_request.max_len = max_len;
      cold_request.hash_mb = session.repair.certified_repair_hash_mb;
      cold_request.node_limit = cold_nodes;
      cold_request.unseeded_node_limit = unseeded_remaining - std::min(unseeded_remaining, spent_nodes);
      cold_request.certificate_node_limit = cold_capacity;
      cold_request.forced_root_move = forced_root_move;
      cold_request.cold_comparison = true;
      auto cold = ProbeCertifiedRepair(n, cold_request, cold_consume);
      reserve_proof(cold);
      current_cold_fallback = true;
      // 専有solverは全攻めを探索するが、readerはforced根を再認証する。未完成なら元の完成ownerを残す。
      const bool improved = cold.context_restored && cold.certificate && !cold.certificate_stop_hit &&
                            cold.rule_certificate && cold.rule_certificate->projection &&
                            cold.rule_certificate->actual_root == cold.certificate->root &&
                            cold.rule_certificate->rule_upper <= max_len;
      if (improved) {
        probe = std::move(cold);
      }
    }
  }
  if (session.finalization_ready && core_.RemainingPvWork() <= session.certified_repair_witness_reserve) {
    session.finalization_due = true;
  }
  if (std::string_view{probe.certificate_reason} == "node_cap") {
    session.repair.certified_search_seed_capacity_blocked = true;
  }
  const auto search_nodes = probe.search_nodes;
  const auto validation_nodes = probe.validation_nodes;
  // 元Hと独立した完成Rを分ける。Hを規則上界へ上書きして採用しない。
  const bool h_completed = probe.context_restored && probe.certificate &&
                           HasCompletedPvProofRootContract(n, *probe.certificate, probe.actual_certificate_cap,
                                                           std::nullopt, session.certified_repair_certificate_limit);
  // solverのpn0でも、Hが高さ/容量で未完成なら同じ選択子の祖先取得は未解決のまま。
  // 通常ShortenMate、別OR手、合駒比較は止めず、同じ不足を祖先で繰り返して総枠を消費しない。
  const bool incomplete_actual = session.native_capture_repair && expected_witness->Update().effective_unused > 0 &&
                                 (std::string_view{probe.certificate_reason} == "upper_cap" ||
                                  std::string_view{probe.certificate_reason} == "node_cap" ||
                                  std::string_view{probe.certificate_reason} == "ordinary_rule_hint");
  if (normal_rule && !current_comparison && !h_completed && probe.context_restored &&
      ((probe.result.Pn() != 0 && probe.result.Dn() != 0) || incomplete_actual) &&
      (incomplete_actual || probe.stops.Has(PvStopReason::kLocalNodes) ||
       std::string_view{probe.search_reason} == "private_tt_pressure" ||
       std::string_view{probe.certificate_capacity_reason} == "logical_minimum")) {
    session.certified_frontier.RecordUnknownPrivate(expected_witness, n.MovesFromStart());
  }
  // 完成Hの保持と規則改善の採用は別。診断HはFindActualRoot/探索の保守的上界だけに使う。
  PvProofCertificateReadStatus completed_h_status;
  completed_h_status.reason = probe.certificate_reason;
  completed_h_status.stop_hit = probe.certificate_stop_hit;
  const bool h_retained = h_completed && core_.PvTt().CertifiedRepair().CommitCompletedH(
                                             n, probe.certificate, completed_h_status, probe.actual_certificate_cap,
                                             session.certified_repair_certificate_limit);
  // 完成した実証明Hは通常TTの保守的上界にも公開する。規則Rの数値は書かない。
  // 比較側は通常の証明持駒によって捕獲駒を除いて使えるかを独立に判定する。
  if (normal_rule && (ordinary_capture || session.native_capture_tt_fallback) && h_retained &&
      !probe.certificate_stop_hit && consume()) {
    std::size_t pushed = 0;
    const auto restore = Defer([&] {
      while (pushed) {
        n.UndoMove();
        --pushed;
      }
    });
    auto proof = probe.certificate->root;
    while (proof && proof->Context() == WitnessContext(n) && consume()) {
      LookupEntry actual;
      static_cast<NodeValue&>(actual) = proof->Update();
      core_.Tt().Store(n, MakeSearchResult(actual, proof->Selected()));
      session.native_capture_tt_fallback = true;
      if (proof->Children().empty() || !IsUsablePvMove(n, proof->Selected()) ||
          n.RepetitionStartOrInferiorAfter(proof->Selected())) {
        break;
      }
      const auto edge = std::find_if(proof->Children().begin(), proof->Children().end(),
                                     [&](const auto& child) { return child.first == proof->Selected(); });
      if (edge == proof->Children().end()) {
        break;
      }
      n.DoMove(proof->Selected());
      ++pushed;
      proof = edge->second;
    }
  }
  const bool r_completed = h_completed && probe.rule_certificate && probe.rule_certificate->projection &&
                           probe.rule_certificate->actual_root == probe.certificate->root;
  const std::uint64_t display_reserve = r_completed ? 3 * (probe.rule_certificate->rule_upper.Len() + 1) : 0;
  const bool display_pool_available = r_completed && display_reserve <= probe.rule_pool_remaining;
  probe.rule_display_reserve = display_pool_available ? display_reserve : 0;
  const bool r_retained = display_pool_available && consume() &&
                          core_.PvTt().CertifiedRepair().RetainRule(n, probe.rule_certificate, consume);
  // 合駒規則でmax_lenより長くなったRも、元witnessより短ければ採る。親の比較を変える余地がある。
  // 同じ履歴に保持済みの同じ長さのRも、今回の取得と同等なので採る。
  const MateLen adopt_limit = expected_witness->Update().len - 1;
  const auto owned = r_retained ? core_.PvTt().CertifiedRepair().FindRule(n, adopt_limit) : nullptr;
  const bool owned_by_probe =
      owned && (owned->root == probe.rule_certificate || owned->root->rule_upper <= probe.rule_certificate->rule_upper);
  // 検証済み表示と完成Hが共に駒余り0の場合だけヒントを保持する。
  // 次の元履歴で完成H/Rを全て再認証し、保持・採用条件はそのまま使う。
  if (!current_comparison && probe.table && h_completed && r_completed && owned &&
      owned->root == probe.rule_certificate && owned->root->rule_upper <= max_len && owned->line_verified &&
      owned->strict && owned->actual_unused == 0 && n.GetNodeType() == NodeType::kAndNode &&
      probe.certificate->resolution.update.effective_unused == 0 &&
      probe.rule_certificate->projection->update.effective_unused == 0) {
    session.repair.certified_repair_private_search_len = probe.search_len;
    session.repair.certified_repair_private_history = n.MovesFromStart();
    session.repair.certified_repair_private_table = std::move(probe.table);
  }
  if (core_.Reporter() && r_retained) {
    const auto held = core_.PvTt().CertifiedRepair().rule_proofs.back();
  }
  const bool r_accepted = owned_by_probe && CanAdoptOwnedPvRuleProof(*owned, adopt_limit) && consume();
  session.finalization_ready = session.finalization_ready || r_accepted;
  session.certified_frontier_stage_completed = session.certified_frontier_stage_completed || r_accepted;
  const bool accepted = r_accepted;  // Hの保持は修復完了ではない。
  CertifiedRepairOutcome outcome;
  if (h_retained && !core_.ShouldStop()) {
    outcome.completed_actual = probe.certificate;
  }
  if (r_retained) {
    outcome.retained_rule = probe.rule_certificate;
  }
  if (core_.Reporter()) {
    core_.DiagStream()
        << "pv certified and repair depth=" << n.GetDepth() << " board=" << n.BoardKey() << " path=" << n.GetPathKey()
        << " private_tt_reused=" << private_tt_reused << " private_hint_reset=" << private_hint_reset
        << " current_cold_fallback=" << current_cold_fallback << " guide_validation_nodes=" << guide_validation_nodes
        << " comparison_child_dependency=" << comparison_child_dependency << " target=" << max_len
        << " acquisition_goal=" << acquisition_max_len << " prior=" << expected_witness->Update().len
        << " global_before_ms=" << global_remaining
        << " global_after_ms=" << core_.Monitor().RemainingMs(core_.ThreadId())
        << " effective_before_ms=" << effective_remaining
        << " certified_repair_witness_reserve=" << session.certified_repair_witness_reserve
        << " pn=" << probe.result.Pn() << " dn=" << probe.result.Dn() << " upper=" << probe.result.SearchedLen()
        << " certificate_slots=" << probe.certificate_slots
        << " certified_len=" << (probe.certificate ? probe.certificate->resolution.update.len : MateLen::Zero())
        << " alternative_attempts=" << probe.alternative_attempts
        << " alternative_successes=" << probe.alternative_successes
        << " actual_certificate_cap=" << probe.actual_certificate_cap << " normalized_target=" << acquisition_max_len
        << " normalized_bound_kind=" << (probe.result.Pn() == 0 ? "solver_rule_upper" : "unknown")
        << " normal_rule=" << normal_rule << " proof_reserved_bytes=" << session.certified_repair_proof_bytes
        << " proof_byte_limit=" << (normal_rule ? PvWorkBudget::ProofBytes() : 0)
        << " proof_capacity=" << proof_capacity << " h_completed=" << h_completed << " h_retained=" << h_retained
        << " h_commit_checks=0 h_completion_reason=" << completed_h_status.reason
        << " h_completion_stop=" << completed_h_status.stop_hit << " r_completed=" << r_completed
        << " r_retained=" << r_retained << " r_accepted=" << r_accepted
        << " rule_roots=" << core_.PvTt().CertifiedRepair().rule_proofs.size()
        << " rule_pool_remaining=" << probe.rule_pool_remaining
        << " display_read_reserve=" << probe.rule_display_reserve
        << " completed_R=" << (probe.rule_certificate ? probe.rule_certificate->rule_upper : MateLen::MaxLen())
        << " projected_unused="
        << (probe.rule_certificate && probe.rule_certificate->projection
                ? static_cast<unsigned>(probe.rule_certificate->projection->update.effective_unused)
                : 0U)
        << " retained_roots=" << core_.PvTt().CertifiedRepair().proofs.size()
        << " certificate_limit=" << session.certified_repair_certificate_limit
        << " certificate_reads=" << probe.certificate_reads
        << " certified_nodes=" << (probe.certificate ? probe.certificate->root->NodeCount() : 0)
        << " fresh_nodes=" << probe.certificate_fresh_nodes
        << " duplicate_context_reads_collected=" << probe.certificate_duplicate_contexts_collected
        << " duplicate_context_reads=" << probe.certificate_duplicate_contexts
        << " reused_nodes=" << probe.certificate_reused_nodes << " search_ms=" << probe.search_ms
        << " validation_ms=" << probe.validation_ms << " search_nodes=" << search_nodes
        << " validation_nodes=" << validation_nodes << " search_seed_hits=" << probe.search_seed_hits
        << " accepted=" << accepted << " reason=" << probe.certificate_reason
        << " capacity_reason=" << probe.certificate_capacity_reason
        << " read_cap_hit=" << probe.stops.Has(PvStopReason::kCertificateReads)
        << " logical_cap_hit=" << probe.stops.Has(PvStopReason::kCertificateLogical)
        << " certificate_stop_hit=" << probe.certificate_stop_hit
        << " failed_depth=" << probe.certificate_failed_context[4]
        << " failed_board=" << probe.certificate_failed_context[0]
        << " failed_path=" << probe.certificate_failed_context[1]
        << " failed_logical_nodes=" << probe.certificate_failed_logical_nodes
        << " search_reason=" << probe.search_reason << " consume_reason=" << consume_reason
        << " clock_ms=" << core_.Monitor().ElapsedMs()
        << " local_node_limit_hit=" << probe.stops.Has(PvStopReason::kLocalNodes)
        << " global_stop=" << core_.Monitor().StopReason()

        << " hash_mb=" << session.repair.certified_repair_hash_mb << " init_ms=" << probe.tt_init_ms
        << " budget_ms=" << session.certified_repair_ms + core_.Monitor().ElapsedMs() - started_ms
        << " budget_nodes=" << session.certified_repair_nodes + core_.Monitor().NodeCount() - started_nodes;
  }
  if (!accepted && normal_rule && consume_reason == std::string_view{"local_node_slice"}) {
    core_.PvTt().CertifiedRepair().RecordExhaustedAttempt(WitnessContext(n), max_len,
                                                          forced_root_move.value_or(MOVE_NONE), local_node_limit);
  }
  if (accepted) {
    LookupEntry result;
    static_cast<NodeValue&>(result) = owned->root->projection->update;
    result.resolved = true;
    outcome.admitted_rule = result;
  }
  return outcome;
}

std::optional<MateShortening> CertifiedStage::RepairSelectedAndComparison(Node& n,
                                                                          const ResolveCandidate& selected,
                                                                          MateLen max_len,
                                                                          PvConstructionSession& session,
                                                                          const PvWitnessNode* expected_witness,
                                                                          bool* selection_changed) {
  if (!expected_witness || selected.move != expected_witness->GetMove()) {
    return std::nullopt;
  }
  // 駒余り0の現選択では、合駒後のAND比較依存を任意の深い子孫短縮より先に再取得する。
  // 元履歴の防御dropからだけ導出し、採用owner/全AND認証/総枠は従来どおり検査する。
  const bool comparison_child = (session.native_capture_repair || expected_witness->Update().effective_unused == 0) &&
                                IsPvInterpositionChildDependency(n.GetNodeType(), n.MovesFromStart(),
                                                                 expected_witness->Update().effective_unused);
  PvInterpositionCandidateEvidence comparison;
  comparison.move = selected.move;
  detail::ObserveInterpositionGeometry(n, comparison);
  // 駒余り0達成後の任意短縮は、通常の子比較から取得目標を絞る。
  // 非0では完成H/Rを得る従来の機会を残し、drop後の比較依存も先行取得する。
  if (!comparison_child &&
      (expected_witness->Update().effective_unused == 0 || !detail::NeedsInterpositionVirtualProof(comparison))) {
    return std::nullopt;
  }
  const MateLen repair_max_len = std::min(max_len, expected_witness->Update().len - 1);
  const auto outcome = TryCertifiedAndRepair(n, repair_max_len, session, expected_witness);
  const auto repaired = CertifiedBoundForParent(n, outcome, repair_max_len, session.certified_repair_certificate_limit);
  if (repaired && selection_changed) {
    *selection_changed = true;
  }
  return repaired;
}

}  // namespace komori::search
