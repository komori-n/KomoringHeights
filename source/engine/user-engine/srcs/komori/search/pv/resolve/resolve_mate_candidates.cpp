#include "komori/search/pv/resolve/resolve_mate_candidates.hpp"

#include <algorithm>
#include <tuple>
#include <vector>

#include "komori/common/pv_candidate_order.hpp"
#include "komori/search/pv/resolve/resolve_candidate.hpp"
#include "komori/search/pv/resolve/resolve_mate_lookup.hpp"

namespace komori::search {

ResolveMateMoveOrderKey ResolveMateMoveOrderKeyFor(const Node& n, Move move) {
  const bool drop = is_drop(move);
  const int captured_piece_value =
      drop || !n.Pos().capture(move) ? 0 : static_cast<int>(raw_type_of(n.Pos().piece_on(to_sq(move))));
  return ResolveMateMoveOrderKey{captured_piece_value, drop ? static_cast<int>(move_dropped_piece(move)) : 0, drop,
                                 is_promote(move)};
}

namespace {

// 手数と駒余りが同じ攻方の手は、持駒を残す盤上の手を打つ手より先に解き、盤上の手は高い駒を取る手と成る手を、
// 打つ手は高い駒を先にする。どの段を外しても PV が伸びる問題があった。
auto AttackerMoveKindRank(const ResolveMateMoveOrderKey& key) {
  return std::tuple{key.is_drop, -key.captured_piece_value, !key.is_promote, -key.dropped_piece_value};
}

// 手数と駒余りが同じ応手は、攻方の駒を高い順に取る手を先に、打つ手(合駒)を盤上の応手より後に解く。取る手を後にすると
// PV が伸びる問題があり、合駒を先にすると盤上の応手と同じ手数の合駒を PV に選ぶ。
auto DefenderMoveKindRank(const ResolveMateMoveOrderKey& key) {
  return std::tuple{-key.captured_piece_value, key.is_drop};
}

// resolved(PV保護済み)の候補を前へ出すか後ろへ回すかだけが、`PreferResolveMateOrCandidate` と
// `PreferTtPvOrCandidate` で違う。
bool PreferOrCandidate(const ResolveCandidate& lhs, const ResolveCandidate& rhs, bool prefer_resolved) {
  if (lhs.lookup.pn != rhs.lookup.pn) {
    return lhs.lookup.pn < rhs.lookup.pn;
  }
  if (lhs.lookup.dn != rhs.lookup.dn) {
    return lhs.lookup.dn < rhs.lookup.dn;
  }
  if (const auto order = ComparePvCandidate(PvSide::kAttacker, lhs.lookup.len, lhs.lookup.effective_unused,
                                            rhs.lookup.len, rhs.lookup.effective_unused);
      order != PvOrder::kEqual) {
    return order == PvOrder::kLhsBetter;
  }
  if (lhs.own_pv_move != rhs.own_pv_move) {
    return lhs.own_pv_move;
  }
  if (lhs.lookup.resolved != rhs.lookup.resolved) {
    return lhs.lookup.resolved == prefer_resolved;
  }
  if (const auto lhs_rank = AttackerMoveKindRank(lhs.move_order_key),
      rhs_rank = AttackerMoveKindRank(rhs.move_order_key);
      lhs_rank != rhs_rank) {
    return lhs_rank < rhs_rank;
  }
  return lhs.move < rhs.move;
}

bool PreferAndCandidate(const ResolveCandidate& lhs,
                        std::size_t lhs_mate_len,
                        const ResolveCandidate& rhs,
                        std::size_t rhs_mate_len) {
  if (lhs.lookup.dn != rhs.lookup.dn) {
    return lhs.lookup.dn < rhs.lookup.dn;
  }
  if (lhs.lookup.pn != rhs.lookup.pn) {
    return lhs.lookup.pn < rhs.lookup.pn;
  }
  // 除外が成立しなかった合駒も、残る防御として実際の上界で比較する。
  const auto order = lhs.lookup.pn == 0 && rhs.lookup.pn == 0
                         ? ComparePvCandidate(PvSide::kDefender, lhs_mate_len, lhs.lookup.effective_unused,
                                              rhs_mate_len, rhs.lookup.effective_unused)
                         : ComparePvCandidate(PvSide::kAttacker, lhs.lookup.len, lhs.lookup.effective_unused,
                                              rhs.lookup.len, rhs.lookup.effective_unused);
  if (order != PvOrder::kEqual) {
    return order == PvOrder::kLhsBetter;
  }
  if (lhs.lookup.resolved != rhs.lookup.resolved) {
    return lhs.lookup.resolved;
  }
  if (const auto lhs_rank = DefenderMoveKindRank(lhs.move_order_key),
      rhs_rank = DefenderMoveKindRank(rhs.move_order_key);
      lhs_rank != rhs_rank) {
    return lhs_rank < rhs_rank;
  }
  return lhs.move < rhs.move;
}

}  // namespace

bool PreferResolveMateOrCandidate(const ResolveCandidate& lhs, const ResolveCandidate& rhs) {
  return PreferOrCandidate(lhs, rhs, /*prefer_resolved=*/false);
}

bool PreferResolveMateAndCandidate(const ResolveCandidate& lhs, const ResolveCandidate& rhs) {
  const std::size_t lhs_mate_len = static_cast<std::size_t>(lhs.lookup.len.Len()) + 1;
  const std::size_t rhs_mate_len = static_cast<std::size_t>(rhs.lookup.len.Len()) + 1;
  return PreferAndCandidate(lhs, lhs_mate_len, rhs, rhs_mate_len);
}

std::size_t CalcShortenWorkPriority(const ResolveCandidate& candidate) {
  const auto length = static_cast<std::size_t>(candidate.lookup.len.Len()) + 1;
  const auto penalty = static_cast<std::size_t>(kInvalidInterpositionPriorityPenalty);
  return candidate.invalid_interposition && !candidate.grouped_proven_new && candidate.fixed_capture
             ? (length > penalty ? length - penalty : 0)
             : length;
}

bool PreferShortenAndWorkCandidate(const ResolveCandidate& lhs, const ResolveCandidate& rhs) {
  return PreferAndCandidate(lhs, CalcShortenWorkPriority(lhs), rhs, CalcShortenWorkPriority(rhs));
}

bool PreferTtPvOrCandidate(const ResolveCandidate& lhs, const ResolveCandidate& rhs) {
  return PreferOrCandidate(lhs, rhs, /*prefer_resolved=*/true);
}

void DeferFarDropCheck(const Node& n, ResolveCandidate& candidate) {
  if (!candidate.move_order_key.is_drop || candidate.lookup.pn == 0 || candidate.lookup.pn >= kPnDnUnit) {
    return;
  }
  const auto interposition_squares = between_bb(n.AndKingSquare(), to_sq(candidate.move)).pop_count();
  candidate.lookup.pn += kPnDnUnit * static_cast<PnDn>(interposition_squares);
}

void RestoreRetainedResolveCandidates(std::vector<ResolveCandidate>& candidates,
                                      std::vector<ResolveCandidate>& all_candidates) {
  for (const auto& updated : candidates) {
    const auto found = std::find_if(all_candidates.begin(), all_candidates.end(),
                                    [&](const auto& item) { return item.move == updated.move; });
    if (found != all_candidates.end()) {
      *found = updated;
    }
  }
  for (auto& candidate : all_candidates) {
    candidate.shorten_restored =
        candidate.shorten_restored || std::none_of(candidates.begin(), candidates.end(),
                                                   [&](const auto& current) { return current.move == candidate.move; });
  }
  candidates = all_candidates;
}

bool IsRedundantInterposition(const ResolveCandidate& candidate, MateLen valid_len) {
  if (candidate.retsq_kept_drop) {
    return false;
  }
  if (candidate.merge_interposition && candidate.lookup.pn == 0) {
    return true;
  }
  return candidate.invalid_interposition && (candidate.lookup.pn == 0 || candidate.inferred_drop_mate) &&
         candidate.fixed_capture &&
         candidate.fixed_capture->branch_upper <= valid_len + kRedundantInterpositionLengthSlack;
}

MateLen ValidReplyLen(const ResolveCandidate& candidate) {
  const MateLen len = candidate.lookup.len + 1;
  return candidate.memo_valid_len ? std::min(len, *candidate.memo_valid_len) : len;
}

MateLen RedundancyValidLen(const std::vector<ResolveCandidate>& candidates) {
  for (const ResolveCandidate& candidate : candidates) {
    // 返却則の基準 M は空中の合を数えない。数えると値を決める玉の隣の有効合を除く。
    if (candidate.lookup.pn == 0 && !candidate.invalid_interposition && !candidate.air_drop) {
      return ValidReplyLen(candidate);
    }
  }
  return MateLen::Zero();
}

MateLen RedundancyAirValidLen(const std::vector<ResolveCandidate>& candidates, MateLen valid_len) {
  MateLen air_valid_len = valid_len;
  for (const ResolveCandidate& candidate : candidates) {
    if (candidate.adjacent_drop && candidate.lookup.pn == 0 && !IsRedundantInterposition(candidate, valid_len)) {
      air_valid_len = std::max(air_valid_len, ValidReplyLen(candidate));
    }
  }
  return air_valid_len;
}

bool LongRepliesRemovedOnlyByAdjacentDrops(const std::vector<ResolveCandidate>& candidates, MateLen min_len) {
  const MateLen valid_len = RedundancyValidLen(candidates);
  const MateLen air_valid_len = RedundancyAirValidLen(candidates, valid_len);
  bool removed_only_by_adjacent = false;
  for (const ResolveCandidate& candidate : candidates) {
    if (candidate.lookup.pn != 0 || candidate.lookup.len < min_len || IsRedundantInterposition(candidate, valid_len)) {
      continue;
    }
    if (!candidate.air_drop || !IsRedundantInterposition(candidate, air_valid_len)) {
      return false;
    }
    removed_only_by_adjacent = true;
  }
  return removed_only_by_adjacent;
}

RedundantInterpositionRemovalResult RemoveRedundantInterpositions(std::vector<ResolveCandidate>& candidates,
                                                                  ResolveStats* stats) {
  RedundantInterpositionRemovalResult result;
  const MateLen valid_len = RedundancyValidLen(candidates);
  const MateLen air_valid_len = RedundancyAirValidLen(candidates, valid_len);

  std::size_t output = 0;
  for (std::size_t i = 0; i < candidates.size(); ++i) {
    auto& candidate = candidates[i];
    const bool redundant = IsRedundantInterposition(candidate, candidate.air_drop ? air_valid_len : valid_len);
    if (stats && candidate.invalid_interposition && candidate.lookup.pn == 0) {
      stats->b_fixed_capture_removed += redundant;
    }
    if (stats && candidate.inferred_drop_mate && redundant) {
      ++stats->inferred_drop_removed;
    }
    if (!redundant) {
      if (output != i) {
        candidates[output] = candidate;
      }
      ++output;
      continue;
    }

    result.invalid_drop_removed = true;
  }
  // output は candidates の走査位置なので ptrdiff_t の範囲内である。
  candidates.erase(candidates.begin() + static_cast<std::ptrdiff_t>(output), candidates.end());
  return result;
}

int EndPlyFromRoot(int parent_depth, const ResolveCandidate& candidate) {
  return parent_depth + 1 + static_cast<int>(candidate.lookup.len.Len());
}

bool IsFiniteProof(const ResolveCandidate& candidate) {
  return candidate.lookup.pn == 0 && candidate.lookup.repetition_start >= kMaxDepthFromRoot;
}

bool AllRepliesEndWithinPly(int and_depth,
                            const std::vector<ResolveCandidate>& candidates,
                            int ancestor_limit_end_ply) {
  return ancestor_limit_end_ply > 0 && std::all_of(candidates.begin(), candidates.end(), [&](const auto& c) {
           return IsFiniteProof(c) && EndPlyFromRoot(and_depth, c) <= ancestor_limit_end_ply;
         });
}

int KeptRepliesLimitEndPly(int and_depth,
                           const std::vector<ResolveCandidate>& all,
                           const std::vector<ResolveCandidate>& kept,
                           int ancestor_limit_end_ply) {
  if (ancestor_limit_end_ply <= 0) {
    return 0;
  }
  const bool removed_beyond_limit = std::any_of(all.begin(), all.end(), [&](const ResolveCandidate& c) {
    return (!IsFiniteProof(c) || EndPlyFromRoot(and_depth, c) > ancestor_limit_end_ply) &&
           std::none_of(kept.begin(), kept.end(), [&](const ResolveCandidate& k) { return k.move == c.move; });
  });
  // AND の手数は偶数なので、除く合駒と kept の手数の差は kRedundantInterpositionLengthSlack より 1 小さい。
  const int margin = removed_beyond_limit ? kRedundantInterpositionLengthSlack - 1 : 0;
  return std::max(0, ancestor_limit_end_ply - margin);
}

int NegligibleReplyEndPly(int and_depth,
                          const std::vector<ResolveCandidate>& all,
                          const std::vector<ResolveCandidate>& kept,
                          int ancestor_limit_end_ply) {
  int end_ply = KeptRepliesLimitEndPly(and_depth, all, kept, ancestor_limit_end_ply);
  for (const ResolveCandidate& reply : kept) {
    if (reply.lookup.resolved && IsFiniteProof(reply)) {
      end_ply = std::max(end_ply, EndPlyFromRoot(and_depth, reply) - 1);
    }
  }
  return end_ply;
}

const ResolveCandidate* FindBestMateWithinPly(int or_depth,
                                              const std::vector<ResolveCandidate>& candidates,
                                              int ancestor_limit_end_ply) {
  if (ancestor_limit_end_ply <= 0 || candidates.empty()) {
    return nullptr;
  }
  const auto best = std::min_element(candidates.begin(), candidates.end(), PreferResolveMateOrCandidate);
  return IsFiniteProof(*best) && EndPlyFromRoot(or_depth, *best) <= ancestor_limit_end_ply ? &*best : nullptr;
}

void AdoptResolution(ResolveCandidate& candidate, const MateResolution& result) {
  static_cast<NodeValue&>(candidate.lookup) = result.update;
  candidate.witness = result.witness;
  candidate.has_witness = result.has_witness;
  candidate.stopped_by_ancestor_limit = result.stopped_by_ancestor_limit;
}

std::vector<ResolveCandidate>& ResolveCandidates(const Node& n, ResolveMateScratch& scratch) {
  scratch.move_picker.emplace(n);
  std::vector<ResolveCandidate>& candidates = scratch.candidate_buffers[n.GetDepth()];
  candidates.clear();
  candidates.reserve(scratch.move_picker->size());
  for (const ExtMove& move : *scratch.move_picker) {
    LookupEntry lookup;
    lookup.hand = n.OrHandAfter(move.move);
    lookup.pn = 1;
    lookup.dn = 1;
    lookup.in_tt = false;
    if (const auto repetition_start = n.RepetitionStartOrInferiorAfter(move.move)) {
      lookup = LookupFromSearchResult(lookup.hand, tt::SearchResult::MakeRepetition(lookup.hand, *repetition_start));
    }
    candidates.push_back(ResolveCandidate{move.move, lookup, ResolveMateMoveOrderKeyFor(n, move.move), false, false,
                                          nullptr, false, false});
  }
  return candidates;
}

void RestoreMaterializedResolveCandidates(const std::vector<ResolveCandidate>& materialized_candidates,
                                          std::vector<ResolveCandidate>& candidates) {
  for (ResolveCandidate& candidate : candidates) {
    const auto materialized =
        std::find_if(materialized_candidates.begin(), materialized_candidates.end(),
                     [&](const ResolveCandidate& item) { return item.move == candidate.move && item.has_witness; });
    if (materialized == materialized_candidates.end()) {
      continue;
    }
    candidate.lookup = materialized->lookup;
    candidate.witness = materialized->witness;
    candidate.has_witness = true;
    candidate.witness_missing = false;
  }
}

}  // namespace komori::search
