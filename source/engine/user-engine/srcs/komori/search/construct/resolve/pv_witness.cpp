#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

#include "komori/search/construct/port/pv_construction_session.hpp"
#include "komori/search/construct/port/pv_diagnostics.hpp"
#include "komori/search/construct/resolve/resolve_stage.hpp"
#include "komori/search/pv/budget/work_budget.hpp"
#include "komori/search/pv/certificate/selection_compare.hpp"
#include "komori/search/pv/resolve/resolve_mate_candidates.hpp"
#include "komori/search/pv/resolve/resolve_mate_lookup.hpp"
#include "komori/shogi/mate_len.hpp"
namespace komori::search {

void AdvanceTtWitnessEpoch(PvConstructionSession& session) {
  if (session.tt_witness_epoch == std::numeric_limits<std::uint64_t>::max()) {
    session.tt_witness_epoch = 0;
    session.witness.tt_witness_failures.clear();
  } else {
    ++session.tt_witness_epoch;
  }
}

TtWitnessNodeKey TtWitnessChildKey(const Node& n, Move move) {
  return TtWitnessNodeKey{n.BoardKeyAfter(move), n.PathKeyAfter(move), n.OrHandAfter(move), n.GetDepth() + 1};
}

namespace {
// 合流する別手順でも再利用できるよう、失敗の記録は `path_key` を区別しない。
// TT が変わると epoch が進むので、記録が使われるのは同じ TT のままでの読み直しだけである。
TtWitnessReadKey TtWitnessFailureKey(TtWitnessReadKey key) {
  key.path_key = 0;
  return key;
}

void RecordTtWitnessFailure(PvConstructionSession& session, const TtWitnessReadKey& read_key) {
  const TtWitnessReadKey key = TtWitnessFailureKey(read_key);
  if (session.witness.tt_witness_failures.size() >= kPvTableCapacity &&
      session.witness.tt_witness_failures.find(key) == session.witness.tt_witness_failures.end()) {
    session.witness.tt_witness_failures.clear();
  }
  session.witness.tt_witness_failures[key] = session.tt_witness_epoch;
}
}  // namespace

bool PvConstructionSession::Consume() {
  if (ShouldStop()) {
    stops.SetIf(PvStopReason::kShorten, !stops.Has(PvStopReason::kShortenSlice));
    return false;
  }
  ++stats.shorten_search_calls;
  return true;
}

bool PvConstructionSession::ShouldStop() {
  // post_adoption_extra_shorten到達後は新しい延期より保持witnessの再構築を優先する。
  if (shorten_budget_active && PvWorkBudget::ExtraShorten::Stopped(core.Monitor().NodeCount())) {
    witness_reconstruct_due = true;
    stops.Set(PvStopReason::kShorten);
    return true;
  }
  // 再帰中に延期・最終化が発生しても、既存の総枠判断を局所sliceより先に通す。
  // 延期認証または当段の完成Rがある場合、同じ総枠内の後続反復へ検証済みownerを渡す。
  if (shorten_budget_active && refinement.deferred_frontier_yield_ready &&
      ((certified_frontier.deferred && !certified_frontier.selected) ||
       (certified_frontier.selected && certified_frontier_stage_completed))) {
    const auto remaining = core.RemainingPvWork();
    const auto reserve = certified_repair_witness_reserve;
    if (reserve > 0 && remaining > reserve && remaining - reserve <= reserve) {
      refinement.deferred_frontier_yielded = !certified_frontier.selected;
      refinement.certified_frontier_reconstruct_due = static_cast<bool>(certified_frontier.selected);
      stops.Set(PvStopReason::kShorten);
      return true;
    }
  }
  if (shorten_budget_active && finalization_ready &&
      (finalization_due || core.RemainingPvWork() <= certified_repair_witness_reserve)) {
    finalization_due = true;
    stops.Set(PvStopReason::kShorten);
    return true;
  }
  if (shorten_budget_active && witness_reconstruct_ready &&
      core.RemainingPvWork() <= certified_repair_witness_reserve) {
    witness_reconstruct_due = true;
    stops.Set(PvStopReason::kShorten);
    return true;
  }
  if (shorten_budget_active && refinement.shorten_reconstruct_node_end &&
      core.Monitor().NodeCount() >= *refinement.shorten_reconstruct_node_end) {
    refinement.certified_frontier_reconstruct_due = true;
    stops.Set(PvStopReason::kShorten);
    return true;
  }
  // pendingは上限に達するまで通常の証拠取得を妨げない。
  if (shorten_pending_slice && shorten_pending_slice->Reached(core.Monitor().NodeCount(), stats.shorten_search_calls)) {
    stops.Set(PvStopReason::kShortenSlice);
    return true;
  }
  // 復帰枝だけの局所中断。全体時計・予約・共有stop・exhaustedを変更しない。
  if (stops.Has(PvStopReason::kShortenSlice)) {
    return true;
  }
  if (shorten_slice && shorten_slice->Reached(core.Monitor().NodeCount(), stats.shorten_search_calls)) {
    stops.Set(PvStopReason::kShortenSlice);
    return true;
  }
  // 初回の反復0の追加局所sliceは全体call予算を新設せず、その分枝枠だけを検査する。
  if ((!shorten_budget_active && shorten_slice) || stats.shorten_search_calls < shorten_search_call_limit) {
    return false;
  }
  stops.Set(PvStopReason::kShorten);
  return true;
}

PvConstructionSession::ScopedResolveLimits::ScopedResolveLimits(PvConstructionSession& session,
                                                                std::uint64_t call_limit,
                                                                std::uint64_t read_limit,
                                                                HitPolicy hit_policy)
    : session_{session},
      previous_call_limit_{session.resolve_mate_call_limit},
      previous_read_limit_{session.tt_witness_read_limit},
      previous_stops_{session.stops},
      hit_policy_{hit_policy} {
  session_.resolve_mate_call_limit = call_limit;
  session_.tt_witness_read_limit = read_limit;
  if (hit_policy_ != HitPolicy::kKeep) {
    session_.stops.Set(PvStopReason::kResolveMateCalls, false);
    session_.stops.Set(PvStopReason::kTtWitnessReads, false);
  }
}

PvConstructionSession::ScopedResolveLimits::~ScopedResolveLimits() {
  if (hit_policy_ == HitPolicy::kRestoreOuter) {
    const bool outer_call_hit = session_.stops.Has(PvStopReason::kResolveMateCalls) &&
                                session_.stats.or_calls + session_.stats.and_calls >= previous_call_limit_;
    const bool outer_read_hit = session_.stops.Has(PvStopReason::kTtWitnessReads) &&
                                session_.stats.tt_witness_read_calls >= previous_read_limit_;
    session_.stops.Set(PvStopReason::kResolveMateCalls,
                       previous_stops_.Has(PvStopReason::kResolveMateCalls) || outer_call_hit);
    session_.stops.Set(PvStopReason::kTtWitnessReads,
                       previous_stops_.Has(PvStopReason::kTtWitnessReads) || outer_read_hit);
  }
  session_.resolve_mate_call_limit = previous_call_limit_;
  session_.tt_witness_read_limit = previous_read_limit_;
}

PvConstructionSession::ScopedShortenSlice::ScopedShortenSlice(PvConstructionSession& session,
                                                              std::optional<PvWorkBudget::Share> slice,
                                                              bool active,
                                                              std::optional<PvWorkBudget::Share> pending)
    : session_{active ? &session : nullptr},
      previous_slice_{session.shorten_slice},
      previous_pending_{session.shorten_pending_slice},
      previous_slice_stopped_{session.stops.Has(PvStopReason::kShortenSlice)} {
  if (session_) {
    if (slice) {
      session_->shorten_slice = slice;
      session_->stops.Set(PvStopReason::kShortenSlice, false);
    }
    if (pending) {
      session_->shorten_pending_slice = pending;
    }
  }
}

PvConstructionSession::ScopedShortenSlice::~ScopedShortenSlice() {
  if (!session_) {
    return;
  }
  session_->shorten_slice = previous_slice_;
  session_->shorten_pending_slice = previous_pending_;
  session_->stops.Set(PvStopReason::kShortenSlice, previous_slice_stopped_);
}

namespace {
/// 完成鎖の局所修復の間だけ、ResolveMate の call 数と TT witness の read 数の上限を絞る RAII scope を作る。
PvConstructionSession::ScopedResolveLimits MakeRepairResolveLimits(PvConstructionSession& session) {
  return {session,
          std::min(session.resolve_mate_call_limit, add_sat(session.stats.or_calls + session.stats.and_calls,
                                                            PvWorkBudget::Default(PvLimit::kSeedReserveNodes))),
          // 完成済み PV 鎖の選択不一致1件を、その場で修復するときの追加 TT reader 上限。
          std::min(session.tt_witness_read_limit, add_sat(session.stats.tt_witness_read_calls, kPvStageLimit)),
          PvConstructionSession::ScopedResolveLimits::HitPolicy::kRestoreOuter};
}

void RecordTtWitnessReselection(PvConstructionSession& session,
                                const Node& n,
                                MateLen len,
                                Move previous_move,
                                Move next_move) {
  const TtWitnessReadKey key{n.BoardKey(), n.GetPathKey(), n.OrHand(), n.GetDepth(), len};
  if (session.tt_witness_reselection_records.size() >= kPvTableCapacity &&
      session.tt_witness_reselection_records.find(key) == session.tt_witness_reselection_records.end()) {
    return;
  }
  auto& record = session.tt_witness_reselection_records[key];
  ++record.count;
  if (record.sfen.empty()) {
    record.sfen = n.Pos().sfen();
  }
  record.previous_move = previous_move;
  record.next_move = next_move;
}

class TtWitnessReadScope {
 public:
  TtWitnessReadScope(PvConstructionSession& session, TtWitnessReadKey key) : session_{session}, key_{key} {
    session_.witness.active_tt_witness_reads.push_back(key_);
  }

  ~TtWitnessReadScope() {
    assert(!session_.witness.active_tt_witness_reads.empty());
    assert(session_.witness.active_tt_witness_reads.back() == key_);
    session_.witness.active_tt_witness_reads.pop_back();
    if (!success_) {
      RecordTtWitnessFailure(session_, key_);
    }
  }

  void Succeed() { success_ = true; }

 private:
  PvConstructionSession& session_;
  TtWitnessReadKey key_;
  bool success_{false};
};

bool VisitExactParentEntry(const Node& n,
                           const LookupEntry& parent_lookup,
                           const tt::Context& context,
                           const tt::EntrySnapshot& entry,
                           std::optional<Move>& parent_move,
                           bool& ambiguous_move,
                           bool require_complete) {
  if (!entry.IsProven() || entry.GetHand() != parent_lookup.hand || entry.ProvenLen() != parent_lookup.len ||
      entry.Unused() != parent_lookup.unused || (require_complete && !entry.IsPvChainComplete()) ||
      (!require_complete && entry.IsProtected(context.protection_generation) != parent_lookup.resolved)) {
    return true;
  }

  const Move move = entry.PvMove16() != Move16{MOVE_NONE} ? n.Pos().to_move(entry.PvMove16()) : MOVE_NONE;
  if (!IsUsablePvMove(n, move)) {
    return true;
  }
  if (parent_move && *parent_move != move) {
    ambiguous_move = true;
    return false;
  }
  parent_move = move;
  return true;
}
}  // namespace

RedundantInterpositionRemovalResult ResolveStage::OrderAndCandidates(Node& n,
                                                                     const std::vector<ResolveCandidate>& source,
                                                                     std::vector<ResolveCandidate>& ordered,
                                                                     PvConstructionSession& session,
                                                                     bool restore_materialized) {
  ordered = source;
  const std::uint64_t virtual_search_start_nodes = core_.Monitor().NodeCount();
  interposition_.MarkInvalidInterpositions(n, ordered, session);
  if (core_.Monitor().NodeCount() != virtual_search_start_nodes) {
    AdvanceTtWitnessEpoch(session);
  }
  if (restore_materialized) {
    RestoreMaterializedResolveCandidates(source, ordered);
  }
  SortResolveCandidates(ordered, PreferResolveMateAndCandidate);
  // 構築の分類(ClassifyAndResponses)と同じく、返却則で読んだ手数で無駄合を判定する。判定がずれると、構築で残した
  // 打合を読み直しで除き、TT に残った古い短い手順へ戻る(v6 unsound 3485 の P*4e)。
  interposition_.TightenKeptDropsByRetSq(n, ordered, session);
  interposition_.TightenValidRepliesForRedundancy(n, ordered, session, /*read_proofs=*/false);
  const auto removal = RemoveRedundantInterpositions(ordered, &session.stats);
  interposition_.PreferRetSqExactTiedReply(n, ordered, session);
  return removal;
}

std::optional<MateResolution> ResolveStage::ReadCompletePvChainCached(Node& n,
                                                                      const LookupEntry& expected_lookup,
                                                                      PvConstructionSession& session) {
  if (core_.PvTt().StrictDisplay().reconstruct) {
    return std::nullopt;  // 局所max_lenの短い省略chainで、元上界内のstrict seedを隠さない。
  }
  const CompleteChainReadKey key{n.BoardKey(), n.OrHand(), expected_lookup.hand, expected_lookup.len,
                                 expected_lookup.unused};
  if (session.complete_chain_failures.find(key) != session.complete_chain_failures.end()) {
    return std::nullopt;
  }

  auto result = ReadCompletePvChain(n, expected_lookup, session);
  if (result) {
  } else if (!core_.ShouldStop() && !session.complete_chain_rejected &&
             (session.complete_chain_failures.size() < kPvTableCapacity ||
              session.complete_chain_failures.find(key) != session.complete_chain_failures.end())) {
    session.complete_chain_failures.insert(key);
  }
  return result;
}

// p99 しきい値導入時点で超過している既存関数 (複雑度=142, lines=290, statements=239, nest=6)。分割は行わない。
// NOLINTNEXTLINE(readability-function-cognitive-complexity,readability-function-size)
std::optional<MateResolution> ResolveStage::ReadCompletePvChain(Node& n,
                                                                const LookupEntry& expected_lookup,
                                                                PvConstructionSession& session) {
  // 修復再帰中の監査抑制を、復帰後の別contextへ持ち越さない。
  const bool previous_audit_suspended = session.complete_chain_selection_audit_suspended;
  const auto audit_context = WitnessContext(n);
  session.complete_chain_selection_audit_suspended =
      std::find(session.witness.active_complete_chain_selection_repairs.begin(),
                session.witness.active_complete_chain_selection_repairs.end(),
                audit_context) != session.witness.active_complete_chain_selection_repairs.end();
  const auto restore_audit =
      Defer([&] { session.complete_chain_selection_audit_suspended = previous_audit_suspended; });
  if (core_.ShouldStop()) {
    return std::nullopt;
  }
  if (const auto proof = core_.PvTt().LookupCertifiedRepairSeed(n, expected_lookup.len)) {
    return proof;
  }
  if (n.GetDepth() >= kMaxDepthFromRoot || expected_lookup.pn != 0 || !expected_lookup.resolved ||
      expected_lookup.len < MateLen::Zero()) {
    return std::nullopt;
  }

  if (expected_lookup.len == MateLen::Zero()) {
    bool found_complete_terminal = false;
    core_.Tt().ForEachEntry(n, [&](const tt::Context&, const tt::EntrySnapshot& entry, std::size_t) {
      if (entry.IsProven() && entry.GetHand() == expected_lookup.hand && entry.ProvenLen() == MateLen::Zero() &&
          entry.Unused() == expected_lookup.unused && entry.IsPvChainComplete()) {
        found_complete_terminal = true;
        return false;
      }
      return true;
    });
    return found_complete_terminal ? std::optional<MateResolution>{MakeTerminalResolution(expected_lookup)}
                                   : std::nullopt;
  }

  const auto parent_record = LookupCompleteExactParentRecord(n, expected_lookup);
  if (!parent_record || n.RepetitionStartAfter(parent_record->move)) {
    return std::nullopt;
  }

  const auto invalidate_stale_complete_chain = [&] {
    if (core_.ShouldStop() || session.ResolveLimitHit()) {
      return;
    }
    if (core_.Tt().ClearPvChainComplete(n, expected_lookup.hand, expected_lookup.len, expected_lookup.unused)) {
      session.complete_chain_invalidated = true;
      AdvanceTtWitnessEpoch(session);
    }
  };
  // 子は値で受け取る。ResolveCandidates は n の深さの候補表を作り直すので、その表の要素への参照は無効になる。
  const auto reconstruct_parent = [&](Move move, NodeValue child_update,
                                      // NOLINTNEXTLINE(performance-unnecessary-value-param)
                                      PvNodePtr<const PvWitnessNode> child_witness) -> std::optional<MateResolution> {
    ++session.stats.complete_chain_reconstruct_attempts;
    std::vector<ResolveCandidate>& refreshed_candidates = ResolveCandidates(n, session.scratch);
    if (refreshed_candidates.empty()) {
      return std::nullopt;
    }
    core_.PvTt().LookupResolveCandidatesFromTt(n, refreshed_candidates, session);
    const auto repaired = std::find_if(refreshed_candidates.begin(), refreshed_candidates.end(),
                                       [&](const ResolveCandidate& candidate) { return candidate.move == move; });
    if (repaired == refreshed_candidates.end()) {
      return std::nullopt;
    }
    static_cast<NodeValue&>(repaired->lookup) = child_update;
    repaired->witness = child_witness;
    repaired->has_witness = HasCompleteWitness(child_update, child_witness);
    repaired->witness_missing = !repaired->has_witness;

    NodeValue parent_update;
    if (n.GetNodeType() == NodeType::kOrNode) {
      SortResolveCandidates(refreshed_candidates, PreferTtPvOrCandidate);
      const auto selected =
          std::find_if(refreshed_candidates.begin(), refreshed_candidates.end(), [&](const ResolveCandidate& item) {
            return item.lookup.pn == 0 && !(expected_lookup.len == MateLen{1} && item.lookup.len != MateLen::Zero());
          });
      if (selected == refreshed_candidates.end() || selected->move != move || !selected->has_witness) {
        if (selected != refreshed_candidates.end() && selected->move != move) {
          RecordTtWitnessReselection(session, n, expected_lookup.len, move, selected->move);
        }
        return std::nullopt;
      }
      parent_update = MakeProvenOrNodeValue(n, move, selected->lookup);
    } else {
      std::vector<ResolveCandidate> ordered_candidates;
      const RedundantInterpositionRemovalResult removal =
          OrderAndCandidates(n, refreshed_candidates, ordered_candidates, session, /*restore_materialized=*/false);
      const auto selected = std::find_if(ordered_candidates.begin(), ordered_candidates.end(),
                                         [](const ResolveCandidate& item) { return item.lookup.pn == 0; });
      if (selected == ordered_candidates.end() || selected->move != move || !selected->has_witness) {
        if (selected != ordered_candidates.end() && selected->move != move) {
          RecordTtWitnessReselection(session, n, expected_lookup.len, move, selected->move);
        }
        return std::nullopt;
      }
      const auto proof_hand = MakeAndProofHand(n, ordered_candidates, removal.invalid_drop_removed);
      if (!proof_hand) {
        return std::nullopt;
      }
      parent_update =
          MakeAndNodeValue(n, selected->lookup, *proof_hand, selected->lookup.len + 1, removal.invalid_drop_removed);
    }

    auto resolution = PrependPvWitness(n, parent_update, move, child_witness);
    if (!resolution.has_witness) {
      return std::nullopt;
    }
    if (expected_lookup.hand != parent_update.hand &&
        core_.Tt().ClearPvChainComplete(n, expected_lookup.hand, expected_lookup.len, expected_lookup.unused)) {
      session.complete_chain_invalidated = true;
    }
    core_.PvTt().StoreNodeValue(n, move, parent_update, /*pv_chain_complete=*/true,
                                /*replace_complete=*/true);
    AdvanceTtWitnessEpoch(session);
    ++session.stats.complete_chain_reconstruct_hits;
    TracePvRootReturn(core_.Reporter(), core_.Env(), n, __func__, __LINE__);
    return resolution;
  };

  if (!session.complete_chain_selection_audit_suspended) {
    std::vector<ResolveCandidate>& candidates = ResolveCandidates(n, session.scratch);
    if (candidates.empty()) {
      ++session.stats.complete_chain_selection_rejections;
      invalidate_stale_complete_chain();
      session.complete_chain_selection_audit_suspended = true;
      session.complete_chain_rejected = true;
      return std::nullopt;
    }
    core_.PvTt().LookupResolveCandidatesFromTt(n, candidates, session);

    std::optional<Move> selected_move;
    if (n.GetNodeType() == NodeType::kOrNode) {
      const auto select = [&](std::vector<ResolveCandidate>& items) -> std::optional<Move> {
        SortResolveCandidates(items, PreferTtPvOrCandidate);
        const auto selected = std::find_if(items.begin(), items.end(), [&](const ResolveCandidate& candidate) {
          return candidate.lookup.pn == 0 &&
                 !(expected_lookup.len == MateLen{1} && candidate.lookup.len != MateLen::Zero());
        });
        return selected != items.end() ? std::optional<Move>{selected->move} : std::nullopt;
      };
      selected_move = select(candidates);
      // 短縮が完成鎖へ書けずに隠した短い証明を子の値に重ねて、鎖の手が選ばれるなら鎖のまま読む。
      // 鎖の手の TT の値は短縮前の長いままなので、重ねないと別の手を選んで局所修復へ進み、失敗して枠を使い切る。
      if (selected_move && *selected_move != parent_record->move && !core_.PvTt().ShortenStore().hidden.empty()) {
        std::vector<ResolveCandidate> with_hidden = candidates;
        for (ResolveCandidate& candidate : with_hidden) {
          if (candidate.lookup.pn != 0) {
            continue;
          }
          const auto hidden =
              core_.PvTt().LookupHiddenShortProof(n.BoardKeyAfter(candidate.move), n.OrHandAfter(candidate.move));
          if (hidden &&
              ComparePvCandidate(PvSide::kAttacker, hidden->len, hidden->effective_unused, candidate.lookup.len,
                                 candidate.lookup.effective_unused) == PvOrder::kLhsBetter) {
            const bool resolved = candidate.lookup.resolved;
            candidate.lookup = *hidden;
            candidate.lookup.resolved = resolved;
          }
        }
        if (select(with_hidden) == parent_record->move) {
          selected_move = parent_record->move;
        }
      }
    } else {
      std::vector<ResolveCandidate> ordered_candidates;
      OrderAndCandidates(n, candidates, ordered_candidates, session, /*restore_materialized=*/false);
      const auto selected = std::find_if(ordered_candidates.begin(), ordered_candidates.end(),
                                         [](const ResolveCandidate& candidate) { return candidate.lookup.pn == 0; });
      if (selected != ordered_candidates.end()) {
        selected_move = selected->move;
      }
    }
    if (!selected_move || *selected_move != parent_record->move) {
      ++session.stats.complete_chain_selection_rejections;
      if (session.witness.active_complete_chain_selection_repairs.size() >= kMaxDepthFromRoot) {
        session.complete_chain_rejected = true;
        return std::nullopt;
      }
      session.witness.active_complete_chain_selection_repairs.push_back(audit_context);
      const auto pop_audit_context = Defer([&] { session.witness.active_complete_chain_selection_repairs.pop_back(); });
      session.complete_chain_selection_audit_suspended = true;
      {
        // TT候補の欠落は不詰証明ではない。同じ有限修復枠で通常ResolveMateにも照会する。
        if (selected_move) {
          RecordTtWitnessReselection(session, n, expected_lookup.len, parent_record->move, *selected_move);
        }
        const auto selected = std::find_if(
            candidates.begin(), candidates.end(),
            [&](const ResolveCandidate& candidate) { return selected_move && candidate.move == *selected_move; });
        std::optional<MateResolution> repaired_parent;
        {
          const auto repair_budget = MakeRepairResolveLimits(session);
          const bool repaired = selected != candidates.end() && EnsureResolveCandidateWitness(n, *selected, session);
          if (repaired) {
            repaired_parent = reconstruct_parent(selected->move, selected->lookup, selected->witness);
          }
          if (!repaired_parent && !core_.ShouldStop() && !session.ResolveLimitHit() &&
              !session.complete_chain_rejected) {
            // 選択監査で食い違った古い完成鎖の印を落としてから再構築し、新しい完成鎖で置換できるようにする。
            invalidate_stale_complete_chain();
            repaired_parent = n.GetNodeType() == NodeType::kOrNode
                                  ? ResolveMateOr(n, expected_lookup.len, session, true)
                                  : ResolveMateAnd(n, expected_lookup.len, session, true);
          }
        }
        if (repaired_parent) {
          const NodeValue old_update = expected_lookup;
          if (selected_move && n.GetNodeType() == NodeType::kAndNode && session.repair_scope &&
              repaired_parent->has_witness && repaired_parent->witness &&
              repaired_parent->witness->GetMove() == *selected_move &&
              SamePvProof(old_update, repaired_parent->update) && !core_.ShouldStop() && !session.ResolveLimitHit()) {
            auto witness = MakePvMemoryOwned<PvWitnessNode>(sizeof(PvWitnessNode) + 96, *repaired_parent->witness);
            if (!witness) {
              return std::nullopt;
            }
            if (!witness->SetRepair(MakePvMemoryOwned<PvSelectionRepair>(
                    sizeof(PvSelectionRepair) + 96,
                    PvSelectionRepair{session.repair_scope, WitnessContext(n), old_update, repaired_parent->update,
                                      parent_record->move, *selected_move}))) {
              return std::nullopt;
            }
            if (!witness->Repair()) {
              return std::nullopt;
            }
            repaired_parent->witness = std::move(witness);
          }
          if (repaired_parent->update.len < old_update.len) {
            ++session.shortened_complete_proofs;
          }
          TracePvRootReturn(core_.Reporter(), core_.Env(), n, __func__, __LINE__);
          return repaired_parent;
        }
        invalidate_stale_complete_chain();
        ++session.stats.complete_chain_local_repair_failures;
      }
      session.complete_chain_rejected = true;
      return std::nullopt;
    }
  }

  std::optional<LookupEntry> child_lookup;
  std::optional<MateResolution> child_result;
  bool child_repair_failed = false;
  {
    const auto move_scope = n.DoMoveScoped(parent_record->move);
    child_lookup = core_.PvTt().LookupCompletePvEntry(n, expected_lookup.len - 1);
    if (child_lookup) {
      child_result = ReadCompletePvChain(n, *child_lookup, session);
    }
    if (!child_result && !session.complete_chain_rejected && !core_.ShouldStop()) {
      child_result = n.GetNodeType() == NodeType::kOrNode ? ResolveMateOr(n, expected_lookup.len - 1, session, true)
                                                          : ResolveMateAnd(n, expected_lookup.len - 1, session, true);
      if (!child_result) {
        ++session.stats.complete_chain_local_repair_failures;
        child_repair_failed = true;
        session.complete_chain_rejected = true;
      }
    }
  }
  if (!child_result) {
    if (child_repair_failed) {
      invalidate_stale_complete_chain();
    }
    return std::nullopt;
  }
  if (!child_lookup || !IsSameNodeValue(child_result->update, *child_lookup)) {
    if (const auto reconstructed =
            reconstruct_parent(parent_record->move, child_result->update, child_result->witness)) {
      TracePvRootReturn(core_.Reporter(), core_.Env(), n, __func__, __LINE__);
      return reconstructed;
    }
    std::optional<MateResolution> reconstructed;
    {
      const auto repair_budget = MakeRepairResolveLimits(session);
      // 古い完成鎖の印を落としてから再構築し、新しい完成鎖で置換できるようにする。
      invalidate_stale_complete_chain();
      reconstructed = n.GetNodeType() == NodeType::kOrNode ? ResolveMateOr(n, expected_lookup.len, session, true)
                                                           : ResolveMateAnd(n, expected_lookup.len, session, true);
    }
    if (!reconstructed) {
      ++session.stats.complete_chain_local_repair_failures;
      session.complete_chain_rejected = true;
    }
    TracePvRootReturn(core_.Reporter(), core_.Env(), n, __func__, __LINE__);
    return reconstructed;
  }
  TracePvRootReturn(core_.Reporter(), core_.Env(), n, __func__, __LINE__);
  return PrependPvWitness(n, expected_lookup, parent_record->move, child_result->witness);
}

MateResolution ResolveStage::StopAtAncestorLimit(const Node& n, Move move, const NodeValue& update) {
  // 保護すると、後で最短まで解決するときに解決済みとして扱われる。
  const tt::SearchResult bound = MakeSearchResult(update, move);
  core_.Tt().StoreProvenForPv(n, bound, /*is_protected=*/false);
  core_.PvTt().RecordHiddenShortProof(n, bound);
  MateResolution resolution = MakeNonWitnessResolution(update);
  resolution.stopped_by_ancestor_limit = true;
  return resolution;
}

int ResolveStage::ReplyLimitEndPly(const Node& n,
                                   const std::vector<ResolveCandidate>& all,
                                   const std::vector<ResolveCandidate>& kept,
                                   const PvConstructionSession& session,
                                   int ancestor_limit_end_ply) {
  return session.resolve.budget_retry ? NegligibleReplyEndPly(n.GetDepth(), all, kept, ancestor_limit_end_ply) : 0;
}

bool ResolveStage::EnsureResolveCandidateWitness(Node& n,
                                                 ResolveCandidate& candidate,
                                                 PvConstructionSession& session,
                                                 int ancestor_limit_end_ply) {
  if (candidate.lookup.pn != 0 || !IsUsablePvMove(n, candidate.move)) {
    return false;
  }
  if (candidate.has_witness) {
    return true;
  }

  const NodeType parent_type = n.GetNodeType();
  std::optional<MateResolution> child_result;
  {
    const auto move_scope = n.DoMoveScoped(candidate.move);
    child_result = ReadCompletePvChainCached(n, candidate.lookup, session);
    if (!child_result && !session.complete_chain_rejected) {
      child_result = parent_type == NodeType::kOrNode
                         ? ResolveMateAnd(n, candidate.lookup.len, session, true, ancestor_limit_end_ply)
                         : ResolveMateOr(n, candidate.lookup.len, session, true, ancestor_limit_end_ply);
    }
  }
  if (!child_result) {
    candidate.witness_missing = true;
    return false;
  }

  AdoptResolution(candidate, *child_result);
  const bool stopped = candidate.stopped_by_ancestor_limit;
  candidate.lookup.resolved = !stopped && candidate.lookup.repetition_start >= kMaxDepthFromRoot;
  candidate.witness_missing = !stopped && candidate.lookup.pn == 0 && !candidate.has_witness;
  return candidate.has_witness && candidate.lookup.pn == 0;
}

bool ResolveStage::ReadPvWitnessThroughCandidate(Node& n, ResolveCandidate& candidate, PvConstructionSession& session) {
  if (candidate.has_witness) {
    return true;
  }
  if (candidate.lookup.pn != 0 || !IsUsablePvMove(n, candidate.move) || n.RepetitionStartAfter(candidate.move)) {
    candidate.witness_missing = true;
    return false;
  }

  const NodeType parent_type = n.GetNodeType();
  // 子の読み直しと、その後の witness 要求の ResolveMate がどちらも失敗した子へは、別の経路から来ても降りない。
  const std::tuple<Key, std::uint64_t, MateLen, bool, bool> through_key{
      n.BoardKeyAfter(candidate.move), static_cast<std::uint64_t>(n.OrHandAfter(candidate.move)), candidate.lookup.len,
      true, parent_type != NodeType::kOrNode};
  if (session.tt_witness_through_failures.count(through_key) != 0) {
    ++session.stats.tt_witness_through_failure_hits;
    candidate.witness_missing = true;
    return false;
  }

  ++session.stats.tt_witness_materializations;
  std::optional<MateResolution> child_result;
  bool fallback_ran = false;
  bool depends_on_ancestors = false;
  {
    const auto move_scope = n.DoMoveScoped(candidate.move);
    const std::size_t repetition_mark = n.BeginRepetitionScope();
    child_result = ReadPvWitnessFromTtImpl(n, candidate.lookup.len, session);
    if (!child_result && !core_.ShouldStop() && !session.ResolveLimitHit()) {
      fallback_ran = true;
      child_result = parent_type == NodeType::kOrNode ? ResolveMateAnd(n, candidate.lookup.len, session, true)
                                                      : ResolveMateOr(n, candidate.lookup.len, session, true);
    }
    depends_on_ancestors = !n.EndRepetitionScope(repetition_mark).empty();
  }
  if (!child_result || !child_result->has_witness) {
    // 停止や予算切れ、子より浅い祖先との千日手による失敗は子の性質ではないので記録しない。
    if (fallback_ran && !core_.ShouldStop() && !session.ResolveLimitHit() && !depends_on_ancestors) {
      session.tt_witness_through_failures.insert(through_key);
    }
    candidate.witness_missing = true;
    return false;
  }

  static_cast<NodeValue&>(candidate.lookup) = child_result->update;
  candidate.witness = child_result->witness;
  candidate.has_witness = true;
  candidate.witness_missing = false;
  const TtWitnessNodeKey child_key = TtWitnessChildKey(n, candidate.move);
  if (session.tt_witness_materialized_lookups.size() < kPvTableCapacity ||
      session.tt_witness_materialized_lookups.find(child_key) != session.tt_witness_materialized_lookups.end()) {
    session.tt_witness_materialized_lookups[child_key] = candidate.lookup;
  }
  return true;
}

std::optional<MateResolution> ResolveStage::ReadPvWitnessFromTt(Node& n, MateLen len, PvConstructionSession& session) {
  session.tt_witness_materialized_lookups.clear();
  return ReadPvWitnessFromTtImpl(n, len, session);
}

bool ResolveStage::SearchAndUpdateCandidates(Node& n,
                                             std::vector<ResolveCandidate>& candidates,
                                             MateLen child_max_len,
                                             PvConstructionSession& session) {
  SortResolveCandidates(candidates, PreferResolveMateAndCandidate);
  while (!core_.ShouldStop() && !candidates.empty()) {
    const auto skips = interposition_.FindInferredDropSkips(n, candidates, session);
    if (core_.ShouldStop()) {
      return false;
    }
    const auto selected = std::find_if(candidates.begin(), candidates.end(), [&](const auto& item) {
      return std::find(skips.begin(), skips.end(), item.move) == skips.end();
    });
    if (selected == candidates.end()) {
      return true;
    }
    ResolveCandidate& candidate = *selected;
    if (candidate.lookup.pn == 0) {
      return true;
    }
    if (candidate.lookup.dn == 0) {
      return false;
    }

    const Move move = candidate.move;
    const auto previous_pn = candidate.lookup.pn;
    const auto previous_dn = candidate.lookup.dn;
    const auto previous_len = candidate.lookup.len;
    const SearchThresholds thresholds{kInfinitePnDn, kInfinitePnDn};
    {
      const auto move_scope = n.DoMoveScoped(move);
      candidate.lookup = core_.ProbeOr(n, child_max_len, thresholds, session);
    }
    const bool unchanged = candidate.lookup.pn == previous_pn && candidate.lookup.dn == previous_dn &&
                           candidate.lookup.len == previous_len;
    SortResolveCandidates(candidates, PreferResolveMateAndCandidate);
    if (unchanged) {
      break;
    }
  }

  return !core_.ShouldStop() && !candidates.empty() && candidates.front().lookup.pn == 0;
}

// p99 しきい値導入時点で超過している既存関数 (lines=222, statements=200)。分割は行わない。
// NOLINTNEXTLINE(readability-function-size)
std::optional<MateResolution> ResolveStage::ReadPvWitnessFromTtImpl(Node& n,
                                                                    MateLen len,
                                                                    PvConstructionSession& session) {
  if (session.TtWitnessReadsExhausted()) {
    session.stops.Set(PvStopReason::kTtWitnessReads);
    return std::nullopt;
  }
  ++session.stats.tt_witness_read_calls;
  if (core_.ShouldStop() || n.GetDepth() >= kMaxDepthFromRoot || len < MateLen::Zero()) {
    return std::nullopt;
  }

  if (const auto proof = core_.PvTt().LookupCertifiedRepairSeed(n, len)) {
    return proof;
  }

  const TtWitnessReadKey key{n.BoardKey(), n.GetPathKey(), n.OrHand(), n.GetDepth(), len};
  if (std::find(session.witness.active_tt_witness_reads.begin(), session.witness.active_tt_witness_reads.end(), key) !=
      session.witness.active_tt_witness_reads.end()) {
    return std::nullopt;
  }
  if (const auto failure = session.witness.tt_witness_failures.find(TtWitnessFailureKey(key));
      failure != session.witness.tt_witness_failures.end() && failure->second == session.tt_witness_epoch) {
    return std::nullopt;
  }
  TtWitnessReadScope read_scope{session, key};

  if (const auto complete_lookup = core_.PvTt().LookupCompletePvEntry(n, len, /*exact_len=*/false)) {
    if (const auto complete = ReadCompletePvChainCached(n, *complete_lookup, session)) {
      read_scope.Succeed();
      TracePvRootReturn(core_.Reporter(), core_.Env(), n, __func__, __LINE__);
      return complete;
    }
    if (session.complete_chain_rejected) {
      read_scope.Succeed();
      return std::nullopt;
    }
  }

  if (len == MateLen::Zero() && IsTerminalMateNode(n)) {
    const NodeValue update = MakeTerminalEntry(n, /*proof_by_invalid_drop=*/false);
    core_.PvTt().StoreNodeValue(n, MOVE_NONE, update, /*pv_chain_complete=*/true);
    AdvanceTtWitnessEpoch(session);
    read_scope.Succeed();
    TracePvRootReturn(core_.Reporter(), core_.Env(), n, __func__, __LINE__);
    return MakeTerminalResolution(update);
  }

  std::vector<ResolveCandidate>& candidates = ResolveCandidates(n, session.scratch);
  if (candidates.empty()) {
    return std::nullopt;
  }
  core_.PvTt().LookupResolveCandidatesFromTt(n, candidates, session);

  if (n.GetNodeType() == NodeType::kOrNode) {
    Move previous_selected_move = MOVE_NONE;
    while (!core_.ShouldStop()) {
      SortResolveCandidates(candidates, PreferTtPvOrCandidate);
      const auto selected = std::find_if(candidates.begin(), candidates.end(), [&](const ResolveCandidate& candidate) {
        return !candidate.witness_missing && candidate.lookup.pn == 0 &&
               !(len == MateLen{1} && candidate.lookup.len != MateLen::Zero());
      });
      if (selected == candidates.end()) {
        return std::nullopt;
      }
      if (previous_selected_move != MOVE_NONE && previous_selected_move != selected->move) {
        RecordTtWitnessReselection(session, n, len, previous_selected_move, selected->move);
      }
      previous_selected_move = selected->move;

      if (!selected->has_witness) {
        const Move selected_move = selected->move;
        ReadPvWitnessThroughCandidate(n, *selected, session);
        if (!selected->has_witness) {
          continue;
        }

        SortResolveCandidates(candidates, PreferTtPvOrCandidate);
        const auto refreshed =
            std::find_if(candidates.begin(), candidates.end(), [&](const ResolveCandidate& candidate) {
              return !candidate.witness_missing && candidate.lookup.pn == 0 &&
                     !(len == MateLen{1} && candidate.lookup.len != MateLen::Zero());
            });
        if (refreshed == candidates.end()) {
          return std::nullopt;
        }
        if (refreshed->move != selected_move) {
          RecordTtWitnessReselection(session, n, len, selected_move, refreshed->move);
        }
        continue;
      }

      const NodeValue update = MakeProvenOrNodeValue(n, selected->move, selected->lookup);
      auto resolution = PrependPvWitness(n, update, selected->move, selected->witness);
      if (!resolution.has_witness) {
        return std::nullopt;
      }
      core_.PvTt().StoreNodeValue(n, selected->move, update, /*pv_chain_complete=*/true);
      AdvanceTtWitnessEpoch(session);
      read_scope.Succeed();
      TracePvRootReturn(core_.Reporter(), core_.Env(), n, __func__, __LINE__);
      return resolution;
    }
    return std::nullopt;
  }

  const MateLen child_max_len = len > MateLen::Zero() ? len - 1 : MateLen::Zero();
  const std::uint64_t search_start_nodes = core_.Monitor().NodeCount();
  if (!SearchAndUpdateCandidates(n, candidates, child_max_len, session)) {
    if (core_.Monitor().NodeCount() != search_start_nodes) {
      AdvanceTtWitnessEpoch(session);
    }
    return std::nullopt;
  }
  if (core_.Monitor().NodeCount() != search_start_nodes) {
    AdvanceTtWitnessEpoch(session);
  }

  Move previous_selected_move = MOVE_NONE;
  while (!core_.ShouldStop()) {
    std::vector<ResolveCandidate> ordered_candidates;
    auto removal = OrderAndCandidates(n, candidates, ordered_candidates, session, /*restore_materialized=*/true);
    if (ordered_candidates.empty()) {
      const NodeValue update = MakeTerminalEntry(n, removal.invalid_drop_removed);
      core_.PvTt().StoreNodeValue(n, MOVE_NONE, update, /*pv_chain_complete=*/true);
      AdvanceTtWitnessEpoch(session);
      read_scope.Succeed();
      TracePvRootReturn(core_.Reporter(), core_.Env(), n, __func__, __LINE__);
      return MakeTerminalResolution(update);
    }

    // ANDでは TT の witness の読み直しの失敗を防御の除外理由にしない。最長候補が未完成なら旧PVを保持する。
    const auto ordered_selected =
        std::find_if(ordered_candidates.begin(), ordered_candidates.end(),
                     [](const ResolveCandidate& candidate) { return candidate.lookup.pn == 0; });
    if (ordered_selected == ordered_candidates.end() || ordered_selected->witness_missing) {
      return std::nullopt;
    }
    const auto selected = std::find_if(candidates.begin(), candidates.end(), [&](const ResolveCandidate& candidate) {
      return candidate.move == ordered_selected->move;
    });
    if (selected == candidates.end()) {
      return std::nullopt;
    }
    if (!IsSameProvenEntry(selected->lookup, ordered_selected->lookup)) {
      selected->lookup = ordered_selected->lookup;
      selected->witness.reset();
      selected->has_witness = false;
    }
    selected->invalid_interposition = ordered_selected->invalid_interposition;
    if (previous_selected_move != MOVE_NONE && previous_selected_move != selected->move) {
      RecordTtWitnessReselection(session, n, len, previous_selected_move, selected->move);
    }
    previous_selected_move = selected->move;

    if (!selected->has_witness) {
      const Move selected_move = selected->move;
      ReadPvWitnessThroughCandidate(n, *selected, session);
      if (!selected->has_witness) {
        continue;
      }

      const auto refreshed_removal =
          OrderAndCandidates(n, candidates, ordered_candidates, session, /*restore_materialized=*/true);
      removal = refreshed_removal;
      if (ordered_candidates.empty()) {
        const NodeValue update = MakeTerminalEntry(n, refreshed_removal.invalid_drop_removed);
        core_.PvTt().StoreNodeValue(n, MOVE_NONE, update, /*pv_chain_complete=*/true);
        AdvanceTtWitnessEpoch(session);
        read_scope.Succeed();
        TracePvRootReturn(core_.Reporter(), core_.Env(), n, __func__, __LINE__);
        return MakeTerminalResolution(update);
      }
      const auto refreshed_selected =
          std::find_if(ordered_candidates.begin(), ordered_candidates.end(),
                       [](const ResolveCandidate& candidate) { return candidate.lookup.pn == 0; });
      if (refreshed_selected == ordered_candidates.end() || refreshed_selected->witness_missing) {
        return std::nullopt;
      }
      if (refreshed_selected->move != selected_move) {
        RecordTtWitnessReselection(session, n, len, selected_move, refreshed_selected->move);
      }
      continue;
    }

    const auto proof_hand = MakeAndProofHand(n, ordered_candidates, removal.invalid_drop_removed);
    if (!proof_hand) {
      return std::nullopt;
    }
    const MateLen selected_len = selected->lookup.len + 1;
    const NodeValue update =
        MakeAndNodeValue(n, selected->lookup, *proof_hand, selected_len, removal.invalid_drop_removed);
    auto resolution = PrependPvWitness(n, update, selected->move, selected->witness);
    if (!resolution.has_witness) {
      return std::nullopt;
    }
    core_.PvTt().StoreNodeValue(n, selected->move, update, /*pv_chain_complete=*/true);
    AdvanceTtWitnessEpoch(session);
    read_scope.Succeed();
    TracePvRootReturn(core_.Reporter(), core_.Env(), n, __func__, __LINE__);
    return resolution;
  }
  return std::nullopt;
}

std::optional<ResolveStage::ExactParentRecord> ResolveStage::LookupCompleteExactParentRecord(
    const Node& n,
    const LookupEntry& expected_lookup) const {
  std::optional<Move> parent_move;
  bool ambiguous_move = false;
  core_.Tt().ForEachEntry(n, [&](const tt::Context& context, const tt::EntrySnapshot& entry, std::size_t) {
    return VisitExactParentEntry(n, expected_lookup, context, entry, parent_move, ambiguous_move,
                                 /*require_complete=*/true);
  });
  if (!parent_move || ambiguous_move) {
    return std::nullopt;
  }
  return ExactParentRecord{expected_lookup, *parent_move};
}

std::optional<ResolveStage::ExactParentRecord> ResolveStage::LookupExactParentRecord(const Node& n,
                                                                                     MateLen max_len) const {
  const auto parent_lookup = core_.PvTt().LookupBestEntry(n);
  if (!parent_lookup || parent_lookup->pn != 0 || parent_lookup->len != max_len) {
    return std::nullopt;
  }

  std::optional<Move> parent_move;
  bool ambiguous_move = false;
  core_.Tt().ForEachEntry(n, [&](const tt::Context& context, const tt::EntrySnapshot& entry, std::size_t) {
    return VisitExactParentEntry(n, *parent_lookup, context, entry, parent_move, ambiguous_move,
                                 /*require_complete=*/false);
  });
  if (!parent_move || ambiguous_move) {
    return std::nullopt;
  }
  return ExactParentRecord{*parent_lookup, *parent_move};
}

}  // namespace komori::search
