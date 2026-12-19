#ifndef KOMORI_SEARCH_CONSTRUCT_SHORTEN_SHORTEN_STAGE_HPP_
#define KOMORI_SEARCH_CONSTRUCT_SHORTEN_SHORTEN_STAGE_HPP_

#include <cstdint>
#include <optional>
#include <vector>

#include "komori/search/construct/interposition/interposition_stage.hpp"
#include "komori/search/construct/port/pv_core_port.hpp"
#include "komori/search/pv/resolve/resolve_candidate.hpp"
#include "komori/search/pv/types/certificate.hpp"
#include "komori/search/pv/types/request_and_value.hpp"
#include "komori/shogi/mate_len.hpp"
#include "komori/shogi/node.hpp"

namespace komori::search {
/// ShortenMate の段(ResolveMate で確定した手順を前提に、より短い証明を探す)。詰み探索の本体は `PvCorePort`
/// だけを通して使う。
class ShortenStage {
 public:
  ShortenStage(PvCorePort& core, InterpositionStage& interposition) : core_{core}, interposition_{interposition} {}

  struct ShortenResult {
    NodeValue update;
    bool selection_changed{true};
    MateShorteningKind kind{MateShorteningKind::kOrdinaryBound};
  };

  /// `ShortenMateOr` の候補ループが共有する入力と状態。
  struct ShortenOrLoop {
    Node& n;
    PvConstructionSession& session;
    std::vector<ResolveCandidate>& candidates;
    const PvWitnessNode* expected_witness;
    PnDn probe_thpn_max;
    MateLen node_max_len;
    bool can_limit_one_ply_probe;
    MateLen child_max_len;  ///< 子へ渡す探索長。採用した上界で縮む。
    bool and_attempted{false};
    std::optional<MateLen> best_and_len;
    int ancestor_limit_end_ply{0};  ///< 祖先の AND から渡された、詰み終端の根からの半手数の上限。0 は上限なし。
    bool stopped_by_ancestor_limit{
        false};  ///< 手順が祖先の上限 ancestor_limit_end_ply に収まり、それ以上縮めずに止めたか。

    void NoteAndLen(MateLen len) {
      child_max_len = std::min(child_max_len, len);
      best_and_len = best_and_len ? std::min(*best_and_len, len) : len;
    }
  };

  class ShortenWriteTrial;

  /// 先頭の応手が僅差の最長なら、次点より短く詰むかを確かめる。縮められれば先頭の応手を更新して true。
  bool VerifyNarrowLongestDefense(Node& n,
                                  std::vector<ResolveCandidate>& candidates,
                                  PnDn probe_thpn_max,
                                  PvConstructionSession& session);
  /// 分類probeを行うAND(`on_pv`)で、仮想捕獲で無効合を決める打合の取り駒を返した局面を有限探索する。
  /// 詰みが見つかれば true。中断したら false で、呼出側が中断を確かめる。
  bool ProbeVirtualCaptureDrops(Node& n,
                                const std::vector<ResolveCandidate>& candidates,
                                bool on_pv,
                                PvConstructionSession& session);
  /// 保護済みか未解決の先頭 `candidate` が PV の応手なら、TryCertifiedAndRepair の上界を親へ返す。
  std::optional<MateShortening> RepairExpectedAndFront(Node& n,
                                                       const ResolveCandidate& candidate,
                                                       MateLen max_len,
                                                       PvConstructionSession& session,
                                                       const PvWitnessNode* expected_witness,
                                                       bool* selection_changed);
  /// 根の手順構築で最長の応手が次点より大きく長ければ、ANDを次点の手数+1以内で有限探索する。
  /// 詰めば all_candidates の評価をTTから引き直して true。見つけた詰みはTTに残る。
  bool ProbeWideLongestDefense(Node& n,
                               const std::vector<ResolveCandidate>& candidates,
                               std::vector<ResolveCandidate>& all_candidates,
                               PvConstructionSession& session);
  /// ANDの短縮で調べる応手の順。並列のpost_adoption_extra_shorten中は、同順位なら完成手順に沿う応手を先にする。
  bool PreferShortenAndWork(const ResolveCandidate& lhs,
                            const ResolveCandidate& rhs,
                            const PvConstructionSession& session,
                            const PvWitnessNode* expected_witness) const;
  /// ResolveMate で確定した手順を前提に、より短い証明を探す短縮。
  std::optional<ShortenResult> ShortenMate(Node& n,
                                           MateLen max_len,
                                           PvConstructionSession& session,
                                           const PvWitnessNode* expected_witness);
  std::optional<MateShortening> ShortenMateOr(Node& n,
                                              MateLen max_len,
                                              MateLen node_max_len,
                                              PnDn probe_thpn_max,
                                              PvConstructionSession& session,
                                              const PvWitnessNode* expected_witness = nullptr,
                                              bool* selection_changed = nullptr);
  std::optional<MateShortening> ShortenMateAnd(Node& n,
                                               MateLen max_len,
                                               PnDn probe_thpn_max,
                                               PvConstructionSession& session,
                                               const PvWitnessNode* expected_witness = nullptr,
                                               bool* selection_changed = nullptr);
  std::optional<MateShortening> StoreShortenOrParent(Node& n,
                                                     ResolveCandidate& candidate,
                                                     MateLen node_max_len,
                                                     PvConstructionSession& session,
                                                     const PvWitnessNode* expected_witness);
  /// ShortenMate 全体の予算切れ、局所 slice の期限切れ、探索停止のいずれかなら true。
  bool IsShortenStopped(PvConstructionSession& session);
  /// `IsShortenStopped` に加え、PVメモリ上限到達でも true。
  bool IsShortenStoppedOrMemoryLimitHit(PvConstructionSession& session);
  /// 証明済み (`pn == 0`) 候補の処理。旧証明の再読を行う。
  void ShortenOrProvenChild(ShortenOrLoop& loop, ResolveCandidate& candidate);
  /// `resolved` でない証明済み候補を `ShortenMateAnd` で再読する。値を採用したら true。
  bool ShortenExistingProof(ShortenOrLoop& loop, ResolveCandidate& candidate);
  /// 未確定 (`pn != 0`) 候補の処理。unknown probe と、証明できた子の再読を行う。
  void ShortenOrUnknownChild(ShortenOrLoop& loop, ResolveCandidate& candidate);
  /// unknown 候補を probe する。probe を打ち切って候補を skip するなら false。
  bool ProbeUnknownChild(ShortenOrLoop& loop,
                         ResolveCandidate& candidate,
                         PnDn probe_threshold,
                         std::uint64_t node_limit,
                         std::optional<MateLen> explicit_max_len = std::nullopt);
  /// 根の改善で、証明済みの別の初手より根を縮める子の詰み手数の上限。probe はこれに無駄合の幅を足して読む。
  /// 対象外(根の改善でない、手数の比べられる証明済みの初手が無い)なら nullopt。
  static std::optional<MateLen> RootShorterProbeLen(const ShortenOrLoop& loop, const ResolveCandidate& candidate);
  /// slack超過で除外する新しい子証明を、slack内の長さ上限で読み直す。上限内の証明が得られたら true。
  bool ReprobeLongNewProof(ShortenOrLoop& loop, ResolveCandidate& candidate);
  /// 目標より大きく長い旧証明を持つ子を、旧証明の再帰の前に目標の手数上限の新しい探索で読み直す。
  /// 上限内の証明が得られたら書込みを残して true、得られなければ書込みを戻す。
  bool ReprobeFarLongerProof(ShortenOrLoop& loop, ResolveCandidate& candidate);
  /// 根で probe 1回の後も未解決の初手を、pn の小さい順に残りの予算内で読み足す。
  void ExtendRootUnknownProbes(ShortenOrLoop& loop);
  /// 根の未解決の初手1つを、しきい値を倍々にして配分内で probe し、証明できたら `tightened_max_len` を目標に再読する。
  /// `pending` はこの手を含め、まだ読み足していない初手の数。
  void ExtendRootUnknownProbe(ShortenOrLoop& loop,
                              ResolveCandidate& candidate,
                              std::uint64_t pending,
                              MateLen tightened_max_len);
  /// probe で新たに証明できた子を `ShortenMateAnd` で再読する。
  /// `slice_calls` があれば、親sliceが無いとき既定の候補枠で呼出回数だけ `*slice_calls` 以下とする局所sliceを
  /// 必ず作る。無ければ従来どおり、長い証明だけに既定の枠を作る。
  void ShortenNewProof(ShortenOrLoop& loop,
                       ResolveCandidate& candidate,
                       std::optional<std::uint64_t> slice_calls = std::nullopt);
  /// `ShortenNewProof` の再読本体。`ordinarily_promising` でなければ局所sliceを作る。
  void RecurseNewProof(ShortenOrLoop& loop,
                       ResolveCandidate& candidate,
                       std::optional<std::uint64_t> slice_calls,
                       bool ordinarily_promising);
  /// 先頭候補のOR子を `ShortenMateOr` で再帰的に短縮する。再帰で候補の手数が縮んだら true。
  bool ShortenCandidate(Node& n,
                        PvConstructionSession& session,
                        ResolveCandidate& candidate,
                        MateLen& child_max_len,
                        PnDn probe_thpn_max,
                        const PvWitnessNode* expected_witness,
                        bool selected_defense_shortened,
                        int ancestor_limit_end_ply);
  /// 推論で省けない応手を `ProbeOr` で調べる。停止したら false。
  bool SearchInferredDrops(Node& n, std::vector<ResolveCandidate>& candidates, PvConstructionSession& session);
  /// 応手なしの AND の詰み結果を保存する。
  std::optional<MateShortening> StoreShortenAndTerminal(Node& n,
                                                        bool proof_by_invalid_drop,
                                                        const PvWitnessNode* expected_witness,
                                                        bool* selection_changed);
  std::optional<MateShortening> StoreShortenAndParent(Node& n,
                                                      std::vector<ResolveCandidate>& candidates,
                                                      bool proof_by_invalid_drop,
                                                      bool* selection_changed);

 private:
  PvCorePort& core_;
  InterpositionStage& interposition_;
};
}  // namespace komori::search

#endif  // KOMORI_SEARCH_CONSTRUCT_SHORTEN_SHORTEN_STAGE_HPP_
