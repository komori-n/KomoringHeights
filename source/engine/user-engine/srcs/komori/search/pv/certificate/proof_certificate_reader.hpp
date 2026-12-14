/**
 * @brief 有限全AND証明の取得。TTやguideから認証済み証明を読み直す。
 */
#ifndef KOMORI_SEARCH_PV_CERTIFICATE_PROOF_CERTIFICATE_READER_HPP_
#define KOMORI_SEARCH_PV_CERTIFICATE_PROOF_CERTIFICATE_READER_HPP_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string_view>
#include <vector>

#include "komori/search/pv/budget/work_budget.hpp"
#include "komori/search/pv/resolve/resolve_candidate.hpp"
#include "komori/search/pv/types/certificate.hpp"
#include "komori/search/pv/types/pv_diag.hpp"
#include "komori/search/pv/types/repair_state.hpp"
#include "komori/search/pv/types/request_and_value.hpp"
#include "komori/shogi/move_picker.hpp"

namespace komori::search {
/// 完成readerの結果の入口契約。全AND認証を新規に行う関数ではない。
/// 既存readerのcoverage/history/consume検証を維持し、root
/// metadataと現context/max_lenを共通確認する。
bool HasCompletedPvProofRootContract(const Node& n,
                                     const PvProofCertificate& proof,
                                     MateLen max_len,
                                     std::optional<Move> forced,
                                     std::uint64_t logical_node_limit);

/// 捕獲駒返却で増えた応手を全readerで再認証する。元HはOR着手ヒントだけで、証明として再利用しない。
std::optional<PvProofCertificate> ReadReturnedPiecePvProof(Node& native,
                                                           const PvNodePtr<const PvProofCertificateNode>& source,
                                                           PieceType piece,
                                                           MateLen cap,
                                                           const std::function<bool()>& consume,
                                                           PvProofCertificateReadStatus& status,
                                                           std::uint64_t read_limit);

/// 先行readerが不正・停止・容量異常を観測していない場合だけ専有再取得へ進む。
bool CanRetryShortenedDefense(const PvProofCertificateReadStatus& status,
                              const PvProofCertificateReadDiagnostics& diagnostics);

/// guideは既知proofの指し手候補であり、抽象proof自体を認証結果へ流用しない。
/// 不明はnullopt、手無しproofはMOVE_NONE。既定adapterはexact-handのみ。
/// claim手数は信用せず、終端からproof hand/駒余りを合成する。合法AND応手を除外しない。
/// optional代替guideは同じread/consume/cap内で完全認証した短い手順だけを選ぶ。
[[nodiscard]] std::optional<PvProofCertificate> ReadBoundedPvProofCertificate(
    Node& n,
    MateLen upper_bound,
    const std::function<std::optional<Move>(const Node&)>& guide,
    const std::function<bool()>& consume,
    std::optional<Move> forced_root_move = std::nullopt,
    PvProofCertificateReadStatus* status = nullptr,
    PvProofCertificateReadDiagnostics* diagnostics = nullptr,
    std::uint64_t node_limit = kPvProofCertificateNodeLimit,
    Depth depth_limit = kPvProofReadDepthLimit);

/// 現TTの有限候補を全AND認証する。部分snapshotは停止、hintは取得順だけに使う。
/// diagnosticsの試行数を引き継ぎ、callbackは呼出し終了時に元へ戻す。
[[nodiscard]] std::optional<PvProofCertificate> ReadCurrentTtPvProofCertificate(
    Node& n,
    tt::TranspositionTable& table,
    MateLen upper_bound,
    const std::function<bool()>& consume,
    PvProofCertificateReadStatus& status,
    PvProofCertificateReadDiagnostics& diagnostics,
    std::uint64_t capacity);

/// 検証済み元Hと選択PVから高さ別の有限全AND証明を取得する。採用前に独立Verifyが必要。
[[nodiscard]] std::optional<PvProofCertificate> ReadStrictPvDisplayRepair(
    Node& n,
    const PvNodePtr<const PvProofCertificateNode>& original,
    const MovesFromRoot& selected,
    MateLen upper,
    const std::function<bool()>& consume,
    PvProofCertificateReadStatus& status,
    std::uint64_t node_limit);

/// 旧防御の短縮hintを同実履歴の全AND証明へ取得する。hintだけでは監査証拠にしない。
[[nodiscard]] std::optional<PvProofCertificate> ReadShortenedPvDefenseProof(
    Node& n,
    MateLen previous_len,
    const std::optional<LookupEntry>& hint,
    const std::function<std::optional<Move>(const Node&)>& guide,
    const std::function<bool()>& consume,
    PvProofCertificateReadStatus* status = nullptr,
    PvProofCertificateReadDiagnostics* diagnostics = nullptr,
    std::uint64_t capacity = kPvProofCertificateNodeLimit);

// hintは候補生成だけに使う。既存の二候補・有限先読みを通常取得と最終監査で共有する。
template <typename Consume, typename ReadSelection>
// p99 しきい値導入時点で超過している既存関数 (複雑度=126, params=10, nest=6)。分割は行わない。
// NOLINTNEXTLINE(readability-function-cognitive-complexity,readability-function-size)
std::vector<Move> GeneratePvCertificateAlternativeGuides(Node& node,
                                                         MateLen max_len,
                                                         Move old_move,
                                                         bool require_short_hint,
                                                         bool actual_cap_override,
                                                         const Consume& consume,
                                                         const ReadSelection& read_selection,
                                                         PvProofCertificateReadDiagnostics& diagnostics) {
  std::vector<Move> alternatives;
  const auto has_response_hints = [&](Node& defending, std::optional<MateLen> upper_cap) {
    const MovePicker responses{defending};
    if (defending.GetDepth() >= kMaxDepthFromRoot - 1 || responses.empty()) {
      return false;
    }
    for (const auto response : responses) {
      if (!consume() || defending.RepetitionStartOrInferiorAfter(response.move)) {
        return false;
      }
      const auto scope = defending.DoMoveScoped(response.move);
      const auto hint = read_selection(defending);
      if (!hint || hint->len >= MateLen::MaxLen() || (upper_cap && hint->len > *upper_cap)) {
        return false;
      }
    }
    return true;
  };
  const MovePicker candidates{node};
  if (actual_cap_override) {
    // 専有の仮想H取得では実際の1手詰を先に具体化する。TTのsoft 0を終端にしない。
    for (const auto item : candidates) {
      if (!consume() || node.GetDepth() >= kMaxDepthFromRoot - 1) {
        return alternatives;
      }
      if (item.move == old_move || !IsUsablePvMove(node, item.move) || node.RepetitionStartOrInferiorAfter(item.move)) {
        continue;
      }
      const auto scope = node.DoMoveScoped(item.move);
      if (node.Pos().in_check() && MoveList<LEGAL_ALL>{node.Pos()}.size() == 0) {
        alternatives.push_back(item.move);
      }
    }
    if (!alternatives.empty()) {
      return alternatives;
    }
  }
  for (const auto item : candidates) {
    if (!consume() || node.GetDepth() >= kMaxDepthFromRoot - 1) {
      break;
    }
    if (item.move == old_move || !IsUsablePvMove(node, item.move) || node.RepetitionStartOrInferiorAfter(item.move)) {
      continue;
    }
    const auto scope = node.DoMoveScoped(item.move);
    ++diagnostics.alternative_child_probes;
    const auto child = read_selection(node);
    if (child && child->len <= max_len - 1) {
      alternatives.push_back(item.move);
    } else {
      // 親guideや候補recordの欠損は反証ではない。全応手のhintを有限readerの候補にする。
      // 長い数値上界を下界や証明へ流用せず、実Hの全防御・手駒・履歴・終端認証を必要とする。
      const MovePicker responses{node};
      bool all_response_hints = !responses.empty();
      for (const auto response : responses) {
        if (!consume() || node.GetDepth() >= kMaxDepthFromRoot - 1 ||
            node.RepetitionStartOrInferiorAfter(response.move)) {
          all_response_hints = false;
          break;
        }
        const auto response_scope = node.DoMoveScoped(response.move);
        const auto response_hint = read_selection(node);
        if (response_hint && response_hint->len < MateLen::MaxLen() &&
            (!require_short_hint || (max_len >= MateLen{2} && response_hint->len <= max_len - 2))) {
          continue;
        }
        // 欠損または短さ未達のOR hintから1組だけ先読みする。再帰peek・探索はしない。
        bool continuation_hint = false;
        const MovePicker continuations{node};
        for (const auto continuation : continuations) {
          if (!consume() || node.GetDepth() >= kMaxDepthFromRoot - 1) {
            break;
          }
          if (!IsUsablePvMove(node, continuation.move) || node.RepetitionStartOrInferiorAfter(continuation.move)) {
            continue;
          }
          const auto continuation_scope = node.DoMoveScoped(continuation.move);
          const bool terminal = node.Pos().in_check() && MoveList<LEGAL_ALL>{node.Pos()}.size() == 0;
          const bool terminal_within_goal = terminal && (!require_short_hint || max_len >= MateLen{3});
          const bool response_hints_within_goal =
              !terminal && (!require_short_hint || max_len >= MateLen{4}) &&
              has_response_hints(node, require_short_hint ? std::optional{max_len - 4} : std::nullopt);
          if (terminal_within_goal || response_hints_within_goal) {
            continuation_hint = true;
            break;
          }
        }
        if (!continuation_hint) {
          all_response_hints = false;
          break;
        }
      }
      if (all_response_hints) {
        alternatives.push_back(item.move);
      }
    }
    if (alternatives.size() >= 2) {
      break;
    }
  }
  return alternatives;
}

/// solverの規則上界RはH capの下界ではない。明示Hモードは全合法readerでcapを判定する。
inline bool CanReadPvActualCertificate(const tt::SearchResult& result,
                                       MateLen max_len,
                                       std::optional<MateLen> actual_cap_override) {
  return result.Pn() == 0 && (actual_cap_override || result.SearchedLen() <= max_len);
}
}  // namespace komori::search

#endif  // KOMORI_SEARCH_PV_CERTIFICATE_PROOF_CERTIFICATE_READER_HPP_
