/**
 * @brief 手順構築の選択比較。候補同士の品質比較と、反復・規則表示の採否判定を行う。
 */
#ifndef KOMORI_SEARCH_PV_CERTIFICATE_SELECTION_COMPARE_HPP_
#define KOMORI_SEARCH_PV_CERTIFICATE_SELECTION_COMPARE_HPP_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string_view>
#include <vector>

#include "komori/search/pv/types/certificate.hpp"
#include "komori/search/pv/types/repair_state.hpp"
#include "komori/search/pv/types/request_and_value.hpp"

namespace komori::search {
/// 短いRだけでは採用しない。S・厳密詰みまたは全終端即取り認証・実駒余りの一致を要求する。
bool CanAdoptOwnedPvRuleProof(const OwnedPvRuleProof& owned, MateLen max_len);

/// 再比較が未完・表示不正・品質悪化なら、同実履歴のstrict完成Rを保持する。
std::optional<MateResolution> SelectPvRuleRecomparison(Node& n,
                                                       const OwnedPvRuleProof& retained,
                                                       std::optional<MateResolution> candidate,
                                                       const std::function<bool()>& consume);

// 同一実履歴で認証済みの省略終端を、表示候補としてだけ選ぶ。
std::optional<MateResolution> SelectPvCaptureRuleDisplay(Node& n,
                                                         const OwnedPvRuleProof& retained,
                                                         const MateResolution& previous,
                                                         const std::function<bool()>& consume);

bool HasStrictPvRuleDisplay(Node& n, const MateResolution& resolution, const std::function<bool()>& consume);

/// 全合法終端合駒を即取り詰みとして認証し、表示metadataも実再生に一致させる。
bool HasCaptureMatePvRuleDisplay(Node& n, const MateResolution& resolution, const std::function<bool()>& consume);

/// 保持と優先採用は別。適合確認済み同contextの完成実長が短い場合だけ優先する。
bool PreferRetainedPvProofByActualLength(const PvProofCertificateNode* retained,
                                         const PvProofCertificateNode* completed_guide);

/// ShortenMateからPV witnessの構築まで完了したならtrue。候補の採否や正当性は問わない。
/// 不採用の iteration も frontier として記録し、採否が収束判定を左右しないようにする。
[[nodiscard]] bool IsCompletedPvConstructionIteration(const PvConstructionIterationState& state,
                                                      bool witness_constructed);

/// 同手数の2本のPVが最初に分かれる手だけが成・不成の違いで、`candidate` が成なら true。
/// 手数と駒余りが同じ場合の最終 tie-break に使う。
[[nodiscard]] bool PrefersPromotionAtFirstDifference(const MovesFromRoot& candidate, const MovesFromRoot& previous);

/// 改善世代の成功候補を保存する。応手間のAND最長選択とは別の品質比較。
/// line_validは渡されたvalidatorの結果（未指定時は既存witness契約）。
[[nodiscard]] bool ShouldSelectImprovedPv(const MateResolution& candidate,
                                          std::size_t actual_len,
                                          bool line_valid,
                                          bool stopped_or_limit_hit,
                                          const std::optional<NodeValue>& current,
                                          bool audited_tie = false,
                                          PvTerminalTieQuality terminal_tie = PvTerminalTieQuality::kUnverified,
                                          bool promotion_tie = false);

/// ResolveMate 内repeatの保存比較。非witnessの回復情報と完成PVを区別する。
[[nodiscard]] bool ShouldSelectResolveMateRepeat(const MateResolution& candidate,
                                                 std::size_t actual_len,
                                                 bool stopped_or_limit_hit,
                                                 const std::optional<MateResolution>& current,
                                                 bool audited_tie = false);

/// 同一証明・局面の完了候補だけ、全手検証後の終端品質を比較する。
[[nodiscard]] PvTerminalTieQuality CompareStrictPvTie(Node& n,
                                                      const MateResolution& candidate,
                                                      const MateResolution& previous,
                                                      const PvValidator& validator);

/// 完成候補同士を不変witnessだけで照合する。TTの最新状態は読まない。
[[nodiscard]] bool HasAuditedPvTie(const MateResolution& candidate, const MateResolution& previous);

/// 監査tieは実validator必須。停止は実行後に呼び出し側が再確認する。
[[nodiscard]] bool ValidateAuditedPvTie(const MateResolution& candidate,
                                        const MateResolution& previous,
                                        const PvValidator& validator);

/// rootの既存表示と監査元が完全一致する場合だけ、同長の監査結果を呼出元へ渡す。
[[nodiscard]] bool IsAuditedRootReselection(const MateResolution& candidate,
                                            const MateResolution& previous,
                                            const std::vector<Move>& baseline,
                                            const PvValidator& validator);

/// 同じ入力手数・root探索状態・frontier手順を実行済みなら、その結果を返す。駒余りは比較しない。
[[nodiscard]] const PvConstructionIterationState* FindPreviousPvConstructionIteration(
    const std::vector<PvConstructionIterationState>& states,
    MateLen input_len,
    const std::optional<NodeValue>& root_update,
    const std::vector<Move>& frontier_pv = {});
bool IsSameNodeValue(const NodeValue& lhs, const NodeValue& rhs);

/// 合駒後のAND依存。余りありでは実捕獲も含む。探索順だけに使い、証明/採用条件には使わない。
inline bool IsPvInterpositionChildDependency(NodeType type, const MovesFromRoot& history, PieceCount previous_unused) {
  return type == NodeType::kAndNode && history.size() >= 2 && is_drop(history[history.size() - 2]) &&
         (previous_unused > 0 || to_sq(history[history.size() - 1]) != to_sq(history[history.size() - 2]));
}
}  // namespace komori::search

#endif  // KOMORI_SEARCH_PV_CERTIFICATE_SELECTION_COMPARE_HPP_
