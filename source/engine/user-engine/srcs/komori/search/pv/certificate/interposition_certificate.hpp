#ifndef KOMORI_SEARCH_PV_CERTIFICATE_INTERPOSITION_CERTIFICATE_HPP_
#define KOMORI_SEARCH_PV_CERTIFICATE_INTERPOSITION_CERTIFICATE_HPP_
// check-file-lines: ignore 整形(InsertBraces)後に行数上限を超過。分割は別課題。

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "komori/common/pv_candidate_order.hpp"
#include "komori/search/pv/budget/memory_budget.hpp"
#include "komori/search/pv/budget/work_budget.hpp"
#include "komori/search/pv/certificate/completed_owner_domain.hpp"
#include "komori/search/pv/certificate/proof_certificate_reader.hpp"
#include "komori/search/pv/certificate/selection_compare.hpp"
#include "komori/search/pv/rule/redundant_interposition.hpp"
#include "komori/search/pv/types/certificate.hpp"

namespace komori::search {
/// 規則用の別projection。実長木は変更しない。callerが除外と全子参照を認証した後に合成する。
std::optional<MateResolution> ComposePvRuleProjection(
    const Node& n,
    MateLen rule_upper,
    const std::vector<std::pair<Move, MateResolution>>& retained_children,
    bool invalid_drop_removed,
    std::optional<Move> completed_selection = std::nullopt);
bool SamePvRuleProjection(const MateResolution& proposed,
                          const MateResolution& composed,
                          const std::function<bool()>& consume_chain = {});

struct PvRuleProofNode;

/// 完成Hだけをsourceとする持駒補正輸送。元graphを所有参照し、現在用の線形witnessだけを保持する。
struct PvHandAdjustedActualProof {
  PvNodePtr<const PvProofCertificateNode> source;
  PvWitnessContext target{};
  std::string sfen;
  std::vector<Move> history;
  PieceType correction{NO_PIECE_TYPE};
  MateResolution projection;
};

struct PvActualHandAdjustedStatus {
  const char* reason{"unknown"};
  std::uint64_t reads{}, peak_workspace_bytes{};
  PvWitnessContext failed_context{};
  Move failed_move{MOVE_NONE};
  std::size_t source_responses{}, target_responses{};
};

/// targetは補正後局面。sourceの全実辺を辿り、全合法応手・履歴・実終端からhand/高さを再計算する。
std::optional<MateResolution> ReplayPvHandAdjustedActualProof(
    Node& target,
    const PvNodePtr<const PvProofCertificateNode>& source,
    PieceType correction,
    const std::function<bool()>& consume,
    PvActualHandAdjustedStatus& status,
    std::uint64_t read_limit,
    Depth depth_limit = kPvProofReadDepthLimit,
    const std::vector<std::pair<Key, Hand>>& ancestors = {},
    const std::vector<const PvProofCertificateNode*>& source_ancestors = {});

/// nativeは同じ実capture直後。補正をscope内で適用し、失敗時も局面/持駒を復元する。
std::shared_ptr<const PvHandAdjustedActualProof> RecordPvHandAdjustedActualProof(
    Node& native,
    const PvNodePtr<const PvProofCertificateNode>& source,
    PieceType correction,
    MateLen cap,
    const std::function<bool()>& consume,
    PvActualHandAdjustedStatus& status,
    std::uint64_t read_limit,
    Depth depth_limit = kPvProofReadDepthLimit);

/// 同じ実2手の履歴で取得する。補正持駒の証明だけを実局面へ流用しない。
struct PvVirtualCaptureEvidence {
  Move capture{MOVE_NONE};
  PvNodePtr<const PvProofCertificateNode> native_proof;
  PvNodePtr<const PvProofCertificateNode> adjusted_proof;
  MateLen comparison_upper{MateLen::Zero()};
  std::shared_ptr<const PvRuleProofNode>
      adjusted_rule_proof{};  // 同じ補正Hを根に持つ独立完成R。数値だけでは受け取らない。
  std::shared_ptr<const PvHandAdjustedActualProof> hand_adjusted_proof{};
  // native_proofを根に持つ独立完成R。除外判定の捕獲枝上界だけに使い、Vの比較値には使わない。
  std::shared_ptr<const PvRuleProofNode> native_rule_proof{};
};

// nは実capture直後。返す両証拠は未信頼であり、callerの同じ実履歴で再検証する。
using PvVirtualProofProvider = std::function<std::optional<
    PvVirtualCaptureEvidence>(Node&, Move, Move, const PvNodePtr<const PvProofCertificateNode>&, MateLen)>;

using PvCaptureMovesProvider =
    std::function<std::optional<std::vector<Move>>(Node&, Move, const std::function<bool()>&)>;

// 形だけで無効合になる遠い打合の捕獲枝。nは実capture直後、MateLenはnative Rの目標。
// 返すnative H/Rは未信頼であり、callerの同じ実履歴で再検証する。補正持駒の欄は使わない。
using PvFarCaptureProvider = std::function<std::optional<PvVirtualCaptureEvidence>(Node&, Move, Move, MateLen)>;

/// 記録値はすべて未信頼。actual_childを全合法根の同じ辺へ結び付ける。
struct PvInterpositionCandidateEvidence {
  Move move{MOVE_NONE};
  PvNodePtr<const PvProofCertificateNode> actual_child;
  MateLen child_rule_upper{MateLen::Zero()};
  std::shared_ptr<const PvRuleProofNode> child_rule_proof;  // 短縮値には完成規則証拠が必要。
  std::optional<int> distance;
  bool defender_effect{};
  bool cross_point{};
  std::optional<PvVirtualCaptureEvidence> virtual_capture;
  // 形だけの無効合の捕獲直後native H/R。actual_childの選択辺に依存しない除外上界だけに使う。
  std::optional<PvVirtualCaptureEvidence> far_capture;
  bool invalid{};
  bool removed{};
};

struct PvInterpositionBatchEvidence {
  PvWitnessContext context{};
  PvOwnedSfen sfen;
  PvOwnedCapacity<Move> moves_from_start;
  PvNodePtr<const PvProofCertificateNode> actual_root;
  PvOwnedCapacity<PvInterpositionCandidateEvidence> candidates;
  std::uint32_t rule_version{1};  // 1: 全比較、2: 仮想比較に依存しない固定Bから個別除外。
  Move baseline_move{MOVE_NONE};
  PvNodePtr<const PvProofCertificateNode> baseline_proof;
  MateLen valid_len{MateLen::Zero()};
  // 返却則の基準Mがここまで達するとみなした手数。合成したRを返却則の読みで確かめられたときだけ上げる。
  MateLen accepted_baseline{MateLen::Zero()};
  MateLen rule_upper{MateLen::Zero()};
  bool PvMemoryReady() const {
    return sfen.AdoptCurrent() && moves_from_start.AdoptCurrent() && candidates.AdoptCurrent();
  }
};

/// 元の完成実長木に結び付けた規則証拠の提案。数値だけでは完成扱いしない。
enum class PvRuleProofKind { kActual, kOr, kAndAll, kInterpositions, kRestoringLoops };

/// 復元型除外だけに必要な完全履歴。局面/経路hashだけを再利用条件にしない。
struct PvRestoringLoopHistory {
  std::shared_ptr<const std::uint8_t> owner;
  PvOwnedCapacity<std::uint8_t> modes;
  PvOwnedCapacity<std::array<std::uint64_t, 4>> repetitions;
  PvOwnedCapacity<Move> moves;
  PvOwnedSfen sfen;
  bool Ready() const {
    return modes.AdoptCurrent() && repetitions.AdoptCurrent() && moves.AdoptCurrent() && sfen.AdoptCurrent();
  }
  bool Matches(const Node& n) const {
    if (!Ready() || !n.HasReceiptSupportedHistory() || owner != n.ReceiptOwnerIdentity() || sfen != n.Pos().sfen() ||
        modes.size() != n.RepetitionModesFromStart().size() || moves.size() != n.MovesFromStart().size() ||
        !std::equal(modes.begin(), modes.end(), n.RepetitionModesFromStart().begin()) ||
        !std::equal(moves.begin(), moves.end(), n.MovesFromStart().begin())) {
      return false;
    }
    const auto snapshot = n.RepetitionEntries();
    return repetitions.size() == snapshot.size() &&
           std::equal(repetitions.begin(), repetitions.end(), snapshot.begin());
  }
};
// 通常producerは編集中のmutable ownerを呼出内に閉じ、証拠の設定後にconst側へ公開する。
// R→H/子R/batch、batch→C/Vの向きに所有し、proofから台帳/receiptへ戻る強参照は作らない。
// 未信頼入力には既存verifierを適用する。この生成順を認証印や全graphの非循環保証には使わない。
struct PvRuleProofNode {
  PvNodePtr<const PvProofCertificateNode> actual_root;
  PvRuleProofKind kind{PvRuleProofKind::kActual};
  MateLen rule_upper{MateLen::Zero()};
  std::shared_ptr<const PvRuleProofNode> or_child;
  PvOwnedCapacity<std::shared_ptr<const PvRuleProofNode>> and_children;  // 全合法辺を同じ順で保持。除外比較とは別証拠。
  std::optional<PvInterpositionBatchEvidence> batch;
  std::optional<MateResolution> projection;  // R用hand/spare/witness。actual_rootのH欄は変更しない。
  std::shared_ptr<const PvRestoringLoopHistory> restoring_history;
  // 同じRead呼出内の親合成だけのhint。再利用/検証では必ずHから再計算する。
  Depth restoring_return_depth{kMaxDepthFromRoot};
  bool PvMemoryReady() const {
    return and_children.AdoptCurrent() && (!batch || batch->PvMemoryReady()) &&
           (!restoring_history || restoring_history->Ready());
  }
};

// 同順位の完成子では実Hと規則Rが一意に一致する証拠を優先する。
// Rの順位や余駒が違う子は対象にせず、全辺の検証・履歴・後続反証は既存readerに委ねる。
template <typename Children>
inline std::optional<Move> SelectTighterActualPvTie(const PvNodePtr<const PvProofCertificateNode>& actual,
                                                    const Children& children) {
  if (!actual || children.size() != actual->Children().size() || children.size() < 2) {
    return std::nullopt;
  }
  MateLen longest{MateLen::Zero()};
  int smallest_unused = std::numeric_limits<int>::max();
  for (std::size_t i = 0; i < children.size(); ++i) {
    const auto& child = children[i];
    if (!child || !child->actual_root || child->actual_root != actual->Children()[i].second || !child->projection ||
        child->actual_root->Update().len < child->rule_upper) {
      return std::nullopt;
    }
    if (child->rule_upper > longest) {
      longest = child->rule_upper;
      smallest_unused = child->projection->update.effective_unused;
    } else if (child->rule_upper == longest) {
      smallest_unused = std::min(smallest_unused, static_cast<int>(child->projection->update.effective_unused));
    }
  }
  std::optional<Move> best;
  std::uint32_t best_gap = std::numeric_limits<std::uint32_t>::max(), worst_gap = 0;
  std::size_t ties = 0, best_count = 0;
  for (std::size_t i = 0; i < children.size(); ++i) {
    const auto& child = children[i];
    if (child->rule_upper != longest || child->projection->update.effective_unused != smallest_unused) {
      continue;
    }
    ++ties;
    const auto gap = child->actual_root->Update().len.Len() - child->rule_upper.Len();
    worst_gap = std::max(worst_gap, gap);
    if (gap < best_gap) {
      best_gap = gap;
      best = actual->Children()[i].first;
      best_count = 1;
    } else if (gap == best_gap) {
      ++best_count;
    }
  }
  return ties > 1 && best_count == 1 && best_gap == 0 && worst_gap > 0 ? best : std::nullopt;
}

/// 現履歴に固定する。通常TTのkey/証明欄へは保存しない。
inline std::shared_ptr<const PvRestoringLoopHistory> CapturePvRestoringLoopHistory(const Node& n) {
  if (!n.HasReceiptSupportedHistory()) {
    return nullptr;
  }
  auto history = MakePvMemoryOwned<PvRestoringLoopHistory>(sizeof(PvRestoringLoopHistory) + 96);
  const auto snapshot = n.RepetitionEntries();
  if (!history || !history->sfen.assign(n.Pos().sfen()) ||
      !history->moves.assign(n.MovesFromStart().begin(), n.MovesFromStart().end()) ||
      !history->modes.assign(n.RepetitionModesFromStart().begin(), n.RepetitionModesFromStart().end()) ||
      !history->repetitions.assign(snapshot.begin(), snapshot.end())) {
    return nullptr;
  }
  history->owner = n.ReceiptOwnerIdentity();
  return history;
}

/// 完成子からの依存を親へ伝える。仮想側Rの依存も親の採用/lookupへ伝える。
inline bool HasPvRestoringLoopDependency(const PvRuleProofNode& proof) {
  if (proof.kind == PvRuleProofKind::kRestoringLoops || (proof.or_child && proof.or_child->restoring_history)) {
    return true;
  }
  for (const auto& child : proof.and_children) {
    if (child && child->restoring_history) {
      return true;
    }
  }
  if (proof.batch) {
    for (const auto& row : proof.batch->candidates) {
      if ((row.child_rule_proof && row.child_rule_proof->restoring_history) ||
          (row.virtual_capture && row.virtual_capture->adjusted_rule_proof &&
           row.virtual_capture->adjusted_rule_proof->restoring_history) ||
          (row.virtual_capture && row.virtual_capture->native_rule_proof &&
           row.virtual_capture->native_rule_proof->restoring_history) ||
          (row.far_capture && row.far_capture->native_rule_proof &&
           row.far_capture->native_rule_proof->restoring_history)) {
        return true;
      }
    }
  }
  return false;
}

inline bool MatchesPvRestoringLoopHistory(const PvRuleProofNode& proof, const Node& n) {
  return HasPvRestoringLoopDependency(proof) == static_cast<bool>(proof.restoring_history) &&
         (!proof.restoring_history || proof.restoring_history->Matches(n));
}

/// 手数だけの診断結果。proof hand/駒余りの正規化やTT採用を許可する型ではない。
struct PvInterpositionBatchVerification {
  PvNodePtr<const PvProofCertificateNode> actual_root;
  MateLen actual_height;
  MateLen rule_upper;
  std::uint64_t removed{};
};

struct PvInterpositionVerificationStatus {
  const char* reason{"unknown"};
  std::uint64_t reads{};
  std::uint64_t checks{};
};

/// 未完成比較を取得対象にする条件。選択提案であり、完成Rの証拠ではない。
struct PvRuleSupportPlan {
  bool eligible{};
  const char* reason{"no_missing_virtual"};
  MateLen max_len{MateLen::Zero()}, child_max{MateLen::Zero()}, fixed_baseline{MateLen::Zero()};
  MateLen possible_goal_baseline{MateLen::Zero()};
  std::vector<std::size_t> missing, high_support;
};

using PvRuleSupportSelector = std::function<bool(Node&, const PvInterpositionBatchEvidence&, const PvRuleSupportPlan&)>;

/// 全実木の再生中に完成した範囲。complete=falseの件数は停止までの部分観測。
struct PvRuleCompositionCoverage {
  std::uint64_t actual_nodes{};
  std::uint64_t batches{};
  std::uint64_t removed{};
  std::uint64_t fallback_actual{};
  std::uint64_t retained_all{}, retained_all_shortened{};
  bool complete{};
  std::uint64_t missing_virtual{}, native_reused{}, nonterminal_virtual{};
  struct SelectedComparison {
    PvWitnessContext context;
    MateLen actual, max_len, child_max, fixed_baseline, before_baseline, after_baseline, rule_upper;
    // fixed_baselineは旧selectorの選択提案。after_baselineが最終契約の認証B。
    std::uint64_t missing_before{}, missing_after{};
    bool completed{}, all_responses{};  // completedはbatch認証。missing_after>0の固定B契約も含む。
  };
  std::vector<SelectedComparison> selected_comparisons;  // 最大4比較。新規取得は台帳側の共有budgetで制限。
  struct Unknown {
    PvWitnessContext context;
    MateLen actual_height;
    Move move;
    const char* reason;
  };
  std::vector<Unknown> examples;  // 診断出力は先頭16件まで。
};

namespace detail {
inline std::uint64_t PvRuleMemoryEstimate(const Node&, std::size_t) {
  // 動的領域はbatch/AND配列自身がstagingから所有する。本体枠へ重ねない。
  return sizeof(PvRuleProofNode) + 96;
}
inline PvWitnessContext InterpositionProofContext(const Node& n) {
  return {n.BoardKey(), n.GetPathKey(), n.OrHand(), n.AndHand(), n.GetDepth(), n.GetNodeType()};
}

inline void ObserveInterpositionGeometry(const Node& n, PvInterpositionCandidateEvidence& row) {
  row.distance = InterpositionDistanceFromKing(n, row.move);
  if (row.distance) {
    row.defender_effect =
        HasUnpinnedDefenderEffectTo(n, to_sq(row.move), is_drop(row.move) ? SQ_NB : from_sq(row.move));
    row.cross_point = MayNeedCrossPointCheck(n, to_sq(row.move));
  }
}

inline DropInvalidity ClassifyPvInterpositionDrop(const PvInterpositionCandidateEvidence& row) {
  if (!is_drop(row.move) || !row.distance) {
    return DropInvalidity::kNever;
  }
  return ClassifyDropInvalidity(*row.distance, row.defender_effect, row.cross_point);
}

inline bool NeedsInterpositionVirtualProof(const PvInterpositionCandidateEvidence& row) {
  return ClassifyPvInterpositionDrop(row) == DropInvalidity::kVirtualCapture;
}

// 表示専用の試行中だけ規則上界を使う。詰み探索と既存TTの意味は変えない。
inline thread_local bool g_pv_display_capture_rule = false;
class ScopedPvDisplayCaptureRule {
 public:
  ScopedPvDisplayCaptureRule() : previous_{g_pv_display_capture_rule} { g_pv_display_capture_rule = true; }
  ~ScopedPvDisplayCaptureRule() { g_pv_display_capture_rule = previous_; }
  ScopedPvDisplayCaptureRule(const ScopedPvDisplayCaptureRule&) = delete;
  ScopedPvDisplayCaptureRule& operator=(const ScopedPvDisplayCaptureRule&) = delete;

 private:
  bool previous_;
};

// 同じ捕獲の完成Rがあれば比較に使う。検証器は先に子Rと実辺を再生する。
inline MateLen FixedCaptureCompletedUpper(const PvInterpositionCandidateEvidence& row,
                                          Move capture,
                                          const PvNodePtr<const PvProofCertificateNode>& native) {
  auto upper = native->Update().len;
  const auto& child = row.child_rule_proof;
  if (g_pv_display_capture_rule && child && child->kind == PvRuleProofKind::kOr &&
      child->actual_root == row.actual_child && child->actual_root && child->actual_root->Selected() == capture &&
      child->or_child && child->or_child->actual_root == native &&
      child->rule_upper == child->or_child->rule_upper + 1 && child->or_child->rule_upper <= upper) {
    upper = child->or_child->rule_upper;
  }
  return upper + 2;
}

// 打合から捕獲直後までの2手を加えた上界。同根のnative Rがあればそちらを使う。
inline std::optional<MateLen> FarCaptureBranchUpper(Move drop,
                                                    const std::optional<PvVirtualCaptureEvidence>& evidence) {
  if (!evidence || !evidence->native_proof || evidence->capture == MOVE_NONE || is_drop(evidence->capture) ||
      to_sq(evidence->capture) != to_sq(drop)) {
    return std::nullopt;
  }
  auto upper = evidence->native_proof->Update().len + 2;
  if (evidence->native_rule_proof && evidence->native_rule_proof->actual_root == evidence->native_proof &&
      evidence->native_rule_proof->rule_upper + 2 < upper) {
    upper = evidence->native_rule_proof->rule_upper + 2;
  }
  return upper;
}

// 認証経路では同じ即捕獲のnative Hか、同じ実辺から完成したRを使う。未知なら応手を保持する。
inline std::optional<MateLen> FixedCaptureInterpositionBranchUpper(const PvInterpositionCandidateEvidence& row) {
  if (!row.distance) {
    return std::nullopt;
  }
  if (NeedsInterpositionVirtualProof(row)) {
    if (!row.virtual_capture || !row.virtual_capture->native_proof || row.virtual_capture->capture == MOVE_NONE ||
        is_drop(row.virtual_capture->capture) || to_sq(row.virtual_capture->capture) != to_sq(row.move)) {
      return std::nullopt;
    }
    const auto& evidence = *row.virtual_capture;
    const auto upper = FixedCaptureCompletedUpper(row, evidence.capture, evidence.native_proof);
    // 検証器が同じnative Hから再認証したRだけを使う。探索側の除外判定と同じ規則上界で比べる。
    if (evidence.native_rule_proof && evidence.native_rule_proof->actual_root == evidence.native_proof &&
        evidence.native_rule_proof->rule_upper + 2 < upper) {
      return evidence.native_rule_proof->rule_upper + 2;
    }
    return upper;
  }
  std::optional<MateLen> result;
  const auto& child = row.actual_child;
  if (child && child->Children().size() == 1 && child->Selected() != MOVE_NONE && !is_drop(child->Selected()) &&
      to_sq(child->Selected()) == to_sq(row.move) && child->Children().front().first == child->Selected() &&
      child->Children().front().second) {
    result = FixedCaptureCompletedUpper(row, child->Selected(), child->Children().front().second);
  }
  // 実子が同じ升の捕獲を選ばない場合も、検証器が再生した捕獲直後のnative H/Rから上界を得る。
  if (const auto upper = FarCaptureBranchUpper(row.move, row.far_capture)) {
    result = result ? std::min(*result, *upper) : *upper;
  }
  return result;
}

inline bool IsFixedPvInterpositionSupport(const PvInterpositionCandidateEvidence& row) {
  const bool needs_virtual = NeedsInterpositionVirtualProof(row);
  const bool static_invalid =
      is_drop(row.move) && row.distance && *row.distance >= 2 && !row.defender_effect && !needs_virtual;
  return !is_drop(row.move) || !row.distance || (!needs_virtual && !static_invalid);
}

/// 輸送予算は、現在のqueryを阻害しない独立Bの個別比較だけに配る。未取得VはBへ使わない。
inline std::vector<std::size_t> PlanPvNativeHandAdjustedRows(const PvInterpositionBatchEvidence& batch,
                                                             MateLen max_len) {
  MateLen baseline{MateLen::Zero()};
  for (const auto& row : batch.candidates) {
    if (IsFixedPvInterpositionSupport(row)) {
      baseline = std::max(baseline, row.child_rule_upper + 1);
    }
  }
  std::vector<std::size_t> selected;
  if (baseline == MateLen::Zero() || baseline > max_len) {
    return selected;
  }
  for (std::size_t i = 0; i < batch.candidates.size(); ++i) {
    const auto& row = batch.candidates[i];
    if (NeedsInterpositionVirtualProof(row) && !row.virtual_capture &&
        row.child_rule_upper + 1 <= baseline + kRedundantInterpositionLengthSlack) {
      selected.push_back(i);
    }
  }
  return selected;
}

/// 固定B契約ではqueryも超える未完成Vだけを個別取得する。低い応手とunknownは保持する。
inline std::vector<std::size_t> PlanPvFixedBaselineAcquisitionRows(const PvInterpositionBatchEvidence& batch,
                                                                   MateLen max_len) {
  MateLen baseline{MateLen::Zero()};
  for (const auto& row : batch.candidates) {
    if (IsFixedPvInterpositionSupport(row)) {
      baseline = std::max(baseline, row.child_rule_upper + 1);
    }
  }
  auto selected = PlanPvNativeHandAdjustedRows(batch, max_len);
  selected.erase(std::remove_if(selected.begin(), selected.end(),
                                [&](std::size_t i) {
                                  return batch.candidates[i].child_rule_upper + 1 <= std::max(baseline, max_len);
                                }),
                 selected.end());
  return selected;
}

/// この打合を返却則で無駄合とするのに、基準Mが達していなければならない手数。
/// 仮想比較を要する打合は r(s) <= M、形だけの無効合(空中の合)は捕獲後の手数 <= M が条件である。
inline MateLen RequiredInterpositionBaseline(const PvInterpositionCandidateEvidence& row) {
  if (NeedsInterpositionVirtualProof(row)) {
    return row.virtual_capture ? row.virtual_capture->comparison_upper : MateLen::MaxLen();
  }
  const auto capture_upper = FixedCaptureInterpositionBranchUpper(row);
  return capture_upper ? *capture_upper - 2 : MateLen::MaxLen();
}

/// 除外に使ってよい基準M。valid_len はMの上界なので使えない。
/// 打合以外の応手があれば、その後に攻方の1手が要るので、読まなくても2手以上である。
inline MateLen UsableInterpositionBaseline(const PvInterpositionBatchEvidence& batch) {
  const bool has_non_drop =
      std::any_of(batch.candidates.begin(), batch.candidates.end(), [](const auto& row) { return !is_drop(row.move); });
  return std::max(batch.accepted_baseline, has_non_drop ? MateLen{2} : MateLen::Zero());
}

/// 無効合を valid_len だけで除けるか。Mの上界しか見ないので、除外には UsableInterpositionBaseline の条件も要る。
inline bool IsRemovableUnderLooseBaseline(const PvInterpositionCandidateEvidence& row, MateLen valid_len) {
  const auto capture_upper = FixedCaptureInterpositionBranchUpper(row);
  return row.invalid && capture_upper && *capture_upper <= valid_len + kRedundantInterpositionLengthSlack &&
         RequiredInterpositionBaseline(row) <= valid_len;
}

/// 玉方の局面 n の返却則の値が cap 手以下と読み切れるか。TTも証明書も使わない。
/// falseは「確かめられない」で、cap を超えることの証明ではない。
bool ConfirmsReturnRuleUpper(Node& n, MateLen cap);

/// 部分比較のBは仮想比較に依存しない完成応手だけに固定する。支持応手は必ず保持する。
inline void ComposeFixedBaselineInterpositionBatch(PvInterpositionBatchEvidence& batch) {
  batch.valid_len = MateLen::Zero();
  batch.baseline_move = MOVE_NONE;
  batch.baseline_proof.reset();
  for (auto& row : batch.candidates) {
    const bool needs_virtual = NeedsInterpositionVirtualProof(row);
    const bool static_invalid =
        is_drop(row.move) && row.distance && *row.distance >= 2 && !row.defender_effect && !needs_virtual;
    row.invalid = static_invalid || (needs_virtual && row.virtual_capture &&
                                     row.virtual_capture->comparison_upper <= row.child_rule_upper + 1);
    if (IsFixedPvInterpositionSupport(row) && row.child_rule_upper + 1 > batch.valid_len) {
      batch.valid_len = row.child_rule_upper + 1;
      batch.baseline_move = row.move;
      batch.baseline_proof = row.actual_child;
    }
  }
  batch.rule_upper = MateLen::Zero();
  const MateLen baseline = UsableInterpositionBaseline(batch);
  for (auto& row : batch.candidates) {
    row.removed = batch.valid_len != MateLen::Zero() && IsRemovableUnderLooseBaseline(row, batch.valid_len) &&
                  RequiredInterpositionBaseline(row) <= baseline;
    if (!row.removed) {
      batch.rule_upper = std::max(batch.rule_upper, row.child_rule_upper + 1);
    }
  }
}

/// recorderの提案と、再検証済み値からの再計算に共通する規則。TTは参照しない。
/// 返却則が無駄合にするのは打合だけなので、移動合は残し、基準にも数える。
inline void ComposeInterpositionBatch(PvInterpositionBatchEvidence& batch) {
  if (batch.rule_version == 2) {
    ComposeFixedBaselineInterpositionBatch(batch);
    return;
  }
  for (auto& row : batch.candidates) {
    row.invalid = is_drop(row.move) && row.distance &&
                  ((*row.distance >= 2 && !row.defender_effect && !NeedsInterpositionVirtualProof(row)) ||
                   (NeedsInterpositionVirtualProof(row) && row.virtual_capture &&
                    row.virtual_capture->comparison_upper <= row.child_rule_upper + 1));
  }
  batch.valid_len = MateLen::Zero();
  batch.baseline_move = MOVE_NONE;
  batch.baseline_proof.reset();
  for (auto& row : batch.candidates) {
    if (!row.invalid && row.child_rule_upper + 1 > batch.valid_len) {
      batch.valid_len = row.child_rule_upper + 1;
      batch.baseline_move = row.move;
      batch.baseline_proof = row.actual_child;
    }
  }
  batch.rule_upper = MateLen::Zero();
  const MateLen baseline = UsableInterpositionBaseline(batch);
  for (auto& row : batch.candidates) {
    row.removed = IsRemovableUnderLooseBaseline(row, batch.valid_len) && RequiredInterpositionBaseline(row) <= baseline;
    if (!row.removed) {
      batch.rule_upper = std::max(batch.rule_upper, row.child_rule_upper + 1);
    }
  }
}

/// accepted を基準Mとみなして合成し直す。読まずに認められる除外だけの上界より短くなるなら、confirm でRを確かめる。
/// 確かめられなければ false を返し、batch は accepted で合成したまま残る。
template <typename Confirm>
inline bool ComposeWithAcceptedBaseline(PvInterpositionBatchEvidence& batch, MateLen accepted, const Confirm& confirm) {
  batch.accepted_baseline = MateLen::Zero();
  ComposeInterpositionBatch(batch);
  if (accepted == MateLen::Zero()) {
    return true;
  }
  const MateLen settled_upper = batch.rule_upper;
  batch.accepted_baseline = accepted;
  ComposeInterpositionBatch(batch);
  return batch.rule_upper >= settled_upper || confirm(batch.rule_upper);
}

/// 確かめられる範囲で最も多くの無効合を除いて合成する。
template <typename Confirm>
inline void ComposeConfirmedInterpositionBatch(PvInterpositionBatchEvidence& batch, const Confirm& confirm) {
  ComposeInterpositionBatch(batch);
  std::vector<MateLen> baselines;
  for (const auto& row : batch.candidates) {
    if (IsRemovableUnderLooseBaseline(row, batch.valid_len)) {
      baselines.push_back(RequiredInterpositionBaseline(row));
    }
  }
  std::sort(baselines.begin(), baselines.end(), [](MateLen lhs, MateLen rhs) { return lhs > rhs; });
  baselines.erase(std::unique(baselines.begin(), baselines.end()), baselines.end());
  if (std::none_of(baselines.begin(), baselines.end(),
                   [&](MateLen accepted) { return ComposeWithAcceptedBaseline(batch, accepted, confirm); })) {
    ComposeWithAcceptedBaseline(batch, MateLen::Zero(), confirm);
  }
}

/// 同じ所有実木から検証済みの子Cを受け取る選択用計算。未確定候補はBの証拠にしない。
inline PvRuleSupportPlan PlanIncompletePvRuleBatch(const PvInterpositionBatchEvidence& batch, MateLen max_len) {
  PvRuleSupportPlan plan;
  plan.max_len = max_len;
  for (std::size_t i = 0; i < batch.candidates.size(); ++i) {
    const auto& row = batch.candidates[i];
    const MateLen c = row.child_rule_upper + 1;
    plan.child_max = std::max(plan.child_max, c);
    const bool missing = NeedsInterpositionVirtualProof(row) && !row.virtual_capture;
    if (missing) {
      plan.missing.push_back(i);
    }
    const bool fixed_valid = !is_drop(row.move) || !row.distance || (!missing && !row.invalid);
    if (fixed_valid) {
      plan.fixed_baseline = std::max(plan.fixed_baseline, c);
    }
    if (c <= max_len && (!row.invalid || missing)) {
      plan.possible_goal_baseline = std::max(plan.possible_goal_baseline, c);
    }
    if (c > max_len) {
      plan.high_support.push_back(i);
    }
  }
  if (plan.missing.empty()) {
    return plan;
  }
  if (batch.actual_root && batch.actual_root->Update().len <= max_len) {
    plan.reason = "actual_already_within_goal";
    return plan;
  }
  if (plan.child_max <= max_len) {
    plan.reason = "all_responses_within_goal";  // 全子Rの最大だけで足りる。Vの除外認証は不要。
    return plan;
  }
  for (const auto index : plan.high_support) {
    const auto& row = batch.candidates[index];
    const MateLen c = row.child_rule_upper + 1;
    if (c > max_len + kRedundantInterpositionLengthSlack) {
      plan.reason = "child_shortening_required";
      return plan;
    }
    const bool missing = NeedsInterpositionVirtualProof(row) && !row.virtual_capture;
    if (!row.invalid && !missing) {
      plan.reason = "retained_high_support";
      return plan;
    }
    if (c > plan.possible_goal_baseline + kRedundantInterpositionLengthSlack) {
      plan.reason = "baseline_support_insufficient";
      return plan;
    }
  }
  plan.eligible = true;
  plan.reason = plan.fixed_baseline == plan.possible_goal_baseline ? "high_support_comparison" : "unsettled_baseline";
  return plan;
}

// 支持Cの取得目標だけ。確定validのB候補があれば、潜在無駄合の子にはB+2まで許す。
// 最終Rの目標や除外条件は変えず、全子の完成後に同じB/C/Vを再計算する。
inline MateLen SupportChildRuleGoal(const PvInterpositionCandidateEvidence& row,
                                    MateLen ordinary_max_len,
                                    MateLen baseline_hint) {
  const bool possibly_invalid = is_drop(row.move) && row.distance &&
                                (NeedsInterpositionVirtualProof(row) || (*row.distance >= 2 && !row.defender_effect));
  if (!possibly_invalid || baseline_hint == MateLen::Zero()) {
    return ordinary_max_len;
  }
  return std::max(ordinary_max_len, std::min(MateLen::MaxLen() - 1, baseline_hint + 2));
}

/// 同じ全Hから完成した固定子Rを使う取得hint。除外/採用の証拠にはしない。
/// 先行Hだけでは得られなかったBを、潜在無駄合の子max_lenへ一度戻す。
inline std::vector<std::pair<std::size_t, MateLen>> PlanPvCompletedSupportChildGoals(
    const PvInterpositionBatchEvidence& batch,
    MateLen max_len) {
  MateLen baseline{MateLen::Zero()}, prior_hint{MateLen::Zero()};
  for (const auto& row : batch.candidates) {
    if (!IsFixedPvInterpositionSupport(row) || !row.actual_child) {
      continue;
    }
    baseline = std::max(baseline, row.child_rule_upper + 1);
    if (row.actual_child->Update().len + 1 <= max_len) {
      prior_hint = std::max(prior_hint, row.actual_child->Update().len + 1);
    }
  }
  std::vector<std::pair<std::size_t, MateLen>> selected;
  if (max_len == MateLen::Zero() || baseline == MateLen::Zero() || baseline > max_len || baseline <= prior_hint) {
    return selected;
  }
  const auto ordinary_max_len = max_len - 1;
  for (std::size_t i = 0; i < batch.candidates.size(); ++i) {
    const auto& row = batch.candidates[i];
    const auto child_max_len = SupportChildRuleGoal(row, ordinary_max_len, baseline);
    if (row.actual_child && row.child_rule_upper + 1 > max_len && child_max_len > ordinary_max_len &&
        child_max_len < row.child_rule_upper) {
      selected.emplace_back(i, child_max_len);
    }
  }
  return selected;
}

/// 完成Hに必要な論理容量の事前admission。短いRの不存在や証明完成を判定しない。
/// callerは完成readerの同じHを渡す。trueでも全既存reader/依存/停止検査が必要。
inline bool HasCompletedPvRuleReadCapacity(const PvProofCertificate& completed, std::uint64_t read_limit) {
  return completed.root && completed.root->NodeCount() > 0 && completed.root->NodeCount() <= read_limit;
}

/// 等値・劣等・比較不能を復元型除外の根拠にしない。
inline Depth PvRestoringLoopReturnDepth(const Node& n) {
  if (!n.HasReceiptSupportedHistory() || n.RepetitionStartOrInferior()) {
    return kMaxDepthFromRoot;
  }
  return n.RepetitionStartOrSuperior().value_or(kMaxDepthFromRoot);
}

/// 完成証明の全辺を、現在の実履歴・合法手から再生する。TT/線形witnessは使わない。
template <typename Consume>
class InterpositionProofReplay {
 public:
  InterpositionProofReplay(Node& n,
                           std::uint64_t limit,
                           const Consume& consume,
                           PvInterpositionVerificationStatus& status,
                           PvVirtualProofProvider virtual_provider = {},
                           PvRuleSupportSelector support_selector = {},
                           PvCaptureMovesProvider capture_moves = {},
                           Depth depth_limit = kPvProofReadDepthLimit,
                           bool actual_below_goal = false,
                           bool allow_restoring_loops = false,
                           PvFarCaptureProvider far_capture_provider = {})
      : n_(n),
        root_depth_(n.GetDepth()),
        depth_limit_(depth_limit),
        limit_(limit),
        consume_(consume),
        status_(status),
        virtual_provider_(std::move(virtual_provider)),
        support_selector_(std::move(support_selector)),
        capture_moves_(std::move(capture_moves)),
        far_capture_provider_(std::move(far_capture_provider)),
        actual_below_goal_(actual_below_goal),
        allow_restoring_loops_(allow_restoring_loops) {}

  bool Fail(const char* reason) {
    if (std::string_view{status_.reason} == "unknown") {
      status_.reason = PvMemoryBudget::LimitHit() ? "memory_cap" : reason;
    }
    return false;
  }

  bool Checkpoint() {
    if (std::string_view{status_.reason} != "unknown") {
      return false;
    }
    if (PvMemoryBudget::LimitHit()) {
      return Fail("memory_cap");
    }
    ++status_.checks;
    return consume_() || Fail("stop");
  }

  struct Height {
    MateLen len;
    Depth restoring_return_depth;
    std::uint64_t nodes;
    Height(MateLen height, std::uint64_t count, Depth returned = kMaxDepthFromRoot)
        : len(height), restoring_return_depth(returned), nodes(count) {}
  };

  std::optional<PvInterpositionBatchVerification> VerifyBatch(const PvInterpositionBatchEvidence& evidence);
  std::optional<MateLen> ReadRule(const std::shared_ptr<const PvRuleProofNode>& proof);

  /// 手駒補正後の同じhistoryでH/Rを全再生する。全入口で停止/read/depth/循環stackを共有する。
  std::optional<MateLen> ReadVirtualAdjusted(const PvVirtualCaptureEvidence& evidence,
                                             std::optional<PieceType> correction = std::nullopt) {
    if (!Checkpoint()) {
      return std::nullopt;
    }
    // 既定producerへ外部Vから復元Rを混ぜない。依存伝播を省く既定経路の入口契約。
    if (!allow_restoring_loops_ && evidence.adjusted_rule_proof &&
        (evidence.adjusted_rule_proof->restoring_history ||
         HasPvRestoringLoopDependency(*evidence.adjusted_rule_proof))) {
      return Fail("restoring_virtual_scope"), std::nullopt;
    }
    if (evidence.hand_adjusted_proof) {
      const auto& hand_adjusted = *evidence.hand_adjusted_proof;
      if (evidence.adjusted_proof || evidence.adjusted_rule_proof || hand_adjusted.source != evidence.native_proof ||
          !correction || hand_adjusted.correction != *correction ||
          hand_adjusted.target != InterpositionProofContext(n_) || hand_adjusted.sfen != n_.Pos().sfen() ||
          hand_adjusted.history.size() != n_.MovesFromStart().size() ||
          !std::equal(hand_adjusted.history.begin(), hand_adjusted.history.end(), n_.MovesFromStart().begin())) {
        return Fail("hand_adjusted_reference"), std::nullopt;
      }
      if (n_.GetDepth() - root_depth_ >= depth_limit_) {
        return Fail("depth_cap"), std::nullopt;
      }
      PvActualHandAdjustedStatus hand_adjusted_status;
      const auto step = [&] { return Checkpoint(); };
      const auto projected = ReplayPvHandAdjustedActualProof(
          n_, hand_adjusted.source, *correction, step, hand_adjusted_status, limit_ - std::min(limit_, status_.reads),
          depth_limit_ - (n_.GetDepth() - root_depth_), active_, active_proofs_);
      status_.reads += hand_adjusted_status.reads;
      if (!projected) {
        return Fail(hand_adjusted_status.reason), std::nullopt;
      }
      if (!SamePvRuleProjection(hand_adjusted.projection, *projected, step)) {
        return Fail("hand_adjusted_projection"), std::nullopt;
      }
      return projected->update.len;
    }
    const auto actual = Read(evidence.adjusted_proof);
    if (!actual) {
      return std::nullopt;
    }
    if (!evidence.adjusted_rule_proof) {
      return actual->len;
    }
    const auto& rule = evidence.adjusted_rule_proof;
    if (rule->actual_root != evidence.adjusted_proof || rule->rule_upper > actual->len) {
      Fail("virtual_rule_reference");
      return std::nullopt;
    }
    return ReadRule(rule);
  }

  /// native Hの再生直後に呼ぶ。同根の完成Rがあれば全再認証し、なければ何もしない。
  bool ReadVirtualNativeRule(const PvVirtualCaptureEvidence& evidence) {
    const auto& rule = evidence.native_rule_proof;
    if (!rule) {
      return true;
    }
    if (!allow_restoring_loops_ && (rule->restoring_history || HasPvRestoringLoopDependency(*rule))) {
      return Fail("restoring_virtual_scope");
    }
    if (!evidence.native_proof || rule->actual_root != evidence.native_proof ||
        rule->rule_upper > evidence.native_proof->Update().len) {
      return Fail("virtual_native_rule_reference");
    }
    const auto upper = ReadRule(rule);
    if (!upper) {
      return false;
    }
    if (*upper != rule->rule_upper) {
      return Fail("virtual_native_rule_upper");
    }
    return true;
  }

  /// 打合前の局面から呼ぶ。打合と捕獲を同じ実履歴で再生し、捕獲直後のnative Hと同根Rを全再認証する。
  bool ReadFarCapture(Move drop, const PvVirtualCaptureEvidence& evidence) {
    if (!Checkpoint()) {
      return false;
    }
    // 補正持駒の比較値は形だけの無効合に不要。数値や別局面の証拠を混ぜない。
    if (!evidence.native_proof || evidence.adjusted_proof || evidence.adjusted_rule_proof ||
        evidence.hand_adjusted_proof || evidence.comparison_upper != MateLen::Zero()) {
      return Fail("far_capture_reference");
    }
    if (n_.RepetitionStartOrInferiorAfter(drop)) {
      return Fail("far_capture_history");
    }
    const auto drop_scope = n_.DoMoveScoped(drop);
    const Move capture = evidence.capture;
    if (capture == MOVE_NONE || is_drop(capture) || to_sq(capture) != to_sq(drop) ||
        !MoveList<LEGAL_ALL>{n_.Pos()}.contains(capture) || !n_.Pos().gives_check(capture) ||
        n_.RepetitionStartOrInferiorAfter(capture)) {
      return Fail("far_capture");
    }
    const auto capture_scope = n_.DoMoveScoped(capture);
    auto* saved_coverage = coverage_;
    coverage_ = nullptr;
    const auto restore_coverage = Defer([&] { coverage_ = saved_coverage; });
    return Read(evidence.native_proof) && ReadVirtualNativeRule(evidence);
  }

  /// 同じ実子・実履歴の再生戻り値だけを利用する。外部から既検証扱いの値は受け取らない。
  std::shared_ptr<const PvRuleProofNode> ReadComposed(const PvNodePtr<const PvProofCertificateNode>& proof,
                                                      PvRuleCompositionCoverage& coverage,
                                                      std::optional<MateLen> max_len = std::nullopt) {
    coverage_ = &coverage;
    const auto actual = Read(proof, max_len);
    return actual ? last_rule_ : nullptr;
  }

  // p99 しきい値導入時点で超過している既存関数 (statements=182)。分割は行わない。
  // NOLINTNEXTLINE(readability-function-size)
  std::optional<Height> Read(const PvNodePtr<const PvProofCertificateNode>& proof,
                             std::optional<MateLen> max_len = std::nullopt,
                             std::vector<Depth>* child_returns = nullptr) {
    // 目標以下の枝は全Hを再検証し、縮約なしの独立Rへまとめる。合法辺・履歴は省略しない。
    if (coverage_ && actual_below_goal_ && max_len && proof && proof->Update().len <= *max_len) {
      auto* coverage = coverage_;
      coverage_ = nullptr;
      const bool old_projection = reconstruct_actual_projection_;
      reconstruct_actual_projection_ = true;
      const auto restore = Defer([&] {
        coverage_ = coverage;
        reconstruct_actual_projection_ = old_projection;
      });
      const auto actual = Read(proof);
      if (!actual || !last_actual_projection_ || !Checkpoint()) {
        return std::nullopt;
      }
      auto result = MakePvMemoryOwned<PvRuleProofNode>(sizeof(PvRuleProofNode) + 96);
      if (!result) {
        return Fail("memory_cap"), std::nullopt;
      }
      result->actual_root = proof;
      result->rule_upper = actual->len;
      result->projection = last_actual_projection_;
      result->restoring_return_depth = actual->restoring_return_depth;
      coverage->actual_nodes += actual->nodes;
      coverage->fallback_actual += actual->nodes;
      last_rule_ = std::move(result);
      return actual;
    }
    if (status_.reads >= limit_) {
      Fail("node_cap");
      return std::nullopt;
    }
    if (!Checkpoint()) {
      return std::nullopt;
    }
    if (!PvWorkBudget::ReadScope::Consume()) {
      return Fail("shared_read_cap"), std::nullopt;
    }
    ++status_.reads;
    if (n_.GetDepth() - root_depth_ >= depth_limit_ || n_.GetDepth() >= kMaxDepthFromRoot) {
      Fail("depth_cap");
      return std::nullopt;
    }
    if (proof && std::find(active_proofs_.begin(), active_proofs_.end(), proof.get()) != active_proofs_.end()) {
      Fail("proof_cycle");
      return std::nullopt;
    }
    if (!proof || proof->Context() != InterpositionProofContext(n_)) {
      Fail("proof_context");
      return std::nullopt;
    }
    const auto state = std::make_pair(n_.BoardKey(), n_.OrHand());
    if (n_.RepetitionStartOrInferior() || std::find(active_.begin(), active_.end(), state) != active_.end()) {
      Fail("history");
      return std::nullopt;
    }
    // 同盤面/手番の厳密な持駒増加だけ。等値/劣等は直前のhistory検査で拒否済み。
    const Depth return_depth = allow_restoring_loops_ ? PvRestoringLoopReturnDepth(n_) : kMaxDepthFromRoot;
    const auto& update = proof->Update();
    if (update.pn != 0 || update.dn != kInfinitePnDn || update.repetition_start != kMaxDepthFromRoot ||
        !hand_is_equal_or_superior(n_.OrHand(), update.hand)) {
      Fail("proof_metadata");
      return std::nullopt;
    }
    const auto legal = std::make_unique<const MoveList<LEGAL_ALL>>(n_.Pos());
    const bool is_and = n_.GetNodeType() == NodeType::kAndNode;
    if (is_and && !n_.Pos().in_check()) {
      Fail("unchecked_and");
      return std::nullopt;
    }
    if (is_and && legal->size() == 0) {
      if (!proof->Children().empty() || proof->Selected() != MOVE_NONE || update.len != MateLen::Zero() ||
          proof->NodeCount() != 1) {
        Fail("terminal");
        return std::nullopt;
      }
      if (reconstruct_actual_projection_) {
        last_actual_projection_ = ComposePvRuleProjection(n_, MateLen::Zero(), {}, false);
        if (!last_actual_projection_) {
          return Fail("actual_projection"), std::nullopt;
        }
      }
      if (coverage_ && !CompleteRule(proof, {}, max_len, return_depth)) {
        return std::nullopt;
      }
      return Height{MateLen::Zero(), 1, return_depth};
    }
    if ((is_and && proof->Children().size() != legal->size()) || (!is_and && proof->Children().size() != 1)) {
      Fail("coverage");
      return std::nullopt;
    }
    active_.push_back(state);
    active_proofs_.push_back(proof.get());
    const auto forget = Defer([&] {
      active_.pop_back();
      active_proofs_.pop_back();
    });
    Height result{MateLen::Zero(), 1, allow_restoring_loops_ ? Depth{0} : kMaxDepthFromRoot};
    std::vector<Move> seen;
    std::optional<MateLen> selected_height;
    std::vector<std::shared_ptr<const PvRuleProofNode>> completed_children;
    std::vector<std::pair<Move, MateResolution>> actual_children;
    MateLen baseline_hint{MateLen::Zero()};
    if (coverage_ && actual_below_goal_ && max_len && is_and) {
      for (const auto& edge : proof->Children()) {
        if (!Checkpoint()) {
          return std::nullopt;
        }
        if (!edge.second || !legal->contains(edge.first)) {
          return Fail("legal_or_history"), std::nullopt;
        }
        PvInterpositionCandidateEvidence row;
        row.move = edge.first;
        ObserveInterpositionGeometry(n_, row);
        const bool fixed_valid = IsFixedPvInterpositionSupport(row);
        const MateLen c = edge.second->Update().len + 1;
        if (fixed_valid && c <= *max_len) {
          baseline_hint = std::max(baseline_hint, c);
        }
      }
    }
    for (const auto& edge : proof->Children()) {
      if (!legal->contains(edge.first) || std::find(seen.begin(), seen.end(), edge.first) != seen.end() ||
          (!is_and && (proof->Selected() != edge.first || !n_.Pos().gives_check(edge.first))) ||
          n_.RepetitionStartOrInferiorAfter(edge.first)) {
        Fail("legal_or_history");
        return std::nullopt;
      }
      seen.push_back(edge.first);
      std::optional<MateLen> child_max_len;
      if (coverage_ && max_len && (actual_below_goal_ || (edge.second && edge.second->Update().len + 1 > *max_len))) {
        child_max_len = *max_len == MateLen::Zero() ? MateLen::Zero() : *max_len - 1;
        if (actual_below_goal_ && is_and) {
          PvInterpositionCandidateEvidence row;
          row.move = edge.first;
          ObserveInterpositionGeometry(n_, row);
          child_max_len = SupportChildRuleGoal(row, *child_max_len, baseline_hint);
        }
      }
      const auto scope = n_.DoMoveScoped(edge.first);
      const auto child = Read(edge.second, child_max_len);
      if (!child) {
        return std::nullopt;
      }
      if (coverage_) {
        completed_children.push_back(last_rule_);
      }
      if (reconstruct_actual_projection_) {
        if (!last_actual_projection_) {
          return Fail("actual_projection"), std::nullopt;
        }
        actual_children.emplace_back(edge.first, *last_actual_projection_);
      }
      if (child->nodes > limit_ - result.nodes) {
        Fail("node_cap");
        return std::nullopt;
      }
      if (child_returns) {
        child_returns->push_back(child->restoring_return_depth);
      }
      // ORは証明に選んだ王手1手、ANDは全合法応手で復元に到達する必要がある。
      if (allow_restoring_loops_) {
        result.restoring_return_depth = std::max(result.restoring_return_depth, child->restoring_return_depth);
      }
      result.nodes += child->nodes;
      result.len = std::max(result.len, child->len + 1);
      if (edge.first == proof->Selected()) {
        selected_height = child->len + 1;
      }
    }
    if (result.len != update.len || result.nodes != proof->NodeCount() ||
        selected_height != std::optional{result.len}) {
      Fail("height_or_count");
      return std::nullopt;
    }
    if (reconstruct_actual_projection_) {
      // 全H再検証を通った元の等品質選択を保持する。kActualを別の同長PVへ並べ替えない。
      last_actual_projection_ = ComposePvRuleProjection(n_, result.len, actual_children, false, proof->Selected());
      if (!last_actual_projection_) {
        return Fail("actual_projection"), std::nullopt;
      }
    }
    if (allow_restoring_loops_) {
      result.restoring_return_depth = std::min(return_depth, result.restoring_return_depth);
    }
    if (coverage_ && !CompleteRule(proof, completed_children, max_len, result.restoring_return_depth)) {
      return std::nullopt;
    }
    return result;
  }

  /// 打合前の局面から呼ぶ。同じ升への王手捕獲ごとにproviderの提案を再認証し、max_len+2以下の上界を返す。
  std::optional<PvVirtualCaptureEvidence> AcquireFarCapture(Move drop, MateLen max_len);

 private:
  bool CompleteRule(const PvNodePtr<const PvProofCertificateNode>& actual,
                    const std::vector<std::shared_ptr<const PvRuleProofNode>>& children,
                    std::optional<MateLen> max_len,
                    Depth restoring_return_depth);
  std::optional<PvVirtualCaptureEvidence> CaptureCompletedVirtual(Move drop,
                                                                  const char*& reason,
                                                                  const PvNodePtr<const PvProofCertificateNode>& child,
                                                                  MateLen cap);
  PvNodePtr<const PvProofCertificateNode> ReadTerminal();
  PvRuleReplayActivity activity_;
  PvRuleCompositionCoverage* coverage_{};
  std::shared_ptr<const PvRuleProofNode> last_rule_;
  std::optional<MateResolution> last_projection_, last_batch_projection_;
  Node& n_;
  Depth root_depth_;
  Depth depth_limit_;
  std::uint64_t limit_;
  const Consume& consume_;
  PvInterpositionVerificationStatus& status_;
  PvVirtualProofProvider virtual_provider_;
  PvRuleSupportSelector support_selector_;
  PvCaptureMovesProvider capture_moves_;
  PvFarCaptureProvider far_capture_provider_;
  std::vector<std::pair<Key, Hand>> active_;
  std::vector<const PvProofCertificateNode*> active_proofs_;
  std::vector<const PvRuleProofNode*> active_rules_;
  bool actual_below_goal_{false}, reconstruct_actual_projection_{false}, allow_restoring_loops_{false};
  std::optional<MateResolution> last_actual_projection_;
};
}  // namespace detail

/// 除外1回分の提案を記録する。完成証明のmetadataもまだ信頼せず、必ずVerifyへ渡す。
template <typename VirtualProof>
inline std::optional<PvInterpositionBatchEvidence> RecordPvInterpositionBatch(
    const Node& n,
    const PvNodePtr<const PvProofCertificateNode>& actual_root,
    const VirtualProof& virtual_proof) {
  if (!actual_root || n.GetNodeType() != NodeType::kAndNode) {
    return std::nullopt;
  }
  PvInterpositionBatchEvidence batch;
  batch.context = detail::InterpositionProofContext(n);
  if (!batch.sfen.assign(n.Pos().sfen()) ||
      !batch.moves_from_start.assign(n.MovesFromStart().begin(), n.MovesFromStart().end()) ||
      !batch.candidates.reserve(actual_root->Children().size())) {
    return std::nullopt;
  }
  batch.actual_root = actual_root;
  for (const auto& edge : actual_root->Children()) {
    const MoveList<LEGAL_ALL> legal{n.Pos()};
    if (!edge.second || !legal.contains(edge.first)) {
      return std::nullopt;
    }
    PvInterpositionCandidateEvidence row;
    row.move = edge.first;
    row.actual_child = edge.second;
    row.child_rule_upper = edge.second->Update().len;
    detail::ObserveInterpositionGeometry(n, row);
    if (detail::NeedsInterpositionVirtualProof(row)) {
      row.virtual_capture = virtual_proof(row.move);
    }
    if (PvMemoryBudget::LimitHit() || !batch.candidates.push_back(std::move(row))) {
      return std::nullopt;
    }
  }
  detail::ComposeInterpositionBatch(batch);
  return batch;
}

template <typename Consume>
inline PvNodePtr<const PvProofCertificateNode> detail::InterpositionProofReplay<Consume>::ReadTerminal() {
  if (status_.reads >= limit_) {
    Fail("node_cap");
    return nullptr;
  }
  PvProofCertificateReadStatus terminal_status;
  const auto proof = ReadBoundedPvProofCertificate(
      n_, MateLen::Zero(), [](const Node&) -> std::optional<Move> { return std::nullopt; },
      [&] { return Checkpoint(); }, std::nullopt, &terminal_status, nullptr, 1);
  status_.reads += terminal_status.reads;
  if (terminal_status.stop_hit) {
    Fail("stop");
  }
  return proof ? proof->root : nullptr;
}

template <typename Consume>
inline std::optional<PvVirtualCaptureEvidence> detail::InterpositionProofReplay<Consume>::CaptureCompletedVirtual(
    Move drop,
    const char*& reason,
    const PvNodePtr<const PvProofCertificateNode>& child,
    MateLen cap) {
  reason = "virtual_capture_missing";
  if (!Checkpoint() || n_.RepetitionStartOrInferiorAfter(drop)) {
    return std::nullopt;
  }
  const auto drop_scope = n_.DoMoveScoped(drop);
  Move representative = MOVE_NONE;
  PvNodePtr<const PvProofCertificateNode> representative_native;
  std::vector<Move> captures;
  if (capture_moves_) {
    const auto saved = capture_moves_(n_, drop, [&] { return Checkpoint(); });
    if (!saved) {
      return std::nullopt;
    }
    captures = *saved;
    for (const Move capture : captures) {
      if (!Checkpoint()) {
        return std::nullopt;
      }
      if (capture == MOVE_NONE || is_drop(capture) || to_sq(capture) != to_sq(drop) ||
          !n_.Pos().template pseudo_legal_s<true>(capture) || !n_.Pos().legal(capture) ||
          !n_.Pos().gives_check(capture)) {
        Fail("capture_move");
        return std::nullopt;
      }
    }
  } else {
    for (const Move capture : MoveList<LEGAL_ALL>{n_.Pos()}) {
      if (!Checkpoint()) {
        return std::nullopt;
      }
      if (!is_drop(capture) && to_sq(capture) == to_sq(drop) && n_.Pos().gives_check(capture) &&
          !n_.RepetitionStartOrInferiorAfter(capture)) {
        captures.push_back(capture);
      }
    }
  }
  std::stable_sort(captures.begin(), captures.end(),
                   [&](Move a, Move b) { return child && a == child->Selected() && b != child->Selected(); });
  const auto acquire =
      [&](Move capture,
          const PvNodePtr<const PvProofCertificateNode>& completed_native) -> std::optional<PvVirtualCaptureEvidence> {
    if (!virtual_provider_ || !Checkpoint()) {
      return std::nullopt;
    }
    auto evidence = virtual_provider_(n_, drop, capture, completed_native, cap);
    if (!evidence) {
      return std::nullopt;
    }
    if (evidence->capture != capture) {
      Fail("virtual_reference");
      return std::nullopt;
    }
    for (const auto* actual : active_proofs_) {
      const auto cyclic = [&](const auto& value) {
        return value.get() == actual || std::any_of(actual->Children().begin(), actual->Children().end(),
                                                    [&](const auto& edge) { return value == edge.second; });
      };
      if (cyclic(evidence->native_proof) || cyclic(evidence->adjusted_proof)) {
        Fail("virtual_dependency_cycle");
        return std::nullopt;
      }
    }
    // 同じ補正Hに結び付くRがあれば全再認証し、なければ全Hの保守的上界をVとする。
    auto* saved_coverage = coverage_;
    coverage_ = nullptr;
    const auto restore_coverage = Defer([&] { coverage_ = saved_coverage; });
    if (completed_native && evidence->native_proof == completed_native) {
      ++saved_coverage->native_reused;
    } else if (!Read(evidence->native_proof)) {
      return std::nullopt;
    }
    if (!ReadVirtualNativeRule(*evidence)) {
      return std::nullopt;
    }
    const PieceType piece = move_dropped_piece(drop);
    const auto restore_hand = StealHandScoped(n_, piece);
    const auto adjusted = ReadVirtualAdjusted(*evidence, piece);
    if (!adjusted) {
      return std::nullopt;
    }
    if (*adjusted != evidence->comparison_upper) {
      Fail("virtual_upper");
      return std::nullopt;
    }
    saved_coverage->nonterminal_virtual += *adjusted != MateLen::Zero();
    return evidence;
  };
  for (const Move capture : captures) {
    if (!Checkpoint()) {
      return std::nullopt;
    }
    const auto capture_scope = n_.DoMoveScoped(capture);
    PvNodePtr<const PvProofCertificateNode> native;
    if (child && child->Selected() == capture && child->Children().size() == 1 &&
        child->Children().front().second->Context() == InterpositionProofContext(n_)) {
      native = child->Children().front().second;  // 同じ実子の検証完了直後の所有参照だけ。
    }
    // 台帳と同じ代表順で非終端取得を試す。全合法捕獲の終端検査は省略しない。
    if (representative == MOVE_NONE || native) {
      representative = capture;
      representative_native = native;
    }
    if (native && native->Update().len != MateLen::Zero()) {
      reason = "native_not_terminal";
      continue;
    }
    if (native) {
      ++coverage_->native_reused;
    } else {
      native = ReadTerminal();
    }
    if (!native) {
      reason = "native_not_terminal";
      continue;
    }
    const PieceType piece = move_dropped_piece(drop);
    const auto restore_hand = StealHandScoped(n_, piece);
    const auto adjusted = ReadTerminal();
    if (adjusted) {
      return PvVirtualCaptureEvidence{capture, native, adjusted, MateLen::Zero()};
    }
    reason = "adjusted_not_terminal";
  }
  if (!virtual_provider_ || representative == MOVE_NONE || !Checkpoint()) {
    return std::nullopt;
  }
  const auto capture_scope = n_.DoMoveScoped(representative);
  return acquire(representative, representative_native);
}

// 同じ升への合法な王手捕獲を全て列挙し、provider提案を同じ実履歴で再認証する。実子の選択辺は使わない。
template <typename Consume>
inline std::optional<PvVirtualCaptureEvidence> detail::InterpositionProofReplay<Consume>::AcquireFarCapture(
    Move drop,
    MateLen max_len) {
  if (!far_capture_provider_ || !Checkpoint() || n_.RepetitionStartOrInferiorAfter(drop)) {
    return std::nullopt;
  }
  std::vector<Move> captures;
  {
    const auto drop_scope = n_.DoMoveScoped(drop);
    for (const Move capture : MoveList<LEGAL_ALL>{n_.Pos()}) {
      if (!is_drop(capture) && to_sq(capture) == to_sq(drop) && n_.Pos().gives_check(capture) &&
          !n_.RepetitionStartOrInferiorAfter(capture)) {
        captures.push_back(capture);
      }
    }
  }
  for (const Move capture : captures) {
    if (!Checkpoint()) {
      return std::nullopt;
    }
    std::optional<PvVirtualCaptureEvidence> evidence;
    {
      const auto drop_scope = n_.DoMoveScoped(drop);
      const auto capture_scope = n_.DoMoveScoped(capture);
      evidence = far_capture_provider_(n_, drop, capture, max_len);
    }
    if (!evidence) {
      continue;
    }
    if (evidence->capture != capture) {
      Fail("far_capture_reference");
      return std::nullopt;
    }
    for (const auto* actual : active_proofs_) {
      const auto& native = evidence->native_proof;
      if (native.get() == actual || std::any_of(actual->Children().begin(), actual->Children().end(),
                                                [&](const auto& edge) { return native == edge.second; })) {
        Fail("virtual_dependency_cycle");
        return std::nullopt;
      }
    }
    if (!ReadFarCapture(drop, *evidence)) {
      return std::nullopt;
    }
    const auto upper = FarCaptureBranchUpper(drop, evidence);
    if (upper && *upper <= max_len + 2) {
      return evidence;
    }
  }
  return std::nullopt;
}

// p99 しきい値導入時点で超過している既存関数 (複雑度=164, lines=219, statements=250, nest=6)。分割は行わない。
template <typename Consume>
// NOLINTNEXTLINE(readability-function-cognitive-complexity,readability-function-size)
inline bool detail::InterpositionProofReplay<Consume>::CompleteRule(
    const PvNodePtr<const PvProofCertificateNode>& actual,
    const std::vector<std::shared_ptr<const PvRuleProofNode>>& initial_children,
    std::optional<MateLen> max_len,
    Depth restoring_return_depth) {
  if (!Checkpoint()) {
    return false;
  }
  // Readが全合法辺・高さ・実履歴を確認した直後だけに到達する。同じ呼出しの子証拠を結ぶ。
  auto result = MakePvMemoryOwned<PvRuleProofNode>(PvRuleMemoryEstimate(n_, initial_children.size()));
  if (!result) {
    return Fail("memory_cap");
  }
  result->actual_root = actual;
  result->restoring_return_depth = restoring_return_depth;
  result->rule_upper = actual->Update().len;
  ++coverage_->actual_nodes;
  for (std::size_t i = 0; i < initial_children.size(); ++i) {
    if (!initial_children[i] || initial_children[i]->actual_root != actual->Children()[i].second ||
        initial_children[i]->rule_upper > actual->Children()[i].second->Update().len) {
      return Fail("completed_child_reference");
    }
  }
  std::vector<std::shared_ptr<const PvRuleProofNode>> revised_children;
  if (actual_below_goal_ && max_len && n_.GetNodeType() == NodeType::kAndNode) {
    PvInterpositionBatchEvidence draft;
    for (std::size_t i = 0; i < initial_children.size(); ++i) {
      PvInterpositionCandidateEvidence row;
      row.move = actual->Children()[i].first;
      row.actual_child = actual->Children()[i].second;
      row.child_rule_proof = initial_children[i];
      row.child_rule_upper = initial_children[i]->rule_upper;
      ObserveInterpositionGeometry(n_, row);
      if (!draft.candidates.push_back(std::move(row))) {
        return Fail("memory_cap");
      }
    }
    const auto plan = PlanPvCompletedSupportChildGoals(draft, *max_len);
    if (!plan.empty()) {
      revised_children = initial_children;  // 元の完成子は保全し、新規ownerも通常会計へ課金する。
      for (const auto& [index, child_max_len] : plan) {
        if (!Checkpoint()) {
          return false;
        }
        const auto scope = n_.DoMoveScoped(actual->Children()[index].first);
        const auto read = Read(actual->Children()[index].second, child_max_len);
        if (!read || !Checkpoint()) {
          return false;  // 共通stop/capを成功や除外へ読み替えない。
        }
        const auto completed = last_rule_;
        if (!completed || completed->actual_root != actual->Children()[index].second || !completed->projection ||
            completed->rule_upper > completed->actual_root->Update().len) {
          return Fail("completed_support_reference");
        }
        if (completed->rule_upper < revised_children[index]->rule_upper) {
          revised_children[index] = completed;
        }
      }
    }
  }
  const auto& children = revised_children.empty() ? initial_children : revised_children;
  const auto restores = [&](std::size_t i) {
    const auto move = actual->Children()[i].first;
    return allow_restoring_loops_ && n_.HasReceiptSupportedHistory() && is_drop(move) && IsInterposition(n_, move) &&
           initial_children[i]->restoring_return_depth <= n_.GetDepth();
  };
  bool has_loop = false;
  if (allow_restoring_loops_ && n_.GetNodeType() == NodeType::kAndNode) {
    for (std::size_t i = 0; i < children.size(); ++i) {
      has_loop = has_loop || restores(i);
    }
  }
  if (n_.GetNodeType() == NodeType::kOrNode) {
    result->kind = PvRuleProofKind::kOr;
    result->or_child = children.front();
    result->rule_upper = children.front()->rule_upper + 1;
  } else if (!children.empty()) {
    std::vector<const char*> reasons(children.size(), "unknown");
    auto batch = RecordPvInterpositionBatch(n_, actual, [&](Move drop) {
      const auto index = std::find_if(actual->Children().begin(), actual->Children().end(),
                                      [&](const auto& edge) { return edge.first == drop; }) -
                         actual->Children().begin();
      return CaptureCompletedVirtual(drop, reasons[index], actual->Children()[index].second,
                                     children[index]->rule_upper + 1);
    });
    if (!batch) {
      return Fail(PvMemoryBudget::LimitHit() ? "memory_cap" : "candidate_reference");
    }
    for (std::size_t i = 0; i < children.size(); ++i) {
      auto& row = batch->candidates[i];
      row.child_rule_proof = children[i];
      row.child_rule_upper = children[i]->rule_upper;
    }
    // 欠落Vを含むB/Rは選択用の未信頼提案だけなので、ここでは基準Mを確かめない。
    batch->accepted_baseline = MateLen::MaxLen();
    ComposeInterpositionBatch(*batch);
    std::optional<PvRuleSupportPlan> selected_plan;
    const MateLen before_baseline = batch->valid_len;
    MateLen all_upper{MateLen::Zero()};
    for (const auto& child : children) {
      all_upper = std::max(all_upper, child->rule_upper + 1);
    }
    if (support_selector_) {
      // queryのない枝でも個別完成証明の輸送は選べる。全応手上界は選択用で、認証値ではない。
      const auto plan = PlanIncompletePvRuleBatch(*batch, max_len.value_or(all_upper));
      if (!Checkpoint()) {
        return false;
      }
      const bool selected = support_selector_(n_, *batch, plan);
      if (!Checkpoint()) {
        return false;
      }
      if (max_len && !plan.missing.empty() && plan.child_max <= plan.max_len) {
        selected_plan = plan;  // 無除外でqueryを満たす分岐も観測。取得はしない。
      }
      if (selected) {
        if (max_len) {
          selected_plan = plan;
        }
        for (const bool high : {true, false}) {
          for (const auto index : plan.missing) {
            if (!Checkpoint()) {
              return false;
            }
            auto& row = batch->candidates[index];
            if ((row.child_rule_upper + 1 > plan.max_len) != high) {
              continue;
            }
            row.virtual_capture = CaptureCompletedVirtual(row.move, reasons[index], actual->Children()[index].second,
                                                          children[index]->rule_upper + 1);
          }
        }
      }
    }
    bool complete = true;
    for (std::size_t i = 0; i < batch->candidates.size(); ++i) {
      const auto& row = batch->candidates[i];
      if (NeedsInterpositionVirtualProof(row) && !row.virtual_capture) {
        complete = false;
        ++coverage_->missing_virtual;
        if (coverage_->examples.size() < 16) {
          coverage_->examples.push_back({InterpositionProofContext(n_), actual->Update().len, row.move, reasons[i]});
        }
      }
    }
    if (!complete) {
      batch->rule_version = 2;
    }
    const auto confirm = [&](MateLen upper) { return Checkpoint() && ConfirmsReturnRuleUpper(n_, upper); };
    if (far_capture_provider_) {
      // 形だけの無効合でCがBを超え、既存の捕獲上界で除外できない行だけ、捕獲直後のnative H/Rを取得する。
      // 除外しても残る行のC以下ではRが下がらないので、Cの大きい順に取得し、失敗した行のCも残る側へ加える。
      ComposeConfirmedInterpositionBatch(*batch, confirm);
      const MateLen b = batch->valid_len;
      MateLen kept = MateLen::Zero();
      std::vector<std::size_t> order;
      for (std::size_t i = 0; i < batch->candidates.size(); ++i) {
        const auto& row = batch->candidates[i];
        const auto upper = FixedCaptureInterpositionBranchUpper(row);
        if (ClassifyPvInterpositionDrop(row) == DropInvalidity::kStatic && !row.far_capture && b != MateLen::Zero() &&
            row.child_rule_upper + 1 > b && !(upper && *upper <= b + kRedundantInterpositionLengthSlack)) {
          order.push_back(i);
        } else if (!row.removed) {
          kept = std::max(kept, row.child_rule_upper + 1);
        }
      }
      std::stable_sort(order.begin(), order.end(), [&](std::size_t lhs, std::size_t rhs) {
        return batch->candidates[lhs].child_rule_upper > batch->candidates[rhs].child_rule_upper;
      });
      for (const auto i : order) {
        auto& row = batch->candidates[i];
        if (!Checkpoint()) {
          return false;
        }
        if (row.child_rule_upper + 1 <= kept) {
          continue;
        }
        row.far_capture = AcquireFarCapture(row.move, b + 1);
        if (!row.far_capture) {
          kept = std::max(kept, row.child_rule_upper + 1);
        }
      }
    }
    ComposeConfirmedInterpositionBatch(*batch, confirm);  // C/VのsnapshotからBと全除外フラグを作り直す。
    const bool certified = complete || std::any_of(batch->candidates.begin(), batch->candidates.end(),
                                                   [](const auto& row) { return row.removed; });
    if (!Checkpoint()) {
      return false;  // stop/capはH fallbackで成功に変えない。
    }
    if (selected_plan && coverage_->selected_comparisons.size() < 4) {
      const auto missing_after = std::count_if(batch->candidates.begin(), batch->candidates.end(), [](const auto& row) {
        return NeedsInterpositionVirtualProof(row) && !row.virtual_capture;
      });
      coverage_->selected_comparisons.push_back(
          {InterpositionProofContext(n_), actual->Update().len, selected_plan->max_len, selected_plan->child_max,
           selected_plan->fixed_baseline, before_baseline, batch->valid_len, certified ? batch->rule_upper : all_upper,
           selected_plan->missing.size(), static_cast<std::uint64_t>(missing_after), certified, !certified});
    }
    if (certified) {
      // Cは同一実子の完成戻り値、Vは上で実2手と補正持駒を再生した完成実証明だけ。
      // 幾何とBも同じ現在局面から記録し、外部の提案値やTTを取り込まない。
      ComposeInterpositionBatch(*batch);
      if (batch->rule_upper > actual->Update().len) {
        return Fail("rule_upper");
      }
      result->kind = PvRuleProofKind::kInterpositions;
      result->rule_upper = batch->rule_upper;
      for (const auto& row : batch->candidates) {
        coverage_->removed += row.removed;
      }
      ++coverage_->batches;
      result->batch = std::move(batch);
    } else {
      // 固定支持応手による個別除外も成立しない場合は、全合法応手の完成子Rを合成する。
      result->kind = PvRuleProofKind::kAndAll;
      if (!result->and_children.assign(children.begin(), children.end())) {
        return Fail("memory_cap");
      }
      result->rule_upper = all_upper;
      ++coverage_->retained_all;
      coverage_->retained_all_shortened += all_upper < actual->Update().len;
    }
  }
  std::vector<std::pair<Move, MateResolution>> retained;
  bool invalid_drop_removed = false;
  for (std::size_t i = 0; i < children.size(); ++i) {
    if (!Checkpoint() || !children[i]->projection) {
      return Fail("rule_projection");
    }
    if (result->batch && result->batch->candidates[i].removed) {
      invalid_drop_removed = true;
      continue;
    }
    retained.emplace_back(actual->Children()[i].first, *children[i]->projection);
  }
  std::optional<Move> preferred;
  if (result->kind == PvRuleProofKind::kAndAll) {
    preferred = SelectTighterActualPvTie(actual, children);
    if (preferred && !Checkpoint()) {
      return false;
    }
  }
  result->projection = ComposePvRuleProjection(n_, result->rule_upper, retained, invalid_drop_removed, preferred);
  if (!result->projection) {
    return Fail("rule_projection");
  }
  if (allow_restoring_loops_ && HasPvRestoringLoopDependency(*result) && !result->restoring_history) {
    result->restoring_history = CapturePvRestoringLoopHistory(n_);
    if (!result->restoring_history) {
      return Fail("memory_cap");
    }
  }
  if (has_loop) {
    // 既存無駄合の除外も保持し、その完成Rとの和集合で復元合駒を除く。
    auto loop = MakePvMemoryOwned<PvRuleProofNode>(PvRuleMemoryEstimate(n_, children.size()));
    if (!loop || !loop->and_children.assign(children.begin(), children.end())) {
      return Fail("memory_cap");
    }
    loop->actual_root = actual;
    loop->kind = PvRuleProofKind::kRestoringLoops;
    loop->or_child = result;  // 同じ根の、復元除外を加える前の完成規則証拠。
    loop->restoring_return_depth = restoring_return_depth;
    retained.clear();
    for (std::size_t i = 0; i < children.size(); ++i) {
      const bool prior_removed = result->batch && result->batch->candidates[i].removed;
      if (restores(i) || prior_removed) {
        coverage_->removed += restores(i) && !prior_removed;
        continue;
      }
      loop->rule_upper = std::max(loop->rule_upper, children[i]->rule_upper + 1);
      retained.emplace_back(actual->Children()[i].first, *children[i]->projection);
    }
    loop->projection = ComposePvRuleProjection(n_, loop->rule_upper, retained, true);
    if (!loop->projection) {
      return Fail("rule_projection");
    }
    result = std::move(loop);
  }
  if (allow_restoring_loops_ && HasPvRestoringLoopDependency(*result) && !result->restoring_history) {
    result->restoring_history = CapturePvRestoringLoopHistory(n_);
    if (!result->restoring_history) {
      return Fail("memory_cap");
    }
  }
  if (!Checkpoint()) {
    return false;
  }
  last_rule_ = std::move(result);
  return true;
}

/// 全実木を一度検証して子から合成する診断用reader。上限は呼出し側の共有pool以内。
/// この結果は手数証拠のみであり、親seed/TT/表示の採用許可ではない。
// p99 しきい値導入時点で超過している既存関数 (params=13)。分割は行わない。
template <typename Consume>
// NOLINTNEXTLINE(readability-function-size)
inline std::shared_ptr<const PvRuleProofNode> ReadComposedPvRuleProof(
    Node& n,
    const PvNodePtr<const PvProofCertificateNode>& actual,
    const Consume& consume,
    PvRuleCompositionCoverage& coverage,
    PvInterpositionVerificationStatus& status,
    std::uint64_t node_limit = 2 * kPvProofCertificateNodeLimit,
    const PvVirtualProofProvider& virtual_provider = {},
    const PvRuleSupportSelector& support_selector = {},
    std::optional<MateLen> max_len = std::nullopt,
    const PvCaptureMovesProvider& capture_moves = {},
    Depth depth_limit = kPvProofReadDepthLimit,
    bool actual_below_goal = false,
    bool allow_restoring_loops = false,
    const PvFarCaptureProvider& far_capture_provider = {}) {
  coverage = {};
  status = {};
  node_limit = std::min(node_limit, PvWorkBudget::ReadCapacity());
  detail::InterpositionProofReplay replay{n,
                                          node_limit,
                                          consume,
                                          status,
                                          virtual_provider,
                                          support_selector,
                                          capture_moves,
                                          depth_limit,
                                          actual_below_goal,
                                          allow_restoring_loops,
                                          far_capture_provider};
  const auto result = replay.ReadComposed(actual, coverage, max_len);
  coverage.complete = static_cast<bool>(result);
  if (result) {
    status.reason = "verified";
  }
  return result;
}

template <typename Consume>
// NOLINTNEXTLINE(readability-function-size)
inline std::optional<PvInterpositionBatchVerification> detail::InterpositionProofReplay<Consume>::VerifyBatch(
    const PvInterpositionBatchEvidence& evidence) {
  auto& n = n_;
  auto& replay = *this;
  const auto reject = [&](const char* reason) -> std::optional<PvInterpositionBatchVerification> {
    replay.Fail(reason);
    return std::nullopt;
  };
  if (!evidence.PvMemoryReady()) {
    return reject("memory_cap");
  }
  if (evidence.rule_version != 1 && evidence.rule_version != 2) {
    return reject("comparison_rule_version");
  }
  if (evidence.context != detail::InterpositionProofContext(n) || n.GetNodeType() != NodeType::kAndNode) {
    return reject("batch_context");
  }
  if (evidence.sfen != n.Pos().sfen() || evidence.moves_from_start.size() != n.MovesFromStart().size() ||
      !std::equal(evidence.moves_from_start.begin(), evidence.moves_from_start.end(), n.MovesFromStart().begin())) {
    return reject("batch_history_snapshot");
  }
  const auto actual = replay.Read(evidence.actual_root);
  if (!actual) {
    return std::nullopt;
  }
  if (evidence.candidates.size() != evidence.actual_root->Children().size()) {
    return reject("candidate_coverage");
  }
  PvInterpositionBatchEvidence checked;
  checked.rule_version = evidence.rule_version;
  checked.context = evidence.context;
  checked.actual_root = evidence.actual_root;
  std::vector<Move> seen;
  std::vector<std::optional<MateResolution>> projections;
  for (const auto& recorded : evidence.candidates) {
    if (!replay.Checkpoint()) {
      return std::nullopt;
    }
    const auto found = std::find_if(evidence.actual_root->Children().begin(), evidence.actual_root->Children().end(),
                                    [&](const auto& edge) { return edge.first == recorded.move; });
    if (found == evidence.actual_root->Children().end() ||
        found != evidence.actual_root->Children().begin() + static_cast<std::ptrdiff_t>(checked.candidates.size()) ||
        found->second != recorded.actual_child || std::find(seen.begin(), seen.end(), recorded.move) != seen.end()) {
      return reject("candidate_reference");
    }
    seen.push_back(recorded.move);
    PvInterpositionCandidateEvidence row;
    std::optional<MateResolution> child_projection;
    row.move = recorded.move;
    row.actual_child = found->second;
    // 完成実長は保守的な規則上界。短縮する場合は同じ実子に結び付いた規則証拠を再検証する。
    row.child_rule_upper = row.actual_child->Update().len;
    if (recorded.child_rule_proof) {
      if (std::find(active_rules_.begin(), active_rules_.end(), recorded.child_rule_proof.get()) !=
          active_rules_.end()) {
        return reject("rule_cycle");
      }
      if (recorded.child_rule_proof->actual_root != row.actual_child) {
        return reject("rule_child_reference");
      }
      const auto scope = n.DoMoveScoped(row.move);
      const auto child_rule = ReadRule(recorded.child_rule_proof);
      if (!child_rule) {
        return std::nullopt;
      }
      row.child_rule_upper = *child_rule;
      child_projection = last_projection_;
      row.child_rule_proof = recorded.child_rule_proof;
    }
    if (recorded.child_rule_upper != row.child_rule_upper) {
      return reject("unverified_child_rule");
    }
    detail::ObserveInterpositionGeometry(n, row);
    if (!replay.Checkpoint()) {
      return std::nullopt;
    }
    if (row.distance != recorded.distance || row.defender_effect != recorded.defender_effect ||
        row.cross_point != recorded.cross_point) {
      return reject("geometry");
    }
    if (detail::NeedsInterpositionVirtualProof(row) && !recorded.virtual_capture && evidence.rule_version == 1) {
      return reject("missing_virtual_proof");
    }
    const auto cyclic = [&](const auto& value) {
      return value == evidence.actual_root ||
             std::any_of(evidence.candidates.begin(), evidence.candidates.end(),
                         [&](const auto& candidate) { return value == candidate.actual_child; }) ||
             std::any_of(active_rules_.begin(), active_rules_.end(),
                         [&](const auto* rule) { return value == rule->actual_root; });
    };
    if (recorded.far_capture) {
      // 形だけの無効合の行だけが持てる。捕獲直後のnative H/Rを同じ実履歴で全再認証する。
      if (ClassifyPvInterpositionDrop(row) != DropInvalidity::kStatic) {
        return reject("unexpected_far_capture");
      }
      if (cyclic(recorded.far_capture->native_proof)) {
        return reject("virtual_dependency_cycle");
      }
      if (!ReadFarCapture(row.move, *recorded.far_capture)) {
        return std::nullopt;
      }
      row.far_capture = recorded.far_capture;
    }
    if (detail::NeedsInterpositionVirtualProof(row) && recorded.virtual_capture) {
      const auto& virtual_proof = *recorded.virtual_capture;
      if (cyclic(virtual_proof.native_proof) || cyclic(virtual_proof.adjusted_proof)) {
        return reject("virtual_dependency_cycle");
      }
      if (n.RepetitionStartOrInferiorAfter(row.move)) {
        return reject("virtual_history");
      }
      const auto drop_scope = n.DoMoveScoped(row.move);
      const Move capture = virtual_proof.capture;
      if (!MoveList<LEGAL_ALL>{n.Pos()}.contains(capture) || !n.Pos().gives_check(capture) || is_drop(capture) ||
          to_sq(capture) != to_sq(row.move) || n.RepetitionStartOrInferiorAfter(capture)) {
        return reject("virtual_capture");
      }
      const auto capture_scope = n.DoMoveScoped(capture);
      const auto native = replay.Read(virtual_proof.native_proof);
      if (!native || !replay.ReadVirtualNativeRule(virtual_proof)) {
        return std::nullopt;
      }
      const PieceType piece = move_dropped_piece(row.move);
      const auto restore_hand = StealHandScoped(n, piece);
      const auto adjusted = replay.ReadVirtualAdjusted(virtual_proof, piece);
      if (!adjusted) {
        return std::nullopt;
      }
      // 調整後Rがあれば全認証値、なければ全Hの保守的上界だけをVにする。
      if (*adjusted != virtual_proof.comparison_upper) {
        return reject("virtual_upper");
      }
      row.virtual_capture = virtual_proof;
    } else if (recorded.virtual_capture) {
      return reject("unexpected_virtual_proof");
    }
    if (!checked.candidates.push_back(std::move(row))) {
      return reject("memory_cap");
    }
    projections.push_back(std::move(child_projection));
  }
  if (!replay.Checkpoint()) {
    return std::nullopt;
  }
  // 基準Mの主張はそのまま信用せず、同じRを読み直す。
  if (!detail::ComposeWithAcceptedBaseline(checked, evidence.accepted_baseline, [&](MateLen upper) {
        return replay.Checkpoint() && detail::ConfirmsReturnRuleUpper(n, upper);
      })) {
    return reject("unconfirmed_rule_upper");
  }
  if (checked.valid_len != evidence.valid_len || checked.rule_upper != evidence.rule_upper ||
      checked.baseline_move != evidence.baseline_move || checked.baseline_proof != evidence.baseline_proof) {
    return reject("comparison_upper");
  }
  std::uint64_t removed = 0;
  for (std::size_t i = 0; i < checked.candidates.size(); ++i) {
    if (!replay.Checkpoint()) {
      return std::nullopt;
    }
    const auto& expected = checked.candidates[i];
    const auto& recorded = evidence.candidates[i];
    if (expected.invalid != recorded.invalid || expected.removed != recorded.removed) {
      return reject("comparison_flags");
    }
    removed += expected.removed;
  }
  if (!replay.Checkpoint()) {
    return std::nullopt;
  }
  last_batch_projection_.reset();
  std::vector<std::pair<Move, MateResolution>> retained;
  bool invalid_drop_removed = false, projection_complete = true;
  for (std::size_t i = 0; i < checked.candidates.size(); ++i) {
    if (!replay.Checkpoint()) {
      return std::nullopt;
    }
    if (checked.candidates[i].removed) {
      invalid_drop_removed = true;
    } else if (projections[i]) {
      retained.emplace_back(checked.candidates[i].move, *projections[i]);
    } else {
      projection_complete = false;
    }
  }
  if (projection_complete) {
    last_batch_projection_ = ComposePvRuleProjection(n, checked.rule_upper, retained, invalid_drop_removed);
  }
  if (!replay.Checkpoint()) {
    return std::nullopt;
  }
  return PvInterpositionBatchVerification{evidence.actual_root, actual->len, checked.rule_upper, removed};
}

// p99 しきい値導入時点で超過している既存関数 (複雑度=140, statements=199)。分割は行わない。
template <typename Consume>
// NOLINTNEXTLINE(readability-function-cognitive-complexity,readability-function-size)
inline std::optional<MateLen> detail::InterpositionProofReplay<Consume>::ReadRule(
    const std::shared_ptr<const PvRuleProofNode>& proof) {
  const auto reject = [&](const char* reason) -> std::optional<MateLen> {
    Fail(reason);
    return std::nullopt;
  };
  if (!Checkpoint()) {
    return std::nullopt;
  }
  if (!proof || !proof->actual_root) {
    return reject("rule_reference");
  }
  if (!proof->PvMemoryReady()) {
    return reject("memory_cap");
  }
  if (std::find(active_rules_.begin(), active_rules_.end(), proof.get()) != active_rules_.end()) {
    return reject("rule_cycle");
  }
  active_rules_.push_back(proof.get());
  const auto forget = Defer([&] { active_rules_.pop_back(); });
  const auto& actual = proof->actual_root;
  if (actual->Context() != InterpositionProofContext(n_)) {
    return reject("proof_context");
  }
  MateLen result{MateLen::Zero()};
  std::optional<MateResolution> composed;
  std::vector<std::pair<Move, MateResolution>> projected_children;
  bool projection_complete = true;
  if (HasPvRestoringLoopDependency(*proof) != static_cast<bool>(proof->restoring_history) ||
      !MatchesPvRestoringLoopHistory(*proof, n_)) {
    return reject("restoring_history");
  }
  const bool incoming_allow = allow_restoring_loops_;
  allow_restoring_loops_ = allow_restoring_loops_ || static_cast<bool>(proof->restoring_history);
  const auto restore_scope = Defer([&] { allow_restoring_loops_ = incoming_allow; });
  if (proof->kind == PvRuleProofKind::kRestoringLoops) {
    if (!proof->restoring_history || !proof->restoring_history->Matches(n_)) {
      return reject("restoring_history");
    }
    if (proof->batch || !proof->or_child || proof->or_child->actual_root != actual ||
        (proof->or_child->kind != PvRuleProofKind::kInterpositions &&
         proof->or_child->kind != PvRuleProofKind::kAndAll) ||
        n_.GetNodeType() != NodeType::kAndNode || actual->Children().empty() ||
        proof->and_children.size() != actual->Children().size()) {
      return reject("rule_structure");
    }
    if (!ReadRule(proof->or_child)) {
      return std::nullopt;
    }
    const auto old_allow = allow_restoring_loops_;
    allow_restoring_loops_ = true;
    const auto restore_allow = Defer([&] { allow_restoring_loops_ = old_allow; });
    std::vector<Depth> returns;
    if (!Read(actual, std::nullopt, &returns)) {
      return std::nullopt;
    }
    bool removed = false;
    for (std::size_t i = 0; i < actual->Children().size(); ++i) {
      if (!Checkpoint()) {
        return std::nullopt;
      }
      const auto& child = proof->and_children[i];
      const auto move = actual->Children()[i].first;
      const auto& base = proof->or_child;
      const auto expected_child = base->batch ? base->batch->candidates[i].child_rule_proof : base->and_children[i];
      if (!child || child != expected_child || child->actual_root != actual->Children()[i].second) {
        return reject("rule_child_reference");
      }
      const bool restoring = is_drop(move) && IsInterposition(n_, move) && returns[i] <= n_.GetDepth();
      removed = removed || restoring;
      if (restoring || (proof->or_child->batch && proof->or_child->batch->candidates[i].removed)) {
        continue;
      }
      const auto scope = n_.DoMoveScoped(move);
      const auto upper = ReadRule(child);
      if (!upper) {
        return std::nullopt;
      }
      result = std::max(result, *upper + 1);
      if (last_projection_) {
        projected_children.emplace_back(move, *last_projection_);
      } else {
        projection_complete = false;
      }
    }
    if (!removed) {
      return reject("missing_restoring_loop");
    }
    if (projection_complete) {
      composed = ComposePvRuleProjection(n_, result, projected_children, true);
    }
  } else if (proof->kind == PvRuleProofKind::kInterpositions) {
    if (proof->or_child || !proof->and_children.empty() || !proof->batch || proof->batch->actual_root != actual) {
      return reject("rule_structure");
    }
    const auto checked = VerifyBatch(*proof->batch);
    if (!checked) {
      return std::nullopt;
    }
    result = checked->rule_upper;
    composed = last_batch_projection_;
  } else {
    const bool old_projection = reconstruct_actual_projection_;
    reconstruct_actual_projection_ = proof->kind == PvRuleProofKind::kActual && proof->projection.has_value();
    const auto restore_projection = Defer([&] { reconstruct_actual_projection_ = old_projection; });
    const auto height = Read(actual);
    if (!height) {
      return std::nullopt;
    }
    if (proof->batch || (proof->kind != PvRuleProofKind::kAndAll && !proof->and_children.empty())) {
      return reject("rule_structure");
    }
    if (proof->kind == PvRuleProofKind::kActual) {
      if (proof->or_child) {
        return reject("rule_structure");
      }
      result = height->len;
      if (reconstruct_actual_projection_) {
        composed = last_actual_projection_;
      } else if (actual->Children().empty()) {
        composed = ComposePvRuleProjection(n_, result, {}, false);
      }
    } else if (proof->kind == PvRuleProofKind::kOr) {
      if (std::find(active_rules_.begin(), active_rules_.end(), proof->or_child.get()) != active_rules_.end()) {
        return reject("rule_cycle");
      }
      if (n_.GetNodeType() != NodeType::kOrNode || actual->Children().size() != 1 || !proof->or_child ||
          proof->or_child->actual_root != actual->Children().front().second) {
        return reject("rule_child_reference");
      }
      const auto scope = n_.DoMoveScoped(actual->Children().front().first);
      const auto child = ReadRule(proof->or_child);
      if (!child) {
        return std::nullopt;
      }
      result = *child + 1;
      if (last_projection_) {
        projected_children.emplace_back(actual->Children().front().first, *last_projection_);
      } else {
        projection_complete = false;
      }
    } else if (proof->kind == PvRuleProofKind::kAndAll) {
      if (proof->or_child || n_.GetNodeType() != NodeType::kAndNode || actual->Children().empty() ||
          proof->and_children.size() != actual->Children().size()) {
        return reject("rule_structure");
      }
      for (std::size_t i = 0; i < actual->Children().size(); ++i) {
        if (!Checkpoint()) {
          return std::nullopt;
        }
        const auto& child_proof = proof->and_children[i];
        if (std::find(active_rules_.begin(), active_rules_.end(), child_proof.get()) != active_rules_.end()) {
          return reject("rule_cycle");
        }
        if (!child_proof || child_proof->actual_root != actual->Children()[i].second) {
          return reject("rule_child_reference");
        }
        const auto scope = n_.DoMoveScoped(actual->Children()[i].first);
        const auto child = ReadRule(child_proof);
        if (!child) {
          return std::nullopt;
        }
        result = std::max(result, *child + 1);
        if (last_projection_) {
          projected_children.emplace_back(actual->Children()[i].first, *last_projection_);
        } else {
          projection_complete = false;
        }
      }
    } else {
      return reject("rule_kind");
    }
  }
  if (result != proof->rule_upper || result > actual->Update().len) {
    return reject("rule_upper");
  }
  if ((proof->kind == PvRuleProofKind::kOr || proof->kind == PvRuleProofKind::kAndAll) && projection_complete) {
    std::optional<Move> preferred;
    if (proof->kind == PvRuleProofKind::kAndAll) {
      preferred = SelectTighterActualPvTie(actual, proof->and_children);
      if (preferred && !Checkpoint()) {
        return std::nullopt;
      }
    }
    composed = ComposePvRuleProjection(n_, result, projected_children, false, preferred);
  }
  if (proof->projection) {
    const bool same =
        composed && (proof->kind == PvRuleProofKind::kActual
                         ? SamePvRuleProjection(*proof->projection, *composed, [&] { return Checkpoint(); })
                         : SamePvRuleProjection(*proof->projection, *composed));
    if (!same) {
      return reject("rule_projection");
    }
    last_projection_ = proof->projection;  // 子で再合成を検証した参照だけ親へ返す。
  } else {
    last_projection_ = composed;  // 旧長さ証拠は保持するが未検証metadataを流用しない。
  }
  if (!Checkpoint()) {
    return std::nullopt;
  }
  return result;
}

/// TTと独立した実長・規則証拠の再検証。proof hand/表示PVの採用は許可しない。
template <typename Consume>
inline std::optional<MateLen> VerifyPvRuleProof(Node& n,
                                                const std::shared_ptr<const PvRuleProofNode>& proof,
                                                const Consume& consume,
                                                PvInterpositionVerificationStatus* output_status = nullptr,
                                                std::uint64_t node_limit = 2 * kPvProofCertificateNodeLimit) {
  PvInterpositionVerificationStatus local;
  auto& status = output_status ? *output_status : local;
  status = {};
  detail::InterpositionProofReplay replay{n, std::min(node_limit, 2 * kPvProofCertificateNodeLimit), consume, status};
  const auto result = replay.ReadRule(proof);
  if (result) {
    status.reason = "verified";
  }
  return result;
}

/// 最終表示だけの候補。詰み探索/親queryの数値seedとしては返さない。
struct PvRestoringLoopDisplay {
  MovesFromRoot moves;
  PieceCount unused{};
};
}  // namespace komori::search
#endif  // KOMORI_SEARCH_PV_CERTIFICATE_INTERPOSITION_CERTIFICATE_HPP_
