#ifndef KOMORI_SEARCH_PV_RESOLVE_GUIDED_OR_SCHEDULE_HPP_
#define KOMORI_SEARCH_PV_RESOLVE_GUIDED_OR_SCHEDULE_HPP_

#include <algorithm>
#include <optional>
#include <utility>
#include <vector>

#include "komori/search/pv/budget/work_budget.hpp"
#include "komori/search/pv/types/certificate.hpp"
#include "komori/search/pv/types/repair_state.hpp"
#include "komori/search/pv/types/request_and_value.hpp"
#include "komori/shogi/move_picker.hpp"
#include "komori/shogi/moves.hpp"

namespace komori::search {

using PvOrGuideBridge = std::pair<PvWitnessContext, Move>;

struct PvGuidedOrCandidate {
  const PvWitnessNode* owner;
  std::size_t offset;
  Move move;
  MateLen hinted_len;
  bool hinted_improvement{true};
  std::optional<PvOrGuideBridge> bridge;
};

struct PvOrGuideStatus {
  const char* reason{"unknown_suffix"};
  bool valid_context{};
  /// 予算切れで読みを打ち切った。
  bool stopped{};
  /// 合法性、文脈、履歴のどれかで guide の対象外になった。
  bool rejected{};
  std::optional<MateLen> direct;
  std::size_t replies{}, checking_continuations{};
  std::optional<PvOrGuideBridge> bridge;
};

/// TT上界は取得順のヒント。全合法応手の短い継続を比較し、欠けるOR guideへの橋を残す。
/// 上界の合成と橋は証明ではなく、採用は全応手を読むfresh H/R readerだけが行う。
template <typename Lookup, typename Consume>
std::optional<MateLen> PeekPvOrGuide(Node& n,
                                     Move attack,
                                     const Lookup& lookup,
                                     const Consume& consume,
                                     PvOrGuideStatus* diagnostic = nullptr,
                                     MateLen short_than = MateLen::MaxLen()) {
  PvOrGuideStatus local;
  auto& status = diagnostic ? *diagnostic : local;
  status = {};
  if (!consume()) {
    status.reason = "stop";
    status.stopped = true;
    return std::nullopt;
  }
  if (n.GetNodeType() != NodeType::kOrNode || !n.Pos().template pseudo_legal_s<true>(attack) ||
      !n.Pos().legal(attack) || !n.Pos().gives_check(attack)) {
    status.reason = "illegal_or_context";
    status.rejected = true;
    return std::nullopt;
  }
  if (n.GetDepth() >= kMaxDepthFromRoot) {
    status.reason = "depth";
    return std::nullopt;
  }
  if (!n.HasReceiptSupportedHistory()) {
    status.reason = "history_domain";
    status.rejected = true;
    return std::nullopt;
  }
  const auto attack_scope = n.DoMoveScoped(attack);
  if (n.RepetitionStartOrInferior()) {
    status.reason = "history";
    status.rejected = true;
    return std::nullopt;
  }
  status.valid_context = true;
  status.direct = lookup(n);
  std::optional<MateLen> best;
  if (status.direct) {
    best = *status.direct + 1;
  }
  const MoveList<LEGAL_ALL> replies{n.Pos()};
  status.replies = replies.size();
  if (replies.size() == 0) {
    status.reason = "terminal_hint";
    return MateLen{1};  // 資格/順序だけ。実際の採用はfresh H/R readerで認証する。
  }
  if (n.GetDepth() >= kMaxDepthFromRoot) {
    status.valid_context = false;
    status.reason = "depth";
    return std::nullopt;
  }
  bool complete = true;
  MateLen worst{0};
  std::size_t missing_guides = 0;
  std::optional<PvOrGuideBridge> missing_bridge, worst_bridge;
  for (const auto reply : replies) {
    if (!consume()) {
      status.reason = "stop";
      status.stopped = true;
      status.bridge.reset();
      return std::nullopt;
    }
    const auto reply_scope = n.DoMoveScoped(reply);
    if (n.RepetitionStartOrInferior()) {
      status.reason = "history";
      status.rejected = true;
      status.bridge.reset();
      return std::nullopt;
    }
    const auto direct_reply = lookup(n);
    std::optional<MateLen> reply_best;
    std::optional<PvOrGuideBridge> reply_bridge;
    if (direct_reply) {
      reply_best = *direct_reply + 2;
    }
    const auto consider = [&](const Node& child, std::uint32_t steps, const PvOrGuideBridge& bridge) {
      if (const auto bound = lookup(child); bound && (!reply_best || *bound + steps < *reply_best)) {
        reply_best = *bound + steps;
        reply_bridge = bridge;
      }
    };
    const MovePicker attacks{n};
    status.checking_continuations += attacks.size();
    for (const auto item : attacks) {
      // 次のAND上界(+3)もその次のOR上界(+4)も非負。既存OR上界(+2)が3以下なら改善しない。
      if (reply_best && *reply_best <= MateLen{3}) {
        break;
      }
      if (!consume()) {
        status.reason = "stop";
        status.stopped = true;
        status.bridge.reset();
        return std::nullopt;
      }
      if (n.GetDepth() >= kMaxDepthFromRoot) {
        break;
      }
      const PvWitnessContext context{n.BoardKey(), n.GetPathKey(), n.OrHand(),
                                     n.AndHand(),  n.GetDepth(),   n.GetNodeType()};
      const PvOrGuideBridge bridge{context, item.move};
      const auto next_scope = n.DoMoveScoped(item.move);
      if (n.RepetitionStartOrInferior()) {
        continue;
      }
      consider(n, 3, bridge);
      const MoveList<LEGAL_ALL> second_replies{n.Pos()};
      if (second_replies.size() == 1 && n.GetDepth() < kMaxDepthFromRoot) {
        if (!consume()) {
          status.reason = "stop";
          status.stopped = true;
          status.bridge.reset();
          return std::nullopt;
        }
        const auto second_reply_scope = n.DoMoveScoped(*second_replies.begin());
        if (!n.RepetitionStartOrInferior()) {
          consider(n, 4, bridge);
        }
      }
    }
    if (!reply_best) {
      complete = false;
    } else if (*reply_best > worst) {
      worst = *reply_best;
      worst_bridge = reply_bridge;
    }
    if (!direct_reply) {
      ++missing_guides;
      missing_bridge = reply_bridge;
    }
  }
  const bool improves_direct = complete && (!best || worst < *best);
  if (improves_direct) {
    best = worst;
  }
  if (best && *best < short_than) {
    // 短縮候補だけ欠損bridgeを強化する。複数欠損はfresh readerが従来経路へ戻す。
    status.bridge = missing_guides == 1 ? missing_bridge : worst_bridge;
  } else if (replies.size() == 1) {
    // 非改善候補は従来のmin更新時だけbridgeを使い、余分な証明で後続H枠を消費しない。
    if (improves_direct) {
      status.bridge = worst_bridge;
    }
  } else {
    best = status.direct ? std::optional{*status.direct + 1} : std::nullopt;
  }
  status.reason = best ? "known_suffix" : "unknown_suffix";
  return best;
}

/// その場で得た合法な橋を、同contextでのfresh readerの指し手guideにだけ使う。
inline std::optional<Move> LookupPvOrBridgeGuide(const Node& n, const std::optional<PvOrGuideBridge>& bridge) {
  const PvWitnessContext context{n.BoardKey(), n.GetPathKey(), n.OrHand(), n.AndHand(), n.GetDepth(), n.GetNodeType()};
  if (!bridge || bridge->first != context || n.GetNodeType() != NodeType::kOrNode || bridge->second == MOVE_NONE ||
      !n.Pos().template pseudo_legal_s<true>(bridge->second) || !n.Pos().legal(bridge->second) ||
      !n.Pos().gives_check(bridge->second)) {
    return std::nullopt;
  }
  return bridge->second;
}

/// 未解決や長い上界を短縮不可へ変えない。cheap入口の不足だけをShortenMateへ残す。
inline bool CanAcquirePvOrGuide(const PvOrGuideStatus& status) {
  return status.valid_context && !status.stopped && !status.rejected;
}

/// 既知MOVE_NONEは実1手詰具体化を指すreader契約。unknownに変えず、そのまま渡す。
/// 短い候補をguideに使い、未知ORだけ有限TT照会で接続する。全ANDのfresh認証はreaderが行う。
template <typename Lookup, typename Consume>
std::optional<Move> LookupPvOrAcquisitionGuide(Node& n,
                                               std::optional<Move> known,
                                               const Lookup& lookup,
                                               const Consume& consume,
                                               const std::vector<PvGuidedOrCandidate>* hints = nullptr) {
  if (known && *known == MOVE_NONE) {
    return known;  // 実1手詰具体化のreader契約をunknown/別hintへ変えない。
  }
  if (n.GetNodeType() != NodeType::kOrNode || !n.HasReceiptSupportedHistory() || n.RepetitionStartOrInferior() ||
      n.GetDepth() >= kMaxDepthFromRoot) {
    return known;
  }
  // history/depthはhint照合だけから外す。証明やreceiptを移植せず、現履歴の全実辺を再認証する。
  const auto same_position = [&](const PvWitnessContext& context) {
    return context.board_key == n.BoardKey() && context.or_hand == n.OrHand() && context.and_hand == n.AndHand() &&
           context.type == n.GetNodeType();
  };
  const auto usable = [&](Move move) {
    return move != MOVE_NONE && n.Pos().template pseudo_legal_s<true>(move) && n.Pos().legal(move) &&
           n.Pos().gives_check(move) && !n.RepetitionStartOrInferiorAfter(move);
  };
  if (hints) {
    for (const auto& hint : *hints) {
      if (!hint.hinted_improvement) {
        break;
      }
      if (!consume()) {
        return std::nullopt;
      }
      if (hint.owner && same_position(hint.owner->Context()) && usable(hint.move)) {
        return hint.move;
      }
      if (!consume()) {
        return std::nullopt;
      }
      if (hint.bridge && same_position(hint.bridge->first) && usable(hint.bridge->second)) {
        return hint.bridge->second;
      }
    }
  }
  if (known) {
    return known;
  }
  std::optional<Move> selected;
  MateLen selected_len = MateLen::MaxLen();
  const MovePicker attacks{n};
  for (const auto item : attacks) {
    PvOrGuideStatus status;
    const auto hint = PeekPvOrGuide(n, item.move, lookup, consume, &status);
    if (status.stopped) {
      return std::nullopt;
    }
    if (hint && CanAcquirePvOrGuide(status) &&
        (!selected || *hint < selected_len || (*hint == selected_len && PreferMoveTieBreak(item.move, *selected)))) {
      selected = item.move;
      selected_len = *hint;
    }
  }
  return selected;
}

inline bool PreferPvGuidedOrCandidate(const PvGuidedOrCandidate& left, const PvGuidedOrCandidate& right) {
  if (left.hinted_improvement != right.hinted_improvement) {
    return left.hinted_improvement;
  }
  if (left.hinted_len != right.hinted_len) {
    return left.hinted_len < right.hinted_len;
  }
  if (left.offset != right.offset) {
    return left.offset < right.offset;
  }
  return PreferMoveTieBreak(left.move, right.move);
}

/// queueは有限のworst-first heap。安い新ヒントを残し、容量落ちは短縮不可にはしない。
inline bool PushBoundedPvGuidedOrCandidate(std::vector<PvGuidedOrCandidate>& candidates,
                                           PvGuidedOrCandidate candidate,
                                           std::size_t limit) {
  if (limit == 0) {
    return false;
  }
  if (candidates.size() < limit) {
    candidates.push_back(std::move(candidate));
  } else {
    if (!PreferPvGuidedOrCandidate(candidate, candidates.front())) {
      return false;
    }
    std::pop_heap(candidates.begin(), candidates.end(), PreferPvGuidedOrCandidate);
    candidates.back() = std::move(candidate);
  }
  std::push_heap(candidates.begin(), candidates.end(), PreferPvGuidedOrCandidate);
  return true;
}

/// 現PVから列挙した短い既存suffixヒントを先に試す。各候補は一度だけ、stop後は取得しない。
template <typename ShouldStop, typename Attempt>
bool RunPvGuidedOrCandidates(std::vector<PvGuidedOrCandidate>& candidates,
                             const ShouldStop& should_stop,
                             const Attempt& attempt) {
  if (should_stop()) {
    return false;
  }
  std::sort(candidates.begin(), candidates.end(), PreferPvGuidedOrCandidate);
  for (std::size_t i = 0; i < candidates.size(); ++i) {
    if (should_stop()) {
      return false;
    }
    if (attempt(candidates[i], candidates.size() - i)) {
      return true;
    }
  }
  return false;
}
}  // namespace komori::search
#endif  // KOMORI_SEARCH_PV_RESOLVE_GUIDED_OR_SCHEDULE_HPP_
