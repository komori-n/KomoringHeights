#include "komori/search/report/search_info_reporter.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>

#include "komori/search/expansion/expansion_record.hpp"
#include "komori/search/pv/budget/work_budget.hpp"
#include "komori/shogi/move_picker.hpp"
#include "komori/shogi/ordered_indices.hpp"
#include "usi.h"

namespace komori::search {

void SearchInfoReporter::TracePvEvent(const char* event) const {
  if (!option_.diag.pv_trace) {
    return;
  }
  DiagStream() << "pv stability event=" << event << " elapsed_ms=" << monitor_.ElapsedMs()
               << " nodes=" << monitor_.NodeCount() << " stop_reason=" << monitor_.StopReason();
}

void SearchInfoReporter::SetBestResult(const tt::SearchResult& result, bool score_is_bound, Move move) {
  score_ = score_maker_.Make(result);
  best_move_ = move;
  score_.AddOneIfFinal();
  score_is_bound_ = score_is_bound && result.Pn() == 0;
}

void SearchInfoReporter::OutputNodeState(NodeType root_node_type) {
  UpdateHashRate();
  const SearchState state = BuildState();
  output_(state, BuildMultiPVInfo(root_node_type));
}

void SearchInfoReporter::OutputResult(NodeState state,
                                      MovesFromRootView pv,
                                      FinalPvStatus pv_status,
                                      std::optional<PvQualityInfo> pv_quality) {
  UpdateHashRate();
  SearchState info = BuildState();
  info.node_state = state;
  info.final_pv_status = pv_status;
  info.pv_quality = std::move(pv_quality);
  TracePvEvent("result_ready");
  output_.OutputResult(info, pv);
}

void SearchInfoReporter::UpdateHashRate() {
  // PV中の時計依存info出力でTT走査を増やさない。明示的に渡された実測値と、PV外の最終更新は維持する。
  if (!PvWorkBudget::Active()) {
    UpdateHashRate(tt_.CalculateHashRate());
  }
}

SearchState SearchInfoReporter::BuildState() const {
  SearchState state{};

  state.nodes = monitor_.NodeCount();
  state.nps = monitor_.Nps();
  state.elapsed_time = monitor_.ElapsedMs();
  state.hashfull = hash_rate_.load(std::memory_order_relaxed);
  state.score = score_;
  state.score_is_bound = score_is_bound_;
  state.show_multipv = option_.multi_pv > 1;
  if (score_is_bound_ && score_.GetValue() >= kMaxDepthFromRoot) {
    state.score.reset();
  } else if (score_is_bound_ && score_.GetKind() == Score::Kind::kLose) {
    const auto upper = ProvenDefenseRootUpperBound();
    if (!upper || score_.GetValue() < *upper) {
      state.score.reset();
    }
  }
  const auto root_view = root_expansion_.GetView();
  if (!root_view.Empty()) {
    state.best_move = root_view.GetMove(0);
  }

  return state;
}

std::optional<Score::ScoreValue> SearchInfoReporter::ProvenDefenseRootUpperBound() const {
  const auto view = root_expansion_.GetView();
  if (view.Empty() || view.Size() != moves_.Size() || view.Size() > kMaxMovesPerNode) {
    return std::nullopt;
  }
  std::array<Move, kMaxMovesPerNode> root_moves;
  std::array<Move, kMaxMovesPerNode> view_moves;
  Score::ScoreValue upper = 0;
  for (std::uint32_t i = 0; i < view.Size(); ++i) {
    const auto& pv = moves_[i].GetPV();
    if (pv.empty()) {
      return std::nullopt;
    }
    const auto [move, result] = view[i];
    if (result.Pn() != 0 || result.GetProvenData().len.Len() >= kMaxDepthFromRoot - 1) {
      return std::nullopt;
    }
    root_moves[i] = pv.front();
    view_moves[i] = move;
    upper = std::max(upper, static_cast<Score::ScoreValue>(result.GetProvenData().len.Len()) + 1);
  }
  std::sort(root_moves.begin(), root_moves.begin() + view.Size());
  std::sort(view_moves.begin(), view_moves.begin() + view.Size());
  if (!std::equal(root_moves.begin(), root_moves.begin() + view.Size(), view_moves.begin())) {
    return std::nullopt;
  }
  return upper;
}

std::vector<Move> SearchInfoReporter::ConstructProgressPv(Move first) const {
  constexpr std::size_t kMaxProgressPvLen = 128;

  Position pos;
  StateInfo state;
  std::atomic_uint64_t nodes{0};
  pos.set(root_sfen_, &state, nullptr);
  pos.set_nodes(&nodes);
  Node n{pos, root_node_type_};
  if (option_.multi_pv > 1) {
    n.KeepRootMirrorMoves();
  }
  {
    const MovePicker picker{n};
    if (std::none_of(picker.begin(), picker.end(), [first](const ExtMove& m) { return m.move == first; })) {
      return {};
    }
  }
  std::vector<Move> pv{first};
  n.DoMove(first);
  while (pv.size() < kMaxProgressPvLen) {
    const auto record = std::make_unique<ExpansionRecord>(tt_, n, VisitState::kRevisited, MateLen::MaxLen());
    const auto view = record->GetExpansion().GetView();
    if (view.Empty()) {
      break;
    }
    const Move move = view.GetMove(0);
    const auto result = view.GetResult(0);
    // 反証済みの子や千日手手前は辿らない。未探索の子は、その手までを表示して止める。
    if (result.Dn() == 0 || n.RepetitionStartOrInferiorAfter(move)) {
      break;
    }
    pv.push_back(move);
    if (!result.IsFinal() && result.GetUnknownData().visit_state == VisitState::kFirstVisit) {
      break;
    }
    n.DoMove(move);
  }
  return pv;
}

MultiPVInfo SearchInfoReporter::BuildMultiPVInfo(NodeType root_node_type) const {
  const ScoreMaker local_score_maker{ScoreCalculationMethod::kPonanza, root_node_type};

  OrderedIndices order;
  InlineStack<Score, kMaxMovesPerNode> scores;
  for (RootMoveIndex i = 0; i < moves_.Size(); ++i) {
    if (const auto maybe_result = moves_[i].GetResult()) {
      order.PushBack(i);
      scores.Emplace(local_score_maker.Make(*maybe_result));
    } else {
      scores.Emplace(Score{});
    }
  }
  // 同じ評価値の候補では、エンジンの最善手を先頭にして bestmove と食い違わないようにする。
  const auto is_best = [this](std::uint32_t i) {
    return best_move_ != MOVE_NONE && moves_[i].FirstMove() == best_move_;
  };
  order.Sort([&scores, &is_best](std::uint32_t i, std::uint32_t j) {
    if (scores[i] == scores[j]) {
      return is_best(i) && !is_best(j);
    }
    return scores[i] > scores[j];
  });

  MultiPVInfo info;
  info.reserve(std::min<std::uint32_t>(order.Size(), option_.multi_pv));
  bool defense_upper_checked = false;
  std::optional<Score::ScoreValue> defense_upper;
  for (const std::uint32_t i : Take(order, option_.multi_pv)) {
    if (const auto maybe_result = moves_[i].GetResult()) {
      PVInfo pv;
      pv.score = score_maker_.Make(*maybe_result);
      pv.score->AddOneIfFinal();
      pv.score_is_bound = maybe_result->Pn() == 0 && (!moves_[i].IsFrozen() || moves_[i].GetPV().empty() ||
                                                      !option_.enable_final_pv_construction ||
                                                      (failed_pvs_ && failed_pvs_->count(moves_[i].FirstMove()) != 0));
      if (pv.score_is_bound &&
          (pv.score->GetValue() >= kMaxDepthFromRoot || (!info.empty() && moves_[i].GetPV().empty()))) {
        pv.suppress_score = true;
      } else if (pv.score_is_bound && info.empty() && pv.score->GetKind() == Score::Kind::kLose) {
        // 先頭PVはrootの評価、後続PVは各指し手に条件付いた評価として扱う。
        if (!defense_upper_checked) {
          defense_upper = ProvenDefenseRootUpperBound();
          defense_upper_checked = true;
        }
        pv.suppress_score = !defense_upper || pv.score->GetValue() < *defense_upper;
      }
      pv.depth = moves_[i].GetDepth();
      pv.sel_depth = moves_[i].GetSeldepth();
      const auto& root_pv = moves_[i].GetPV();
      pv.pv.assign(root_pv.begin(), root_pv.end());
      // 探索中の最後の訪問経路は短く、currmove とも食い違うので、未確定の単一PVはTTの最善の子を辿って表示する。
      if (option_.multi_pv == 1 && !root_sfen_.empty() && !root_pv.empty() && !moves_[i].IsFrozen() &&
          !maybe_result->IsFinal() && monitor_.CanWalkTt()) {
        if (auto walked = ConstructProgressPv(root_pv.front()); !walked.empty()) {
          pv.pv = std::move(walked);
        }
      }
      // 探索中の経路には未設定の手(none)が混ざる。手が確かな先頭側だけを出す。
      pv.pv.erase(std::find(pv.pv.begin(), pv.pv.end(), MOVE_NONE), pv.pv.end());
      info.emplace_back(std::move(pv));
    }
  }

  return info;
}

}  // namespace komori::search
