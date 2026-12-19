#ifndef KOMORI_SEARCH_CONSTRUCT_CERTIFIED_CERTIFIED_STAGE_HPP_
#define KOMORI_SEARCH_CONSTRUCT_CERTIFIED_CERTIFIED_STAGE_HPP_

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>

#include "komori/search/construct/interposition/interposition_stage.hpp"
#include "komori/search/construct/port/pv_core_port.hpp"
#include "komori/search/pv/budget/work_budget.hpp"
#include "komori/search/pv/types/certificate.hpp"
#include "komori/search/pv/types/request_and_value.hpp"
#include "komori/shogi/mate_len.hpp"
#include "komori/shogi/node.hpp"
#include "komori/tt/transposition_table.hpp"

namespace komori::search {
/// 認証付き修復と probe の段(完成した手順の防御を独立に検証し、より短い証明へ置き換える)。詰み探索の本体は
/// `PvCorePort` だけを通して使う。
class CertifiedStage {
 public:
  CertifiedStage(PvCorePort& core, InterpositionStage& interposition) : core_{core}, interposition_{interposition} {}

  /// 非終端Vの独立有限探索。実捕獲状態/補正状態は別々に渡す。
  std::optional<PvProofCertificate> ReadFinitePvVirtualProof(
      Node& n,
      MateLen actual_cap,
      const std::function<bool()>& consume,
      std::uint64_t time_ms,
      std::uint64_t requested_node_limit,
      std::uint64_t requested_read_limit,
      CertifiedRepairProbe& status,
      tt::TranspositionTable* guide_table = nullptr,
      std::unique_ptr<tt::TranspositionTable>* private_table = nullptr,
      std::optional<MateLen> rule_max_len = std::nullopt,
      bool expanded_budget = false,
      bool independent_leaf = false);
  /// 通常TTを読む別の探索本体を作り、その段を `read` に渡す。呼び出し元の探索本体の展開や停止の状態を汚さない。
  std::optional<PvProofCertificate> ReadWithIndependentCore(
      const std::function<std::optional<PvProofCertificate>(CertifiedStage&)>& read);

  /// 完成Hを保全し、一段・有限件のVを共通有限枠で取得する。
  std::shared_ptr<const PvRuleProofNode> ReadOneLevelPvRule(Node& n,
                                                            const PvNodePtr<const PvProofCertificateNode>& actual,
                                                            const std::shared_ptr<const PvRuleProofNode>& previous,
                                                            MateLen max_len,
                                                            const std::function<bool()>& consume,
                                                            std::uint64_t time_ms,
                                                            std::uint64_t node_limit,
                                                            std::uint64_t read_limit,
                                                            PvOneLevelStatus& status,
                                                            std::size_t request_limit = 1);

  /// 実捕獲直後の完成native Hから、max_len以下の完成Rを有限枠で構成する。未知はnullptrで元のHを保つ。
  /// nesting>0なら内側の合駒の捕獲直後Rと補正Rも同じ有限枠で1段ずつ組む。
  std::shared_ptr<const PvRuleProofNode> ReadVirtualNativeRule(
      Node& n,
      const PvNodePtr<const PvProofCertificateNode>& native,
      MateLen max_len,
      const std::function<bool()>& consume,
      PvWorkBudget::Share budget,
      std::uint64_t& spent_reads,
      const char*& reason,
      int nesting = 0,
      std::unique_ptr<tt::TranspositionTable>* leaf_table = nullptr);

  std::optional<PvProofCertificate> LookupCompletedPvDefense(const Node& current,
                                                             MateLen limit,
                                                             PvConstructionSession& session,
                                                             bool allow_unhinted);
  bool AuditCertifiedReselection(Node& n,
                                 MateResolution& candidate,
                                 const MateResolution& previous,
                                 PvConstructionSession& session);
  bool ConfirmCertifiedDefenseSelection(Node& n,
                                        Move chosen,
                                        MateLen length,
                                        Move previous,
                                        const PvProofCertificate& completed_previous,
                                        PvConstructionSession& session);
  /// 認証済み修復の probe。入力は context にまとめ、導出値は本関数が埋める。
  CertifiedRepairProbe ProbeCertifiedRepair(Node& n,
                                            const CertifiedRepairProbeContext& request,
                                            const std::function<bool()>& consume_input,
                                            std::unique_ptr<tt::TranspositionTable> private_table = nullptr);
  // ProbeCertifiedRepair の専有TTでの探索。probeをそのまま返すべきときtrueを返す。
  bool RunProbeIsolatedSearch(Node& n,
                              const CertifiedRepairProbeContext& ctx,
                              CertifiedRepairProbe& probe,
                              std::unique_ptr<PvCorePort>& local_core);
  // 専有TTの圧力停止を確認し、停止していればprobeへ理由と復元状態を記録してtrueを返す。
  bool ProbePrivatePressureStopped(Node& n,
                                   const CertifiedRepairProbeContext& ctx,
                                   const PvCorePort& local_core,
                                   CertifiedRepairProbe& probe);
  std::uint64_t ProbeCountedNodes(const CertifiedRepairProbeContext& ctx) const;
  TimePoint ProbeElapsed(const CertifiedRepairProbeContext& ctx) const;
  // ProbeCertifiedRepair の途中。親が保持する完成owner/子の完成Hと全AND応手を比較する。
  // probeをそのまま返すべきときtrueを返す。
  bool CompareAllAndDefenses(Node& n,
                             const CertifiedRepairProbeContext& ctx,
                             const std::function<std::optional<Move>(const Node&)>& local_guide,
                             CertifiedRepairProbe& probe,
                             std::uint64_t& owner_pool_reads);
  // ProbeCertifiedRepair の後半。完成Hから規則証明Rを合成してprobeへ載せる。
  void ComposeProbeVirtualRule(Node& n,
                               const CertifiedRepairProbeContext& ctx,
                               CertifiedRepairProbe& probe,
                               std::unique_ptr<PvCorePort>& local_core,
                               PvProofCertificateReadStatus& status,
                               std::uint64_t& rule_diagnostic_reads);
  std::optional<MateResolution> RepairSelectedOrCandidates(Node& n, PvConstructionSession& session);
  bool RepairDeferredOrProposals(Node& n, PvConstructionSession& session);
  bool RepairSelectedDeepOrNodes(Node& n, PvConstructionSession& session);
  /// 子で採ったRの短縮量 `improvement` を親 `expected` へ伝える。親でも採れたら短縮量を更新して true を返す。
  bool PropagateCertifiedImprovement(Node& n,
                                     PvConstructionSession& session,
                                     const PvWitnessNode* expected,
                                     const PvWorkBudget::Share& work,
                                     MateLen& improvement);
  std::optional<MateShortening> CertifiedBoundForParent(const Node& n,
                                                        const CertifiedRepairOutcome& outcome,
                                                        MateLen max_len,
                                                        std::uint64_t logical_node_limit,
                                                        std::optional<Move> forced = std::nullopt);
  CertifiedRepairOutcome TryCertifiedAndRepair(Node& n,
                                               MateLen max_len,
                                               PvConstructionSession& session,
                                               const PvWitnessNode* expected_witness,
                                               std::optional<Move> forced_root_move = std::nullopt);
  /// 選択済み合駒の比較依存を、子孫の任意短縮より先に再検証する。
  std::optional<MateShortening> RepairSelectedAndComparison(Node& n,
                                                            const ResolveCandidate& selected,
                                                            MateLen max_len,
                                                            PvConstructionSession& session,
                                                            const PvWitnessNode* expected_witness,
                                                            bool* selection_changed);

 private:
  PvCorePort& core_;
  InterpositionStage& interposition_;
};
}  // namespace komori::search

#endif  // KOMORI_SEARCH_CONSTRUCT_CERTIFIED_CERTIFIED_STAGE_HPP_
