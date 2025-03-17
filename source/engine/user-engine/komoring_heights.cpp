#include "komoring_heights.hpp"

#include "../../usi.h"
#include "mate_len.hpp"
#include "search_result.hpp"
#include "search_state.hpp"
#include "typedefs.hpp"

namespace komori {
namespace {
/// GC で削除するエントリの割合
constexpr double kGcRemovalRatio = 0.5;
static_assert(kGcRemovalRatio > 0 && kGcRemovalRatio < 1.0, "kGcRemovalRatio must be greater than 0 and less than 1");

// 反復深化のしきい値を適当に伸ばす
std::pair<PnDn, PnDn> NextPnDnThresholds(PnDn pn, PnDn dn, PnDn curr_thpn, PnDn curr_thdn) {
  const auto thpn = static_cast<PnDn>(static_cast<double>(pn) * (1.7 + 0.3 * tl_thread_id)) + 1;
  const auto thdn = static_cast<PnDn>(static_cast<double>(dn) * (1.7 + 0.3 * tl_thread_id)) + 1;

  return std::make_pair(ClampPnDn(curr_thpn, thpn, kInfinitePnDn), ClampPnDn(curr_thdn, thdn, kInfinitePnDn));
}

/**
 * @brief AND node `n` において、詰みを逃れる手を1つ任意に選んで返す
 * @param tt  置換表
 * @param n   現局面（AND node）
 * @return `n` において詰みを逃れる手（あれば）
 */
std::optional<Move> GetEvasion(tt::TranspositionTable& tt, Node& n) {
  for (const auto move : MovePicker{n}) {
    const auto query = tt.BuildChildQuery(n, move);
    bool does_have_old_child = false;
    const auto result =
        query.LookUp(does_have_old_child, kDepthMaxMateLen, [&n, &move = move]() { return InitialPnDn(n, move.move); });
    if (result.Dn() == 0) {
      return {move};
    }
  }

  return std::nullopt;
}

std::pair<Move, MateLen> LookUpBestMove(tt::TranspositionTable& tt, Node& n, MateLen len) {
  Move best_move = MOVE_NONE;
  MateLen best_len = n.IsOrNode() ? kDepthMaxMateLen : kZeroMateLen;
  MateLen best_disproven_len = kZeroMateLen;
  for (const auto move : MovePicker{n}) {
    const auto query = tt.BuildChildQuery(n, move.move);
    const auto [disproven_len, proven_len] = query.FinalRange();
    if (n.IsOrNode() && proven_len < best_len) {
      best_move = move.move;
      best_len = proven_len;
      best_disproven_len = disproven_len;
    } else if (!n.IsOrNode()) {
      if (proven_len > best_len || (proven_len == best_len && best_disproven_len < disproven_len)) {
        best_move = move.move;
        best_len = proven_len;
        best_disproven_len = disproven_len;
      }
    }
  }

  if (len - 1 < best_len) {
    best_move = MOVE_NONE;
  }

  return {best_move, best_len};
}

std::pair<Move, MateLen> LookUpBestMoveOrNode(tt::TranspositionTable& tt, Node& n) {
  Move best_move = MOVE_NONE;
  MateLen best_proven_len = kDepthMaxPlus1MateLen;
  MateLen best_disproven_len = kMinus1MateLen;
  for (const auto move : MovePicker{n}) {
    const auto query = tt.BuildChildQuery(n, move.move);
    const auto [disproven_len, proven_len] = query.FinalRange();
    if (proven_len < best_proven_len || (proven_len == best_proven_len && disproven_len > best_disproven_len)) {
      best_move = move.move;
      best_proven_len = proven_len;
      best_disproven_len = disproven_len;
    }
  }

  return {best_move, best_proven_len};
}

std::pair<Move, MateLen> LookUpBestMoveAndNode(tt::TranspositionTable& tt, Node& n) {
  Move best_move = MOVE_NONE;
  MateLen best_proven_len = kMinus1MateLen;
  MateLen best_disproven_len = kDepthMaxPlus1MateLen;
  for (const auto move : MovePicker{n}) {
    const auto query = tt.BuildChildQuery(n, move.move);
    const auto [disproven_len, proven_len] = query.FinalRange();
    if (proven_len > best_proven_len || (proven_len == best_proven_len && disproven_len < best_disproven_len)) {
      best_move = move.move;
      best_proven_len = proven_len;
      best_disproven_len = disproven_len;
    }
  }

  return {best_move, best_proven_len};
}

std::pair<Move, MateLen> LookUpMaxDisprovenAndNode(tt::TranspositionTable& tt, Node& n) {
  Move best_move = MOVE_NONE;
  MateLen best_proven_len = kDepthMaxPlus1MateLen;
  MateLen best_disproven_len = kMinus1MateLen;
  for (const auto move : MovePicker{n}) {
    const auto query = tt.BuildChildQuery(n, move.move);
    const auto [disproven_len, proven_len] = query.FinalRange();
    if (disproven_len > best_disproven_len || (disproven_len == best_disproven_len && proven_len < best_proven_len)) {
      best_move = move.move;
      best_proven_len = proven_len;
      best_disproven_len = disproven_len;
    }
  }

  return {best_move, best_proven_len};
}
}  // namespace

void KomoringHeights::Init(const EngineOption& option, EngineOutputInterface* output) {
  option_ = option;
  tt_.Resize(option_.hash_mb);
  expansion_list_.resize(option.threads);
  expansion_list_.shrink_to_fit();

  output_ = output;
}

void KomoringHeights::Clear() {
  tt_.Clear();
}

void KomoringHeights::Stop() {
  monitor_.Stop();
}

void KomoringHeights::NewSearch(const Node& n) {
  tt_.NewSearch();
  monitor_.NewSearch(tt_.Capacity(), option_.pv_interval, option_.nodes_limit);
  best_moves_.clear();
  score_ = Score{};
  pv_list_.NewSearch(n);

  if (tt_.Hashfull() >= kExecuteGcHashfullThreshold) {
    tt_.Clear();
  }
}

NodeState KomoringHeights::Search(const Node& n) {
  Node& nn = const_cast<Node&>(n);
  auto [state, len] = SearchMainLoop(nn);

  if (tl_thread_id == 0 && state == NodeState::kProven) {
    if (best_moves_.size() % 2 != static_cast<int>(n.IsRootOrNode())) {
      sync_cout << "info string Failed to detect PV" << sync_endl;
    }
  }

  return state;
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
std::pair<NodeState, MateLen> KomoringHeights::SearchMainLoop(Node& n) {
  NodeState node_state = NodeState::kUnknown;
  auto len{kDepthMaxMateLen};

  for (Depth i = 0; i < kDepthMax && !monitor_.ShouldStop(); ++i) {
    const auto result = SearchEntry(n, len);
    const auto old_score = score_;
    const auto score = Score::Make(option_.score_method, result, n.IsRootOrNode());

    if (tl_thread_id == 0) {
      score_ = score;
    }

    if (result.Pn() == 0) {
      node_state = NodeState::kProven;

      // len 以下の手数の詰みが帰ってくるはず
      KOMORI_PRECONDITION(result.Len().Len() <= len.Len());
      if (tl_thread_id == 0) {
        best_moves_ = pv_list_.BestMoves();

        if (output_ != nullptr) {
          const std::string message = "# " + OrdinalNumber(i + 1) + " result: mate in " +
                                      std::to_string(best_moves_.size()) +
                                      "(upper_bound:" + std::to_string(result.Len().Len()) + ")";
          (*output_)(CurrentState(), message);
        }
        Print(n);

        if (option_.post_search_level == PostSearchLevel::kNone ||
            (option_.post_search_level == PostSearchLevel::kUpperBound && best_moves_.size() == result.Len().Len())) {
          break;
        }
      }

      if (result.Len().Len() <= 1) {
        break;
      }

      // 余詰探索に突入する
      len = result.Len() - 2;
    } else {
      if (tl_thread_id == 0 && output_ != nullptr && result.Dn() == 0 && result.Len() < len) {
        (*output_)(CurrentState(), "Failed to detect PV");
      }

      if (len != kDepthMaxMateLen) {
        len = len + 2;
        if (tl_thread_id == 0) {
          best_moves_ = GetMatePath(n, len, true);
          const auto final_result = SearchResult::MakeFinal<true>(n.OrHand(), len - 1, result.Amount());
          pv_list_.Update(best_moves_[0], final_result, 0, best_moves_);
          score_ = old_score;
        }
      } else {
        node_state = result.GetNodeState();
      }

      if (tl_thread_id == 0 && output_ != nullptr) {
        const std::string message = "# " + OrdinalNumber(i + 1) + " result: " + ToString(result);
        (*output_)(CurrentState(), message);
      }
      break;
    }
  }

  return {node_state, len};
}

SearchResult KomoringHeights::SearchEntry(Node& n, MateLen len) {
  SearchResult result{};
  PnDn thpn = (len == kDepthMaxMateLen) ? tl_thread_id : kInfinitePnDn;
  PnDn thdn = (len == kDepthMaxMateLen) ? tl_thread_id : kInfinitePnDn;

  expansion_list_[tl_thread_id].Emplace(tt_, n, len, true, option_.multi_pv);
  if (tl_thread_id == 0 && n.GetDepth() == 0) {
    for (const auto& [move, result] : expansion_list_[0].front().GetAllResults()) {
      if (!result.IsFinal()) {
        continue;
      }

      // Final な手を見つけたとき、pv_list_ へその手順を記録しておく
      UpdateFinalPv(n, move, result);
    }
  }
  while (!monitor_.ShouldStop() && thpn <= kInfinitePnDn && thdn <= kInfinitePnDn) {
    if (n.GetDepth() == 0) {
      result = SearchImplForRoot(n, thpn, thdn, len);
    } else {
      std::uint32_t inc_flag = 0;
      result = SearchImpl(n, thpn, thdn, len, inc_flag);
    }
    if (result.IsFinal() || monitor_.ShouldStop()) {
      break;
    }

    if (tl_thread_id == 0 && output_ != nullptr && (result.Pn() >= kInfinitePnDn || result.Dn() >= kInfinitePnDn)) {
      using std::string_literals::operator""s;
      const std::string message = "error: "s + (result.Pn() >= kInfinitePnDn ? "pn" : "dn") + " overflow detected";
      (*output_)(CurrentState(), message);
      break;
    }

    std::tie(thpn, thdn) = NextPnDnThresholds(result.Pn(), result.Dn(), thpn, thdn);
  }

  auto query = tt_.BuildQuery(n);
  query.SetResult(result);
  bool tmp = false;
  result = query.LookUp(tmp, len, [&n]() { return std::make_pair(kPnDnUnit, kPnDnUnit); });
  expansion_list_[tl_thread_id].Pop();

  return result;
}

SearchResult KomoringHeights::SearchImplForRoot(Node& n, PnDn thpn, PnDn thdn, MateLen len) {
  // 実装内容は SearchImpl() とほぼ同様なので詳しいロジックについてはそちらも参照。

  const auto orig_thpn = thpn;
  const auto orig_thdn = thdn;
  std::uint32_t inc_flag = 0;
  auto& local_expansion = expansion_list_[tl_thread_id].back();

  if (tl_thread_id == 0 && monitor_.ShouldPrint()) {
    Print(n);
  }

  auto curr_result = local_expansion.CurrentResult(n);
  if (local_expansion.DoesHaveOldChild()) {
    inc_flag++;
    ExtendSearchThreshold(curr_result, thpn, thdn);
  }

  while (!monitor_.ShouldStop() && (curr_result.Pn() < thpn && curr_result.Dn() < thdn)) {
    const auto best_move = local_expansion.BestMove();
    const bool is_first_search = local_expansion.FrontIsFirstVisit();
    const auto [child_thpn, child_thdn] = local_expansion.FrontPnDnThresholds(thpn, thdn);

    n.DoMove(best_move);
    expansion_list_[tl_thread_id].Emplace(tt_, n, len - 1, is_first_search);
    auto& child_expansion = expansion_list_[tl_thread_id].back();

    SearchResult child_result;
    if (is_first_search) {
      child_result = child_expansion.CurrentResult(n);
      if (inc_flag > 0) {
        inc_flag--;
      }

      if (child_result.Pn() >= child_thpn || child_result.Dn() >= child_thdn) {
        goto CHILD_SEARCH_END;
      }
    }
    child_result = SearchImpl(n, child_thpn, child_thdn, len - 1, inc_flag);

  CHILD_SEARCH_END:
    expansion_list_[tl_thread_id].Pop();
    n.UndoMove();

    local_expansion.UpdateBestChild(child_result);
    curr_result = local_expansion.CurrentResult(n);

    if (tl_thread_id == 0 && n.GetDepth() == 0 && child_result.IsFinal()) {
      // Final な手を見つけたとき、pv_list_ へその手順を記録しておく
      UpdateFinalPv(n, best_move, child_result);
    }

    thpn = orig_thpn;
    thdn = orig_thdn;

    if (inc_flag > 0) {
      ExtendSearchThreshold(curr_result, thpn, thdn);
    }
  }

  return curr_result;
}

SearchResult KomoringHeights::SearchImpl(Node& n, PnDn thpn, PnDn thdn, MateLen len, std::uint32_t& inc_flag) {
  const PnDn orig_thpn = thpn;
  const PnDn orig_thdn = thdn;
  const std::uint32_t orig_inc_flag = inc_flag;

  auto& local_expansion = expansion_list_[tl_thread_id].back();
  monitor_.Visit(n.GetDepth());
  if (tl_thread_id == 0 && monitor_.ShouldPrint()) {
    Print(n);
  }

  if (n.GetDepth() >= kDepthMax) {
    return SearchResult::MakeRepetition(n.OrHand(), len, 1, 0);
  }

  // 必要があれば TCA による探索延長をしたいので、このタイミングで現局面の pn/dn を取得する。
  auto curr_result = local_expansion.CurrentResult(n);
  // Threshold Controlling Algorithm(TCA).
  // 浅い結果を参照している場合、無限ループになる可能性があるので少しだけ探索を延長する
  if (local_expansion.DoesHaveOldChild()) {
    inc_flag++;
  }

  if (inc_flag > 0) {
    ExtendSearchThreshold(curr_result, thpn, thdn);
  }

  if (tl_gc_thread && monitor_.ShouldCheckHashfull()) {
    if (tt_.Hashfull() >= kExecuteGcHashfullThreshold) {
      tt_.CollectGarbage(kGcRemovalRatio);
    }
    monitor_.ResetNextHashfullCheck();
  }

  while (!monitor_.ShouldStop() && (curr_result.Pn() < thpn && curr_result.Dn() < thdn)) {
    // local_expansion.BestMove() にしたがい子局面を展開する
    // （curr_result.Pn() > 0 && curr_result.Dn() > 0 なので、BestMove が必ず存在する）
    const auto best_move = local_expansion.BestMove();
    const bool is_first_search = local_expansion.FrontIsFirstVisit();
    const auto [child_thpn, child_thdn] = local_expansion.FrontPnDnThresholds(thpn, thdn);

    n.DoMove(best_move);

    // 子局面を展開する。展開した expansion は UndoMove() の直前に忘れずに開放しなければならない。
    expansion_list_[tl_thread_id].Emplace(tt_, n, len - 1, is_first_search);
    auto& child_expansion = expansion_list_[tl_thread_id].back();

    SearchResult child_result;
    if (is_first_search) {
      child_result = child_expansion.CurrentResult(n);
      // 新規局面を展開したので、inc_flag を 1 つ減らしておく
      // オリジナルの TCA では inc_flag は bool 値なので単に false を代入していたが、KomoringHeights では
      // 非負整数へ拡張している。
      if (inc_flag > 0) {
        inc_flag--;
      }

      // 子局面を初展開する場合、child_result を計算した時点で threshold を超過する可能性がある
      // しかし、SearchImpl をコールしてしまうと TCA の探索延長によりすぐに返ってこない可能性がある
      // ゆえに、この時点で Exceed している場合は SearchImpl を呼ばないようにする。
      if (child_result.Pn() >= child_thpn || child_result.Dn() >= child_thdn) {
        goto CHILD_SEARCH_END;
      }
    }
    child_result = SearchImpl(n, child_thpn, child_thdn, len - 1, inc_flag);

  CHILD_SEARCH_END:
    expansion_list_[tl_thread_id].Pop();
    n.UndoMove();

    local_expansion.UpdateBestChild(child_result);
    curr_result = local_expansion.CurrentResult(n);

    // TCA で延長したしきい値はいったん戻す
    thpn = orig_thpn;
    thdn = orig_thdn;
    if (inc_flag > 0) {
      // TCA 継続中ならしきい値を伸ばす
      ExtendSearchThreshold(curr_result, thpn, thdn);
    } else if (inc_flag == 0 && orig_inc_flag > 0) {
      // TCA の展開が終わったので、いったん親局面に戻る
      break;
    }
  }

  /// `inc_flag` の値は探索前より小さくなっているはず
  inc_flag = std::min(inc_flag, orig_inc_flag);
  return curr_result;
}

std::vector<Move> KomoringHeights::GetMatePath(Node& n, MateLen len, bool exact) {
  std::vector<Move> best_moves;
  pv_search_ = true;
  while (len.Len() > 0) {
    // 1手詰はTTに書かれていない可能性があるので先にチェックする
    const auto [move, hand] = CheckMate1Ply(n.Pos());
    if (move != MOVE_NONE) {
      best_moves.push_back(move);
      n.DoMove(move);
      break;
    }

    // 子ノードの中から最善っぽい手を選ぶ
    const auto [best_move, next_len] =
        (n.IsOrNode() ? GetBestMoveOrNode(n, len, exact) : GetBestMoveAndNode(n, len, exact));

    if (best_move == MOVE_NONE) {
      break;
    }

    len = next_len;
    n.DoMove(best_move);
    best_moves.push_back(best_move);
  }
  pv_search_ = false;

  RollBack(n, best_moves);
  return best_moves;
}

std::pair<Move, MateLen> KomoringHeights::GetBestMoveOrNode(Node& n, MateLen len, bool exact) {
  KOMORI_PRECONDITION(n.IsOrNode());
  if (!exact) {
    const auto [move, proven_len] = LookUpBestMoveOrNode(tt_, n);
    if (proven_len + 1 <= len) {  // proven_len <= len - 1
      return {move, proven_len};
    }
  }

  expansion_list_[tl_thread_id].Emplace(tt_, n, len, true, option_.multi_pv);
  auto& expansion = expansion_list_[tl_thread_id].back();
  std::uint32_t inc_flag = 0;
  SearchImpl(n, kInfinitePnDn, kInfinitePnDn, len, inc_flag);
  // exclude を無視して最善手を取りたいので、expansion.BestMove() は使えないので注意。
  const auto [move, result] = *expansion.GetAllResults().begin();
  expansion_list_[tl_thread_id].Pop();

  // exact, !exact の両方のケースで len 手以下の詰みになるような手を返せば良い
  if (result.Pn() != 0 || result.Len() + 1 > len) {
    std::this_thread::sleep_for(std::chrono::seconds(1));
    return {MOVE_NONE, kDepthMaxMateLen};
  }

  return {move, result.Len()};
}

std::pair<Move, MateLen> KomoringHeights::GetBestMoveAndNode(Node& n, MateLen len, bool exact) {
  KOMORI_PRECONDITION(!n.IsOrNode());
  if (exact) {
    expansion_list_[tl_thread_id].Emplace(tt_, n, len - 2, true, option_.multi_pv);
    auto& expansion = expansion_list_[tl_thread_id].back();
    std::uint32_t inc_flag = 0;
    SearchImpl(n, kInfinitePnDn, kInfinitePnDn, len - 2, inc_flag);
    // exclude を無視して最善手を取りたいので、expansion.BestMove() は使えないので注意。
    const auto [move2, result] = *expansion.GetAllResults().begin();
    expansion_list_[tl_thread_id].Pop();

    // len - 2 手の探索で詰みを逃れる手が見つかるはずなので、それを返す
    if (result.Dn() != 0) {
      sync_cout << "info string error: failed to get best move (and node)@" << n.GetDepth() << sync_endl;
      return {MOVE_NONE, kDepthMaxMateLen};
    }
    return {move2, len - 1};
  } else {
    const auto [move, proven_len] = LookUpBestMoveAndNode(tt_, n);
    if (proven_len + 1 <= len) {  // proven_len <= len - 1
      return {move, proven_len};
    }

    expansion_list_[tl_thread_id].Emplace(tt_, n, len, true, option_.multi_pv);
    auto& expansion = expansion_list_[tl_thread_id].back();
    std::uint32_t inc_flag = 0;
    SearchImpl(n, kInfinitePnDn, kInfinitePnDn, len, inc_flag);
    // exclude を無視して最善手を取りたいので、expansion.BestMove() は使えないので注意。
    const auto [move2, result] = *expansion.GetAllResults().begin();
    expansion_list_[tl_thread_id].Pop();

    if (result.Pn() != 0 || result.Len() + 1 > len) {
      sync_cout << "info string error: failed to get best move (and node)@" << n.GetDepth() << sync_endl;
      return {MOVE_NONE, kDepthMaxMateLen};
    }
    return {move2, result.Len()};
  }
}

void KomoringHeights::UpdateFinalPv(Node& n, Move move, const SearchResult& result) {
  if (result.Pn() == 0) {
    std::vector<Move> pv{move};
    n.DoMove(move);
    const auto best_moves = GetMatePath(n, result.Len());
    pv.insert(pv.end(), best_moves.begin(), best_moves.end());
    n.UndoMove();

    pv_list_.Update(move, result, 1, std::move(pv));
  } else if (result.Dn() == 0 && !pv_list_.IsProven(move)) {
    std::vector<Move> pv{move};
    if (n.IsOrNode()) {
      n.DoMove(move);
      if (const auto evasion_move = GetEvasion(tt_, n)) {
        pv.push_back(*evasion_move);
      }
      n.UndoMove();
    }

    pv_list_.Update(move, result, 1, std::move(pv));
  } else {  // (child_result.Dn() == 0 && pv_list_.IsProven(move))
    // 余詰探索中に不詰を見つけたときは何もしない
    // 余詰探索完了後に GetMatePath(n, len, true) を呼び出すことで最終的な詰み手順を構成する
  }
}

SearchState KomoringHeights::CurrentState() const {
  SearchState state;

  state.sel_depth = monitor_.SelDepth();
  state.nodes = monitor_.MoveCount();
  state.nps = monitor_.Nps();
  state.elapsed_time = monitor_.ElapsedTime();
  state.hashfull = tt_.Hashfull() / 1000.0;
  state.score = score_;

  if (!expansion_list_[0].empty() && !pv_search_) {
    state.best_move = expansion_list_[0].front().BestMove();
  } else if (!pv_list_.BestMoves().empty()) {
    state.best_move = pv_list_.BestMoves()[0];
  }

  return state;
}

void KomoringHeights::Print(const Node& n) {
  if (output_ == nullptr) {
    return;
  }

  if (!expansion_list_[0].empty() && !pv_search_) {
    // 探索中なら現在の探索情報で pv_list_ を更新する
    const auto& root = expansion_list_[0].front();
    const auto result = root.FrontResult();
    const auto& moves_from_start = n.MovesFromStart();
    std::vector<Move> best_moves(moves_from_start.begin(), moves_from_start.end());
    pv_list_.Update(root.BestMove(), result, n.GetDepth(), std::move(best_moves));

    // pv_list_ を昇順に並び替えるために、multi_pv_ の値に関係なくすべての子の探索結果を更新しなければならない
    for (const auto& [move, result] : root.GetAllResults()) {
      if (move == root.BestMove() || result.IsFinal()) {
        // best_move -> 上で更新済み
        // final -> SearchImplForRoot で更新済み
        continue;
      }

      pv_list_.Update(move, result);
    }
  }

  MultiPVInfo multi_pv_info;
  for (const auto& pv_info : Take(pv_list_.GetPvList(), option_.multi_pv)) {
    PVInfo info{};

    info.score = Score::Make(option_.score_method, pv_info.result, n.IsRootOrNode());
    info.depth = pv_info.depth;
    info.score->AddOneIfFinal();
    info.pv = pv_info.pv;

    multi_pv_info.push_back(std::move(info));
  }

  (*output_)(CurrentState(), multi_pv_info);
}
}  // namespace komori
