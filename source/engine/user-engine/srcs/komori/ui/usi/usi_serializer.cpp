#include "komori/ui/usi/usi_serializer.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <sstream>
#include <utility>

#include "komori/common/ranges.hpp"

// 1000 は秒あたり局面数の単位変換係数として用いる。
// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers)
namespace komori::ui::usi {
namespace {

std::string ToUsiSquareString(Square sq) {
  if (sq < SQ_ZERO || sq >= SQ_NB) {
    return "??";
  }
  return std::string{static_cast<char>('1' + static_cast<int>(file_of(sq))),
                     static_cast<char>('a' + static_cast<int>(rank_of(sq)))};
}

std::string ToUsiMoveString(Move move) {
  const Move16 move16{move};
  if (!is_ok(move16)) {
    if (move16 == MOVE_RESIGN) {
      return "resign";
    }
    if (move16 == MOVE_WIN) {
      return "win";
    }
    if (move16 == MOVE_NULL) {
      return "null";
    }
    if (move16 == MOVE_NONE) {
      return "none";
    }
    return "";
  }

  if (is_drop(move16)) {
    const auto dropped = static_cast<std::size_t>(move_dropped_piece(move16));
    const char piece = dropped < PieceToCharBW.size() ? PieceToCharBW[dropped] : '?';
    return std::string{piece} + "*" + ToUsiSquareString(to_sq(move16));
  }

  std::string out = ToUsiSquareString(from_sq(move16)) + ToUsiSquareString(to_sq(move16));
  if (is_promote(move16)) {
    out += '+';
  }
  return out;
}

void OutputScore(std::ostream& os, search::Score score, bool is_bound) {
  os << " score " << ToUsiString(score);
  if (is_bound && score.IsFinal()) {
    // 詰み手数の上限は、勝ちなら評価値の下限、負けなら上限になる。
    os << (score.GetKind() == search::Score::Kind::kWin ? " lowerbound" : " upperbound");
  }
}

}  // namespace

std::string ToUsiString(search::Score score) {
  static constexpr search::Score::ScoreValue kMatePrintMax = 9999;

  const auto depth_max_to_print_max = [](search::Score::ScoreValue value) {
    return value >= kMaxDepthFromRoot ? kMatePrintMax : value;
  };
  switch (score.GetKind()) {
    case search::Score::Kind::kWin:
      return std::string{"mate "} + std::to_string(depth_max_to_print_max(score.GetValue()));
    case search::Score::Kind::kLose:
      return std::string{"mate -"} + std::to_string(depth_max_to_print_max(score.GetValue()));
    default:
      return std::string{"cp "} + std::to_string(score.GetValue());
  }
}

UsiSerializer::UsiSerializer(std::function<void(const std::string&)> fn, MultiPvDepthMode depth_mode)
    : fn_{std::move(fn)}, depth_mode_{depth_mode} {}

void UsiSerializer::operator()(const search::SearchState& state, const search::MultiPVInfo& multi_pv) {
  std::ostringstream oss_header;
  // MultiPV=1 では、currmove を先頭PVの初手に揃える。
  if (!state.show_multipv && state.best_move.has_value() && !multi_pv.empty() && !multi_pv.front().pv.empty()) {
    search::SearchState aligned = state;
    aligned.best_move = multi_pv.front().pv.front();
    Output(oss_header, aligned);
  } else {
    Output(oss_header, state);
  }

  const std::string header = oss_header.str();
  std::ostringstream oss;

  const std::uint32_t len = multi_pv.size();
  for (const auto& [i, pv_info] : WithIndex(multi_pv)) {
    oss << header;
    const auto& depth_info = depth_mode_ == MultiPvDepthMode::kBestPv && len > 1 ? multi_pv.front() : pv_info;
    if (depth_info.depth.has_value()) {
      oss << " depth " << *depth_info.depth;
      // seldepth は depth があるときだけ出力する。score/PVは各候補自身のまま保持する。
      if (depth_info.sel_depth.has_value()) {
        oss << " seldepth " << *depth_info.sel_depth;
      }
    }
    if (!pv_info.suppress_score && (pv_info.score.has_value() || state.score.has_value())) {
      const auto score = pv_info.score.value_or(state.score.value_or(search::Score{}));
      OutputScore(oss, score, pv_info.score_is_bound);
    }
    if (state.show_multipv) {
      oss << " multipv " << i + 1;
    }
    if (!pv_info.pv.empty()) {
      oss << " pv";
      for (const Move move : pv_info.pv) {
        oss << " " << ToUsiMoveString(move);
      }
    }
    if (i < len - 1) {
      oss << '\n';
    }
  }

  fn_(oss.str());
}

void UsiSerializer::operator()(const search::SearchState& state, std::string_view message) {
  std::ostringstream oss;
  Output(oss, state);

  if (state.score.has_value()) {
    OutputScore(oss, *state.score, state.score_is_bound);
  }
  if (!message.empty()) {
    std::string message_str{message};
    std::replace(message_str.begin(), message_str.end(), '\n', ' ');
    oss << " string " << message_str;
  }
  fn_(oss.str());
}

void UsiSerializer::OutputResult(const search::SearchState& state, MovesFromRootView pv) {
  const NodeState result_state = state.node_state;
  const auto pv_to_string = [](MovesFromRootView mvs) {
    std::ostringstream oss;
    for (const Move m : mvs) {
      oss << ' ' << ToUsiMoveString(m);
    }
    return oss.str();
  };

  // 既定設定で増える出力行はこの1行だけにする。他のinfoより前に出し、checkmate行を最後に残す。
  if (state.pv_quality.has_value()) {
    const auto& quality = *state.pv_quality;
    std::ostringstream oss;
    oss << "info string kh_pv_quality exit=" << quality.exit << " origin=" << quality.origin
        << " repair_budget_hit=" << quality.repair_budget_hit << " unused=";
    if (quality.unused.has_value()) {
      oss << *quality.unused;
    } else {
      oss << "unknown";
    }
    oss << " terminal=" << quality.terminal << " rolled_back=" << quality.rolled_back_nodes << " session_exits=";
    for (std::size_t i = 0; i < quality.session_exits.size(); ++i) {
      oss << (i == 0 ? "" : ",") << quality.session_exits[i];
    }
    if (quality.session_exits.empty()) {
      oss << "none";
    }
    oss << " stopped=" << quality.stopped;
    fn_(oss.str());
  }

  if (is_mate_search_) {
    if (result_state == NodeState::kProven && state.final_pv_status == search::FinalPvStatus::kDisabled &&
        !pv.empty()) {
      // PvMode=Off: 最終PVを構築していないので、証明済みの初手だけを返す。詰み手数は主張しない。
      std::ostringstream proof;
      Output(proof, state);
      proof << " string kh_mate_proof status=proven pv=root_only root=" << ToUsiMoveString(pv[0]);
      fn_(proof.str());
      fn_("checkmate " + ToUsiMoveString(pv[0]));
    } else if (result_state == NodeState::kProven && state.final_pv_status != search::FinalPvStatus::kComplete) {
      std::ostringstream proof;
      Output(proof, state);
      proof << " string kh_mate_proof status=proven pv=unavailable reason="
            << (state.final_pv_status == search::FinalPvStatus::kDisabled ? "disabled" : "incomplete");
      if (!pv.empty()) {
        proof << " root=" << ToUsiMoveString(pv[0]);
      }
      fn_(proof.str());
      fn_(state.final_pv_status == search::FinalPvStatus::kDisabled ? "checkmate notimplemented" : "checkmate timeout");
    } else if (result_state == NodeState::kProven) {
      if (pv.empty()) {
        // USI GUI の一部は score mate 0 を手数未確定と解釈する。
        fn_("info string mate 0 moves");
      } else {
        const std::string sign = pv.size() % 2 == 0 ? "-" : "";
        fn_("info score mate " + sign + std::to_string(pv.size()) + " pv" + pv_to_string(pv));
      }
      fn_(std::string{"checkmate"} + pv_to_string(pv));
    } else if (result_state == NodeState::kDisproven || result_state == NodeState::kRepetition) {
      fn_("checkmate nomate");
    } else {
      fn_("checkmate timeout");
    }
  } else {
    if (pv.empty()) {
      best_move_ = "resign";
    } else {
      // root改善後の確定手順を通常goでも表示し、直前の途中PVを最終表示に残さない。
      // 最終検証に失敗した手順は主張せず、初手だけを bestmove で返す。
      const bool verification_failed = state.pv_quality.has_value() && state.pv_quality->terminal == "invalid";
      if (result_state == NodeState::kProven && !verification_failed) {
        std::ostringstream info;
        info << "info";
        if (state.score) {
          OutputScore(info, *state.score, state.score_is_bound);
        }
        info << " pv" << pv_to_string(pv);
        fn_(info.str());
      }
      best_move_ = ToUsiMoveString(pv[0]);
    }
  }
}

void UsiSerializer::SetMateSearch(bool is_mate_search) {
  is_mate_search_ = is_mate_search;
}

void UsiSerializer::OnSearchEnd() {
  if (!is_mate_search_) {
    fn_("bestmove " + best_move_);
  }
}

void UsiSerializer::Output(std::ostream& os, const search::SearchState& state) {
  os << "info";
  if (state.best_move.has_value()) {
    os << " currmove " << ToUsiMoveString(*state.best_move);
  }
  if (state.nps.has_value()) {
    os << " nps " << static_cast<std::uint64_t>(*state.nps);
  }
  if (state.nodes.has_value()) {
    os << " nodes " << *state.nodes;
  }
  if (state.hashfull.has_value()) {
    os << " hashfull " << static_cast<std::int32_t>(std::round(*state.hashfull * 1000));
  }
  if (state.elapsed_time.has_value()) {
    os << " time " << *state.elapsed_time;
  }
}

}  // namespace komori::ui::usi
// NOLINTEND(cppcoreguidelines-avoid-magic-numbers)
