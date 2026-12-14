/**
 * @brief 手順構築が失敗したときの最終fallback。TTの証明済み結果だけをたどって詰み手順を返す。
 */
#ifndef KOMORI_SEARCH_PV_FAIL_SAFE_PV_HPP_
#define KOMORI_SEARCH_PV_FAIL_SAFE_PV_HPP_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <unordered_set>
#include <vector>

#include "komori/common/defer.hpp"
#include "komori/search/pv/budget/work_budget.hpp"
#include "komori/search/pv/rule/validation.hpp"
#include "komori/shogi/mate_len.hpp"
#include "komori/shogi/moves.hpp"
#include "komori/shogi/node.hpp"

namespace komori::search {

/// `n`（OR局面）の1手詰めを1つ返す。無ければ `MOVE_NONE`。
inline Move FindMateInOne(Node& n) {
  for (const Move move : MoveList<LEGAL_ALL>{n.Pos()}) {
    if (!n.Pos().gives_check(move)) {
      continue;
    }
    const auto scope = n.DoMoveScoped<kSkipRepetitionJudge>(move);
    if (n.Pos().is_mated()) {
      return move;
    }
  }
  return MOVE_NONE;
}

/// `FindMateInOne` と同じく1手詰めの有無を判定する。指し手を進める判定は探索の node 数に数えるので、先に指し手を
/// 進めない近接王手の判定（`Mate::mate_1ply_for_pv`）を試す。見つける手は `FindMateInOne` と異なることがある。
inline Move FindMateInOneNearFirst(Node& n) {
  if (!n.Pos().in_check()) {
    if (const Move move = Mate::mate_1ply_for_pv(n.Pos()); move != MOVE_NONE) {
      return move;
    }
  }
  return FindMateInOne(n);
}

/// ConstructPv が失敗した後に作り直すときの `kPvStageLimit` の代わり。最後の手段なので、
/// GCで消えた深い証明を作り直せるよう大きく取る。毎回作る構築前の手順には使わない。
inline constexpr std::uint64_t kFailSafeLastResortRepairNodes = 64000000;
/// この node 数以下で終わった有限探索は、修復回数(kPvProofReadDepthLimit)に数えない。
inline constexpr std::uint64_t kFailSafeCheapRepairNodes = 5;
/// 選び直しの有限探索に使ってよい合計node上限。全体の `repair_nodes` の内数でもある。
/// `repair_nodes` が大きい最後の手段では、その3/4まで使ってよい。
inline constexpr std::uint64_t kFailSafeBacktrackNodes = 750000;
/// 選んだ受けのTTの手数が、続きの実際の手数をこの値以上上回るAND局面だけを差し替えの対象にする。
inline constexpr std::uint32_t kFailSafeAuditMinDrop = 8;

namespace detail {
/// `kSkipRepetitionJudge` で指した末尾 `count` 手を千日手判定ありで指し直した状態で `f()` を呼ぶ。
/// fallback の手順は、TTの展開で手順中の局面へ戻る子を証明済みのまま見るため千日手判定なしで指す。有限探索に
/// だけ履歴を渡さないと、手順へ戻る循環を詰みの候補として読み続ける。
template <typename F>
inline auto WithPathHistory(Node& n, std::size_t count, const F& f) {
  const auto& from_start = n.MovesFromStart();
  const std::vector<Move> moves(from_start.end() - static_cast<std::ptrdiff_t>(count), from_start.end());
  for (std::size_t i = 0; i < count; ++i) {
    n.UndoMove<kSkipRepetitionJudge>();
  }
  for (const Move move : moves) {
    n.DoMove(move);
  }
  const auto restore = Defer([&n, &moves] {
    for (std::size_t i = 0; i < moves.size(); ++i) {
      n.UndoMove();
    }
    for (const Move move : moves) {
      n.DoMove<kSkipRepetitionJudge>(move);
    }
  });
  return f();
}

template <typename View, typename IsVisited, typename Len>
inline Move SelectFromView(const View& view,
                           Node& n,
                           const IsVisited& is_visited,
                           Len& remaining,
                           std::vector<Move>& candidates,
                           bool detect_return,
                           bool& returns_to_path) {
  if (detect_return && n.GetNodeType() == NodeType::kAndNode) {
    for (std::uint32_t i = 0; i < view.Size(); ++i) {
      if (is_visited(view.GetMove(i))) {
        returns_to_path = true;
        return MOVE_NONE;
      }
    }
  }
  for (std::uint32_t i = 0; i < view.Size(); ++i) {
    const auto result = view.GetResult(i);
    const Move child = view.GetMove(i);
    if (result.Pn() != 0) {
      if (n.GetNodeType() == NodeType::kAndNode) {
        return MOVE_NONE;  // 証明されていない受けがある。
      }
      if (!is_visited(child)) {
        candidates.push_back(child);
      }
      continue;
    }
    if (is_visited(child)) {
      continue;
    }
    // ORは短い順、ANDは長い順に並ぶ。先頭の未訪問の手だけを候補にする。
    // 詰み手数が減らない手を選ぶと、同一局面の循環で終わらなくなる。
    if (result.GetProvenData().len.Len() >= remaining) {
      if (n.GetNodeType() == NodeType::kAndNode) {
        return MOVE_NONE;
      }
      // TTの手数は経路によらない上界で、局面の手数が手順中の局面へ戻る子だけで決まることがある。
      // 詰ませる子が長く見えても捨てず、有限探索で証明し直す候補にする。
      candidates.push_back(child);
      continue;
    }
    remaining = result.GetProvenData().len.Len();
    return child;
  }
  return MOVE_NONE;
}

/**
 * @brief TTの証明済みの子から、fallback PVの次の手を選ぶ。
 *
 * 手順中の局面へ戻る手は選ばない。選んだ手の詰み手数で `remaining` を更新する。
 * ORでは自局面の証明の pv_move を先に試す。pv_move の先のANDの証明がTTに無ければ、受けの後のORの証明から
 * 手数を組み立てる（`expand.ProvenLenAfter`）。
 * 組み立てられなければ、`prove_missing(n, pv_move)` で欠けた孫を補ってから組み立て直す。
 * ORで証明されていない未訪問の手と、TTの手数が `remaining` 以上の未訪問の手は `candidates` に積む。
 * `detect_return` のとき、ANDに手順中の局面へ戻る受けが1つでもあれば、何も選ばず `returns_to_path` を立てる。
 *
 * @return 選んだ手。無ければ `MOVE_NONE`
 */
template <typename Expand, typename IsVisited, typename Len, typename ProveMissing>
inline Move SelectProvenMove(const Expand& expand,
                             Node& n,
                             const IsVisited& is_visited,
                             Len& remaining,
                             std::vector<Move>& candidates,
                             bool detect_return,
                             bool& returns_to_path,
                             const ProveMissing& prove_missing) {
  if (n.GetNodeType() == NodeType::kOrNode) {
    if (const Move pv_move = expand.OwnPvMove(n); pv_move != MOVE_NONE && !is_visited(pv_move)) {
      auto len = expand.ProvenLenAfter(n, pv_move);
      if (!len && prove_missing(n, pv_move)) {
        len = expand.ProvenLenAfter(n, pv_move);
      }
      if (len && len->Len() < remaining) {
        remaining = len->Len();
        return pv_move;
      }
    }
  }
  Move selected = MOVE_NONE;
  expand(n, [&](const auto& view) {
    selected = SelectFromView(view, n, is_visited, remaining, candidates, detect_return, returns_to_path);
  });
  return selected;
}

/// TTで証明済みの子のうち、手順中の局面へ戻るものがあるか。
template <typename Expand, typename IsVisited>
inline bool HasProvenReturn(const Expand& expand, Node& n, const IsVisited& is_visited) {
  bool found = false;
  expand(n, [&](const auto& view) {
    for (std::uint32_t i = 0; i < view.Size() && !found; ++i) {
      found = view.GetResult(i).Pn() == 0 && is_visited(view.GetMove(i));
    }
  });
  return found;
}

/// 手順中のANDで選んだ受けと、そのTTの手数。
struct AndChoice {
  std::uint32_t index;   ///< 受けの手順中の位置
  std::uint32_t tt_len;  ///< 受けを指した後の局面のTTの手数
};

using PathStateSet = std::unordered_set<PvValidationState, PvValidationStateHash>;

/// fallback の手順。循環の中のORの手を外して選び直し、選び直せなければ外した手を指し直せるよう、
/// 各手を選んだ時点の値も持つ。
class FailSafePath {
 public:
  struct Step {
    Move move;
    std::uint32_t bound;                  ///< この手を選んだ時点の `node_bound`
    PvValidationState state;              ///< この手を指す前の局面
    std::optional<AndChoice> and_choice;  ///< ANDの受けのときだけ持つ
  };

  FailSafePath(Node& n, MovesFromRoot& suffix, std::size_t& applied, std::vector<AndChoice>& and_choices)
      : n_{n}, suffix_{suffix}, applied_{applied}, and_choices_{and_choices} {}

  void Push(const Step& step) {
    if (step.and_choice) {
      and_choices_.push_back(*step.and_choice);
    }
    steps_.push_back(step);
    n_.DoMove<kSkipRepetitionJudge>(step.move);
    ++applied_;
    suffix_.Push(step.move);
  }

  /// 最後の手を外し、その手を選んだ時点の `node_bound` を返す。
  std::uint32_t Pop() {
    const Step step = steps_.back();
    steps_.pop_back();
    if (step.and_choice) {
      and_choices_.pop_back();
    }
    suffix_.Pop();
    n_.UndoMove<kSkipRepetitionJudge>();
    --applied_;
    popped_.push_back(step);
    return step.bound;
  }

  /// 選び直しを始める。`n` の手が戻る手順中の局面のうち、最も手前のものを循環の入口とする。
  /// ORの手がAND局面へ戻るときは、そのANDへ指したORの手も循環に含める。選び直せるかを返す。
  bool BeginBacktrack() {
    popped_.clear();
    lowest_ = steps_.size() - 1;
    for (const Move reply : MoveList<LEGAL_ALL>{n_.Pos()}) {
      const PvValidationState after{n_.BoardKeyAfter(reply), n_.OrHandAfter(reply)};
      const auto it = std::find_if(steps_.begin(), steps_.begin() + static_cast<std::ptrdiff_t>(lowest_),
                                   [&after](const Step& step) { return step.state == after; });
      lowest_ = static_cast<std::size_t>(it - steps_.begin());
    }
    if (n_.GetNodeType() == NodeType::kOrNode && lowest_ > 0) {
      --lowest_;
    }
    return CanRetreat();
  }

  /// 循環の入口より後ろに、まだ外していないORの手があるか。今はAND局面か、選び直せなかったOR局面にいる。
  bool CanRetreat() const { return steps_.size() >= lowest_ + 2; }

  void RestorePopped() {
    for (; !popped_.empty(); popped_.pop_back()) {
      Push(popped_.back());
    }
  }

 private:
  Node& n_;
  MovesFromRoot& suffix_;
  std::size_t& applied_;
  std::vector<AndChoice>& and_choices_;
  std::vector<Step> steps_;   // `suffix_` と同じ順の各手
  std::vector<Step> popped_;  // 選び直しで外した手。末尾ほど手前の手
  std::size_t lowest_{};      // 選び直してよい最も手前のORの手の位置
};

/// fallback の有限探索の予算。選び直し中の探索は、選び直しの専用予算からも差し引く。
class FailSafeBudget {
 public:
  explicit FailSafeBudget(std::uint64_t repair_nodes)
      : repair_nodes_{repair_nodes},
        repair_nodes_left_{repair_nodes},
        backtrack_nodes_left_{std::max(std::min(repair_nodes, kFailSafeBacktrackNodes), repair_nodes / 4 * 3)} {}

  /// 有限探索を1回行う。
  template <typename Search>
  auto SearchWithin(const Search& search_within_nodes, Node& node, bool backtracking) {
    --repairs_left_;
    const std::uint64_t budget =
        backtracking ? std::min(repair_nodes_left_, backtrack_nodes_left_) : repair_nodes_left_;
    std::uint64_t spent = 0;
    const auto proof = budget == 0 ? std::nullopt : search_within_nodes(node, budget, &spent);
    repair_nodes_left_ -= std::min(repair_nodes_left_, spent);
    if (backtracking) {
      backtrack_nodes_left_ -= std::min(backtrack_nodes_left_, spent);
    }
    if (spent <= kFailSafeCheapRepairNodes && repairs_left_ < static_cast<std::uint32_t>(kPvProofReadDepthLimit)) {
      ++repairs_left_;  // 軽い補修は回数に数えない。
    }
    return proof;
  }

  bool Exhausted(bool backtracking) const {
    return repair_nodes_left_ == 0 || repairs_left_ == 0 || (backtracking && backtrack_nodes_left_ == 0);
  }

  /// ORの pv_move の先の欠けた孫を、孫ごとの上限つきで1つ有限探索する。
  template <typename Search>
  auto SearchGrandchild(const Search& search_within_nodes, Node& node) {
    // 欠けた孫1つあたりの有限探索のnode上限。
    const std::uint64_t budget = std::min(grandchild_nodes_left_, kPvProbeLimit);
    std::uint64_t spent = 0;
    const auto proof = budget == 0 ? std::nullopt : search_within_nodes(node, budget, &spent);
    grandchild_nodes_left_ -= std::min(grandchild_nodes_left_, spent);
    return proof;
  }

  bool GrandchildExhausted() const { return grandchild_nodes_left_ == 0; }

  std::uint64_t Spent() const {
    return repair_nodes_ - repair_nodes_left_ + grandchild_nodes_ - grandchild_nodes_left_;
  }

 private:
  std::uint64_t repair_nodes_;
  std::uint64_t repair_nodes_left_;
  // ORの pv_move の先で、受けの後のORの証明が欠けた孫を補う有限探索の、手順全体での合計node上限。
  // `repair_nodes` とは別枠で、`repair_nodes` を超えては使わない。
  std::uint64_t grandchild_nodes_{std::min(repair_nodes_, kPvStageLimit)};
  std::uint64_t grandchild_nodes_left_{grandchild_nodes_};
  std::uint32_t repairs_left_{static_cast<std::uint32_t>(kPvProofReadDepthLimit)};
  std::uint64_t backtrack_nodes_left_;
};

/// ORの pv_move の先で、受けの後のORの証明も1手詰めも無い孫だけを有限探索で証明し、TTに書く。
/// TT では、ANDの証明が受けの一部の後のORの証明ごと欠けることがある。
template <typename Expand, typename Search>
class GrandchildProver {
 public:
  /// `path_start` は、有限探索へ履歴として渡す手順が `MovesFromStart` で始まる位置。
  GrandchildProver(const Expand& expand,
                   const Search& search_within_nodes,
                   FailSafeBudget& budget,
                   std::size_t path_start)
      : expand_{expand}, search_within_nodes_{search_within_nodes}, budget_{budget}, path_start_{path_start} {}

  /// 欠けた孫を全て証明できたかを返す。
  bool operator()(Node& n, Move pv_move) const {
    const auto missing = expand_.UnprovenRepliesAfter(n, pv_move);
    if (!missing || missing->empty() || missing->size() > kPvSmallRetryLimit) {
      return false;
    }
    const auto and_scope = n.DoMoveScoped<kSkipRepetitionJudge>(pv_move);
    for (const Move reply : *missing) {
      if (budget_.GrandchildExhausted()) {
        return false;
      }
      const auto or_scope = n.DoMoveScoped<kSkipRepetitionJudge>(reply);
      const auto proof = WithPathHistory(n, n.MovesFromStart().size() - path_start_,
                                         [&] { return budget_.SearchGrandchild(search_within_nodes_, n); });
      if (!proof || proof->Pn() != 0) {
        return false;
      }
      expand_.StoreProof(n, *proof);
    }
    return true;
  }

 private:
  const Expand& expand_;
  const Search& search_within_nodes_;
  FailSafeBudget& budget_;
  std::size_t path_start_;
};

/// ANDの受けやORの証明が手順中の局面へ戻るとき、ORの手を外して選び直す。その状態。
template <typename Len>
struct FailSafeBacktrack {
  PvValidationState origin_state{};  ///< 戻る手を見つけた局面
  Len origin_bound{};                ///< 外す前の `remaining`
  bool origin_repaired{false};       ///< 元へ戻したとき `repaired_here` に戻す値
  bool active{false};
};

template <typename Expand, typename Search>
inline std::optional<MovesFromRoot> ConstructFailSafePvImpl(const Expand& expand,
                                                            const Search& search_within_nodes,
                                                            Node& n,
                                                            MateLen len,
                                                            std::uint64_t repair_nodes,
                                                            std::uint64_t audit_nodes,
                                                            const PathStateSet* seed_visited,
                                                            std::size_t prefix_moves,
                                                            std::uint64_t* spent_nodes);

/// 差し替えを試す受け。
struct DefenseCandidate {
  Move move;
  std::uint32_t len;
};

/// `n` の証明済みの受けのうち、`current` と手順中の局面 `prefix` へ戻る手を除いたもの。
template <typename Expand>
inline std::vector<DefenseCandidate> CollectDefenseCandidates(const Expand& expand,
                                                              Node& n,
                                                              Move current,
                                                              const PathStateSet& prefix) {
  std::vector<DefenseCandidate> candidates;
  expand(n, [&](const auto& view) {
    for (std::uint32_t i = 0; i < view.Size(); ++i) {
      const Move move = view.GetMove(i);
      const auto result = view.GetResult(i);
      if (move == current || result.Pn() != 0 ||
          prefix.count(PvValidationState{n.BoardKeyAfter(move), n.OrHandAfter(move)}) != 0) {
        continue;
      }
      candidates.push_back({move, static_cast<std::uint32_t>(result.GetProvenData().len.Len())});
    }
  });
  return candidates;
}

/**
 * @brief 完成した手順の、TTの手数と続きの実際の手数が大きく食い違うANDで、別の受けを試して長い続きへ差し替える。
 *
 * TTの手数は緩い上界で、TT上は長い受けでも実際は数手で詰むことがある。食い違いの大きいANDを後ろから順に、
 * 選んだ受けより短いTTの手数の受けをTTの手数の長い順に試し、続きの手数が元より長ければ差し替える。
 * 続きの手数は、その受けの先でfallback PVを作り直して数える。手順中の局面へ戻る受けは試さない。
 * 差し替えた位置より後ろのAND局面は対象から外す。
 *
 * @param path 手順。`n` は開始局面で、`applied` は `path` の全手を指した状態を表す。差し替えた手順に更新する
 * @param choices 手順中のANDの受けの一覧
 * @param audit_nodes 有限探索の合計node上限
 */
template <typename Expand, typename Search>
inline void ImproveAndDefenses(const Expand& expand,
                               const Search& search_within_nodes,
                               Node& n,
                               std::vector<Move>& path,
                               std::size_t& applied,
                               std::vector<AndChoice> choices,
                               std::uint64_t audit_nodes) {
  const auto drop_of = [&path](const AndChoice& c) {
    const auto actual = static_cast<std::uint32_t>(path.size() - c.index - 1);
    return c.tt_len > actual ? c.tt_len - actual : 0U;
  };
  choices.erase(std::remove_if(choices.begin(), choices.end(),
                               [&](const AndChoice& c) { return drop_of(c) < kFailSafeAuditMinDrop; }),
                choices.end());
  if (choices.empty() || audit_nodes == 0) {
    return;
  }
  // 後ろのANDから手前へ向かう。後ろの差し替えは手前のANDの手順を変えず、手前の差し替えは後ろのANDを捨てるため。
  std::sort(choices.begin(), choices.end(), [](const AndChoice& a, const AndChoice& b) { return a.index > b.index; });

  // 手順の各局面。`states[k]` は k 手指した後。
  std::vector<PvValidationState> states(path.size() + 1);
  for (std::size_t k = path.size();; --k) {
    states[k] = PvValidationState{n.BoardKey(), n.OrHand()};
    if (k == 0) {
      break;
    }
    n.UndoMove<kSkipRepetitionJudge>();
    --applied;
  }
  const auto goto_ply = [&](std::size_t target) {
    while (applied > target) {
      n.UndoMove<kSkipRepetitionJudge>();
      --applied;
    }
    while (applied < target) {
      n.DoMove<kSkipRepetitionJudge>(path[applied]);
      ++applied;
    }
  };

  std::uint64_t nodes_left = audit_nodes;
  std::size_t stale_from = path.size();  // これ以降のAND局面は差し替え済みの手順に含まれない。
  for (const auto& choice : choices) {
    const auto index = choice.index;
    if (nodes_left == 0) {
      break;
    }
    if (index >= stale_from) {
      continue;
    }
    goto_ply(index);
    const std::size_t current_cont = path.size() - index - 1;

    PathStateSet prefix;
    for (std::size_t k = 0; k <= index; ++k) {
      prefix.insert(states[k]);
    }
    auto candidates = CollectDefenseCandidates(expand, n, path[index], prefix);
    std::stable_sort(candidates.begin(), candidates.end(),
                     [](const DefenseCandidate& a, const DefenseCandidate& b) { return a.len > b.len; });

    std::size_t best_cont = current_cont;
    Move best_move = MOVE_NONE;
    std::vector<Move> best_path;
    std::uint32_t tried = 0;
    for (const auto& candidate : candidates) {
      if (tried >= kPvRetryLimit || nodes_left == 0 || candidate.len <= best_cont) {
        break;
      }
      ++tried;
      n.DoMove<kSkipRepetitionJudge>(candidate.move);
      ++applied;
      auto seed = prefix;
      seed.insert(PvValidationState{n.BoardKey(), n.OrHand()});
      std::uint64_t used = 0;
      const auto cont = ConstructFailSafePvImpl(expand, search_within_nodes, n, MateLen{candidate.len},
                                                // 差し替えを試す受け1つあたりの有限探索のnode上限。
                                                std::min(kPvProbeLimit, nodes_left),
                                                /*audit_nodes=*/0, &seed, index + 1, &used);
      n.UndoMove<kSkipRepetitionJudge>();
      --applied;
      nodes_left -= std::min(nodes_left, used);
      if (cont && cont->size() > best_cont) {
        best_cont = cont->size();
        best_move = candidate.move;
        best_path.assign(cont->begin(), cont->end());
      }
    }
    if (best_move != MOVE_NONE) {
      path.resize(index);
      path.push_back(best_move);
      path.insert(path.end(), best_path.begin(), best_path.end());
      stale_from = index;
    }
  }
  goto_ply(0);
}

/// 完成した手順 `suffix` のAND局面の受けを差し替えて試す。差し替えた手順が検証に通らなければ元へ戻す。
template <typename Expand, typename Search>
inline void AuditAndDefenses(const Expand& expand,
                             const Search& search_within_nodes,
                             Node& n,
                             MovesFromRoot& suffix,
                             std::size_t& applied,
                             std::vector<AndChoice> choices,
                             std::uint64_t audit_nodes) {
  const std::vector<Move> original(suffix.begin(), suffix.end());
  std::vector<Move> path = original;
  ImproveAndDefenses(expand, search_within_nodes, n, path, applied, std::move(choices), audit_nodes);
  if (path == original) {
    return;
  }
  const auto assign = [&suffix](const std::vector<Move>& moves) {
    while (!suffix.empty()) {
      suffix.Pop();
    }
    for (const Move move : moves) {
      suffix.Push(move);
    }
  };
  assign(path);
  if (!ValidatePvSuffix(n, suffix, nullptr) || !IsStrictPvTerminal(n, suffix)) {
    assign(original);
  }
}

template <typename Expand, typename Search>
inline std::optional<MovesFromRoot> ConstructFailSafePvImpl(const Expand& expand,
                                                            const Search& search_within_nodes,
                                                            Node& n,
                                                            MateLen len,
                                                            std::uint64_t repair_nodes,
                                                            std::uint64_t audit_nodes,
                                                            const PathStateSet* seed_visited,
                                                            std::size_t prefix_moves,
                                                            std::uint64_t* spent_nodes) {
  MovesFromRoot suffix;
  std::size_t applied = 0;
  const auto rollback = Defer([&n, &applied] {
    for (; applied > 0; --applied) {
      n.UndoMove<kSkipRepetitionJudge>();
    }
  });

  // 手順に現れた局面。TTの証明は経路によらず保存されるため、千日手でつながる証明が循環して見えることがある。
  // 同じ局面へ戻る手を採ると、補った証明の手数で `remaining` が戻り、同じ循環を繰り返す。
  PathStateSet visited{{n.BoardKey(), n.OrHand()}};
  if (seed_visited) {
    visited.insert(seed_visited->begin(), seed_visited->end());
  }
  const auto is_visited = [&visited, &n](Move move) {
    return visited.count(PvValidationState{n.BoardKeyAfter(move), n.OrHandAfter(move)}) != 0;
  };

  auto remaining = len.Len();
  FailSafeBudget budget{repair_nodes};
  const auto report_spent_nodes = Defer([&] {
    if (spent_nodes) {
      *spent_nodes = budget.Spent();
    }
  });
  std::vector<AndChoice> and_choices;  // 手順中のANDの受け。ORの選び直しで外した手の分は取り除く。
  bool repaired_here = false;          // 現在の局面で補い済みか。補っても進めないなら子を補う。
  FailSafePath path{n, suffix, applied, and_choices};

  using Backtrack = FailSafeBacktrack<decltype(remaining)>;
  Backtrack backtrack;
  // 選び直せず元の手へ戻した局面。以降はここで選び直さず、ANDは戻る受けを飛ばして続ける。
  std::unordered_set<PvValidationState, PvValidationStateHash> accepted_returns;
  std::uint32_t backtracks_left = kPvRetryLimit;
  auto node_bound = remaining;  // 現在の局面の `remaining`（補う前の値）

  const auto search_within = [&, path_start = n.MovesFromStart().size() - prefix_moves](Node& node) {
    return WithPathHistory(node, node.MovesFromStart().size() - path_start,
                           [&] { return budget.SearchWithin(search_within_nodes, node, backtrack.active); });
  };
  const auto budget_exhausted = [&] { return budget.Exhausted(backtrack.active); };
  const GrandchildProver prove{expand, search_within_nodes, budget, n.MovesFromStart().size() - prefix_moves};
  const auto pop_move = [&] {
    remaining = path.Pop();
    node_bound = remaining;
    repaired_here = true;  // 局面全体の補修は、TTを見た後なので役に立たない。子ごとの補修から始める。
  };
  // 今のORで選び直せないとき、循環の中の1つ手前のORへ戻る。外した手の先の局面は `visited` に残るので、
  // 手前のORでは元の手を選ばない。循環の外まで戻るか予算が尽きたら、外した手をすべて指し直す。
  const auto retreat_or_restore = [&] {
    if (path.CanRetreat() && !budget_exhausted()) {
      pop_move();
      pop_move();
      return;
    }
    path.RestorePopped();
    remaining = backtrack.origin_bound;
    accepted_returns.insert(backtrack.origin_state);
    backtrack.active = false;
    repaired_here = backtrack.origin_repaired;
    node_bound = remaining;
  };
  // 循環の中の手前のORで選び直し始める。ORの局面では、直前のANDの手も外す。
  const auto begin_backtrack = [&](const PvValidationState& state, bool origin_repaired) {
    const bool at_or = n.GetNodeType() == NodeType::kOrNode;
    if (!path.BeginBacktrack() && at_or) {
      return false;
    }
    --backtracks_left;
    backtrack = Backtrack{state, remaining, origin_repaired, true};
    pop_move();
    if (at_or) {
      pop_move();
    }
    return true;
  };

  while (true) {
    if (MoveList<LEGAL_ALL>{n.Pos()}.size() == 0) {
      if (n.GetNodeType() != NodeType::kAndNode || !n.Pos().in_check()) {
        return std::nullopt;
      }
      if (audit_nodes > 0 && !and_choices.empty()) {
        AuditAndDefenses(expand, search_within_nodes, n, suffix, applied, std::move(and_choices), audit_nodes);
      }
      return suffix;
    }
    // 詰み探索と同じく、詰みの判定を深さの判定より先に行う。深さ kMaxDepthFromRoot - 1 の詰みは受け付ける。
    if (n.GetDepth() + 1 >= kMaxDepthFromRoot) {
      return std::nullopt;
    }

    std::vector<Move> candidates;  // ORで選べなかった未訪問の手。局面を補っても進めないときの補修候補。
    const PvValidationState state{n.BoardKey(), n.OrHand()};
    const bool can_backtrack =
        applied > 0 && backtracks_left > 0 && repair_nodes > 0 && accepted_returns.count(state) == 0;
    const bool detect_return = can_backtrack && n.GetNodeType() == NodeType::kAndNode;
    bool returns_to_path = false;
    Move move = SelectProvenMove(expand, n, is_visited, remaining, candidates, detect_return, returns_to_path, prove);
    if (returns_to_path) {
      // 連続王手の千日手は攻方の負けなので、循環の中のORの手のどれかを替えなければ詰みにつながらない。
      // 直前のORの手から外して選び直す。
      begin_backtrack(state, false);
      continue;
    }
    if (move == MOVE_NONE && n.GetNodeType() == NodeType::kOrNode) {
      // 1手詰めの局面は、詰ませる手の先を TT に保存しないことがある。
      move = FindMateInOne(n);
      if (move != MOVE_NONE) {
        remaining = 0;
      }
    }
    if (move == MOVE_NONE) {
      if (budget_exhausted()) {
        if (backtrack.active) {
          retreat_or_restore();
          continue;
        }
        return std::nullopt;
      }
      if (!repaired_here) {
        // TTの証明が途切れている。残りの予算内で、この局面を証明し直して続きを埋める。
        repaired_here = true;
        const auto proof = search_within(n);
        if (proof && proof->Pn() == 0) {
          // 補った証明は元の手数より長いことがある。以降はこの証明の手数が減る手だけを採る。
          remaining = proof->GetProvenData().len.Len();
          node_bound = remaining;
          continue;
        }
        // 有限探索は手順へ戻る循環を千日手と見るので、TTで証明済みの局面でも証明できないことがある。
        // そのときは循環の中のORの手が詰みにつながっていないので、手前のORで選び直す。
        if (backtrack.active) {
          retreat_or_restore();
        } else if (!can_backtrack || !begin_backtrack(state, true)) {
          return std::nullopt;
        }
        continue;
      }
      // 局面の証明が手順中の局面へ戻る手だけに頼っている。ORなら他の手を1つずつ証明し直す。
      for (const Move child : candidates) {
        if (budget_exhausted()) {
          break;
        }
        n.DoMove<kSkipRepetitionJudge>(child);
        const auto proof = search_within(n);
        n.UndoMove<kSkipRepetitionJudge>();
        if (proof && proof->Pn() == 0) {
          remaining = proof->GetProvenData().len.Len();
          move = child;
          break;
        }
      }
      if (move == MOVE_NONE) {
        // 連続王手の千日手は攻方の負けなので、他の手も詰まなければ循環の中の手前のORで選び直す。
        // 先に選び直すと、選び直した手の先で行き詰まったとき、ここで他の手を補う機会を失う。
        if (backtrack.active) {
          retreat_or_restore();
        } else if (!(can_backtrack && n.GetNodeType() == NodeType::kOrNode &&
                     detail::HasProvenReturn(expand, n, is_visited) && begin_backtrack(state, true))) {
          return std::nullopt;
        }
        continue;
      }
    }

    backtrack.active = false;
    std::optional<AndChoice> and_choice;
    if (n.GetNodeType() == NodeType::kAndNode) {
      and_choice = AndChoice{static_cast<std::uint32_t>(suffix.size()), static_cast<std::uint32_t>(remaining)};
    }
    path.Push({move, node_bound, state, and_choice});
    visited.insert(PvValidationState{n.BoardKey(), n.OrHand()});
    repaired_here = false;
    node_bound = remaining;
  }
}

}  // namespace detail

/**
 * @brief `n` からの詰み手順を、TTの証明済み結果をたどって作る。
 *
 * 通常の手順構築と違い、無駄合の除去や手数短縮は行わない。各局面で `LocalExpansion` の先頭の手
 * （ORは最短の詰み、ANDは最長の受け）を選び、詰み手数が必ず減る手だけを採る。手順中の局面へ戻る手は採らない。
 * TTの証明が途切れた局面は、合計 `repair_nodes` node 以内の有限探索（`search_within_nodes`）で
 * 証明し直して続きを埋める。有限探索には手順の履歴を渡し、手順中の局面へ戻る手を千日手として扱わせる。
 * ORの自局面の pv_move の先で受けの後のORの証明が欠けていれば、欠けた孫だけを `repair_nodes` とは別枠の予算
 * （`kPvStageLimit`）で有限探索して補い、pv_move の手数を組み立てる。
 * 証明し直しても手順中の局面へ戻る手しか残らないORでは、証明されていない手とTTの手数が減らない手を1つずつ
 * 有限探索する。
 * ANDに手順中の局面へ戻る受けがあるとき、ORの証明済みの手が手順中の局面へ戻る手だけで他の手も証明できない
 * とき、局面を証明し直せないときは、循環の中のORの手が詰みにつながっていないので、手前のORから循環の入口の
 * ORまで1つずつ戻って選び直す（回数と node に上限がある）。選び直せなければ元の手へ戻し、ANDは戻る受けを
 * 飛ばして続ける。
 * 手順が完成したら、TTの手数と続きの実際の手数が大きく食い違うANDで、別の受けの続きを作り直して比べ、
 * 長いほうへ差し替える（`detail::ImproveAndDefenses`。合計 `audit_nodes` node 以内。検証に失敗すれば元の手順を返す）。
 * 外部stopとnode上限は有限探索中も有効で、時計による停止は呼出し側のmonitor設定に従う。
 * 詰み局面まで到達した手順だけを返し、証明が見つからなければ `std::nullopt` を返す。
 * 呼出し側は返った手順を `ValidatePvSuffix` 等で検証すること。
 *
 * @param expand `(Node&, visitor)`。`n` を展開し、子の一覧（`Size()`、`GetMove(i)`、`GetResult(i)`）を `visitor` に渡す
 * @param search_within_nodes `(Node&, node_limit, std::uint64_t* spent) ->
 * std::optional<tt::SearchResult>`。有限探索を行う
 * @param n 手順の開始局面。呼出し前後で同じ状態になる
 * @param len `n` の証明済み手数
 * @param repair_nodes 有限探索の合計node上限。0なら補わず、TTの証明だけをたどる
 * @param audit_nodes 受けの差し替えを試す有限探索の合計node上限。0なら差し替えを試さない
 * @param spent_nodes 非nullなら、有限探索に使ったnode数（受けの差し替えの分を除く）を書く
 */
template <typename Expand, typename Search>
inline std::optional<MovesFromRoot> ConstructFailSafePv(
    const Expand& expand,
    const Search& search_within_nodes,
    Node& n,
    MateLen len,
    std::uint64_t repair_nodes = kPvStageLimit,
    // 手順の完成後に、ANDの受けを別の受けへ差し替えて試す有限探索の、合計node上限。`repair_nodes` とは別枠。
    std::uint64_t audit_nodes = kPvStageLimit,
    std::uint64_t* spent_nodes = nullptr) {
  return detail::ConstructFailSafePvImpl(expand, search_within_nodes, n, len, repair_nodes, audit_nodes, nullptr, 0,
                                         spent_nodes);
}

}  // namespace komori::search

#endif  // KOMORI_SEARCH_PV_FAIL_SAFE_PV_HPP_
