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

// 並び順で最初の印のない proven 候補の ValidReplyLen（なければ 0）。
MateLen RedundancyValidLen(const std::vector<ResolveCandidate>& candidates);

// 返却則の規則4で空中の合を除く基準 max(M, A)。A は玉の隣の打合で除かれないものの ValidReplyLen の最大。
MateLen RedundancyAirValidLen(const std::vector<ResolveCandidate>& candidates, MateLen valid_len);

RedundantInterpositionRemovalResult RemoveRedundantInterpositions(std::vector<ResolveCandidate>& candidates,
                                                                  ResolveStats* stats = nullptr);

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
