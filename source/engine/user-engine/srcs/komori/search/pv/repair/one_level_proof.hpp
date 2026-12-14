#ifndef KOMORI_SEARCH_PV_REPAIR_ONE_LEVEL_PROOF_HPP_
#define KOMORI_SEARCH_PV_REPAIR_ONE_LEVEL_PROOF_HPP_

#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "komori/common/pv_candidate_order.hpp"
#include "komori/search/pv/budget/work_budget.hpp"
#include "komori/search/pv/certificate/interposition_certificate.hpp"
#include "komori/search/pv/certificate/selection_compare.hpp"

namespace komori::search {
/// 共通外枠の中だけでphaseを切替える。checkpointをread課金に数えない。
class PvOneLevelBudget {
 public:
  enum class Phase { kDiscover, kAcquire, kFinalize };
  PvOneLevelBudget(std::function<bool()> checkpoint,
                   std::function<std::uint64_t()> elapsed,
                   std::function<std::uint64_t()> nodes,
                   std::uint64_t ms,
                   std::uint64_t node_limit,
                   std::uint64_t reads)
      : checkpoint_{std::move(checkpoint)},
        elapsed_{std::move(elapsed)},
        nodes_{std::move(nodes)},
        ms_{ms},
        node_limit_{node_limit},
        read_limit_{reads} {}
  bool Checkpoint() {
    stopped_ = stopped_ || !checkpoint_() || (!PvWorkBudget::Active() && elapsed_() >= ms_) || nodes_() >= node_limit_;
    if (stopped_) {
      return false;
    }
    if (phase_ == Phase::kAcquire &&
        ((!PvWorkBudget::Active() && elapsed_() >= ms_ - reserve_ms_) || nodes_() >= node_limit_ - reserve_nodes_)) {
      phase_exhausted_ = true;
    }
    if (phase_ == Phase::kAcquire && slice_active_ &&
        ((!PvWorkBudget::Active() && elapsed_() >= slice_ms_) || nodes_() >= slice_nodes_)) {
      phase_exhausted_ = true;
    }
    return !phase_exhausted_;
  }
  bool Read() {
    if (!Checkpoint()) {
      return false;
    }
    auto cap = phase_ == Phase::kAcquire ? read_limit_ - reserve_reads_ : read_limit_;
    if (phase_ == Phase::kAcquire && slice_active_) {
      cap = std::min(cap, slice_reads_);
    }
    if (reads_ >= cap) {
      phase_exhausted_ = true;
      return false;
    }
    ++reads_;
    return true;
  }
  bool Reserve(std::uint64_t reads, std::uint64_t nodes, std::uint64_t ms) {
    if (!Checkpoint() || !reads || !nodes || (!PvWorkBudget::Active() && (!ms || ms >= RemainingMs())) ||
        reads >= RemainingReads() || nodes >= RemainingNodes()) {
      return false;
    }
    reserve_reads_ = reads;
    reserve_nodes_ = nodes;
    reserve_ms_ = ms;
    return true;
  }
  void SetPhase(Phase phase) {
    phase_ = phase;
    phase_exhausted_ = false;  // phase局所枠だけ。外側の停止は解除しない。
    slice_active_ = false;
  }
  bool SetAcquireSlice(std::uint64_t reads, std::uint64_t nodes, std::uint64_t ms) {
    if (phase_ != Phase::kAcquire || slice_active_ || !Checkpoint() || !reads || !nodes ||
        (!PvWorkBudget::Active() && !ms)) {
      return false;
    }
    slice_reads_ = PvWorkBudget::End(reads_, std::min(reads, AcquireReads()));
    slice_nodes_ = PvWorkBudget::End(nodes_(), std::min(nodes, AcquireNodes()));
    slice_ms_ = PvWorkBudget::Active() ? 0 : PvWorkBudget::End(elapsed_(), std::min(ms, AcquireMs()));
    slice_active_ = true;
    return Checkpoint();
  }
  std::uint64_t Reads() const { return reads_; }
  std::uint64_t RemainingReads() const { return read_limit_ - std::min(read_limit_, reads_); }
  std::uint64_t RemainingNodes() const { return node_limit_ - std::min(node_limit_, nodes_()); }
  std::uint64_t RemainingMs() const { return PvWorkBudget::Active() ? 0 : ms_ - std::min(ms_, elapsed_()); }
  std::uint64_t AcquireReads() const {
    const auto remaining = RemainingReads() - std::min(RemainingReads(), reserve_reads_);
    return slice_active_ ? std::min(remaining, slice_reads_ - std::min(slice_reads_, reads_)) : remaining;
  }
  std::uint64_t AcquireNodes() const {
    const auto remaining = RemainingNodes() - std::min(RemainingNodes(), reserve_nodes_);
    return slice_active_ ? std::min(remaining, slice_nodes_ - std::min(slice_nodes_, nodes_())) : remaining;
  }
  std::uint64_t AcquireMs() const {
    const auto remaining = RemainingMs() - std::min(RemainingMs(), reserve_ms_);
    return slice_active_ ? std::min(remaining, slice_ms_ - std::min(slice_ms_, elapsed_())) : remaining;
  }
  bool Stopped() const { return stopped_; }

 private:
  std::function<bool()> checkpoint_;
  std::function<std::uint64_t()> elapsed_, nodes_;
  std::uint64_t ms_, node_limit_, read_limit_, reads_{}, reserve_reads_{}, reserve_nodes_{}, reserve_ms_{};
  Phase phase_{Phase::kDiscover};
  std::uint64_t slice_reads_{}, slice_nodes_{}, slice_ms_{};
  bool stopped_{}, phase_exhausted_{}, slice_active_{};
};

/// 所有Hの実辺から封印する。板/pathだけ一致する別持駒・履歴の証拠は照合しない。
struct PvOneLevelRequest {
  PvWitnessContext parent{}, native{}, adjusted{};
  std::string parent_sfen, native_sfen, adjusted_sfen;
  std::vector<Move> history, prefix;
  PvNodePtr<const PvProofCertificateNode> actual_parent, actual_child, native_proof;
  Move drop{MOVE_NONE}, capture{MOVE_NONE};
  MateLen cap{MateLen::Zero()}, fixed_baseline{MateLen::Zero()};
};

struct PvOneLevelStatus {
  const char* reason{"not_attempted"};
  bool attempted{}, evidence_ready{}, verified{}, improved{}, context_restored{};
  std::uint64_t requests{}, solver_calls{}, reads{}, discovery_reads{}, acquisition_reads{}, final_reads{};
  std::uint64_t reserved_reads{}, reserved_nodes{}, reserved_ms{}, reserve_bytes{}, provider_hits{};
  std::uint64_t max_ties{}, completed_count{};
  std::shared_ptr<const PvRuleProofNode> baseline, candidate;
  CertifiedRepairProbe leaf;
  // 選択は旧完成H/Bだけから一括封印。兄弟の新証拠を次の選択根拠にしない。
  std::array<std::shared_ptr<const PvOneLevelRequest>, 4> sealed;
  std::array<std::shared_ptr<const PvVirtualCaptureEvidence>, 4> completed;
  struct LeafSummary {
    MateLen height{MateLen::MaxLen()};
    const char* certificate_reason{"not_attempted"};
    std::uint64_t certificate_reads{};
  };
  std::array<LeafSummary, 4> leaves;
};

template <typename History>
inline bool PvOneLevelHistoryMatches(const Node& n, const History& expected) {
  const auto& current = n.MovesFromStart();
  return current.size() == expected.size() && std::equal(current.begin(), current.end(), expected.begin());
}

/// selectorは値の観測だけ。取得は完成した最初のroot合成の外で一度だけ行う。
template <typename CheckpointFn>
inline std::shared_ptr<PvOneLevelRequest> SealPvOneLevelRequest(Node& parent,
                                                                const PvInterpositionBatchEvidence& batch,
                                                                std::size_t index,
                                                                std::size_t root_history,
                                                                const CheckpointFn& checkpoint) {
  if (!checkpoint() || batch.context != detail::InterpositionProofContext(parent) ||
      batch.sfen != parent.Pos().sfen() || !PvOneLevelHistoryMatches(parent, batch.moves_from_start) ||
      !batch.actual_root || index >= batch.candidates.size()) {
    return nullptr;
  }
  const auto& row = batch.candidates[index];
  if (!row.actual_child || !row.child_rule_proof || row.child_rule_proof->actual_root != row.actual_child ||
      !is_drop(row.move) || row.actual_child->Children().size() != 1 ||
      !MoveList<LEGAL_ALL>{parent.Pos()}.contains(row.move) || parent.RepetitionStartOrInferiorAfter(row.move)) {
    return nullptr;
  }
  const auto edge =
      std::find_if(batch.actual_root->Children().begin(), batch.actual_root->Children().end(),
                   [&](const auto& value) { return value.first == row.move && value.second == row.actual_child; });
  if (edge == batch.actual_root->Children().end()) {
    return nullptr;
  }
  auto result =
      MakePvMemoryOwned<PvOneLevelRequest>(sizeof(PvOneLevelRequest) + 1024 + 16 * batch.moves_from_start.size());
  if (!result) {
    return nullptr;
  }
  result->parent = batch.context;
  result->parent_sfen = batch.sfen.View();
  result->actual_parent = batch.actual_root;
  result->actual_child = row.actual_child;
  result->drop = row.move;
  result->cap = row.child_rule_upper + 1;
  for (const auto& fixed : batch.candidates) {
    if (detail::IsFixedPvInterpositionSupport(fixed)) {
      result->fixed_baseline = std::max(result->fixed_baseline, fixed.child_rule_upper + 1);
    }
  }
  if (root_history > batch.moves_from_start.size()) {
    return nullptr;
  }
  result->prefix.assign(batch.moves_from_start.begin() + root_history, batch.moves_from_start.end());
  const auto drop_scope = parent.DoMoveScoped(row.move);
  result->capture = row.actual_child->Selected();
  if (row.actual_child->Context() != detail::InterpositionProofContext(parent) ||
      row.actual_child->Children().front().first != result->capture || is_drop(result->capture) ||
      to_sq(result->capture) != to_sq(row.move) || !MoveList<LEGAL_ALL>{parent.Pos()}.contains(result->capture) ||
      !parent.Pos().gives_check(result->capture) || parent.RepetitionStartOrInferiorAfter(result->capture)) {
    return nullptr;
  }
  const auto capture_scope = parent.DoMoveScoped(result->capture);
  result->native = detail::InterpositionProofContext(parent);
  result->native_sfen = parent.Pos().sfen();
  result->native_proof = row.actual_child->Children().front().second;
  if (!result->native_proof || result->native_proof->Context() != result->native ||
      result->native_proof == batch.actual_root || result->native_proof == row.actual_child) {
    return nullptr;
  }
  const auto& history = parent.MovesFromStart();
  result->history.assign(history.begin(), history.end());
  parent.Pos().steal_hand(move_dropped_piece(row.move));
  const auto restore = Defer([&] { parent.Pos().give_hand(move_dropped_piece(row.move)); });
  result->adjusted = detail::InterpositionProofContext(parent);
  result->adjusted_sfen = parent.Pos().sfen();
  return checkpoint() ? result : nullptr;
}

/// 完成discovery内の独立batchを取得前に仮封印する。拒否後の部分取得はしない。
struct PvOneLevelRequestSelection {
  std::vector<std::shared_ptr<PvOneLevelRequest>> requests;
  bool selection_decided{}, rejected{};
  const char* selection_rejection{"no_eligible_completed_native"};
  std::uint64_t max_ties{};
  void Reject(const char* reason) {
    requests.clear();
    selection_decided = true;
    rejected = true;
    selection_rejection = reason;
  }
  /// 同じ元辺の完全再訪だけを除く。取得するdrop枝の祖先・子孫依存は取得しない。
  bool AppendSealed(std::vector<std::shared_ptr<PvOneLevelRequest>> sealed, std::size_t limit) {
    if (rejected) {
      return false;
    }
    auto combined = requests;
    for (auto& request : sealed) {
      bool duplicate = false;
      for (const auto& old : combined) {
        if (old->actual_parent == request->actual_parent &&
            (old->parent != request->parent || old->parent_sfen != request->parent_sfen ||
             old->prefix != request->prefix || old->fixed_baseline != request->fixed_baseline)) {
          Reject("batch_identity_conflict");
          return false;
        }
        if (old->actual_parent == request->actual_parent && old->drop == request->drop) {
          duplicate = old->actual_child == request->actual_child && old->native_proof == request->native_proof &&
                      old->capture == request->capture && old->parent == request->parent &&
                      old->native == request->native && old->adjusted == request->adjusted &&
                      old->parent_sfen == request->parent_sfen && old->native_sfen == request->native_sfen &&
                      old->adjusted_sfen == request->adjusted_sfen && old->history == request->history &&
                      old->prefix == request->prefix && old->cap == request->cap &&
                      old->fixed_baseline == request->fixed_baseline;
          if (!duplicate) {
            Reject("request_identity_conflict");
            return false;
          }
          break;
        }
        const auto includes = [](const auto& a, const auto& b) {
          return a.size() <= b.size() && std::equal(a.begin(), a.end(), b.begin());
        };
        // 親経路が重なっても別の実子辺なら元native Hは独立。drop枝内の依存は従来通り拒否する。
        const auto depends = [&](const auto& ancestor, const auto& descendant) {
          if (!includes(ancestor->prefix, descendant->prefix)) {
            return false;
          }
          const auto depth = ancestor->prefix.size();
          return depth == descendant->prefix.size() || descendant->prefix[depth] == ancestor->drop;
        };
        const bool same_batch = old->actual_parent == request->actual_parent && old->prefix == request->prefix;
        if (!same_batch && (depends(old, request) || depends(request, old))) {
          Reject("dependent_batch_prefix");
          return false;
        }
      }
      if (!duplicate) {
        combined.push_back(std::move(request));
      }
      if (combined.size() > limit) {
        Reject("tied_max_count");
        return false;
      }
    }
    requests = std::move(combined);
    return true;
  }
  template <typename CheckpointFn>
  bool Observe(Node& current,
               const PvInterpositionBatchEvidence& batch,
               MateLen max_len,
               std::size_t root_history,
               std::size_t request_limit,
               const CheckpointFn& checkpoint) {
    if ((request_limit == 1 && (!requests.empty() || selection_decided)) || (selection_decided && requests.empty())) {
      return false;
    }
    const auto selected = detail::PlanPvFixedBaselineAcquisitionRows(batch, max_len);
    if (selected.empty()) {
      return false;
    }
    // 1件modeは旧経路を保持。複数modeは全保持maxの同率全辺だけをatomicに選ぶ。
    std::vector<std::size_t> ties;
    if (request_limit == 1) {
      ties.push_back(selected.front());
    } else {
      selection_decided = true;  // poolは仮封印。完成rootまで取得を開始しない。
      MateLen maximum{MateLen::Zero()};
      for (const auto& row : batch.candidates) {
        if (!row.removed) {
          maximum = std::max(maximum, row.child_rule_upper + 1);
        }
      }
      if (maximum <= max_len) {
        return false;
      }
      for (std::size_t i = 0; i < batch.candidates.size(); ++i) {
        const auto& row = batch.candidates[i];
        if (!row.removed && row.child_rule_upper + 1 == maximum) {
          ties.push_back(i);
        }
      }
      max_ties = std::max<std::uint64_t>(max_ties, ties.size());
      for (const auto index : ties) {
        if (std::find(selected.begin(), selected.end(), index) == selected.end()) {
          Reject("tied_max_not_eligible");
          return false;
        }
      }
      if (ties.empty() || ties.size() > request_limit) {
        Reject("tied_max_count");
        return false;
      }
    }
    std::vector<std::shared_ptr<PvOneLevelRequest>> sealed;
    for (const auto index : ties) {
      auto request = SealPvOneLevelRequest(current, batch, index, root_history, checkpoint);
      if (!request) {
        if (request_limit == 1) {
          selection_rejection = "tied_max_native_unavailable";
        } else {
          Reject("tied_max_native_unavailable");
        }
        return false;  // 一件封印失敗なら部分集合を取得しない。
      }
      sealed.push_back(std::move(request));
    }
    if (request_limit == 1) {
      requests = std::move(sealed);
    } else {
      AppendSealed(std::move(sealed), request_limit);
    }
    return false;
  }
};

/// 取得機能を持たない照合provider。Rの再合成中にsolverへ再入しない。
inline std::optional<PvVirtualCaptureEvidence> LookupPvOneLevelEvidence(
    Node& native,
    Move drop,
    Move capture,
    const PvNodePtr<const PvProofCertificateNode>& completed_native,
    MateLen cap,
    const PvOneLevelRequest& request,
    const PvVirtualCaptureEvidence& evidence) {
  if (drop != request.drop || capture != request.capture || completed_native != request.native_proof ||
      evidence.native_proof != request.native_proof || evidence.capture != capture || evidence.hand_adjusted_proof ||
      !evidence.adjusted_proof || evidence.comparison_upper > cap || evidence.comparison_upper > request.cap ||
      detail::InterpositionProofContext(native) != request.native || native.Pos().sfen() != request.native_sfen ||
      !PvOneLevelHistoryMatches(native, request.history) || evidence.adjusted_proof->Context() != request.adjusted ||
      (evidence.adjusted_rule_proof && evidence.adjusted_rule_proof->actual_root != evidence.adjusted_proof)) {
    return std::nullopt;
  }
  native.Pos().steal_hand(move_dropped_piece(drop));
  const auto restore = Defer([&] { native.Pos().give_hand(move_dropped_piece(drop)); });
  if (detail::InterpositionProofContext(native) != request.adjusted || native.Pos().sfen() != request.adjusted_sfen) {
    return std::nullopt;
  }
  return evidence;  // 未信頼の所有証拠を渡すだけ。既存readerが全再認証する。
}

/// 採用入口だけ。独立Verify済みであることはcallerが別に要求する。
inline bool CanImproveOneLevelPvRule(const PvNodePtr<const PvProofCertificateNode>& actual,
                                     const std::shared_ptr<const PvRuleProofNode>& baseline,
                                     const std::shared_ptr<const PvRuleProofNode>& candidate,
                                     const std::shared_ptr<const PvRuleProofNode>& previous) {
  if (!actual || !baseline || !candidate || baseline->actual_root != actual || candidate->actual_root != actual ||
      !candidate->projection || candidate->projection->update.len != candidate->rule_upper) {
    return false;
  }
  const auto baseline_unused =
      baseline->projection ? baseline->projection->update.effective_unused : actual->Update().effective_unused;
  if (ComparePvCandidate(PvSide::kAttacker, candidate->rule_upper, candidate->projection->update.effective_unused,
                         baseline->rule_upper, baseline_unused) != PvOrder::kLhsBetter) {
    return false;
  }
  return !previous || (previous->actual_root == actual && previous->projection &&
                       ComparePvCandidate(PvSide::kAttacker, candidate->rule_upper,
                                          candidate->projection->update.effective_unused, previous->rule_upper,
                                          previous->projection->update.effective_unused) == PvOrder::kLhsBetter);
}

using PvOneLevelAcquirer = std::function<
    std::optional<PvVirtualCaptureEvidence>(Node&, const PvOneLevelRequest&, PvOneLevelBudget&, PvOneLevelStatus&)>;

// p99 しきい値導入時点で超過している既存関数 (nest=6)。分割は行わない。
// NOLINTNEXTLINE(readability-function-size)
inline std::shared_ptr<const PvRuleProofNode> ReadOneLevelOwnedPvRule(
    Node& n,
    const PvNodePtr<const PvProofCertificateNode>& actual,
    const std::shared_ptr<const PvRuleProofNode>& previous,
    MateLen max_len,
    PvOneLevelBudget& budget,
    PvOneLevelStatus& status,
    const PvOneLevelAcquirer& acquire,
    std::uint64_t search_core_bytes,
    std::size_t request_limit = 1) {
  // statusはrequestの寿命を持つ。unknown後や繰返しproviderの再呼出しでも追加取得しない。
  if (status.attempted || status.requests) {
    return previous;
  }
  const auto context = detail::InterpositionProofContext(n);
  const auto sfen = n.Pos().sfen();
  const auto& old_moves = n.MovesFromStart();
  const std::vector<Move> history{old_moves.begin(), old_moves.end()};
  const auto finish = Defer([&] {
    status.reads = budget.Reads();
    status.context_restored = detail::InterpositionProofContext(n) == context && n.Pos().sfen() == sfen &&
                              PvOneLevelHistoryMatches(n, history);
  });
  if (!request_limit || request_limit > status.sealed.size() || !actual || actual->Context() != context ||
      (previous && (previous->actual_root != actual || !previous->projection ||
                    previous->projection->update.len != previous->rule_upper)) ||
      !PvMemoryBudget::Current() || !budget.Checkpoint()) {
    status.reason = "context_owner_or_stop";
    return previous;
  }
  const auto checkpoint = [&] { return budget.Checkpoint(); };
  const auto read = [&] { return budget.Read(); };
  const PvWorkBudget::ReadScope common_reads{read};
  PvOneLevelRequestSelection selection;
  const auto& requests = selection.requests;
  const PvRuleSupportSelector record = [&](Node& current, const PvInterpositionBatchEvidence& batch,
                                           const PvRuleSupportPlan& plan) {
    return selection.Observe(current, batch, plan.max_len, history.size(), request_limit,
                             [&] { return budget.RemainingNodes() >= 2 && checkpoint(); });
  };
  PvRuleCompositionCoverage coverage;
  PvInterpositionVerificationStatus verification;
  const auto discovery_begin = budget.Reads();
  status.baseline = ReadComposedPvRuleProof(n, actual, checkpoint, coverage, verification, budget.RemainingReads(), {},
                                            record, max_len, {}, kPvProofReadDepthLimit, true);
  status.discovery_reads = budget.Reads() - discovery_begin;
  status.max_ties = selection.max_ties;
  if (!status.baseline || !coverage.complete || requests.empty()) {
    status.reason = !status.baseline ? verification.reason : selection.selection_rejection;
    return previous;
  }
  status.requests = requests.size();
  for (std::size_t i = 0; i < requests.size(); ++i) {
    status.sealed[i] = requests[i];
  }
  // 全根再合成/Verifyと追加native再生の枠を先に確保。補正Hは取得readの3倍を残す。
  std::uint64_t fixed_reads = 2 * status.discovery_reads;
  for (const auto& request : requests) {
    fixed_reads += 4 * request->native_proof->NodeCount();
  }
  if (fixed_reads >= budget.RemainingReads()) {
    status.reason = "finalization_read_reserve";
    return previous;
  }
  const auto acquisition_grant =
      std::min<std::uint64_t>(4096, (budget.RemainingReads() - fixed_reads) / (4 * requests.size()));
  status.reserved_reads = fixed_reads + 3 * acquisition_grant * requests.size();
  status.reserved_nodes = 2 * status.reserved_reads + kMaxMovesPerNode + 1;
  status.reserved_ms = std::max<std::uint64_t>(1, budget.RemainingMs() / 2);
  if (!acquisition_grant || !budget.Reserve(status.reserved_reads, status.reserved_nodes, status.reserved_ms)) {
    status.reason = "finalization_reserve";
    return previous;
  }
  status.reserve_bytes = 2048 * status.reserved_reads;
  const PvMemoryBudgetScope final_owner{PvMemoryBudget::Current(), status.reserve_bytes};
  const auto scratch_bytes = std::max<std::uint64_t>(
      PvMemoryBudget::kNestedAuxiliary, 2 * search_core_bytes + 16ULL * 1024 * 1024 + 512 * acquisition_grant);
  const PvMemoryBudgetScope scratch_owner{PvMemoryBudget::Current(), scratch_bytes};
  if (!final_owner.Ready() || !scratch_owner.Ready()) {
    status.reason = "finalization_owner_reserve";
    return previous;
  }
  status.attempted = true;
  const auto before_reads = budget.Reads();
  for (std::size_t i = 0; i < requests.size(); ++i) {
    const auto& request = requests[i];
    budget.SetPhase(PvOneLevelBudget::Phase::kAcquire);
    const auto remaining = requests.size() - i;
    if (!budget.SetAcquireSlice(std::min(acquisition_grant, budget.AcquireReads() / remaining),
                                budget.AcquireNodes() / remaining, budget.AcquireMs() / remaining)) {
      status.reason = "sibling_acquisition_reserve";
      status.acquisition_reads = budget.Reads() - before_reads;
      return previous;
    }
    status.leaf = {};
    std::optional<PvVirtualCaptureEvidence> evidence;
    {
      auto current = actual;
      std::vector<const PvProofCertificateNode*> ancestors;
      std::size_t pushed{};
      const auto restore = Defer([&] {
        while (pushed) {
          n.UndoMove();
          --pushed;
        }
      });
      for (const auto move : request->prefix) {
        if (!checkpoint() || !current || !MoveList<LEGAL_ALL>{n.Pos()}.contains(move) ||
            n.RepetitionStartOrInferiorAfter(move)) {
          break;
        }
        ancestors.push_back(current.get());
        const auto edge = std::find_if(current->Children().begin(), current->Children().end(),
                                       [&](const auto& value) { return value.first == move; });
        if (edge == current->Children().end()) {
          break;
        }
        n.DoMove(move);
        ++pushed;
        current = edge->second;
        if (!current || current->Context() != detail::InterpositionProofContext(n)) {
          break;
        }
      }
      if (pushed == request->prefix.size() && current == request->actual_parent &&
          detail::InterpositionProofContext(n) == request->parent && n.Pos().sfen() == request->parent_sfen &&
          budget.AcquireNodes() >= 2 &&
          std::find(ancestors.begin(), ancestors.end(), request->native_proof.get()) == ancestors.end()) {
        const auto drop_scope = n.DoMoveScoped(request->drop);
        const auto capture_scope = n.DoMoveScoped(request->capture);
        if (detail::InterpositionProofContext(n) == request->native && PvOneLevelHistoryMatches(n, request->history)) {
          n.Pos().steal_hand(move_dropped_piece(request->drop));
          const auto restore_hand = Defer([&] { n.Pos().give_hand(move_dropped_piece(request->drop)); });
          if (detail::InterpositionProofContext(n) == request->adjusted && n.Pos().sfen() == request->adjusted_sfen) {
            evidence = acquire(n, *request, budget, status);
          }
        }
      }
    }
    status.leaves[i] = {status.leaf.certificate ? status.leaf.certificate->root->Update().len : MateLen::MaxLen(),
                        status.leaf.certificate_reason, status.leaf.certificate_reads};
    status.acquisition_reads = budget.Reads() - before_reads;
    if (!evidence || evidence->comparison_upper > request->cap || !budget.Checkpoint()) {
      status.reason = budget.Stopped() ? "stop" : "adjusted_unknown_or_above_cap";
      return previous;
    }
    status.completed[i] = MakePvMemoryOwned<PvVirtualCaptureEvidence>(sizeof(PvVirtualCaptureEvidence) + 96, *evidence);
    if (!status.completed[i]) {
      status.reason = "memory_cap";
      return previous;
    }
    ++status.completed_count;
  }
  status.evidence_ready = true;
  budget.SetPhase(PvOneLevelBudget::Phase::kFinalize);
  const PvVirtualProofProvider lookup = [&](Node& native, Move drop, Move capture, const auto& completed, MateLen cap) {
    std::optional<PvVirtualCaptureEvidence> result;
    for (std::size_t i = 0; i < requests.size() && !result; ++i) {
      result = LookupPvOneLevelEvidence(native, drop, capture, completed, cap, *requests[i], *status.completed[i]);
    }
    status.provider_hits += result.has_value();
    return result;
  };
  const auto final_start_reads = budget.Reads();
  status.candidate = ReadComposedPvRuleProof(n, actual, checkpoint, coverage, verification, budget.RemainingReads(),
                                             lookup, {}, max_len, {}, kPvProofReadDepthLimit, true);
  if (status.candidate && coverage.complete && status.candidate->rule_upper <= max_len && checkpoint()) {
    const auto verified = VerifyPvRuleProof(n, status.candidate, checkpoint, &verification, budget.RemainingReads());
    status.verified = verified && *verified == status.candidate->rule_upper && checkpoint();
    status.improved = status.verified &&
                      CanImproveOneLevelPvRule(actual, status.baseline, status.candidate, previous) &&
                      budget.RemainingNodes() > 4ULL * status.candidate->rule_upper.Len() + kMaxMovesPerNode + 1 &&
                      HasStrictPvRuleDisplay(n, *status.candidate->projection, checkpoint);
  }
  status.final_reads = budget.Reads() - final_start_reads;
  status.reason = status.improved   ? "verified_improvement"
                  : status.verified ? "verified_without_admitted_improvement"
                                    : verification.reason;
  return status.improved ? status.candidate : previous;
}
}  // namespace komori::search
#endif  // KOMORI_SEARCH_PV_REPAIR_ONE_LEVEL_PROOF_HPP_
