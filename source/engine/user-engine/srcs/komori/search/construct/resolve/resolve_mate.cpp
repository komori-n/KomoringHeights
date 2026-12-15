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
  session.repetition_or_stage_limit_hit = true;
  return true;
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
  return !stopped && !session.resolve_mate_limit_hit && !session.tt_witness_limit_hit;
}

/// 先頭候補の ResolveMateAnd が失敗したとき、次点が証明済みなら先頭を外して true を返す。
/// 次点が未解決のとき外すと OR の反証が偽になるので、先頭を未完成にして false を返す。停止と予算切れも false。
bool DropFailedFrontCandidate(std::vector<ResolveCandidate>& candidates, PvConstructionSession& session, bool stopped) {
  ++session.stats.or_front_and_failures;
  if (stopped || session.resolve_mate_limit_hit || session.tt_witness_limit_hit || candidates.size() < 2 ||
      candidates[1].lookup.pn != 0) {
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
      session.tt_witness_limit_hit = session.tt_witness_limit_hit || session.TtWitnessReadsExhausted();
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
    session.resolve_mate_limit_hit = true;
    return false;
  }
  return true;
}

void AdoptResolution(ResolveCandidate& candidate, const MateResolution& result) {
  static_cast<NodeValue&>(candidate.lookup) = result.update;
  candidate.witness = result.witness;
  candidate.has_witness = result.has_witness;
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
  const PnDn past_runner_up = candidates.size() > 1 ? candidates[1].lookup.pn + 1 : kInfiniteThreshold;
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
  session.repetition_or_stage_limit_hit = false;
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
    if (const auto root_entry = core_.LookupBestEntry(n);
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
      if (iteration_root_result &&
          (iteration_root_result->has_witness || session.resolve_mate_limit_hit || session.tt_witness_limit_hit)) {
        TracePvRootReturn(core_.Reporter(), core_.Env(), n, __func__, __LINE__);
        return iteration_root_result;
      }
      return std::nullopt;
    }
    max_len = propagation_result->update.len;
    // 同じ実履歴で保持した完成witnessをTTの別経路で上書きしない。
    root_result = core_.LookupCertifiedRepairSeed(n, max_len);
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
      const bool stopped_or_limit_hit =
          core_.ShouldStop() || session.resolve_mate_limit_hit || session.tt_witness_limit_hit;
      const bool accepted = ShouldSelectResolveMateRepeat(*root_result, actual_len, stopped_or_limit_hit,
                                                          iteration_root_result, tie_valid);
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
          !session.resolve_mate_limit_hit && !session.tt_witness_limit_hit && repeat + 1 < kPvRetryLimit &&
          !core_.ShouldStop()) {
        continue;
      }
      if (iteration_root_result &&
          (iteration_root_result->has_witness || session.resolve_mate_limit_hit || session.tt_witness_limit_hit)) {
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
    if (const auto entry = core_.LookupBestEntryAfter(n, candidate.move, false);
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
      const bool proven = proof && proof->Pn() == 0 && proof->GetProvenData().len <= bound && !core_.UndoGcStopped();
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
    if (const auto entry = core_.LookupBestEntryAfter(n, candidate.move, false);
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
                                                          bool require_witness) {
  return ResolveThroughFailureMemo(
      n, session, MakeResolveFailureKey(n, max_len, require_witness),
      core_.StrictDisplayReconstructing() ? nullptr : core_.CertifiedRepair().FindRule(n, max_len),
      [&] { return ResolveMateOrRecompare(n, max_len, session, require_witness); }, [&] { return core_.ShouldStop(); });
}

// p99 しきい値導入時点で超過している既存関数 (lines=179)。分割は行わない。
// NOLINTNEXTLINE(readability-function-size,readability-function-cognitive-complexity)
std::optional<MateResolution> ResolveStage::ResolveMateOrRecompare(Node& n,
                                                                   MateLen max_len,
                                                                   PvConstructionSession& session,
                                                                   bool require_witness) {
  if (const auto proof = core_.LookupCertifiedRepairSeed(n, max_len)) {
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
  if (const auto one_ply_mate = core_.TryStoreOnePlyMate(n, max_len, &mate_move)) {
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
    if (const auto entry = core_.LookupProtectedEntryAfter(n, candidate.move)) {
      candidate.lookup = *entry;
    }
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
  // 外した候補は不詰と確かめていないので、候補を外した後は OR の反証を返さない。
  bool candidate_dropped = false;
  // 候補は常に並び順を保ち、先頭の状態ごとに 1 つの作業をして並べ直す。先頭が選べる詰みになったら抜ける。
  std::vector<Move> shortened_moves;
  bool constructing_replies = false;
  for (bool settled = false; !settled && !core_.ShouldStop();) {
    ResolveCandidate& front = candidates.front();
    const OrFrontWork work = NextOrFrontWork(front, max_len, require_witness, constructing_replies, shortened_moves);
    if (work == OrFrontWork::kSearch) {
      constructing_replies = false;
    } else if (work == OrFrontWork::kConstruct || work == OrFrontWork::kWitness || work == OrFrontWork::kSettled) {
      constructing_replies = true;
    }
    switch (work) {
      case OrFrontWork::kSearch: {
        // 千日手の反証になる候補を持つ ResolveMateOr の読み全体で使える node 上限。
        // 残りの候補を葉1つずつ展開しても収束しない OR 局面で PV 全体枠を使い切るのを防ぐ。
        if (has_repetition_candidate && core_.Monitor().NodeCount() - main_loop_start_nodes >= kPvStageLimit) {
          session.resolve.repetition_or_failures.insert(failure_key);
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
          static_cast<void>(ChargeRepetitionOrStageNodes(session, has_repetition_candidate,
                                                         core_.Monitor().NodeCount() - probe_start_nodes));
        }
        ReinsertFrontResolveCandidate(candidates, PreferResolveMateOrCandidate);
        if (ReachedResolveOrNodeLimit(core_.Reporter(), n, has_repetition_candidate,
                                      core_.Monitor().NodeCount() - main_loop_start_nodes, candidates)) {
          return std::nullopt;
        }
        const LookupEntry& after = candidates.front().lookup;
        if (!made_progress && candidates.front().move == move && after.pn == before.pn && after.dn == before.dn &&
            after.len == before.len) {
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
          result = ResolveMateAnd(n, front.lookup.len, session, require_witness);
        }
        if (!result) {
          if (!DropFailedFrontCandidate(candidates, session, core_.ShouldStop())) {
            return std::nullopt;
          }
          candidate_dropped = true;
          break;
        }
        AdoptResolution(front, *result);
        front.lookup.resolved = front.lookup.repetition_start >= kMaxDepthFromRoot;
        ReinsertFrontResolveCandidate(candidates, PreferResolveMateOrCandidate);
        break;
      }
      case OrFrontWork::kWitness: {
        if (EnsureResolveCandidateWitness(n, front, session)) {
          ReinsertFrontResolveCandidate(candidates, PreferResolveMateOrCandidate);
          break;
        }
        // TT の証明が手順中の局面へ戻る候補では witness を作れない。外して次の候補を見る。
        if (candidates.size() < 2 || core_.ShouldStop() || session.resolve_mate_limit_hit ||
            session.tt_witness_limit_hit) {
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
  core_.StoreNodeValue(n, move, resolution.update, resolution.has_witness);
  if (witness_required && !resolution.has_witness) {
    return std::nullopt;
  }
  return resolution;
}

void ResolveStage::ConstructResolveMateAndCandidate(Node& n,
                                                    ResolveCandidate& candidate,
                                                    PvConstructionSession& session) {
  if (candidate.lookup.resolved) {
    return;
  }
  if (candidate.lookup.dn != 0) {
    const Move move = candidate.move;
    const MateLen child_len = candidate.lookup.len;
    if (child_len != MateLen::Zero()) {
      ++session.stats.and_descents;
      const auto move_scope = n.DoMoveScoped(move);
      const auto result = ResolveMateOr(n, child_len, session, false);
      if (result) {
        AdoptResolution(candidate, *result);
      } else {
        candidate.witness_missing = true;
        candidate.alternatives_incomplete = true;
        return;
      }
    }
  }
  candidate.lookup.resolved = true;
}

bool ResolveStage::EnsureResolveCandidateWitness(Node& n, ResolveCandidate& candidate, PvConstructionSession& session) {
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
    if (!child_result && session.complete_chain_rejected) {
      candidate.witness_missing = true;
      return false;
    }
    if (!child_result) {
      child_result = parent_type == NodeType::kOrNode ? ResolveMateAnd(n, candidate.lookup.len, session, true)
                                                      : ResolveMateOr(n, candidate.lookup.len, session, true);
    }
  }
  if (!child_result) {
    candidate.witness_missing = true;
    return false;
  }

  AdoptResolution(candidate, *child_result);
  candidate.lookup.resolved = candidate.lookup.repetition_start >= kMaxDepthFromRoot;
  candidate.witness_missing = candidate.lookup.pn == 0 && !candidate.has_witness;
  return !candidate.witness_missing && candidate.lookup.pn == 0;
}

std::optional<MateResolution> ResolveStage::TryResolveMateAndWitness(Node& n,
                                                                     MateLen max_len,
                                                                     std::vector<ResolveCandidate>& candidates,
                                                                     PvConstructionSession& session,
                                                                     bool require_witness) {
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

  ++session.stats.and_witness_attempts;
  if (require_witness) {
    EnsureResolveCandidateWitness(n, *seed, session);
  } else {
    ConstructResolveMateAndCandidate(n, *seed, session);
  }
  if ((require_witness && !seed->has_witness) || core_.ShouldStop() || seed->witness_missing || seed->lookup.pn != 0 ||
      seed->lookup.len > target_child_len) {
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
      const auto refreshed = core_.LookupProtectedEntryAfter(n, candidate.move);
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
        interposition_.MarkInvalidInterpositions(n, ordered_candidates, session);
        SortResolveCandidates(ordered_candidates, PreferResolveMateAndCandidate);
        const auto removal = RemoveRedundantInterpositions(ordered_candidates, &session.stats);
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
      if (interposition_.ProbeCaptureDependentDrops(n, verified_candidates, /*on_pv=*/true, session,
                                                    /*include_merged=*/true) &&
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

    auto selected =
        std::find_if(verified_candidates.begin(), verified_candidates.end(),
                     [&](const ResolveCandidate& candidate) { return candidate.move == selected_candidate.move; });
    if (selected == verified_candidates.end()) {
      return std::nullopt;
    }
    const bool selected_ready = require_witness ? selected->has_witness : selected->lookup.resolved;
    if (!selected_ready) {
      if (require_witness) {
        EnsureResolveCandidateWitness(n, *selected, session);
      } else {
        ConstructResolveMateAndCandidate(n, *selected, session);
      }
      if ((require_witness && !selected->has_witness) || selected->witness_missing || selected->lookup.pn != 0) {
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
                                                           bool require_witness) {
  return ResolveThroughFailureMemo(
      n, session, MakeResolveFailureKey(n, max_len, require_witness),
      core_.StrictDisplayReconstructing() ? nullptr : core_.CertifiedRepair().FindRule(n, max_len),
      [&] { return ResolveMateAndRecompare(n, max_len, session, require_witness); },
      [&] { return core_.ShouldStop(); });
}

// p99 しきい値導入時点で超過している既存関数 (lines=195)。分割は行わない。
// NOLINTNEXTLINE(readability-function-size)
std::optional<MateResolution> ResolveStage::ResolveMateAndRecompare(Node& n,
                                                                    MateLen max_len,
                                                                    PvConstructionSession& session,
                                                                    bool require_witness) {
  if (const auto proof = core_.LookupCertifiedRepairSeed(n, max_len)) {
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
    if (const auto entry = core_.LookupProtectedEntryAfter(n, candidate.move)) {
      candidate.lookup = *entry;
    }
    // 再比較中のみ、同じ実履歴で完成したHをこの直接lookup経路にも渡す。
    // TTへは書き戻さず、全防御の通常比較とwitness再構築を続ける。
    if (core_.CertifiedSeedRecompareConsume() && !core_.CertifiedRepair().proofs.empty() && candidate.lookup.pn == 0 &&
        candidate.lookup.len > MateLen::Zero() && IsUsablePvMove(n, candidate.move) &&
        !n.RepetitionStartOrInferiorAfter(candidate.move)) {
      if (!core_.CertifiedSeedRecompareConsume()()) {
        return std::nullopt;
      }
      std::optional<PvProofCertificate> completed;
      {
        const auto scope = n.DoMoveScoped(candidate.move);
        bool stopped = false;
        const auto* proof =
            core_.CertifiedRepair().FindIndexedProofForHistory(n, core_.CertifiedSeedRecompareConsume(), stopped);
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
                                                            core_.CertifiedSeedRecompareConsume()));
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

  if (const auto witness_update = TryResolveMateAndWitness(n, max_len, candidates, session, require_witness)) {
    TracePvRootReturn(core_.Reporter(), core_.Env(), n, "ResolveMateAnd", __LINE__);
    return witness_update;
  }
  if (session.complete_chain_rejected) {
    return std::nullopt;
  }

  std::vector<ResolveCandidate> all_candidates = candidates;
  const auto construct_candidates = [&](std::vector<ResolveCandidate>& targets, bool defer_interpositions) {
    for (ResolveCandidate& candidate : targets) {
      if (core_.ShouldStop()) {
        break;
      }
      if (!candidate.lookup.resolved && !(defer_interpositions && candidate.invalid_interposition)) {
        ConstructResolveMateAndCandidate(n, candidate, session);
      }
    }
  };

  // protected 候補の手数が実読で変わった場合は、除去前の候補集合へ戻して無駄合判定からやり直す。
  for (std::size_t pass = 0; pass <= all_candidates.size() && !core_.ShouldStop(); ++pass) {
    std::vector<ResolveCandidate> working_candidates = all_candidates;

    // 無駄合候補を除く応手を先に実読し、その長さで無駄合を再判定する。
    construct_candidates(working_candidates, /*defer_interpositions=*/true);
    all_candidates = working_candidates;
    interposition_.MarkInvalidInterpositions(n, working_candidates, session);
    SortResolveCandidates(working_candidates, PreferResolveMateAndCandidate);
    redundant_interposition = RemoveRedundantInterpositions(working_candidates, &session.stats);
    proof_by_invalid_drop = redundant_interposition.invalid_drop_removed;

    // 実読後も除去されなかった合駒は防御手として必要なので、その手順も構築する。
    construct_candidates(working_candidates, /*defer_interpositions=*/false);
    ReplaceCandidatesByMove(all_candidates, working_candidates);
    interposition_.MarkInvalidInterpositions(n, working_candidates, session);
    SortResolveCandidates(working_candidates, PreferResolveMateAndCandidate);
    const RedundantInterpositionRemovalResult final_redundant_interposition =
        RemoveRedundantInterpositions(working_candidates, &session.stats);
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

    const ResolveCandidate& selected_candidate = working_candidates.front();
    if (require_witness && !selected_candidate.has_witness) {
      const auto selected =
          std::find_if(all_candidates.begin(), all_candidates.end(),
                       [&](const ResolveCandidate& item) { return item.move == selected_candidate.move; });
      if (selected == all_candidates.end() || !EnsureResolveCandidateWitness(n, *selected, session)) {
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
  const auto entry = core_.LookupBestEntryAfter(n, target.move, false);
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
      core_.StoreNodeValue(n, seed_move, update, /*pv_chain_complete=*/true);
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
      const auto entry = core_.LookupBestEntryAfter(n, candidate.move, false);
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
      interposition_.MarkInvalidInterpositions(n, selection, session);
      SortResolveCandidates(selection, PreferResolveMateAndCandidate);
      removal = RemoveRedundantInterpositions(selection, &session.stats);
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

}  // namespace komori::search
