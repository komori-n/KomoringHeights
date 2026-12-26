#ifndef KOMORI_SEARCH_CONSTRUCT_RESOLVE_RESOLVE_STAGE_HPP_
#define KOMORI_SEARCH_CONSTRUCT_RESOLVE_RESOLVE_STAGE_HPP_

#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include "komori/search/construct/interposition/interposition_stage.hpp"
#include "komori/search/construct/port/pv_core_port.hpp"
#include "komori/search/pv/resolve/resolve_candidate.hpp"
#include "komori/search/pv/rule/redundant_interposition.hpp"
#include "komori/search/pv/types/certificate.hpp"
#include "komori/search/pv/types/request_and_value.hpp"
#include "komori/shogi/mate_len.hpp"
#include "komori/shogi/node.hpp"

namespace komori::search {
/// witness と ResolveMate の段(TT の証明から最短・駒余り最小の手順を確定し、witness を組む)。
/// 詰み探索の本体は `PvCorePort` だけを通して使う。
class ResolveStage {
 public:
  ResolveStage(PvCorePort& core, InterpositionStage& interposition) : core_{core}, interposition_{interposition} {}

  struct ExactParentRecord {
    LookupEntry lookup;
    Move move;
  };

  /// 詰む手順 `seed` の末尾から、ResolveMate と同じ値で witness を組む。玉方局面で手順外の受けの方が長ければ、
  /// その枝だけを組み直して手順を切り替える。組めなければ nullopt。
  std::optional<MateResolution> ResolveSeedLineWitness(Node& n,
                                                       const MovesFromRoot& seed,
                                                       PvConstructionSession& session);
  /// 受け `target` が `len` 手以内で詰むかを `node_limit` node まで探す。詰めば `target` の値を更新して true。
  bool ProveSeedLineReplyWithin(Node& n, ResolveCandidate& target, MateLen len, std::uint64_t node_limit);
  /// 同長の先頭の受け `target` を2手短く証明し直す。縮めば true。縮まない確認は session に記録して繰り返さない。
  bool ShortenTiedReply(Node& n, ResolveCandidate& target, PvConstructionSession& session);
  /// TT 上の証明から最短・駒余り最小の手順を確定する再帰処理の入口。
  std::optional<MateResolution> ResolveMate(Node& n, MateLen max_len, PvConstructionSession& session);
  /// `resolution` の値を `n` に書き戻して返す。`witness_required` で witness を作れていなければ nullopt。
  std::optional<MateResolution> StoreResolution(const Node& n,
                                                Move move,
                                                const MateResolution& resolution,
                                                bool witness_required);
  /// 詰みが根から `ancestor_limit_end_ply` 半手以下で終わると分かれば、最短と確かめずに
  /// `stopped_by_ancestor_limit` を立てて返す。0 なら最短まで解決する。
  std::optional<MateResolution> ResolveMateOr(Node& n,
                                              MateLen max_len,
                                              PvConstructionSession& session,
                                              bool require_witness,
                                              int ancestor_limit_end_ply = 0);
  std::optional<MateResolution> ResolveMateOrRecompare(Node& n,
                                                       MateLen max_len,
                                                       PvConstructionSession& session,
                                                       bool require_witness,
                                                       int ancestor_limit_end_ply = 0);
  /// OR `n` の候補のうち読んだ量の無い値を、子を読んだ TT の値に置き換える。
  void ProbeUnreadOrCandidates(Node& n,
                               std::vector<ResolveCandidate>& candidates,
                               const std::pair<Key, std::uint64_t>& failure_key,
                               PvConstructionSession& session);
  /// TT の自局面の詰みが `kResolveShortProofLen` より長い OR `n` で、その手数以内の詰みを経路つきで探して TT へ書く。
  void StoreShortOwnProof(Node& n, MateLen max_len, PvConstructionSession& session);
  /// 先頭の候補が witness つきで `kResolveShortProofLen` 以内に詰む OR `n` で、未解決の候補がより短く詰むか探して
  /// TT と候補を更新する。更新したら true。
  bool StoreShorterOrCandidateProofs(Node& n,
                                     std::vector<ResolveCandidate>& candidates,
                                     PvConstructionSession& session);
  /// AND `n` の受けのうち TT の詰みが `max_len - 1` より長いものを、その手数以内で詰むか探して TT と候補を更新する。
  /// `max_len` より長い子の証明が resolved のまま残ると、その受けが選ばれて AND が `max_len` を超えるため。
  void StoreShortAndChildProofs(Node& n,
                                MateLen max_len,
                                std::vector<ResolveCandidate>& candidates,
                                PvConstructionSession& session);
  std::optional<MateResolution> ResolveMateAnd(Node& n,
                                               MateLen max_len,
                                               PvConstructionSession& session,
                                               bool require_witness,
                                               int ancestor_limit_end_ply = 0);
  std::optional<MateResolution> ResolveMateAndRecompare(Node& n,
                                                        MateLen max_len,
                                                        PvConstructionSession& session,
                                                        bool require_witness,
                                                        int ancestor_limit_end_ply);
  /// `source` の写しを無効合の印付け、整列、冗長合の除去の順に整えて `ordered` へ入れる。
  /// `restore_materialized` なら、印付けで落ちた `source` の witness を戻してから整列する。
  RedundantInterpositionRemovalResult OrderAndCandidates(Node& n,
                                                         const std::vector<ResolveCandidate>& source,
                                                         std::vector<ResolveCandidate>& ordered,
                                                         PvConstructionSession& session,
                                                         bool restore_materialized);
  void ConstructResolveMateAndCandidate(Node& n,
                                        ResolveCandidate& candidate,
                                        PvConstructionSession& session,
                                        int ancestor_limit_end_ply = 0);
  bool EnsureResolveCandidateWitness(Node& n,
                                     ResolveCandidate& candidate,
                                     PvConstructionSession& session,
                                     int ancestor_limit_end_ply = 0);
  std::optional<MateResolution> ReadCompletePvChain(Node& n,
                                                    const LookupEntry& expected_lookup,
                                                    PvConstructionSession& session);
  std::optional<MateResolution> ReadCompletePvChainCached(Node& n,
                                                          const LookupEntry& expected_lookup,
                                                          PvConstructionSession& session);
  std::optional<MateResolution> ReadPvWitnessFromTt(Node& n, MateLen len, PvConstructionSession& session);
  bool SearchAndUpdateCandidates(Node& n,
                                 std::vector<ResolveCandidate>& candidates,
                                 MateLen child_max_len,
                                 PvConstructionSession& session);
  std::optional<MateResolution> ReadPvWitnessFromTtImpl(Node& n, MateLen len, PvConstructionSession& session);
  bool ReadPvWitnessThroughCandidate(Node& n, ResolveCandidate& candidate, PvConstructionSession& session);
  std::optional<ExactParentRecord> LookupCompleteExactParentRecord(const Node& n,
                                                                   const LookupEntry& expected_lookup) const;
  std::optional<ExactParentRecord> LookupExactParentRecord(const Node& n, MateLen max_len) const;
  std::optional<MateResolution> TryResolveMateAndWitness(Node& n,
                                                         MateLen max_len,
                                                         std::vector<ResolveCandidate>& candidates,
                                                         PvConstructionSession& session,
                                                         bool require_witness,
                                                         int ancestor_limit_end_ply);

 private:
  /// AND の応手 `all` から無駄合を除いた `kept` に渡す祖先上限。0 なら最短まで解決する。
  static int ReplyLimitEndPly(const Node& n,
                              const std::vector<ResolveCandidate>& all,
                              const std::vector<ResolveCandidate>& kept,
                              const PvConstructionSession& session,
                              int ancestor_limit_end_ply);
  /// 祖先上限までに終わると分かった局面の値を、保護せずに TT へ書いて返す。
  MateResolution StopAtAncestorLimit(const Node& n, Move move, const NodeValue& update);
  /// AND の応手 `all` から無駄合を除いた `kept` が全て祖先上限までに終わるなら、その値で止める。
  std::optional<MateResolution> TryStopAndAtAncestorLimit(const Node& n,
                                                          const std::vector<ResolveCandidate>& all,
                                                          const std::vector<ResolveCandidate>& kept,
                                                          bool proof_by_invalid_drop,
                                                          int ancestor_limit_end_ply);

  PvCorePort& core_;
  InterpositionStage& interposition_;
};
}  // namespace komori::search

#endif  // KOMORI_SEARCH_CONSTRUCT_RESOLVE_RESOLVE_STAGE_HPP_
