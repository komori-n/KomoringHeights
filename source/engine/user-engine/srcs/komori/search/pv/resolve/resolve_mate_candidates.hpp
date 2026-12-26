/**
 * @brief 手順構築のResolveMate候補の生成、優先順位、無駄合の除去。
 */
#ifndef KOMORI_SEARCH_PV_RESOLVE_RESOLVE_MATE_CANDIDATES_HPP_
#define KOMORI_SEARCH_PV_RESOLVE_RESOLVE_MATE_CANDIDATES_HPP_

#include <cstddef>
#include <vector>

#include "komori/search/pv/resolve/resolve_candidate.hpp"
#include "komori/search/pv/types/certificate.hpp"
#include "komori/search/pv/types/repair_state.hpp"
#include "komori/search/pv/types/request_and_value.hpp"
#include "komori/shogi/node.hpp"

namespace komori::search {
ResolveMateMoveOrderKey ResolveMateMoveOrderKeyFor(const Node& n, Move move);

bool PreferResolveMateOrCandidate(const ResolveCandidate& lhs, const ResolveCandidate& rhs);

bool PreferResolveMateAndCandidate(const ResolveCandidate& lhs, const ResolveCandidate& rhs);

// ShortenMateの探索順だけに従来の補正を使う。返却する防御は除外後に実際の上界で選ぶ。
std::size_t CalcShortenWorkPriority(const ResolveCandidate& candidate);

bool PreferShortenAndWorkCandidate(const ResolveCandidate& lhs, const ResolveCandidate& rhs);

bool PreferTtPvOrCandidate(const ResolveCandidate& lhs, const ResolveCandidate& rhs);

// pn が 1 単位に満たない(まだ単位の値を持たない)遠い打ち王手は、合駒できるマスごとに 1 単位を pn に足して後に回す。
void DeferFarDropCheck(const Node& n, ResolveCandidate& candidate);

void RestoreRetainedResolveCandidates(std::vector<ResolveCandidate>& candidates,
                                      std::vector<ResolveCandidate>& all_candidates);

// 無駄合として除外できる条件。valid_len は RedundancyValidLen で求める。
bool IsRedundantInterposition(const ResolveCandidate& candidate, MateLen valid_len);

// 印のない proven 候補の手数 + 1。厳密探索で確かめた有効合はその手数で数える。
MateLen ValidReplyLen(const ResolveCandidate& candidate);

// 並び順で最初の、印のない proven で空中の合でない候補の ValidReplyLen（なければ 0）。
MateLen RedundancyValidLen(const std::vector<ResolveCandidate>& candidates);

// 返却則の規則4で空中の合を除く基準 max(M, A)。A は玉の隣の打合で除かれないものの ValidReplyLen の最大。
MateLen RedundancyAirValidLen(const std::vector<ResolveCandidate>& candidates, MateLen valid_len);

// 応手の後の手数が `min_len` 以上の応手がすべて除かれ、その中に A が無ければ残る空中の合があるか。A は TT の手数に
// よる上界なので、真なら、A を支える打合を返却則で縮めるまで空中の合を除けるとは限らない。
bool LongRepliesRemovedOnlyByAdjacentDrops(const std::vector<ResolveCandidate>& candidates, MateLen min_len);

RedundantInterpositionRemovalResult RemoveRedundantInterpositions(std::vector<ResolveCandidate>& candidates,
                                                                  ResolveStats* stats = nullptr);

// 候補の手の後の詰みが終わる、根からの半手数。parent_depth は候補の手を指す局面の深さ。
int EndPlyFromRoot(int parent_depth, const ResolveCandidate& candidate);

// 千日手に依らない詰みか。
bool IsFiniteProof(const ResolveCandidate& candidate);

// AND の全応手の詰みが祖先上限 ancestor_limit_end_ply 以下で終わるか。上限が無ければ(0)偽。
bool AllRepliesEndWithinPly(int and_depth, const std::vector<ResolveCandidate>& candidates, int ancestor_limit_end_ply);

// AND の応手 all から無駄合を除いた kept が全てこの半手数以下で終わるなら、AND も祖先上限以下で終わる。0 は上限なし。
// 無駄合を除く基準は kept の手数なので、最短でない手数を基準にすると、実際には残る合駒まで除くことがある。
// 祖先上限を超える合駒を除いたときは、その合駒が残る場合の差だけ早く終わることを kept に求める。
int KeptRepliesLimitEndPly(int and_depth,
                           const std::vector<ResolveCandidate>& all,
                           const std::vector<ResolveCandidate>& kept,
                           int ancestor_limit_end_ply);

// all から無駄合を除いた kept のうち、この半手数以下で終わる応手は AND の値を決めない。0 なら分からない。
// 最短と確かめた(`resolved`)応手より早く終わるか、KeptRepliesLimitEndPly 以下で終わる応手がこれに当たる。
int NegligibleReplyEndPly(int and_depth,
                          const std::vector<ResolveCandidate>& all,
                          const std::vector<ResolveCandidate>& kept,
                          int ancestor_limit_end_ply);

// OR の候補のうち祖先上限以下で終わる最良の詰み。無ければ nullptr。
const ResolveCandidate* FindBestMateWithinPly(int or_depth,
                                              const std::vector<ResolveCandidate>& candidates,
                                              int ancestor_limit_end_ply);

// 子を解決した値と witness を候補に写す。`resolved` は呼び出し側が決める。
void AdoptResolution(ResolveCandidate& candidate, const MateResolution& result);

std::vector<ResolveCandidate>& ResolveCandidates(const Node& n, ResolveMateScratch& scratch);

template <typename Prefer>
void SortResolveCandidates(std::vector<ResolveCandidate>& candidates, Prefer prefer) {
  if (candidates.size() < 2) {
    return;
  }
  std::stable_sort(candidates.begin(), candidates.end(), prefer);
}

void RestoreMaterializedResolveCandidates(const std::vector<ResolveCandidate>& materialized_candidates,
                                          std::vector<ResolveCandidate>& candidates);

template <typename Prefer>
void ReinsertFrontResolveCandidate(std::vector<ResolveCandidate>& candidates, Prefer prefer) {
  if (candidates.size() < 2) {
    return;
  }

  const auto begin = candidates.begin();
  const auto insertion = std::lower_bound(begin + 1, candidates.end(), *begin, prefer);
  std::rotate(begin, begin + 1, insertion);
}

}  // namespace komori::search
#endif  // KOMORI_SEARCH_PV_RESOLVE_RESOLVE_MATE_CANDIDATES_HPP_
