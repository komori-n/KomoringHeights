#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <tuple>
#include <utility>
#include <vector>

#include "komori/search/construct/port/pv_construction_session.hpp"
#include "komori/search/construct/port/pv_diagnostics.hpp"
#include "komori/search/construct/resolve/resolve_stage.hpp"
#include "komori/search/pv/budget/work_budget.hpp"
#include "komori/search/pv/certificate/interposition_certificate.hpp"
#include "komori/search/pv/certificate/selection_compare.hpp"
#include "komori/search/pv/repair/defense_audit.hpp"
#include "komori/search/pv/resolve/resolve_mate_candidates.hpp"
#include "komori/search/pv/resolve/resolve_mate_lookup.hpp"
#include "komori/shogi/mate_len.hpp"
#include "komori/shogi/move_picker.hpp"

namespace komori::search {
namespace {

/// 千日手候補つき OR が使った node を ResolveMate 1 回分の計数へ足し、段上限に達したかを返す。
/// 千日手候補がない OR は数えず、常に false を返す。
bool ChargeRepetitionOrStageNodes(PvConstructionSession& session, bool has_repetition_candidate, std::uint64_t nodes) {
  if (!has_repetition_candidate) {
    return false;
  }
  session.resolve.repetition_or_stage_nodes += nodes;
  if (session.resolve.repetition_or_stage_nodes < kPvLargeStageLimit) {
    return false;
  }
  session.stops.Set(PvStopReason::kRepetitionOrStage);
  return true;
}

/// 千日手の反証になる候補を持つ ResolveMateOr の読み全体で使える node 上限。収束しない読みを止める。
/// 同じ構築で前に読んで詰まなかった局面は、短縮で変わった TT で詰むかを小さい上限で確かめるだけにする。
/// 毎回上限まで読み直すと、短縮と関係のない失敗で PV 全体枠が切れ、縮めた証明を手順に組めない。
std::uint64_t RepetitionOrNodeLimit(const PvConstructionSession& session, const std::pair<Key, std::uint64_t>& key) {
  return session.resolve.exhausted_repetition_ors.count(key) != 0 ? kPvProbeLimit : kPvStageLimit;
}

bool HasRepetitionCandidate(const std::vector<ResolveCandidate>& candidates) {
  return std::any_of(candidates.begin(), candidates.end(), [](const ResolveCandidate& item) {
    return item.lookup.dn == 0 && item.lookup.repetition_start < kMaxDepthFromRoot;
  });
}

bool HasProvenCandidate(const std::vector<ResolveCandidate>& candidates) {
  return std::any_of(candidates.begin(), candidates.end(),
                     [](const ResolveCandidate& item) { return item.lookup.pn == 0; });
}

/// 直前 kResolveShortRepetitionDisproofMaxSpan 手以内の即時往復千日手で上限に達したときは、
/// 失敗(nullopt)で構築全体を落とさず、その千日手反証を返して親 OR が別の攻め手へ切り替えられるようにする。
/// 深い祖先への千日手を広く伝播させると未解決の正常な枝まで巻き込むため、戻り幅 4 手以内に限る。
std::optional<MateResolution> TryMakeShortRepetitionDisproof(const Node& n,
                                                             const std::vector<ResolveCandidate>& candidates) {
  const auto rep = std::find_if(candidates.begin(), candidates.end(), [&](const ResolveCandidate& item) {
    return item.lookup.dn == 0 && item.lookup.repetition_start < n.GetDepth() &&
           n.GetDepth() - item.lookup.repetition_start <= kResolveShortRepetitionDisproofMaxSpan;
  });
  if (rep != candidates.end()) {
    return MakeNonWitnessResolution(MakeOrDisproofUpdate(n, *rep, candidates));
  }
  return std::nullopt;
}

enum class RepetitionOrPrecheck {
  kContinue,
  kShortRepetitionDisproof,
  kStageLimitHit,
};

RepetitionOrPrecheck CheckRepetitionOrBeforeSearch(PvConstructionSession& session,
                                                   const std::pair<Key, std::uint64_t>& failure_key,
                                                   const std::vector<ResolveCandidate>& candidates) {
  if (!HasRepetitionCandidate(candidates)) {
    return RepetitionOrPrecheck::kContinue;
  }
  if (!HasProvenCandidate(candidates) && session.resolve.repetition_or_failures.count(failure_key) != 0) {
    return RepetitionOrPrecheck::kShortRepetitionDisproof;
  }
  if (ChargeRepetitionOrStageNodes(session, true, 0)) {
    return RepetitionOrPrecheck::kStageLimitHit;
  }
  return RepetitionOrPrecheck::kContinue;
}

bool ShouldAbortKnownRepetitionOrFailure(const PvConstructionSession& session,
                                         const std::pair<Key, std::uint64_t>& failure_key,
                                         bool has_repetition_candidate,
                                         const std::vector<ResolveCandidate>& candidates) {
  return has_repetition_candidate && !HasProvenCandidate(candidates) &&
         session.resolve.repetition_or_failures.count(failure_key) != 0;
}

using ResolveFailureKey = std::tuple<Key, std::uint64_t, MateLen, bool, bool>;

ResolveFailureKey MakeResolveFailureKey(const Node& n, MateLen max_len, bool require_witness) {
  return {n.BoardKey(), static_cast<std::uint64_t>(n.OrHand()), max_len, require_witness,
          n.GetNodeType() == NodeType::kOrNode};
}

bool FindResolveFailure(const Node& n, const PvConstructionSession& session, const ResolveFailureKey& key) {
  const auto itr = session.resolve.resolve_failures.find(key);
  return itr != session.resolve.resolve_failures.end() &&
         std::any_of(itr->second.begin(), itr->second.end(),
                     [&](const auto& ancestors) { return n.HasRepetitionAncestors(ancestors); });
}

void MemoizeResolveFailure(PvConstructionSession& session,
                           const ResolveFailureKey& key,
                           std::vector<RepetitionAncestor> ancestors) {
  if (ancestors.size() > static_cast<std::size_t>(kPvProofReadDepthLimit)) {
    return;
  }
  auto& variants = session.resolve.resolve_failures[key];
  if (ancestors.empty()) {
    variants.assign(1, {});
  } else if (variants.size() < kPvSmallRetryLimit) {
    variants.push_back(std::move(ancestors));
  }
}

/// ResolveMateOr/ResolveMateAnd の失敗を、同じ ResolveMate の中で再利用してよいかを返す。
/// 停止や予算切れによる失敗は局面の性質ではなく、予算は途中で戻ることがあるので記録しない。
/// 千日手候補つき OR の段上限による失敗は記録する。段上限は ResolveMate の終わりまで戻らず、千日手候補の祖先は memo の
/// 照合条件に入るので、再計算しても同じ失敗になる。記録しないと上位から同じ失敗を呼び直し、呼出し上限を使い切る。
/// 完成鎖の棄却(`complete_chain_rejected`)は memo と同じく反復の終わりまで残るので、棄却後の失敗は記録する。
bool IsMemoizableResolveFailure(const PvConstructionSession& session, bool stopped) {
  return !stopped && !session.ResolveLimitHit();
}

/// 先頭候補の ResolveMateAnd が失敗したとき、次点が証明済みなら先頭を外して true を返す。
/// 次点が未解決のとき外すと OR の反証が偽になるので、先頭を未完成にして false を返す。停止と予算切れも false。
bool DropFailedFrontCandidate(std::vector<ResolveCandidate>& candidates, PvConstructionSession& session, bool stopped) {
  ++session.stats.or_front_and_failures;
  if (stopped || session.ResolveLimitHit() || candidates.size() < 2 || candidates[1].lookup.pn != 0) {
    candidates.front().witness_missing = true;
    return false;
  }
  ++session.stats.or_next_candidate_attempts;
  candidates.erase(candidates.begin());
  return true;
}

/// 千日手候補がない OR の主ループで、次の probe に渡す node 上限(上限までの残り量)を返す。
/// 千日手候補つき OR は別の上限で管理するため、0(上限なし)を返す。
std::uint64_t ResolveOrProbeNodeLimit(bool has_repetition_candidate, std::uint64_t main_loop_nodes) {
  // 千日手の反証になる候補を持たない ResolveMateOr の主ループ1回で使える node 上限。
  // 1つの OR 局面の探索で PV 全体枠を使い切るのを防ぐ。
  return has_repetition_candidate ? 0 : kPvLargeStageLimit - main_loop_nodes;
}

/// 千日手候補がない OR の主ループが node 上限に達し、先頭候補が未解決なら診断行を出して true を返す。
bool ReachedResolveOrNodeLimit(SearchInfoReporter* reporter,
                               const Node& n,
                               bool has_repetition_candidate,
                               std::uint64_t main_loop_nodes,
                               const std::vector<ResolveCandidate>& candidates) {
  if (has_repetition_candidate || main_loop_nodes < kPvLargeStageLimit || candidates.empty() ||
      candidates.front().lookup.pn == 0 || candidates.front().lookup.dn == 0) {
    return false;
  }
  if (reporter) {
    auto&& os = reporter->DiagStream();
    os << "pv resolve_mate or node limit: depth=" << n.GetDepth() << " nodes=" << main_loop_nodes
       << " limit=" << kPvLargeStageLimit << " moves=";
    for (const Move history_move : n.MovesFromStart()) {
      os << ' ' << USI::move(history_move);
    }
  }
  return true;
}

/// 千日手候補がない OR の先頭が pn と dn を変えない probe を `kProbeStallLimit` 回続けたら、診断行を出して true
/// を返す。
bool ReachedResolveOrStallLimit(SearchInfoReporter* reporter,
                                const Node& n,
                                std::uint32_t stall_count,
                                std::uint64_t main_loop_nodes) {
  if (stall_count < kProbeStallLimit) {
    return false;
  }
  if (reporter) {
    auto&& os = reporter->DiagStream();
    os << "pv resolve_mate or stall: depth=" << n.GetDepth() << " nodes=" << main_loop_nodes
       << " limit=" << kProbeStallLimit << " moves=";
    for (const Move history_move : n.MovesFromStart()) {
      os << ' ' << USI::move(history_move);
    }
  }
  return true;
}

/// ResolveMateOr/ResolveMateAnd の共通部分。失敗メモにある局面は `recompare` を呼び直さず、
/// `retained` が strict なら、その規則の証明と結果を比べ直す。
template <typename Recompare, typename Stopped>
std::optional<MateResolution> ResolveThroughFailureMemo(Node& n,
                                                        PvConstructionSession& session,
                                                        const ResolveFailureKey& failure_key,
                                                        const std::shared_ptr<const OwnedPvRuleProof>& retained,
                                                        const Recompare& recompare,
                                                        const Stopped& stopped) {
  std::optional<MateResolution> candidate;
  if (FindResolveFailure(n, session, failure_key)) {
    if (n.GetNodeType() == NodeType::kOrNode) {
      ++session.stats.or_failure_memo_hits;
    }
  } else {
    const std::size_t repetition_mark = n.BeginRepetitionScope();
    candidate = recompare();
    auto ancestors = n.EndRepetitionScope(repetition_mark);
    if (!candidate && IsMemoizableResolveFailure(session, stopped())) {
      MemoizeResolveFailure(session, failure_key, std::move(ancestors));
    }
  }
  if (!retained || !retained->strict) {
    return candidate;
  }
  const auto consume = [&] {
    if (stopped() || session.TtWitnessReadsExhausted()) {
      session.stops.SetIf(PvStopReason::kTtWitnessReads, session.TtWitnessReadsExhausted());
      return false;
    }
    ++session.stats.tt_witness_read_calls;
    return true;
  };
  return SelectPvRuleRecomparison(n, *retained, std::move(candidate), consume);
}

/// ResolveMate の呼出し上限に達していれば記録して false を返す。
bool AllowResolveMateCall(PvConstructionSession& session) {
  if (session.ResolveMateCallsExhausted()) {
    session.stops.Set(PvStopReason::kResolveMateCalls);
    return false;
  }
  return true;
}

/// 受け `reply` を選んだ AND `n` の値と、`reply` に witness があれば手順も付ける。TT には書かない。
MateResolution MakeAndReplyResolution(const Node& n,
                                      const ResolveCandidate& reply,
                                      Hand proof_hand,
                                      bool proof_by_invalid_drop) {
  const NodeValue update = MakeAndNodeValue(n, reply.lookup, proof_hand, reply.lookup.len + 1, proof_by_invalid_drop);
  return reply.has_witness ? PrependPvWitness(n, update, reply.move, reply.witness) : MakeNonWitnessResolution(update);
}

/// `updates` と同じ手の候補を `updates` の値に置き換える。
void ReplaceCandidatesByMove(std::vector<ResolveCandidate>& target, const std::vector<ResolveCandidate>& updates) {
  for (const ResolveCandidate& update : updates) {
    const auto candidate = std::find_if(target.begin(), target.end(),
                                        [&](const ResolveCandidate& item) { return item.move == update.move; });
    if (candidate != target.end()) {
      *candidate = update;
    }
  }
}

/// ResolveMateOr が先頭の候補に次に行う作業。
enum class OrFrontWork {
  kSearch,     ///< 未決着。次点を超えるまで読む
  kShorten,    ///< 要求の手数より長く駒余りも無い詰み。手ごとに 1 回だけ縮め直す
  kConstruct,  ///< 詰みだが、受けの手順をまだ構築していない
  kWitness,    ///< 受けの手順は構築したが、要求された witness が無い
  kSettled,    ///< 選んでよい詰み
  kRefuted,    ///< 不詰。候補は pn の順に並ぶので、残りも全て不詰
};

/// 受けの手順を構築し始めた後(`constructing_replies`)は、次に読むまで縮めない。縮めた値は構築した手順の手数と比べられず、
/// 並びが崩れて別の手の手順を構築し直すことになり、PV が伸びる。
OrFrontWork NextOrFrontWork(const ResolveCandidate& front,
                            MateLen max_len,
                            bool require_witness,
                            bool constructing_replies,
                            const std::vector<Move>& shortened_moves) {
  const LookupEntry& value = front.lookup;
  if (value.pn != 0) {
    return value.dn == 0 ? OrFrontWork::kRefuted : OrFrontWork::kSearch;
  }
  if (!constructing_replies && max_len < value.len && value.effective_unused == 0 &&
      std::find(shortened_moves.begin(), shortened_moves.end(), front.move) == shortened_moves.end()) {
    return OrFrontWork::kShorten;
  }
  if (!value.resolved) {
    return OrFrontWork::kConstruct;
  }
  return require_witness && !front.has_witness ? OrFrontWork::kWitness : OrFrontWork::kSettled;
}

/// TT に実体の無い仮値か、pn が初期値と同じ半単位のままの値。どちらも読んだ量が無いに等しく、並べる前に読む。
bool IsUnreadValue(const LookupEntry& value) {
  return !value.in_tt || value.pn == kPnDnUnit / 2;
}

/// 未決着の先頭の候補を読む pn しきい値。主探索の子と同じく次点の pn を超えるまで読むが、次点と pn が並ぶと
/// 1 ずつ交互に読み直すことになるので、少なくとも 1 単位は進める。先頭の pn は `kInfiniteThreshold` 未満とする。
PnDn OrFrontThpn(const std::vector<ResolveCandidate>& candidates) {
  const PnDn one_unit_more = candidates.front().lookup.pn + kPnDnUnit;
  const PnDn past_runner_up = candidates.size() > 1 ? candidates[1].lookup.pn + kPnDnStep : kInfiniteThreshold;
  return std::min(kInfiniteThreshold, std::max(one_unit_more, past_runner_up));
}

}  // namespace

// p99 しきい値導入時点で超過している既存関数 (lines=186)。分割は行わない。
// NOLINTNEXTLINE(readability-function-size)
std::optional<MateResolution> ResolveStage::ResolveMate(Node& n, MateLen max_len, PvConstructionSession& session) {
  const auto previous_scope = session.repair_scope;
  session.repair_scope = std::make_shared<PvRepairScope>(
      PvRepairScope{WitnessContext(n), max_len, session.trace.generation, session.trace.stage});
  const auto restore_scope = Defer([&] { session.repair_scope = previous_scope; });
  // 失敗 memo は ResolveMate 1 回の中だけで使う。入れ子の ResolveMate から戻ったら呼出元の memo へ戻す。
  auto previous_failures = std::exchange(session.resolve.resolve_failures, {});
  auto previous_through_failures = std::exchange(session.tt_witness_through_failures, {});
  const auto restore_failures = Defer([&] {
    session.resolve.resolve_failures = std::move(previous_failures);
    session.tt_witness_through_failures = std::move(previous_through_failures);
  });
  const MateLen requested_len = max_len;
  std::optional<MateResolution> iteration_root_result;
  session.resolve.repetition_or_stage_nodes = 0;
  session.stops.Set(PvStopReason::kRepetitionOrStage, false);
  for (std::uint32_t repeat = 0; repeat < kPvRetryLimit && !core_.ShouldStop(); ++repeat) {
    session.trace.repeat = repeat;
    max_len = std::max(max_len, requested_len);
    session.complete_chain_selection_audit_suspended = false;
    session.complete_chain_rejected = false;
    session.complete_chain_invalidated = false;
    session.complete_chain_failures.clear();
    // 反復ごとに完成鎖の状態を初期化するので、その状態の下で失敗した memo も捨てる。
    session.resolve.resolve_failures.clear();
    session.tt_witness_through_failures.clear();
    session.resolve.repetition_or_failures.clear();
    std::optional<PvConstructionSession::ScopedResolveLimits> repeat_limits;
    if (repeat > 0 && iteration_root_result && iteration_root_result->has_witness) {
      const std::uint64_t current_calls = session.stats.or_calls + session.stats.and_calls;
      const std::uint64_t current_reads = session.stats.tt_witness_read_calls;
      repeat_limits.emplace(session,
                            std::min(session.resolve_mate_call_limit,
                                     PvWorkBudget::End(current_calls, PvWorkBudget::Get(PvLimit::kResolveCalls))),
                            std::min(session.tt_witness_read_limit,
                                     PvWorkBudget::End(current_reads, PvWorkBudget::Get(PvLimit::kTtReads))));
    }
    const ResolveStats repeat_start_stats = session.stats;
    core_.Tt().AdvanceProtectionGeneration();
    if (const auto root_entry = core_.PvTt().LookupBestEntry(n);
        root_entry && root_entry->pn == 0 && root_entry->len > MateLen::Zero()) {
      if (!iteration_root_result || !iteration_root_result->has_witness) {
        iteration_root_result = MakeNonWitnessResolution(*root_entry);
      }
      max_len = std::max(max_len, root_entry->len);
    }
    std::optional<MateResolution> root_result;
    bool completed_reconstruct = false;
    const auto propagation_result = n.GetNodeType() == NodeType::kOrNode ? ResolveMateOr(n, max_len, session, false)
                                                                         : ResolveMateAnd(n, max_len, session, false);
    if (!propagation_result) {
      if (iteration_root_result && (iteration_root_result->has_witness || session.ResolveLimitHit())) {
        TracePvRootReturn(core_.Reporter(), core_.Env(), n, __func__, __LINE__);
        return iteration_root_result;
      }
      return std::nullopt;
    }
    max_len = propagation_result->update.len;
    // 同じ実履歴で保持した完成witnessをTTの別経路で上書きしない。
    root_result = core_.PvTt().LookupCertifiedRepairSeed(n, max_len);
    if (!root_result) {
      root_result = ReadPvWitnessFromTt(n, max_len, session);
    }
    if (root_result) {
      root_result->repair_scope = session.repair_scope;
      std::size_t actual_len = 0;
      for (auto witness = root_result->witness; witness != nullptr; witness = witness->Next()) {
        ++actual_len;
      }
      const bool audited_tie = iteration_root_result && HasAuditedPvTie(*root_result, *iteration_root_result);
      const bool tie_valid = audited_tie && session.tie_validator &&
                             ValidateAuditedPvTie(*root_result, *iteration_root_result, *session.tie_validator);
      const bool stopped = core_.ShouldStop() || session.ResolveLimitHit();
      const bool accepted =
          ShouldSelectResolveMateRepeat(*root_result, actual_len, stopped, iteration_root_result, tie_valid);
      if (accepted) {
        iteration_root_result = root_result;
        // 通常witnessの予約中は、完成した短縮候補を追加反復で期限まで引き延ばさない。
        // 呼出元で履歴・手順・終端・採用条件を検証し、失敗時は保存fallbackを維持する。
        completed_reconstruct = session.witness_reconstruct_due && !session.finalization_ready &&
                                root_result->has_witness && root_result->update.pn == 0 &&
                                root_result->update.repetition_start == kMaxDepthFromRoot &&
                                root_result->update.len < requested_len;
      }
      max_len = root_result->update.len;
    } else {
      const bool selection_rejected =
          session.stats.complete_chain_selection_rejections > repeat_start_stats.complete_chain_selection_rejections ||
          session.complete_chain_invalidated;
      if (selection_rejected && (!iteration_root_result || !iteration_root_result->has_witness) &&
          !session.ResolveLimitHit() && repeat + 1 < kPvRetryLimit && !core_.ShouldStop()) {
        continue;
      }
      if (iteration_root_result && (iteration_root_result->has_witness || session.ResolveLimitHit())) {
        TracePvRootReturn(core_.Reporter(), core_.Env(), n, __func__, __LINE__);
        return iteration_root_result;
      }
      return std::nullopt;
    }
    if (completed_reconstruct ||
        session.stats.complete_chain_selection_rejections == repeat_start_stats.complete_chain_selection_rejections) {
      break;
    }
  }
  TracePvRootReturn(core_.Reporter(), core_.Env(), n, __func__, __LINE__);
  return iteration_root_result;
}

void ResolveStage::StoreShortOwnProof(Node& n, MateLen max_len, PvConstructionSession& session) {
  auto& stats = session.resolve.short_proof_stats;
  const MateLen bound = std::min(max_len, kResolveShortProofLen);
  if (stats.nodes >= PvWorkBudget::Default(PvLimit::kNarrowDefenseSessionNodes) || core_.ShouldStop()) {
    return;
  }
  const auto own_len = core_.LookupOwnProvenLen(n);
  if (!own_len || *own_len <= bound ||
      !session.resolve.short_proof_tried.emplace(n.BoardKey(), static_cast<std::uint64_t>(n.OrHand())).second) {
    return;
  }
  std::uint64_t spent = 0;
  // TT に残る探索済み手数で止まらないよう `explore_to_len` で探す。
  const auto proof = core_.SearchWithinNodes(n, kResolveShortProofNodeLimit, &spent, bound, /*explore_to_len=*/true);
  ++stats.attempts;
  stats.nodes += spent;
  if (proof && proof->Pn() == 0) {
    ++stats.proven;
    core_.Tt().Store(n, *proof);
  }
}

void ResolveStage::StoreShortAndChildProofs(Node& n,
                                            MateLen max_len,
                                            std::vector<ResolveCandidate>& candidates,
                                            PvConstructionSession& session) {
  // 上限手数の詰みが深さ上限に届く局面では、PV に使えない証明を足さない。
  if (max_len <= MateLen::Zero() || n.GetDepth() + static_cast<Depth>(max_len.Len()) >= kMaxDepthFromRoot) {
    return;
  }
  auto& stats = session.resolve.short_and_child_proof_stats;
  const MateLen bound = max_len - 1;
  for (ResolveCandidate& candidate : candidates) {
    if (stats.nodes >= PvWorkBudget::Default(PvLimit::kNarrowDefenseSessionNodes) || core_.ShouldStop()) {
      return;
    }
    if (candidate.lookup.pn != 0 || candidate.lookup.len <= bound || candidate.invalid_interposition ||
        candidate.lookup.repetition_start < kMaxDepthFromRoot) {
      continue;
    }
    std::optional<tt::SearchResult> proof;
    std::uint64_t spent = 0;
    {
      const auto move_scope = n.DoMoveScoped(candidate.move);
      if (!session.resolve.short_and_child_proof_tried.emplace(n.BoardKey(), static_cast<std::uint64_t>(n.OrHand()))
               .second) {
        continue;
      }
      proof = core_.SearchWithinNodes(n, kResolveShortProofNodeLimit, &spent, bound, /*explore_to_len=*/true);
      ++stats.attempts;
      stats.nodes += spent;
      if (!proof || proof->Pn() != 0 || proof->GetProvenData().len > bound) {
        continue;
      }
      core_.Tt().Store(n, *proof);
    }
    if (const auto entry = core_.PvTt().LookupBestEntryAfter(n, candidate.move, false);
        entry && entry->pn == 0 && entry->len <= bound) {
      ++stats.proven;
      candidate.lookup = *entry;
      candidate.has_witness = false;
      candidate.witness = {};
    }
  }
}

bool ResolveStage::StoreShorterOrCandidateProofs(Node& n,
                                                 std::vector<ResolveCandidate>& candidates,
                                                 PvConstructionSession& session) {
  // 主探索の証明は手数を問わずに組まれ、詰みの近くでも最短より長い手に証明を残す。証明済みの候補は未解決の候補より
  // 先に選ばれるので、短い手は解決されずに残る。解決した先頭の手数と比べ、より短く詰む手の子に証明を
  // 足して解決し直させる。witness のない解決の手数は TT の手数のままで、実際の手順より長いことがあるので比べない。
  // 自局面の証明は書き換えないので、TT に偽の短い証明があっても、その手の解決が崩れれば先頭の解決が残る。
  const ResolveCandidate& front = candidates.front();
  if (front.lookup.pn != 0 || !front.lookup.resolved || !front.has_witness || !front.witness ||
      front.lookup.repetition_start < kMaxDepthFromRoot) {
    return false;
  }
  MateLen best = front.witness->Update().len;
  // AND の詰みの手数は偶数で、0手の詰みは core_.TryStoreOnePlyMate が先に返す。先頭が4手未満なら探さない。
  if (best + 1 > kResolveShortProofLen || best < MateLen{4} ||
      n.GetDepth() + static_cast<Depth>(best.Len()) >= kMaxDepthFromRoot ||
      !session.resolve.shorter_or_candidate_tried.emplace(n.BoardKey(), static_cast<std::uint64_t>(n.OrHand()))
           .second) {
    return false;
  }
  auto& stats = session.resolve.shorter_or_candidate_stats;
  bool updated = false;
  for (ResolveCandidate& candidate : candidates) {
    // StoreShorterOrCandidateProofs の探索の、手順構築1回あたりの node 上限。
    if (stats.nodes >= kPvLargeStageLimit || core_.ShouldStop() || best < MateLen{4}) {
      break;
    }
    if (candidate.lookup.pn == 0 || candidate.lookup.dn == 0 || candidate.lookup.repetition_start < kMaxDepthFromRoot) {
      continue;
    }
    const MateLen bound = best - 2;
    std::optional<tt::SearchResult> proof;
    {
      const auto move_scope = n.DoMoveScoped(candidate.move);
      // 最短より短い上限の探索は上限つきの不詰を TT に残し、手数を問わない読み出しがそれを詰みより先に選ぶので、
      // 詰みを示せなかった探索の書込みは戻す。
      const bool owns_undo = !core_.Tt().WriteUndoActive();
      if (owns_undo) {
        core_.BeginTtWriteUndo();
      }
      const auto mark = core_.MarkTtWriteUndo();
      std::uint64_t spent = 0;
      proof = core_.SearchWithinNodes(n, kResolveShortProofNodeLimit, &spent, bound, /*explore_to_len=*/true);
      ++stats.attempts;
      stats.nodes += spent;
      const bool proven = proof && proof->Pn() == 0 && proof->GetProvenData().len <= bound;
      if (proven) {
        core_.Tt().Store(n, *proof);
      }
      if (owns_undo) {
        proven ? core_.CommitTtWriteUndo() : core_.RollbackTtWriteUndo();
      } else {
        proven ? core_.CommitTtWriteUndoTo(mark) : core_.RollbackTtWriteUndoTo(mark);
      }
      if (!proven) {
        continue;
      }
    }
    if (const auto entry = core_.PvTt().LookupBestEntryAfter(n, candidate.move, false);
        entry && entry->pn == 0 && entry->len <= bound) {
      ++stats.proven;
      candidate.lookup = *entry;
      candidate.has_witness = false;
      candidate.witness = {};
      best = entry->len;
      updated = true;
    }
  }
  if (updated) {
    SortResolveCandidates(candidates, PreferResolveMateOrCandidate);
  }
  return updated;
}

std::optional<MateResolution> ResolveStage::ResolveMateOr(Node& n,
                                                          MateLen max_len,
                                                          PvConstructionSession& session,
                                                          bool require_witness,
                                                          int ancestor_limit_end_ply) {
  const auto retained =
      core_.PvTt().StrictDisplay().reconstruct ? nullptr : core_.PvTt().CertifiedRepair().FindRule(n, max_len);
  // 規則の証明とは、最短まで解決した値を比べる。
  const int limit = retained && retained->strict ? 0 : ancestor_limit_end_ply;
  return ResolveThroughFailureMemo(
      n, session, MakeResolveFailureKey(n, max_len, require_witness), retained,
      [&] { return ResolveMateOrRecompare(n, max_len, session, require_witness, limit); },
      [&] { return core_.ShouldStop(); });
}

// p99 しきい値導入時点で超過している既存関数 (lines=179)。分割は行わない。
// NOLINTNEXTLINE(readability-function-size,readability-function-cognitive-complexity)
std::optional<MateResolution> ResolveStage::ResolveMateOrRecompare(Node& n,
                                                                   MateLen max_len,
                                                                   PvConstructionSession& session,
                                                                   bool require_witness,
                                                                   int ancestor_limit_end_ply) {
  if (const auto proof = core_.PvTt().LookupCertifiedRepairSeed(n, max_len)) {
    return proof;
  }
  if (!AllowResolveMateCall(session)) {
    return std::nullopt;
  }
  if (n.GetDepth() >= kMaxDepthFromRoot - 1 || max_len <= MateLen::Zero() || core_.ShouldStop()) {
    return std::nullopt;
  }
  ++session.stats.or_calls;

  Move mate_move = MOVE_NONE;
  if (const auto one_ply_mate = core_.PvTt().TryStoreOnePlyMate(n, max_len, &mate_move)) {
    const NodeValue update = *one_ply_mate;
    return PrependPvWitness(n, update, mate_move, nullptr);
  }

  StoreShortOwnProof(n, max_len, session);
  std::vector<ResolveCandidate>& candidates = ResolveCandidates(n, session.scratch);
  if (candidates.empty()) {
    return std::nullopt;
  }
  const std::pair<Key, std::uint64_t> failure_key{n.BoardKey(), static_cast<std::uint64_t>(n.OrHand())};
  // 既知の千日手候補は未読の値の probe の対象外なので、probe に node を使う前に TT
  // の証明済み候補と失敗メモ・段上限を見る。
  for (auto& candidate : candidates) {
    if (candidate.lookup.repetition_start < kMaxDepthFromRoot) {
      continue;
    }
    if (const auto entry = core_.PvTt().LookupProtectedEntryAfter(n, candidate.move)) {
      candidate.lookup = *entry;
    }
  }
  const auto stop_at_ancestor_limit = [&]() -> std::optional<MateResolution> {
    const auto* within = FindBestMateWithinPly(n.GetDepth(), candidates, ancestor_limit_end_ply);
    if (within == nullptr) {
      return std::nullopt;
    }
    return StopAtAncestorLimit(n, within->move, MakeProvenOrNodeValue(n, within->move, within->lookup));
  };
  if (const auto stopped = stop_at_ancestor_limit()) {
    return stopped;
  }
  if (const auto precheck = CheckRepetitionOrBeforeSearch(session, failure_key, candidates);
      precheck != RepetitionOrPrecheck::kContinue) {
    return precheck == RepetitionOrPrecheck::kShortRepetitionDisproof ? TryMakeShortRepetitionDisproof(n, candidates)
                                                                      : std::nullopt;
  }
  const std::uint64_t leaf_start_nodes = core_.Monitor().NodeCount();
  // ANDの証明が TT から消えた手は未読の値の probe で証明しきれないことがある。自局面の
  // pv_move なら受けの後のORの証明から手数を組み立て、同じ手数の手の中で先に試す。ANDの証明が残る手は優先しない。
  // 直前の構築が書いた pv_move に短縮の反復が留まり、短い手へ移れなくなる。
  if (const Move pv_move = core_.LookupOwnPvMove(n); pv_move != MOVE_NONE) {
    for (auto& candidate : candidates) {
      if (candidate.move != pv_move || candidate.lookup.repetition_start < kMaxDepthFromRoot ||
          (candidate.lookup.in_tt && candidate.lookup.pn == 0)) {
        continue;
      }
      candidate.own_pv_move = true;
      if (const auto len = core_.ProvenLenAfter(n, pv_move)) {
        const Hand hand = n.OrHandAfter(pv_move);
        candidate.lookup = MakeLookupEntry(hand, hand, *len, 0, false);
      } else if (!candidate.lookup.in_tt) {
        // 子が TT に無く孫の証明も揃わないと、未読の値の probe は展開だけで終わり、証明済みの代わりの候補が無くなる。
        // 他の候補の証明が ResolveMateAnd で崩れても OR が残るよう、未読の値の probe の前に上限つきで証明する。
        const auto move_scope = n.DoMoveScoped(pv_move);
        const SearchThresholds thresholds{kInfiniteThreshold, kInfiniteThreshold};
        const std::uint64_t probe_start_nodes = core_.Monitor().NodeCount();
        // TCA の復帰で probe が途中で返るので、決着するか進まなくなるまで上限の残りで繰り返す。
        for (bool made_progress = true; made_progress && !core_.ShouldStop();) {
          const std::uint64_t used = core_.Monitor().NodeCount() - probe_start_nodes;
          // ResolveMateOr が、子が TT に無く孫の証明も揃わない自局面の pv_move を、他の候補より先に証明する探索の node
          // 上限。
          if (used >= kPvProbeLimit) {
            break;
          }
          candidate.lookup = core_.ProbeAnd(n, MateLen::MaxLen(), thresholds, session, &made_progress, false, nullptr,
                                            kPvProbeLimit - used);
          if (candidate.lookup.pn == 0 || candidate.lookup.dn == 0) {
            break;
          }
        }
      }
    }
  }

  ProbeUnreadOrCandidates(n, candidates, failure_key, session);
  SortResolveCandidates(candidates, PreferResolveMateOrCandidate);
  // 自局面の証明に沿う pv_move を最初に解決する。手数の比較は解決後の並べ替えで行うので、候補は絞らない。
  // 手数が max_len を超える手は先頭に置かない。置くと先頭を見て始まる短縮が余計に走る。
  if (const auto own = std::find_if(candidates.begin(), candidates.end(),
                                    [](const ResolveCandidate& item) { return item.own_pv_move; });
      own != candidates.end() && own->lookup.pn == 0 && own->lookup.len <= max_len) {
    std::rotate(candidates.begin(), own, std::next(own));
  }

  const bool has_repetition_candidate = HasRepetitionCandidate(candidates);
  if (ShouldAbortKnownRepetitionOrFailure(session, failure_key, has_repetition_candidate, candidates)) {
    return TryMakeShortRepetitionDisproof(n, candidates);
  }
  // 先頭が詰み済みで一度も読まずに子へ進む場合も、上限に達していれば打ち切る。
  if (ChargeRepetitionOrStageNodes(session, has_repetition_candidate, core_.Monitor().NodeCount() - leaf_start_nodes)) {
    return std::nullopt;
  }
  const std::uint64_t main_loop_start_nodes = core_.Monitor().NodeCount();
  const std::uint64_t repetition_or_node_limit = RepetitionOrNodeLimit(session, failure_key);
  std::uint64_t searched_nodes = 0;
  // 外した候補は不詰と確かめていないので、候補を外した後は OR の反証を返さない。
  bool candidate_dropped = false;
  // 候補は常に並び順を保ち、先頭の状態ごとに 1 つの作業をして並べ直す。先頭が選べる詰みになったら抜ける。
  std::vector<Move> shortened_moves;
  bool constructing_replies = false;
  std::uint32_t stall_count = 0;
  for (bool settled = false; !settled && !core_.ShouldStop();) {
    if (const auto stopped = stop_at_ancestor_limit()) {
      return stopped;
    }
    ResolveCandidate& front = candidates.front();
    // 縮め直しは、1つの局面で残りの枠を使い切ることがある。
    const bool keep_proven_len = constructing_replies || session.resolve.budget_retry;
    const OrFrontWork work = NextOrFrontWork(front, max_len, require_witness, keep_proven_len, shortened_moves);
    if (work == OrFrontWork::kSearch) {
      constructing_replies = false;
    } else if (work == OrFrontWork::kConstruct || work == OrFrontWork::kWitness || work == OrFrontWork::kSettled) {
      constructing_replies = true;
    }
    switch (work) {
      case OrFrontWork::kSearch: {
        if (has_repetition_candidate &&
            core_.Monitor().NodeCount() - main_loop_start_nodes >= repetition_or_node_limit) {
          session.resolve.repetition_or_failures.insert(failure_key);
          // 入れ子の構築だけで上限に達した局面は、残りの候補を読んでいないので次の ResolveMate で上限まで読ませる。
          if (searched_nodes >= kPvProbeLimit) {
            session.resolve.exhausted_repetition_ors.insert(failure_key);
          }
          return candidate_dropped ? std::nullopt : TryMakeShortRepetitionDisproof(n, candidates);
        }
        if (ChargeRepetitionOrStageNodes(session, has_repetition_candidate, 0) ||
            front.lookup.pn >= kInfiniteThreshold) {
          return std::nullopt;
        }
        const Move move = front.move;
        const NodeValue before = front.lookup;
        bool made_progress = false;
        {
          const auto move_scope = n.DoMoveScoped(move);
          const std::uint64_t probe_start_nodes = core_.Monitor().NodeCount();
          // 1回の probe で OR の上限を越えないよう、残り量を probe の上限にする。上限の判定は probe の後で行う。
          const auto probe_node_limit =
              ResolveOrProbeNodeLimit(has_repetition_candidate, probe_start_nodes - main_loop_start_nodes);
          front.lookup =
              core_.ProbeAnd(n, MateLen::MaxLen(), SearchThresholds{OrFrontThpn(candidates), kInfiniteThreshold},
                             session, &made_progress, false, nullptr, probe_node_limit);
          // 上限の判定は次の反復の先頭で行う。ここで返すと、詰みを示した候補を使わずに終わる。
          const std::uint64_t probe_nodes = core_.Monitor().NodeCount() - probe_start_nodes;
          searched_nodes += probe_nodes;
          static_cast<void>(ChargeRepetitionOrStageNodes(session, has_repetition_candidate, probe_nodes));
        }
        ReinsertFrontResolveCandidate(candidates, PreferResolveMateOrCandidate);
        if (ReachedResolveOrNodeLimit(core_.Reporter(), n, has_repetition_candidate,
                                      core_.Monitor().NodeCount() - main_loop_start_nodes, candidates)) {
          return std::nullopt;
        }
        const LookupEntry& after = candidates.front().lookup;
        const bool same_pn_dn = candidates.front().move == move && after.pn == before.pn && after.dn == before.dn;
        if (!made_progress && same_pn_dn && after.len == before.len) {
          return std::nullopt;
        }
        // probe が pn しきい値の手前で返り続けると、made_progress が立ったまま OR の上限まで読む。
        // 未決着の値の len は読むたびに揺れるので、停滞は pn と dn だけで判定する。
        stall_count = same_pn_dn && !has_repetition_candidate ? stall_count + 1 : 0;
        if (ReachedResolveOrStallLimit(core_.Reporter(), n, stall_count,
                                       core_.Monitor().NodeCount() - main_loop_start_nodes)) {
          return std::nullopt;
        }
        break;
      }
      case OrFrontWork::kShorten: {
        shortened_moves.push_back(front.move);
        {
          const auto move_scope = n.DoMoveScoped(front.move);
          if (const auto entry = core_.ShortenMateAnd(n, max_len, session.probe_thpn_max, session)) {
            front.lookup = entry->entry;
          }
        }
        ReinsertFrontResolveCandidate(candidates, PreferResolveMateOrCandidate);
        break;
      }
      case OrFrontWork::kConstruct: {
        std::optional<MateResolution> result;
        {
          const auto move_scope = n.DoMoveScoped(front.move);
          result = ResolveMateAnd(n, front.lookup.len, session, require_witness, ancestor_limit_end_ply);
        }
        if (!result) {
          if (!DropFailedFrontCandidate(candidates, session, core_.ShouldStop())) {
            return std::nullopt;
          }
          candidate_dropped = true;
          break;
        }
        AdoptResolution(front, *result);
        front.lookup.resolved = !front.stopped_by_ancestor_limit && front.lookup.repetition_start >= kMaxDepthFromRoot;
        ReinsertFrontResolveCandidate(candidates, PreferResolveMateOrCandidate);
        break;
      }
      case OrFrontWork::kWitness: {
        if (EnsureResolveCandidateWitness(n, front, session)) {
          ReinsertFrontResolveCandidate(candidates, PreferResolveMateOrCandidate);
          break;
        }
        // TT の証明が手順中の局面へ戻る候補では witness を作れない。外して次の候補を見る。
        if (candidates.size() < 2 || core_.ShouldStop() || session.ResolveLimitHit()) {
          front.witness_missing = true;
          return std::nullopt;
        }
        candidates.erase(candidates.begin());
        candidate_dropped = true;
        constructing_replies = false;
        break;
      }
      case OrFrontWork::kRefuted: {
        const auto repetition = std::find_if(candidates.begin(), candidates.end(), [](const auto& item) {
          return item.lookup.dn == 0 && item.lookup.repetition_start < kMaxDepthFromRoot;
        });
        if (repetition != candidates.end() && !candidate_dropped) {
          return MakeNonWitnessResolution(MakeOrDisproofUpdate(n, *repetition, candidates));
        }
        return std::nullopt;
      }
      case OrFrontWork::kSettled:
        settled = !StoreShorterOrCandidateProofs(n, candidates, session);
        break;
    }
  }
  if (candidates.empty()) {
    return std::nullopt;
  }
  const ResolveCandidate& candidate = candidates.front();

  if (candidate.lookup.pn != 0 && (candidate.lookup.dn != 0 || candidate_dropped)) {
    return std::nullopt;
  }
  if (candidate.witness_missing) {
    return std::nullopt;
  }

  const NodeValue node_update = candidate.lookup.pn == 0 ? MakeProvenOrNodeValue(n, candidate.move, candidate.lookup)
                                                         : MakeOrDisproofUpdate(n, candidate, candidates);
  const auto resolution = candidate.has_witness && node_update.pn == 0
                              ? PrependPvWitness(n, node_update, candidate.move, candidate.witness)
                              : MakeNonWitnessResolution(node_update);
  return StoreResolution(n, candidate.move, resolution,
                         node_update.pn == 0 && (require_witness || candidate.has_witness));
}

void ResolveStage::ProbeUnreadOrCandidates(Node& n,
                                           std::vector<ResolveCandidate>& candidates,
                                           const std::pair<Key, std::uint64_t>& failure_key,
                                           PvConstructionSession& session) {
  for (auto& candidate : candidates) {
    if (!IsUnreadValue(candidate.lookup) || candidate.lookup.repetition_start < kMaxDepthFromRoot) {
      continue;
    }
    const std::tuple<Key, std::uint64_t, Move> probe_key{failure_key.first, failure_key.second, candidate.move};
    // 上限で打ち切られた probe は、同じ OR へ戻るたびに読み直しても上限まで回って同じ値を返し、PV 枠を使い切る。
    // 打ち切った値を使い回す。TT で詰みまたは不詰が決まった子は、読み直しが軽いので probe し直す。
    const auto cut = session.resolve.leaf_probe_cutoffs.find(probe_key);
    const auto undecided_in_tt = [&] {
      const auto child = core_.Tt().RetrieveAfter<LookupMode::kExactLen>(n, candidate.move).result;
      return child.Pn() != 0 && child.Dn() != 0;
    };
    if (cut != session.resolve.leaf_probe_cutoffs.end() && undecided_in_tt()) {
      candidate.lookup = cut->second;
      ++session.stats.leaf_probe_cutoff_reuses;
      continue;
    }
    const auto move_scope = n.DoMoveScoped(candidate.move);
    const SearchThresholds thresholds{kUnreadProbeThpn, kInfiniteThreshold};
    const std::uint64_t probe_start_nodes = core_.Monitor().NodeCount();
    candidate.lookup =
        core_.ProbeAndWithNodeLimit(n, MateLen::MaxLen(), thresholds, session, session.resolve.leaf_probe_node_limit);
    if (core_.Monitor().NodeCount() - probe_start_nodes >= session.resolve.leaf_probe_node_limit &&
        candidate.lookup.pn != 0 && candidate.lookup.dn != 0 &&
        candidate.lookup.repetition_start >= kMaxDepthFromRoot && !core_.ShouldStop()) {
      session.resolve.leaf_probe_cutoffs.insert_or_assign(probe_key, candidate.lookup);
      ++session.stats.leaf_probe_cutoffs;
    }
  }
}

std::optional<MateResolution> ResolveStage::StoreResolution(const Node& n,
                                                            Move move,
                                                            const MateResolution& resolution,
                                                            bool witness_required) {
  core_.PvTt().StoreNodeValue(n, move, resolution.update, resolution.has_witness);
  if (witness_required && !resolution.has_witness) {
    return std::nullopt;
  }
  return resolution;
}

void ResolveStage::ConstructResolveMateAndCandidate(Node& n,
                                                    ResolveCandidate& candidate,
                                                    PvConstructionSession& session,
                                                    int ancestor_limit_end_ply) {
  if (candidate.lookup.resolved) {
    return;
  }
  if (candidate.lookup.dn != 0) {
    const Move move = candidate.move;
    const MateLen child_len = candidate.lookup.len;
    if (child_len != MateLen::Zero()) {
      ++session.stats.and_descents;
      const auto move_scope = n.DoMoveScoped(move);
      const auto result = ResolveMateOr(n, child_len, session, false, ancestor_limit_end_ply);
      if (result) {
        AdoptResolution(candidate, *result);
      } else {
        candidate.witness_missing = true;
        candidate.alternatives_incomplete = true;
        return;
      }
    }
  }
  candidate.lookup.resolved = !candidate.stopped_by_ancestor_limit;
}

std::optional<MateResolution> ResolveStage::TryStopAndAtAncestorLimit(const Node& n,
                                                                      const std::vector<ResolveCandidate>& all,
                                                                      const std::vector<ResolveCandidate>& kept,
                                                                      bool proof_by_invalid_drop,
                                                                      int ancestor_limit_end_ply) {
  const int kept_limit = KeptRepliesLimitEndPly(n.GetDepth(), all, kept, ancestor_limit_end_ply);
  if (kept.empty() || kept.front().witness_missing || !AllRepliesEndWithinPly(n.GetDepth(), kept, kept_limit)) {
    return std::nullopt;
  }
  const auto proof_hand = MakeAndProofHand(n, kept, proof_by_invalid_drop);
  if (!proof_hand) {
    return std::nullopt;
  }
  const ResolveCandidate& longest = kept.front();
  return StopAtAncestorLimit(
      n, longest.move, MakeAndNodeValue(n, longest.lookup, *proof_hand, longest.lookup.len + 1, proof_by_invalid_drop));
}

std::optional<MateResolution> ResolveStage::TryResolveMateAndWitness(Node& n,
                                                                     MateLen max_len,
                                                                     std::vector<ResolveCandidate>& candidates,
                                                                     PvConstructionSession& session,
                                                                     bool require_witness,
                                                                     int ancestor_limit_end_ply) {
  std::vector<ResolveCandidate> kept_candidates;
  if (session.resolve.budget_retry) {
    kept_candidates = candidates;
    const bool drop_removed = RemoveRedundantInterpositions(kept_candidates).invalid_drop_removed;
    if (const auto stopped =
            TryStopAndAtAncestorLimit(n, candidates, kept_candidates, drop_removed, ancestor_limit_end_ply)) {
      return stopped;
    }
  }
  if (candidates.size() < 2 || max_len <= MateLen::Zero() || core_.ShouldStop()) {
    return std::nullopt;
  }
  const auto parent_record = LookupExactParentRecord(n, max_len);
  if (!parent_record) {
    return std::nullopt;
  }

  const MateLen target_child_len = max_len - 1;
  for (const ResolveCandidate& candidate : candidates) {
    if (candidate.lookup.pn != 0 || candidate.lookup.len > target_child_len) {
      return std::nullopt;
    }
  }

  ResolveCandidate* seed = nullptr;
  for (ResolveCandidate& candidate : candidates) {
    if (candidate.move == parent_record->move && !candidate.invalid_interposition &&
        candidate.lookup.len == target_child_len) {
      seed = &candidate;
      break;
    }
  }
  if (seed == nullptr) {
    seed = &candidates.front();
  }

  // `all` から無駄合を除いた `kept` のうち値を決める応手だけを、最短まで解決する。
  const auto construct = [&](ResolveCandidate& reply, const std::vector<ResolveCandidate>& all,
                             const std::vector<ResolveCandidate>& kept) {
    const int reply_limit = ReplyLimitEndPly(n, all, kept, session, ancestor_limit_end_ply);
    if (require_witness) {
      EnsureResolveCandidateWitness(n, reply, session, reply_limit);
    } else {
      ConstructResolveMateAndCandidate(n, reply, session, reply_limit);
    }
    const bool has_required_witness = !require_witness || reply.has_witness || reply.stopped_by_ancestor_limit;
    return has_required_witness && !reply.witness_missing && reply.lookup.pn == 0;
  };

  ++session.stats.and_witness_attempts;
  if (!construct(*seed, candidates, kept_candidates) || core_.ShouldStop() || seed->lookup.len > target_child_len) {
    return std::nullopt;
  }

  std::vector<ResolveCandidate> verified_candidates = candidates;
  std::vector<Move> materialized_moves;
  materialized_moves.reserve(verified_candidates.size());
  materialized_moves.push_back(seed->move);
  bool tie_checked = false;
  std::optional<MateLen> tie_len;
  bool tie_dependence_probed = false;

  for (std::size_t retry = 0; retry <= 2 * verified_candidates.size() && !core_.ShouldStop(); ++retry) {
    for (ResolveCandidate& candidate : verified_candidates) {
      if (std::find(materialized_moves.begin(), materialized_moves.end(), candidate.move) != materialized_moves.end()) {
        continue;
      }
      const auto refreshed = core_.PvTt().LookupProtectedEntryAfter(n, candidate.move);
      if (!refreshed || !IsSameProvenEntry(candidate.lookup, *refreshed)) {
        return std::nullopt;
      }
      candidate.lookup.resolved = refreshed->resolved;
    }

    std::vector<ResolveCandidate> ordered_candidates;
    bool verified_by_invalid_drop = false;
    const auto classify = [&] {
      ordered_candidates = verified_candidates;
      verified_by_invalid_drop = false;
      for (int pass = 0; pass < 2; ++pass) {
        const auto removal = interposition_.ClassifyAndResponses(n, ordered_candidates, session);
        verified_by_invalid_drop = verified_by_invalid_drop || removal.invalid_drop_removed;
        if (ordered_candidates.empty()) {
          return false;
        }
      }
      return true;
    };
    if (!classify()) {
      return std::nullopt;
    }
    // 同長の先頭を縮めた証明で合流の印が増え、有効合まで無駄合として除くと AND の値が縮む
    // (新桃花源 第1198手の 4f〜4h の銀・金・飛)。取った駒で詰みが縮む打合を調べて有効合へ戻す。
    if (tie_len && !tie_dependence_probed && ordered_candidates.front().lookup.len < *tie_len) {
      tie_dependence_probed = true;
      if (interposition_.ProbeCaptureDependentDrops(n, verified_candidates, session, /*include_merged=*/true) &&
          !classify()) {
        return std::nullopt;
      }
    }

    const ResolveCandidate& selected_candidate = ordered_candidates.front();
    if (selected_candidate.witness_missing || selected_candidate.lookup.pn != 0) {
      return std::nullopt;
    }
    if (selected_candidate.lookup.len > target_child_len) {
      return std::nullopt;
    }
    for (const ResolveCandidate& candidate : ordered_candidates) {
      if (candidate.lookup.pn != 0 || candidate.lookup.len > target_child_len) {
        return std::nullopt;
      }
    }

    if (const auto stopped = TryStopAndAtAncestorLimit(n, verified_candidates, ordered_candidates,
                                                       verified_by_invalid_drop, ancestor_limit_end_ply)) {
      return stopped;
    }

    auto selected =
        std::find_if(verified_candidates.begin(), verified_candidates.end(),
                     [&](const ResolveCandidate& candidate) { return candidate.move == selected_candidate.move; });
    if (selected == verified_candidates.end()) {
      return std::nullopt;
    }
    const bool selected_ready = require_witness ? selected->has_witness : selected->lookup.resolved;
    if (!selected_ready) {
      if (!construct(*selected, verified_candidates, ordered_candidates)) {
        return std::nullopt;
      }
      materialized_moves.push_back(selected->move);
      continue;
    }
    // 同長の受けが並ぶと安定順で先頭を選ぶので、TT の長い証明のまま選ぶと受け後の攻方手順が最短にならない。
    // 先頭を 2 手短く証明できれば下げて並べ直す。短くできない受けが先頭に来たら、その長さが AND の値になる。
    // 攻方が駒を取った直後の AND では縮めない。縮めると、仮想捕獲の判定が取り駒を返した局面の短い詰みを
    // TT から引けずに打合を有効合とし、上の AND の打合をメモ定義より短く数えた(short1000 #776)。
    if (n.Pos().captured_piece() == NO_PIECE && !tie_checked && ordered_candidates.size() >= 2 &&
        ordered_candidates[1].lookup.len == selected_candidate.lookup.len &&
        selected_candidate.lookup.len >= MateLen{3} &&
        session.resolve.tie_probe_failures.Size() < kTieProbeFailureLimit) {
      if (ShortenTiedReply(n, *selected, session)) {
        tie_len = tie_len.value_or(selected_candidate.lookup.len);
        selected->witness = nullptr;
        selected->has_witness = false;
        selected->lookup.resolved = false;
        continue;
      }
      tie_checked = true;
    }

    const auto proof_hand = MakeAndProofHand(n, ordered_candidates, verified_by_invalid_drop);
    if (!proof_hand) {
      return std::nullopt;
    }

    std::uint64_t skipped_descents = 0;
    for (const ResolveCandidate& candidate : ordered_candidates) {
      if (candidate.move != selected_candidate.move && !candidate.lookup.resolved && candidate.lookup.dn != 0 &&
          candidate.lookup.len != MateLen::Zero()) {
        ++skipped_descents;
      }
    }

    ++session.stats.and_witness_hits;
    session.stats.and_witness_skipped_descents += skipped_descents;
    const auto resolution =
        StoreResolution(n, selected_candidate.move,
                        MakeAndReplyResolution(n, selected_candidate, *proof_hand, verified_by_invalid_drop),
                        require_witness || selected_candidate.has_witness);
    if (selected_candidate.has_witness) {
      TracePvRootReturn(core_.Reporter(), core_.Env(), n, __func__, __LINE__);
    }
    return resolution;
  }
  return std::nullopt;
}

std::optional<MateResolution> ResolveStage::ResolveMateAnd(Node& n,
                                                           MateLen max_len,
                                                           PvConstructionSession& session,
                                                           bool require_witness,
                                                           int ancestor_limit_end_ply) {
  const auto retained =
      core_.PvTt().StrictDisplay().reconstruct ? nullptr : core_.PvTt().CertifiedRepair().FindRule(n, max_len);
  // 規則の証明とは、最短まで解決した値を比べる。
  const int limit = retained && retained->strict ? 0 : ancestor_limit_end_ply;
  return ResolveThroughFailureMemo(
      n, session, MakeResolveFailureKey(n, max_len, require_witness), retained,
      [&] { return ResolveMateAndRecompare(n, max_len, session, require_witness, limit); },
      [&] { return core_.ShouldStop(); });
}

// p99 しきい値導入時点で超過している既存関数 (lines=195)。分割は行わない。
// NOLINTNEXTLINE(readability-function-size)
std::optional<MateResolution> ResolveStage::ResolveMateAndRecompare(Node& n,
                                                                    MateLen max_len,
                                                                    PvConstructionSession& session,
                                                                    bool require_witness,
                                                                    int ancestor_limit_end_ply) {
  if (const auto proof = core_.PvTt().LookupCertifiedRepairSeed(n, max_len)) {
    return proof;
  }
  if (!AllowResolveMateCall(session)) {
    return std::nullopt;
  }
  if (n.GetDepth() >= kMaxDepthFromRoot || core_.ShouldStop()) {
    return std::nullopt;
  }
  if (max_len < MateLen::Zero()) {
    return std::nullopt;
  }
  ++session.stats.and_calls;
  std::vector<ResolveCandidate>& candidates = ResolveCandidates(n, session.scratch);
  if (candidates.empty()) {
    const auto resolution = StoreResolution(
        n, MOVE_NONE, MakeTerminalResolution(MakeTerminalEntry(n, /*proof_by_invalid_drop=*/false)), false);
    TracePvRootReturn(core_.Reporter(), core_.Env(), n, "ResolveMateAnd", __LINE__);
    return resolution;
  }
  const MateLen resolve_mate_lookup_len = MateLen::MaxLen();

  for (auto& candidate : candidates) {
    if (candidate.lookup.repetition_start < kMaxDepthFromRoot) {
      continue;
    }
    if (const auto entry = core_.PvTt().LookupProtectedEntryAfter(n, candidate.move)) {
      candidate.lookup = *entry;
    }
    // 再比較中のみ、同じ実履歴で完成したHをこの直接lookup経路にも渡す。
    // TTへは書き戻さず、全防御の通常比較とwitness再構築を続ける。
    if (core_.PvTt().CertifiedSeedRecompareConsume() && !core_.PvTt().CertifiedRepair().proofs.empty() &&
        candidate.lookup.pn == 0 && candidate.lookup.len > MateLen::Zero() && IsUsablePvMove(n, candidate.move) &&
        !n.RepetitionStartOrInferiorAfter(candidate.move)) {
      if (!core_.PvTt().CertifiedSeedRecompareConsume()()) {
        return std::nullopt;
      }
      std::optional<PvProofCertificate> completed;
      {
        const auto scope = n.DoMoveScoped(candidate.move);
        bool stopped = false;
        const auto* proof = core_.PvTt().CertifiedRepair().FindIndexedProofForHistory(
            n, core_.PvTt().CertifiedSeedRecompareConsume(), stopped);
        if (stopped) {
          return std::nullopt;
        }
        if (proof && proof->resolution.update.len < candidate.lookup.len) {
          completed = *proof;
        }
      }
      if (completed) {
        const auto before = candidate.lookup.len;
        static_cast<void>(ApplyCompletedPvDefenseUpperBound(n, candidate.move, candidate.lookup, *completed, before,
                                                            core_.PvTt().CertifiedSeedRecompareConsume()));
      }
    }
  }
  SortResolveCandidates(candidates, PreferResolveMateAndCandidate);
  std::uint32_t stall_count = 0;
  while (!core_.ShouldStop()) {
    if (candidates.empty()) {
      break;
    }
    const auto skips = interposition_.FindInferredDropSkips(n, candidates, session);
    if (core_.ShouldStop()) {
      return std::nullopt;
    }
    const auto selected = std::find_if(candidates.begin(), candidates.end(), [&](const auto& item) {
      return std::find(skips.begin(), skips.end(), item.move) == skips.end();
    });
    if (selected == candidates.end()) {
      break;
    }
    ResolveCandidate& candidate = *selected;

    if (candidate.lookup.pn == 0 || candidate.lookup.dn == 0) {
      break;
    }
    const Move move = candidate.move;
    const PnDn previous_pn = candidate.lookup.pn;
    const PnDn previous_dn = candidate.lookup.dn;
    const MateLen previous_len = candidate.lookup.len;
    const SearchThresholds thresholds{kInfiniteThreshold, kInfiniteThreshold};
    bool made_progress = false;
    {
      const auto move_scope = n.DoMoveScoped(move);
      candidate.lookup = core_.ProbeOr(n, resolve_mate_lookup_len, thresholds, session, true, &made_progress);
    }
    const bool unchanged = candidate.lookup.pn == previous_pn && candidate.lookup.dn == previous_dn &&
                           candidate.lookup.len == previous_len;
    stall_count = unchanged ? stall_count + 1 : 0;
    SortResolveCandidates(candidates, PreferResolveMateAndCandidate);
    // TT 満杯では子を展開しても保存できず、made_progress が立ったまま同じ反復が続くことがある。
    if ((unchanged && !made_progress) || stall_count >= kProbeStallLimit) {
      return std::nullopt;
    }
  }

  if (candidates.front().lookup.dn == 0) {
    return MakeNonWitnessResolution(MakeAndDisproofUpdate(n, candidates.front()));
  }

  interposition_.MarkInvalidInterpositions(n, candidates, session);
  StoreShortAndChildProofs(n, max_len, candidates, session);
  SortResolveCandidates(candidates, PreferResolveMateAndCandidate);
  RedundantInterpositionRemovalResult redundant_interposition;
  bool proof_by_invalid_drop = false;

  if (const auto witness_update =
          TryResolveMateAndWitness(n, max_len, candidates, session, require_witness, ancestor_limit_end_ply)) {
    TracePvRootReturn(core_.Reporter(), core_.Env(), n, "ResolveMateAnd", __LINE__);
    return witness_update;
  }
  if (session.complete_chain_rejected) {
    return std::nullopt;
  }

  std::vector<ResolveCandidate> all_candidates = candidates;
  const auto construct_candidates = [&](std::vector<ResolveCandidate>& targets, bool defer_interpositions) {
    std::vector<ResolveCandidate> kept;
    std::copy_if(targets.begin(), targets.end(), std::back_inserter(kept),
                 [&](const ResolveCandidate& item) { return !defer_interpositions || !item.invalid_interposition; });
    for (ResolveCandidate& reply : kept) {
      if (core_.ShouldStop()) {
        break;
      }
      const int reply_limit = ReplyLimitEndPly(n, all_candidates, kept, session, ancestor_limit_end_ply);
      const bool negligible = IsFiniteProof(reply) && EndPlyFromRoot(n.GetDepth(), reply) <= reply_limit;
      // 値を決めないと分かっている応手は、TT の手数のまま残す。
      if (!reply.lookup.resolved && !negligible) {
        ConstructResolveMateAndCandidate(n, reply, session, IsFiniteProof(reply) ? reply_limit : 0);
      }
    }
    ReplaceCandidatesByMove(targets, kept);
  };

  // protected 候補の手数が実読で変わった場合は、除去前の候補集合へ戻して無駄合判定からやり直す。
  for (std::size_t pass = 0; pass <= 2 * all_candidates.size() && !core_.ShouldStop(); ++pass) {
    std::vector<ResolveCandidate> working_candidates = all_candidates;

    // 無駄合候補を除く応手を先に実読し、その長さで無駄合を再判定する。
    construct_candidates(working_candidates, /*defer_interpositions=*/true);
    all_candidates = working_candidates;
    redundant_interposition = interposition_.ClassifyAndResponses(n, working_candidates, session);
    proof_by_invalid_drop = redundant_interposition.invalid_drop_removed;

    // 実読後も除去されなかった合駒は防御手として必要なので、その手順も構築する。
    construct_candidates(working_candidates, /*defer_interpositions=*/false);
    ReplaceCandidatesByMove(all_candidates, working_candidates);
    const RedundantInterpositionRemovalResult final_redundant_interposition =
        interposition_.ClassifyAndResponses(n, working_candidates, session);
    proof_by_invalid_drop = proof_by_invalid_drop || final_redundant_interposition.invalid_drop_removed;

    if (working_candidates.empty()) {
      const auto resolution =
          StoreResolution(n, MOVE_NONE, MakeTerminalResolution(MakeTerminalEntry(n, proof_by_invalid_drop)), false);
      TracePvRootReturn(core_.Reporter(), core_.Env(), n, "ResolveMateAnd", __LINE__);
      return resolution;
    }
    if (working_candidates.front().lookup.dn == 0) {
      return MakeNonWitnessResolution(MakeAndDisproofUpdate(n, working_candidates.front()));
    }
    if (working_candidates.front().lookup.pn != 0) {
      // 読み飛ばした合駒(FindInferredDropSkips)は、他の応手を組み立てて手数が縮むと無駄合と判定されずに残る。
      // 読まずに失敗すると、ANDの証明が組めない(dificulu-05 の迂回の解き直し後)。読んでから判定し直す。
      const Move unread = working_candidates.front().move;
      const auto target = std::find_if(all_candidates.begin(), all_candidates.end(),
                                       [&](const ResolveCandidate& item) { return item.move == unread; });
      if (target == all_candidates.end() || target->lookup.in_tt || target->lookup.dn == 0) {
        return std::nullopt;
      }
      const SearchThresholds thresholds{kInfiniteThreshold, kInfiniteThreshold};
      const auto move_scope = n.DoMoveScoped(unread);
      target->lookup = core_.ProbeOr(n, resolve_mate_lookup_len, thresholds, session);
      if (!target->lookup.in_tt) {
        return std::nullopt;
      }
      continue;
    }

    if (const auto stopped = TryStopAndAtAncestorLimit(n, all_candidates, working_candidates, proof_by_invalid_drop,
                                                       ancestor_limit_end_ply)) {
      return stopped;
    }
    const ResolveCandidate& selected_candidate = working_candidates.front();
    const auto selected = std::find_if(all_candidates.begin(), all_candidates.end(), [&](const ResolveCandidate& item) {
      return item.move == selected_candidate.move;
    });
    if (selected == all_candidates.end()) {
      return std::nullopt;
    }
    // 値を決めないとみて解決を省いた応手が、無駄合を除き直すと先頭に来ることがある。分類は値を差し替えることがあるので、
    // 省いたかどうかは除く前の候補で見る。
    if (!selected->lookup.resolved && !selected->witness_missing) {
      ConstructResolveMateAndCandidate(
          n, *selected, session,
          ReplyLimitEndPly(n, all_candidates, working_candidates, session, ancestor_limit_end_ply));
      continue;
    }
    if (require_witness && !selected_candidate.has_witness) {
      if (!EnsureResolveCandidateWitness(n, *selected, session)) {
        return std::nullopt;
      }
      continue;
    }
    if (selected_candidate.witness_missing) {
      return std::nullopt;
    }

    const auto proof_hand = MakeAndProofHand(n, working_candidates, proof_by_invalid_drop);
    if (!proof_hand) {
      return std::nullopt;
    }
    const auto resolution = StoreResolution(
        n, selected_candidate.move, MakeAndReplyResolution(n, selected_candidate, *proof_hand, proof_by_invalid_drop),
        require_witness || selected_candidate.has_witness);
    if (selected_candidate.has_witness) {
      TracePvRootReturn(core_.Reporter(), core_.Env(), n, "ResolveMateAnd", __LINE__);
    }
    return resolution;
  }
  return std::nullopt;
}

bool ResolveStage::ShortenTiedReply(Node& n, ResolveCandidate& target, PvConstructionSession& session) {
  const Key board_key = n.BoardKeyAfter(target.move);
  const Key path_key = n.PathKeyAfter(target.move);
  const MateLen shorter_len = target.lookup.len - 2;
  // 有限探索は返却則で残る合も除いて詰ませることがあり、最長の応手を下げてしまう(v6 unsound 3485 の P*4e)。
  // 返却則でこの手数以内に詰まないと読み切れた応手は縮めない。
  if (const auto shortest = interposition_.RetSqShortest(n, {target.move}, shorter_len, session);
      shortest && *shortest < 0) {
    return false;
  }
  const std::uint64_t node_limit = PvWorkBudget::Get(PvLimit::kRetryCandidateNodes);
  if (session.resolve.tie_probe_failures.Covers(board_key, path_key, shorter_len.Len(), node_limit)) {
    return false;
  }

  const bool shortened = ProveSeedLineReplyWithin(n, target, shorter_len, node_limit);
  if (!shortened) {
    session.resolve.tie_probe_failures.Record(board_key, path_key, shorter_len.Len(), node_limit);
  }
  return shortened;
}

bool ResolveStage::ProveSeedLineReplyWithin(Node& n, ResolveCandidate& target, MateLen len, std::uint64_t node_limit) {
  {
    const auto reply_scope = n.DoMoveScoped(target.move);
    const auto proof = core_.SearchWithinNodes(n, node_limit, nullptr, len, /*explore_to_len=*/true);
    if (proof && proof->Pn() == 0 && proof->GetProvenData().len <= len) {
      core_.StoreTt(n, *proof);
    }
  }
  const auto entry = core_.PvTt().LookupBestEntryAfter(n, target.move, false);
  if (!entry || entry->pn != 0 || entry->len > len) {
    return false;
  }
  target.lookup = *entry;
  return true;
}

std::optional<MateResolution> ResolveStage::ResolveSeedLineWitness(Node& n,
                                                                   const MovesFromRoot& seed,
                                                                   PvConstructionSession& session) {
  const TimePoint start_time = core_.Monitor().ElapsedMs();
  const std::uint64_t start_nodes = core_.Monitor().NodeCount();
  // TT 上の長い受けを手順の受けの手数以内で証明し直す探索は、1 回で数百万 node を使うことがある。
  // 初回の ResolveMate が PV 全体枠を使い切っていても、この分は広げる。
  const std::uint64_t node_limit = PvWorkBudget::Get(PvLimit::kSeedWitnessNodes);
  PvWorkBudget::EnsureRemaining(start_nodes, node_limit);
  const std::uint64_t node_end = PvWorkBudget::End(start_nodes, node_limit);
  std::uint64_t bounded = 0;
  std::uint64_t switched = 0;
  const char* stop = "none";
  std::size_t stop_ply = 0;
  std::size_t played = 0;
  const auto undo = Defer([&] {
    for (; played > 0; --played) {
      n.UndoMove();
    }
  });
  const auto report = Defer([&] {
    if (core_.Reporter()) {
      core_.Reporter()->DiagStream() << "pv construction seed witness: len=" << seed.size() << " bounded=" << bounded
                                     << " switched=" << switched
                                     << " nodes=" << core_.Monitor().NodeCount() - start_nodes
                                     << " elapsed=" << core_.Monitor().ElapsedMs() - start_time << " stop=" << stop
                                     << " stop_ply=" << stop_ply;
    }
  });
  const auto fail = [&](const char* reason) -> std::optional<MateResolution> {
    stop = reason;
    stop_ply = played;
    return std::nullopt;
  };
  const auto out_of_budget = [&] { return core_.ShouldStop() || core_.Monitor().NodeCount() >= node_end; };

  for (const Move move : seed) {
    if (n.GetDepth() + 2 >= kMaxDepthFromRoot || !n.Pos().pseudo_legal(move) || !n.Pos().legal(move)) {
      return fail("illegal");
    }
    n.DoMove(move);
    ++played;
  }
  if (n.GetNodeType() != NodeType::kAndNode || MoveList<LEGAL_ALL>{n.Pos()}.size() != 0) {
    return fail("not_terminal");
  }

  // 枝の組み直しは ResolveMate の関数を使う。初回の ResolveMate が使い切った呼出しと読取の枠を、ここで足す。
  const PvConstructionSession::ScopedResolveLimits seed_limits{
      session,
      PvWorkBudget::End(session.stats.or_calls + session.stats.and_calls, PvWorkBudget::Get(PvLimit::kResolveCalls)),
      PvWorkBudget::End(session.stats.tt_witness_read_calls, PvWorkBudget::Get(PvLimit::kTtReads)),
      PvConstructionSession::ScopedResolveLimits::HitPolicy::kClear};

  MateResolution resolution = MakeTerminalResolution(MakeTerminalEntry(n, /*proof_by_invalid_drop=*/false));
  static_cast<void>(StoreResolution(n, MOVE_NONE, resolution, false));
  for (std::size_t i = seed.size(); i-- > 0;) {
    n.UndoMove();
    --played;
    if (out_of_budget()) {
      return fail("stop");
    }
    const Move seed_move = seed[i];
    LookupEntry child;
    static_cast<NodeValue&>(child) = resolution.update;
    if (n.GetNodeType() == NodeType::kOrNode) {
      const NodeValue update = MakeProvenOrNodeValue(n, seed_move, child);
      resolution = PrependPvWitness(n, update, seed_move, resolution.witness);
      if (!resolution.has_witness) {
        return fail("witness");
      }
      core_.PvTt().StoreNodeValue(n, seed_move, update, /*pv_chain_complete=*/true);
      continue;
    }

    // ResolveCandidates の作業領域は入れ子の呼出しが使い直すので、写しで持つ。
    std::vector<ResolveCandidate> candidates = ResolveCandidates(n, session.scratch);
    for (auto& candidate : candidates) {
      if (candidate.move == seed_move) {
        candidate.lookup = child;
        candidate.lookup.resolved = true;
        candidate.witness = resolution.witness;
        candidate.has_witness = resolution.has_witness;
        continue;
      }
      const auto entry = core_.PvTt().LookupBestEntryAfter(n, candidate.move, false);
      if (candidate.lookup.repetition_start < kMaxDepthFromRoot || !entry || entry->pn != 0) {
        return fail("reply_unproven");
      }
      candidate.lookup = *entry;
    }

    // 最長の受けに witness が無ければ、まず witness のある受けの手数以内で詰むかを確かめる。TT 上の手数は
    // 長い上限のことが多い。詰まなければ、その受けの枝だけを組み直して手順を切り替える。
    std::vector<ResolveCandidate> selection;
    RedundantInterpositionRemovalResult removal;
    std::vector<Move> bound_tried;
    bool selected = false;
    for (std::size_t attempt = 0; attempt <= 2 * candidates.size() && !selected; ++attempt) {
      selection = candidates;
      removal = interposition_.ClassifyAndResponses(n, selection, session);
      if (selection.empty()) {
        return fail("no_reply");
      }
      if (selection.front().has_witness) {
        selected = true;
        break;
      }
      if (out_of_budget()) {
        return fail("stop");
      }
      auto& target = *std::find_if(candidates.begin(), candidates.end(),
                                   [&](const ResolveCandidate& item) { return item.move == selection.front().move; });
      MateLen witness_len = MateLen::Zero();
      for (const auto& item : selection) {
        if (item.has_witness) {
          witness_len = std::max(witness_len, item.lookup.len);
        }
      }
      if (witness_len > MateLen::Zero() && target.lookup.len > witness_len &&
          std::find(bound_tried.begin(), bound_tried.end(), target.move) == bound_tried.end()) {
        bound_tried.push_back(target.move);
        ++bounded;
        if (ProveSeedLineReplyWithin(n, target, witness_len, node_end - core_.Monitor().NodeCount())) {
          continue;
        }
      }
      ++switched;
      if (!EnsureResolveCandidateWitness(n, target, session)) {
        return fail("switch");
      }
    }
    if (!selected) {
      return fail("selection");
    }
    const ResolveCandidate& reply = selection.front();
    const auto proof_hand = MakeAndProofHand(n, selection, removal.invalid_drop_removed);
    if (!proof_hand) {
      return fail("proof_hand");
    }
    resolution = MakeAndReplyResolution(n, reply, *proof_hand, removal.invalid_drop_removed);
    if (!resolution.has_witness) {
      return fail("witness");
    }
    static_cast<void>(StoreResolution(n, reply.move, resolution, true));
  }
  return resolution;
}

void PvTtStore::StoreResolveMateEntry(const Node& n,
                                      MateLen resolved_len,
                                      Move move,
                                      const tt::SearchResult& result,
                                      const LookupEntry& lookup_entry,
                                      bool pv_chain_complete) {
  if (result.Pn() != 0 || resolved_len <= MateLen::Zero() || !IsUsablePvMove(n, move)) {
    return;
  }

  tt::SearchResult tree_result = WithPvMove(result, move);
  if (lookup_entry.len > MateLen::Zero() && hand_is_equal_or_superior(n.OrHand(), lookup_entry.hand)) {
    tree_result = tt::SearchResult::MakeProven(lookup_entry.hand, lookup_entry.len, lookup_entry.unused, move);
  }
  StoreProvenLookup(n, lookup_entry, move, !shorten_store_.unprotected);
  if (shorten_store_.unprotected) {
    tt_.StoreProvenForPv(n, tree_result, /*is_protected=*/false);
  } else {
    tt_.StoreProtected(n, tree_result, pv_chain_complete);
  }
  if (!pv_chain_complete) {
    RecordHiddenShortProof(n, tree_result);
  }
}

void PvTtStore::StoreNodeValue(const Node& n,
                               Move move,
                               const NodeValue& update,
                               bool pv_chain_complete,
                               bool replace_complete) {
  if (update.pn != 0) {
    return;
  }

  const tt::SearchResult result = tt::SearchResult::MakeProven(update.hand, update.len, update.unused, move);
  if (shorten_store_.unprotected) {
    tt_.StoreProvenForPv(n, result, /*is_protected=*/false);
  } else {
    tt_.StoreProtected(n, result, pv_chain_complete, replace_complete);
  }
  if (!pv_chain_complete) {
    RecordHiddenShortProof(n, result);
  }
}

std::optional<LookupEntry> PvTtStore::TryStoreOnePlyMate(Node& n, MateLen max_len, Move* mate_move) {
  if (max_len > MateLen{1} || n.Pos().in_check()) {
    return std::nullopt;
  }

  const Move move = Mate::mate_1ply_for_pv(n.Pos());
  if (move == MOVE_NONE || n.RepetitionStartAfter(move)) {
    return std::nullopt;
  }

  LookupEntry child_lookup;
  {
    const auto move_scope = n.DoMoveScoped<kSkipRepetitionJudge>(move);
    child_lookup = MakeTerminalEntry(n, /*proof_by_invalid_drop=*/false);
    StoreNodeValue(n, MOVE_NONE, child_lookup, /*pv_chain_complete=*/true);
  }

  const NodeValue parent_value = MakeProvenOrNodeValue(n, move, child_lookup);
  const tt::SearchResult parent_result = MakeSearchResult(parent_value, move);
  const LookupEntry parent_lookup{parent_value, child_lookup.resolved};
  StoreResolveMateEntry(n, MateLen{1}, move, parent_result, parent_lookup, /*pv_chain_complete=*/true);
  if (mate_move != nullptr) {
    *mate_move = move;
  }
  return parent_lookup;
}

void PvTtStore::StoreProvenLookup(const Node& n, const LookupEntry& lookup_entry, Move move, bool is_protected) {
  const bool len_ok = lookup_entry.len > MateLen::Zero();
  const bool move_present = move != MOVE_NONE;
  const bool hand_ok = hand_is_equal_or_superior(n.OrHand(), lookup_entry.hand);
  const bool move_ok = move_present && IsUsablePvMove(n, move);
  if (!len_ok || !move_present || !hand_ok || !move_ok) {
    return;
  }

  const tt::SearchResult result =
      tt::SearchResult::MakeProven(lookup_entry.hand, lookup_entry.len, lookup_entry.unused, move);
  tt_.StoreProvenForPv(n, result, is_protected);
}

tt::SearchResult PvTtStore::StoreResolveMateSearchResult(const Node& n, const tt::SearchResult& result) {
  if (result.Pn() == 0) {
    const tt::ProvenData& data = result.GetProvenData();
    if (data.len == MateLen::Zero() && data.pv_move == MOVE_NONE && IsTerminalMateNode(n)) {
      tt_.StoreProtected(n, result);
      return result;
    }

    const Move move = data.pv_move;
    if (IsUsablePvMove(n, move)) {
      const MateLen resolved_len = MateResolutionLen(result);
      std::optional<LookupEntry> lookup_entry;
      if (n.GetNodeType() == NodeType::kOrNode && resolved_len == MateLen{1}) {
        // constインターフェースの局面をRAIIで一時更新し、スコープ終了時に必ず復元する。
        Node& mutable_n = const_cast<Node&>(n);  // NOLINT(cppcoreguidelines-pro-type-const-cast)
        const auto move_scope = mutable_n.DoMoveScoped<kSkipRepetitionJudge>(move);
        if (IsTerminalMateNode(mutable_n)) {
          const LookupEntry terminal_child_lookup = MakeTerminalEntry(mutable_n, false);
          tt_.StoreProtected(mutable_n, MakeSearchResult(terminal_child_lookup));
          lookup_entry =
              LookupEntry{MakeProvenOrNodeValue(n, move, terminal_child_lookup), terminal_child_lookup.resolved};
        }
      }
      if (!lookup_entry) {
        lookup_entry = LookupFromFinalResult(n.OrHand(), result);
      }
      if (lookup_entry) {
        StoreProvenLookup(n, *lookup_entry, move, false);
      }
    }
    return result;
  }

  return result;
}

std::optional<LookupEntry> PvTtStore::LookupBestEntry(const Node& n, bool resolved_from_protection) const {
  const Hand current_hand = n.OrHand();
  tt::PvLookup lookup{current_hand, n.GetDepth()};
  tt_.ForEachEntry(n, [&](const tt::Context& context, const tt::EntrySnapshot& entry, std::size_t) {
    lookup.Visit(entry, context.protection_generation);
  });

  return PickLookupEntry(current_hand, lookup, resolved_from_protection);
}

std::optional<LookupEntry> PvTtStore::LookupBestEntryAfter(const Node& n,
                                                           Move move,
                                                           bool resolved_from_protection) const {
  const Hand current_hand = n.OrHandAfter(move);
  const Depth current_depth = n.GetDepth() + 1;
  tt::PvLookup lookup{current_hand, current_depth};
  tt_.ForEachEntryAfter(n, move, [&](const tt::Context& context, const tt::EntrySnapshot& entry, std::size_t) {
    lookup.Visit(entry, context.protection_generation);
  });

  return PickLookupEntry(current_hand, lookup, resolved_from_protection);
}

bool PvTtStore::HasExactProtectedProofAfter(const Node& n, Move move) const {
  const Hand current_hand = n.OrHandAfter(move);
  bool found = false;
  tt_.ForEachEntryAfter(n, move, [&](const tt::Context& context, const tt::EntrySnapshot& entry, std::size_t) {
    found = found ||
            (entry.IsProven() && entry.GetHand() == current_hand && entry.IsProtected(context.protection_generation));
  });
  return found;
}

// NOLINTNEXTLINE(readability-function-size)
std::optional<MateResolution> PvTtStore::LookupCertifiedRepairSeed(const Node& n, MateLen max_len) const {
  if (memo_exact_probe_running_) {
    return std::nullopt;
  }
  if (strict_display_.reconstruct) {
    if (n.GetDepth() < strict_display_.root_depth) {
      return std::nullopt;
    }
    const auto used = static_cast<std::uint32_t>(n.GetDepth() - strict_display_.root_depth);
    if (strict_display_.upper < MateLen{used}) {
      return std::nullopt;
    }
    max_len = strict_display_.upper - used;
  }
  const auto should_recompare = [&](const MateResolution& retained) {
    if (certified_seed_recompare_consume_) {
      bool stopped = false;
      const auto bounded = [&] {
        if (stopped) {
          return false;
        }
        stopped = !certified_seed_recompare_consume_();
        return !stopped;
      };
      const auto completed = [&](const Node& current, MateLen upper) -> std::optional<PvProofCertificate> {
        for (const auto& proof : certified_repair_state_.proofs) {
          if (!bounded()) {
            return std::nullopt;
          }
          if (proof.root->Context() == WitnessContext(current) && proof.resolution.update.len <= upper) {
            return proof;
          }
        }
        return std::nullopt;
      };
      Node& mutable_n = const_cast<Node&>(n);  // NOLINT(cppcoreguidelines-pro-type-const-cast)
      const auto completed_rule = [&](const Node& current, MateLen upper) {
        if (!bounded()) {
          return false;
        }
        const auto owned = certified_repair_state_.FindRule(current, upper);
        return owned && owned->strict && CanAdoptOwnedPvRuleProof(*owned, upper);
      };
      const auto shortened_hint = [&](const Node& current, MateLen upper) {
        if (!bounded()) {
          return false;
        }
        const auto hint = LookupBestEntry(current, false);
        const bool shortened =
            hint && hint->pn == 0 && hint->repetition_start == kMaxDepthFromRoot && hint->len <= upper;
        return shortened;
      };
      // 新しいTT短縮は旧owned seedを再比較へ戻す入口だけ。採用には別途全AND Hと選択監査が必要。
      if (HasShortenedPvSelectedDefense(mutable_n, retained, completed, bounded, completed_rule, shortened_hint)) {
        return true;
      }
    }
    if (!recompare_nonzero_unused_seeds_ || retained.update.effective_unused == 0) {
      return false;
    }
    const auto fresh = LookupBestEntry(n, /*resolved_from_protection=*/false);
    const bool recompare =
        fresh && fresh->pn == 0 && fresh->repetition_start == kMaxDepthFromRoot &&
        retained.update.effective_unused > 0 &&
        ComparePvCandidate(PvSide::kAttacker, fresh->len, fresh->effective_unused, retained.update.len,
                           retained.update.effective_unused) != PvOrder::kRhsBetter;
    // 駒余りのある保存証拠で通常TTの同長以下の候補を隠さない。
    // TTは再比較の入口だけ。新しい数値を証明として返さず、通常readerで実手順を検証する。
    return recompare;
  };
  if (const auto owned = certified_repair_state_.FindRule(n, max_len, nullptr, strict_display_.reconstruct);
      owned && !should_recompare(*owned->root->projection)) {
    return owned->root->projection;
  }
  for (const auto& proof : certified_repair_state_.proofs) {
    if (proof.root->Context() != WitnessContext(n) || proof.root->NodeCount() > PvWorkBudget::ReadCapacity() ||
        proof.resolution.update.pn != 0 || proof.resolution.update.repetition_start != kMaxDepthFromRoot ||
        proof.resolution.update.len > max_len || !proof.resolution.has_witness || !proof.resolution.witness ||
        (strict_display_.reconstruct && proof.resolution.update.effective_unused != 0) ||
        !hand_is_equal_or_superior(n.OrHand(), proof.resolution.update.hand)) {
      continue;
    }
    if (!should_recompare(proof.resolution)) {
      return proof.resolution;
    }
  }
  return std::nullopt;
}

void PvTtStore::RecordHiddenShortProof(const Node& n, const tt::SearchResult& result) {
  if (result.Pn() != 0) {
    return;
  }
  const tt::ProvenData& data = result.GetProvenData();
  if (data.len <= MateLen::Zero() || data.pv_move == MOVE_NONE) {
    return;
  }
  // 完成済みPVは未完成のproofで崩さない(Entry::UpdateProtectedProven)。同一持駒で拒否された短いproofだけを残す。
  bool hidden = false;
  tt_.ForEachEntry(n, [&](const tt::Context&, const tt::EntrySnapshot& entry, std::size_t) {
    if (entry.GetHand() == data.proof_hand && entry.IsProven() && entry.IsPvChainComplete() &&
        data.len < entry.ProvenLen()) {
      hidden = true;
      return false;
    }
    return true;
  });
  if (!hidden) {
    return;
  }
  const Key board_key = n.BoardKey();
  const auto [begin, end] = shorten_store_.hidden.equal_range(board_key);
  for (auto itr = begin; itr != end; ++itr) {
    const tt::ProvenData& recorded = itr->second.GetProvenData();
    if (recorded.proof_hand != data.proof_hand) {
      continue;
    }
    if (ComparePvCandidate(PvSide::kAttacker, data.len, data.unused, recorded.len, recorded.unused) ==
        PvOrder::kLhsBetter) {
      itr->second = result;
    }
    return;
  }
  shorten_store_.hidden.emplace(board_key, result);
}

std::optional<LookupEntry> PvTtStore::LookupHiddenShortProof(Key board_key, Hand current_hand) const {
  std::optional<LookupEntry> best;
  const auto [begin, end] = shorten_store_.hidden.equal_range(board_key);
  for (auto itr = begin; itr != end; ++itr) {
    const tt::ProvenData& data = itr->second.GetProvenData();
    if (!hand_is_equal_or_superior(current_hand, data.proof_hand)) {
      continue;
    }
    LookupEntry entry = LookupFromSearchResult(current_hand, itr->second);
    if (!best || ComparePvCandidate(PvSide::kAttacker, entry.len, entry.effective_unused, best->len,
                                    best->effective_unused) == PvOrder::kLhsBetter) {
      best = entry;
    }
  }
  return best;
}

std::optional<LookupEntry> PvTtStore::LookupProtectedEntryAfter(const Node& n, Move move) const {
  auto lookup = LookupProtectedEntryAfterInTt(n, move);
  if (shorten_store_.use_hidden && lookup && lookup->pn == 0 && !shorten_store_.hidden.empty()) {
    // 完成鎖に隠れた短いshorten結果を未保護の候補値として戻し、ResolveMateに全応手を再構築させる。
    if (auto hidden = LookupHiddenShortProof(n.BoardKeyAfter(move), n.OrHandAfter(move));
        hidden && ComparePvCandidate(PvSide::kAttacker, hidden->len, hidden->effective_unused, lookup->len,
                                     lookup->effective_unused) == PvOrder::kLhsBetter) {
      hidden->resolved = false;
      return hidden;
    }
  }
  return lookup;
}

std::optional<LookupEntry> PvTtStore::LookupProtectedEntryAfterInTt(const Node& n, Move move) const {
  if ((!certified_repair_state_.proofs.empty() || !certified_repair_state_.rule_proofs.empty()) &&
      IsUsablePvMove(n, move)) {
    Node& mutable_n = const_cast<Node&>(n);  // NOLINT(cppcoreguidelines-pro-type-const-cast)
    const auto scope = mutable_n.DoMoveScoped(move);
    if (const auto proof = LookupCertifiedRepairSeed(mutable_n, MateLen::MaxLen())) {
      LookupEntry lookup;
      static_cast<NodeValue&>(lookup) = proof->update;
      lookup.resolved = true;
      return lookup;
    }
  }
  const Hand current_hand = n.OrHandAfter(move);
  const Depth current_depth = n.GetDepth() + 1;
  tt::PvLookup all_entries{current_hand, current_depth};
  tt::PvLookup complete_entries{current_hand, current_depth};
  tt_.ForEachEntryAfter(n, move, [&](const tt::Context& context, const tt::EntrySnapshot& entry, std::size_t) {
    if (entry.IsProven() && entry.IsPvChainComplete()) {
      complete_entries.Visit(entry, context.protection_generation);
    }
    all_entries.Visit(entry, context.protection_generation);
  });
  const auto found = all_entries.Pick();
  auto lookup = found ? std::optional{LookupFromPvLookup(current_hand, *found, /*resolved_from_protection=*/false)}
                      : std::nullopt;
  if (auto complete = PickLookupEntry(current_hand, complete_entries, /*resolved_from_protection=*/false);
      complete && complete->pn == 0) {
    // 短い未完成候補は保護を外して既存の全再構築へ渡す。完成フラグは変更しない。
    if (lookup && lookup->pn == 0 &&
        ComparePvCandidate(PvSide::kAttacker, lookup->len, lookup->effective_unused, complete->len,
                           complete->effective_unused) == PvOrder::kLhsBetter) {
      lookup->resolved = false;
      return lookup;
    }
    complete->resolved = true;
    return complete;
  }
  // 選ばれた詰みが同一持駒で TT の保護済みなら、その印だけを引き継ぐ。
  if (lookup && found && found->exact_hand && found->is_protected) {
    lookup->resolved = true;
  }
  return lookup;
}

std::optional<LookupEntry> PvTtStore::LookupCompletePvEntry(const Node& n, MateLen len, bool exact_len) const {
  const Hand current_hand = n.OrHand();
  tt::PvLookup complete_lookup{current_hand, n.GetDepth()};
  tt_.ForEachEntry(n, [&](const tt::Context& context, const tt::EntrySnapshot& entry, std::size_t) {
    if (!entry.IsProven() || (exact_len ? entry.ProvenLen() != len : entry.ProvenLen() > len) ||
        !entry.IsPvChainComplete()) {
      return;
    }
    complete_lookup.Visit(entry, context.protection_generation);
  });
  auto lookup = PickLookupEntry(current_hand, complete_lookup, /*resolved_from_protection=*/false);
  if (lookup && lookup->pn == 0) {
    lookup->resolved = true;
  }
  return lookup;
}

std::optional<LookupEntry> PvTtStore::LookupProtectedResolveMateEntry(const Node& n,
                                                                      const tt::SearchResult& result,
                                                                      MateLen max_len) const {
  if (result.Pn() != 0) {
    return std::nullopt;
  }

  const auto& data = result.GetProvenData();
  if (data.len <= MateLen::Zero() || data.len > max_len || !IsUsablePvMove(n, data.pv_move)) {
    return std::nullopt;
  }

  ProtectedResultLookupState state{n, max_len, data.len, data.pv_move};
  tt_.ForEachEntry(n, [&](const tt::Context& context, const tt::EntrySnapshot& entry, std::size_t) {
    VisitProtectedResultEntry(state, entry, context.protection_generation);
  });

  if (!state.best) {
    return std::nullopt;
  }

  return state.best;
}

void PvTtStore::LookupResolveCandidatesFromTt(Node& n,
                                              std::vector<ResolveCandidate>& candidates,
                                              PvConstructionSession& session) {
  const NodeType parent_node_type = n.GetNodeType();
  for (auto& candidate : candidates) {
    if (const auto repetition_start = n.RepetitionStartOrInferiorAfter(candidate.move)) {
      candidate.lookup =
          LookupFromSearchResult(n.OrHandAfter(candidate.move),
                                 tt::SearchResult::MakeRepetition(n.OrHandAfter(candidate.move), *repetition_start));
      continue;
    }

    if (const auto entry = LookupProtectedEntryAfter(n, candidate.move)) {
      candidate.lookup = *entry;
    }
    if (const auto materialized = session.tt_witness_materialized_lookups.find(TtWitnessChildKey(n, candidate.move));
        materialized != session.tt_witness_materialized_lookups.end()) {
      candidate.lookup = materialized->second;
    }

    // 再比較時はcomplete-chain監査側でも同じ完成H上界を使う。
    if (parent_node_type == NodeType::kAndNode && certified_seed_recompare_consume_ &&
        !certified_repair_state_.proofs.empty() && candidate.lookup.pn == 0 && candidate.lookup.len > MateLen::Zero() &&
        IsUsablePvMove(n, candidate.move)) {
      if (!certified_seed_recompare_consume_()) {
        return;
      }
      std::optional<PvProofCertificate> completed;
      {
        const auto scope = n.DoMoveScoped(candidate.move);
        bool stopped = false;
        const auto* proof =
            certified_repair_state_.FindIndexedProofForHistory(n, certified_seed_recompare_consume_, stopped);
        if (stopped) {
          return;
        }
        if (proof && proof->resolution.update.len < candidate.lookup.len) {
          completed = *proof;
        }
      }
      if (completed) {
        const auto before = candidate.lookup.len;
        static_cast<void>(ApplyCompletedPvDefenseUpperBound(n, candidate.move, candidate.lookup, *completed, before,
                                                            certified_seed_recompare_consume_));
      }
    }
    if (parent_node_type == NodeType::kOrNode) {
      DeferFarDropCheck(n, candidate);
    }
  }
}

}  // namespace komori::search
