#ifndef KOMORI_SEARCH_CONSTRUCT_REFINE_REFINE_STAGE_HPP_
#define KOMORI_SEARCH_CONSTRUCT_REFINE_REFINE_STAGE_HPP_

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>

#include "komori/search/construct/port/pv_core_port.hpp"
#include "komori/search/params/engine_option.hpp"
#include "komori/search/pv/types/fwd.hpp"
#include "komori/search/pv/types/request_and_value.hpp"
#include "komori/shogi/mate_len.hpp"
#include "komori/shogi/node.hpp"

namespace komori::search {
class DisplayStage;
class ResolveStage;
class ShortenStage;

/// PV の改善反復の段(根の手順の再構築、候補の評価と採用、反復の前の準備と後の仕上げ)。詰み探索の本体は
/// `PvCorePort` だけを通して使う。
class RefineStage {
 public:
  RefineStage(PvCorePort& core, ResolveStage& resolve, ShortenStage& shorten, DisplayStage& display)
      : core_{core}, resolve_{resolve}, shorten_{shorten}, display_{display} {}

  void SetIterationExtendMax(std::uint32_t max) { pv_iteration_extend_max_ = max; }
  std::uint32_t IterationExtendMax() const { return pv_iteration_extend_max_; }
  void SetPrePvProofShortened(bool shortened) { pre_pv_proof_shortened_ = shortened; }
  bool PrePvProofShortened() const { return pre_pv_proof_shortened_; }

  /// 初回とrootの追加node上限を共有する。全体stop・時間制限は変更しない。
  static std::uint64_t PublishCompletedPvNodeEnd(std::atomic<std::uint64_t>* shared, std::uint64_t node_end);
  /// strict 選択の初期化、完成 PV の node 上限、continuation の準備を行い、改善の反復へ渡す状態を整える。
  void PrepareRefinementEntry(Node& n,
                              const PvConstructionRequest& request,
                              PvConstructionSession& session,
                              RefinementEntryState& st);
  void RefinePvConstruction(ConstructPvFrame& f, std::uint32_t first_iteration, std::uint32_t end_iteration);
  /// 根 OR `n` で選んだ手と同手数の witness を組める別の手を1つ探し、その手から始まる witness を返す。
  /// 修復は選んだ witness の上だけで行うため、同じ frontier で止まった後に別の手の側も1段だけ修復する。
  PvNodePtr<const PvWitnessNode> FindEqualRootAlternative(Node& n,
                                                          PvConstructionSession& session,
                                                          const MateResolution& selected);
  // RefinePvConstruction の反復を工程ごとに分けた関数。
  void PrepareRefinementSlice(ConstructPvFrame& f, RefinementIteration& it);
  RefinementFlow RunRefinementShortenStage(ConstructPvFrame& f, RefinementIteration& it);
  RefinementFlow ReconstructRefinementRoot(ConstructPvFrame& f, RefinementIteration& it);
  RefinementCandidateVerdict EvaluateRefinementCandidate(ConstructPvFrame& f, RefinementIteration& it);
  RefinementFlow AdoptRefinementCandidate(ConstructPvFrame& f,
                                          RefinementIteration& it,
                                          const RefinementCandidateVerdict& v);
  void ReconstructStrictDisplayAfterRefinement(ConstructPvFrame& f);
  void MeasureAndSeedCertificates(ConstructPvFrame& f);
  void UpdateWitnessReconstructReady(PvConstructionSession& session,
                                     std::optional<MovesFromRoot>& last_successful_pv,
                                     std::optional<MateResolution>& selected_root_result,
                                     bool& selected_line_validated,
                                     bool& continuation_active);
  void EnablePvContinuation(std::optional<MovesFromRoot>& last_successful_pv,
                            bool& continuation_active,
                            bool validated);
  /// 短縮した証明を根から組み直す。`pv_nodes` で切れる前に、値を決める応手だけの組み直しへ切り替える。
  std::optional<MateResolution> ResolveMateWithinBudget(Node& n, MateLen max_len, PvConstructionSession& session);
  std::optional<MateResolution> ReconstructStrictDisplay(Node& n,
                                                         MateLen max_len,
                                                         PvConstructionSession& session,
                                                         std::optional<MovesFromRoot>& last_successful_pv,
                                                         bool& strict_display_reconstruct_attempted);
  void ArmCompletedPvNodeEnd(bool completed_pv_work_cap,
                             std::atomic<std::uint64_t>* shared_completed_node_end,
                             PvConstructionSession& session);
  void UpdateStrictZeroSelection(MateLen max_len,
                                 Node& n,
                                 PvConstructionSession& session,
                                 std::optional<MovesFromRoot>& last_successful_pv,
                                 std::optional<NodeValue>& selected_root_update,
                                 bool& selected_line_validated,
                                 bool& selected_strict);
  void ExportOrdinaryPvResult(std::shared_ptr<const PvOrdinaryRuleResult>* ordinary_result,
                              const PvValidator& validator,
                              Node& n,
                              PvConstructionSession& session,
                              std::optional<MovesFromRoot>& last_successful_pv,
                              std::optional<NodeValue>& selected_root_update,
                              std::optional<MateResolution>& selected_root_result);
  bool HasReachedRefinementGoal(const PvValidator& validator,
                                Node& n,
                                std::optional<MovesFromRoot>& last_successful_pv,
                                std::optional<NodeValue>& selected_root_update);
  /// `pv` が `max_len` 手以内で、駒余りの無い厳密な詰みで終わる検証済みの手順か。
  bool IsRefinementGoalPv(const PvValidator& validator,
                          Node& n,
                          const std::optional<MovesFromRoot>& pv,
                          const std::optional<NodeValue>& update,
                          std::size_t max_len);
  void CapturePvStopCertificate(std::optional<MovesFromRoot>* completed_on_stop,
                                const PvValidator& validator,
                                Node& n,
                                MateLen max_len);

 private:
  PvCorePort& core_;
  ResolveStage& resolve_;
  ShortenStage& shorten_;
  DisplayStage& display_;
  bool pre_pv_proof_shortened_{false};
  std::uint32_t pv_iteration_extend_max_{kDefaultPvIterationExtendMax};
};
}  // namespace komori::search

#endif  // KOMORI_SEARCH_CONSTRUCT_REFINE_REFINE_STAGE_HPP_
