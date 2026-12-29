#include "komori/search/engine/komoring_heights_fixture.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <search.h>

#include "komori/common/span.hpp"
#include "komori/diagnostic/fixture_history.hpp"
#include "komori/search/construct/port/proof_cycle_repair.hpp"
#include "komori/search/engine/crash_context.hpp"
#include "komori/search/engine/final_pv_validation.hpp"
#include "komori/search/engine/komoring_heights.hpp"
#include "komori/search/engine/pv_fixture.hpp"
#include "komori/search/engine/search_request.hpp"
#include "komori/search/expansion/local_expansion.hpp"
#include "komori/search/expansion/search_thresholds.hpp"
#include "komori/search/monitor/search_monitor.hpp"
#include "komori/search/monitor/search_monitor_defs.hpp"
#include "komori/search/params/engine_option.hpp"
#include "komori/search/params/evaluation_parameters.hpp"
#include "komori/search/pv/budget/proof_limits.hpp"
#include "komori/search/pv/certificate/proof_certificate_reader.hpp"
#include "komori/search/pv/fail_safe_pv.hpp"
#include "komori/search/pv/length_first_poc.hpp"
#include "komori/search/pv/rule/validation.hpp"
#include "komori/search/report/engine_output_interface.hpp"
#include "komori/search/report/score.hpp"
#include "komori/shogi/guess_node_type.hpp"
#include "komori/shogi/hands.hpp"
#include "komori/shogi/mate_len.hpp"
#include "komori/shogi/moves.hpp"
#include "komori/shogi/node.hpp"
#include "komori/shogi/path_keys.hpp"
#include "komori/shogi/typedefs.hpp"
#include "komori/tt/search_result.hpp"

namespace komori::search {
namespace detail {
bool IsFixtureSfen(const std::string& sfen) {
  std::istringstream input{sfen};
  std::string board, side, hands, ply, extra;
  if (!(input >> board >> side >> hands >> ply) || (input >> extra) || (side != "b" && side != "w")) {
    return false;
  }
  unsigned rank = 0, files = 0;
  bool promoted = false;
  std::array<unsigned, 8> counts{};
  const std::string pieces = "PLNSGBRK";
  for (const unsigned char ch : board) {
    if (ch == '/') {
      if (files != 9 || promoted) {
        return false;
      }
      ++rank;
      files = 0;
    } else if (ch == '+') {
      if (promoted) {
        return false;
      }
      promoted = true;
    } else if (ch >= '1' && ch <= '9') {
      if (promoted) {
        return false;
      }
      files += ch - '0';
    } else {
      const auto index = pieces.find(static_cast<char>(std::toupper(ch)));
      if (index == std::string::npos || (promoted && (index == 4 || index == 7))) {
        return false;
      }
      ++counts[index];
      ++files;
      promoted = false;
    }
    if (files > 9 || rank > 8) {
      return false;
    }
  }
  if (rank != 8 || files != 9 || promoted || counts[7] > 2) {
    return false;
  }
  unsigned number = 0;
  if (hands != "-") {
    for (const unsigned char ch : hands) {
      if (ch >= '0' && ch <= '9') {
        number = number * 10 + ch - '0';
        if (number > 18) {
          return false;
        }
      } else {
        const auto index = pieces.find(static_cast<char>(std::toupper(ch)));
        if (index >= 7) {
          return false;
        }
        counts[index] += number ? number : 1;
        number = 0;
      }
    }
  }
  if (number) {
    return false;
  }
  constexpr std::array<unsigned, 8> maxima = {18, 4, 4, 4, 4, 2, 2, 2};
  for (std::size_t i = 0; i < counts.size(); ++i) {
    if (counts[i] > maxima[i]) {
      return false;
    }
  }
  if (ply.empty() || ply.size() > 6) {
    return false;
  }
  return std::all_of(ply.begin(), ply.end(), [](unsigned char ch) { return ch >= '0' && ch <= '9'; });
}

// p99 しきい値導入時点で超過している既存関数 (params=11)。分割は行わない。
// NOLINTNEXTLINE(readability-function-size)
std::string FormatFixtureResult(KomoringHeights& engine,
                                Node& node,
                                const std::optional<MovesFromRoot>& suffix,
                                PieceCount unused,
                                bool valid,
                                bool strict,
                                const std::string& origin,
                                std::uint64_t max_bytes,
                                const std::string& metadata,
                                TimePoint* result_state_ms,
                                bool history_aware,
                                const std::function<bool()>& keep_running,
                                std::uint64_t* post_digest) {
  PvCaptureTerminalStatus terminal;
  const auto consume = [&] {
    return (!keep_running || keep_running()) && (!history_aware || !diagnostic::FourfoldReason(node.Pos()));
  };
  const bool certified_capture = suffix && valid && !strict &&
                                 (HasCertifiedCaptureMateTerminal(node, *suffix, consume, &terminal) ||
                                  HasActualCaptureTreeTerminal(node, *suffix, consume, &terminal));
  const char* terminal_kind = terminal.kind == PvCaptureTerminalKind::kActualCaptureTree      ? "actual_capture_tree"
                              : terminal.kind == PvCaptureTerminalKind::kImmediate            ? "immediate"
                              : terminal.kind == PvCaptureTerminalKind::kDescendingLongEffect ? "descending_long_effect"
                              : terminal.kind == PvCaptureTerminalKind::kDescendingRook       ? "descending_rook"
                                                                                              : "none";
  std::ostringstream os;
  os << "{\"schema\":\"kh_pv_replay_result.v1\",\"present\":" << (suffix ? "true" : "false")
     << ",\"unused\":" << static_cast<unsigned>(unused) << ",\"valid\":" << (valid ? "true" : "false")
     << ",\"strict_mate\":" << (strict ? "true" : "false") << ",\"origin\":\"" << origin << "\""
     << ",\"capture_terminal\":" << (certified_capture ? "true" : "false") << ",\"capture_terminal_kind\":\""
     << terminal_kind << "\"" << ",\"capture_terminal_states\":" << terminal.states
     << ",\"capture_terminal_evasions\":" << terminal.evasions << ",\"moves\":[";
  bool has_move = false;
  if (!node.MovesFromStart().empty()) {
    os << '"' << USI::move(node.MovesFromStart().front()) << '"';
    has_move = true;
  }
  if (suffix) {
    for (const auto move : *suffix) {
      if (has_move) {
        os << ",";
      }
      os << '"' << USI::move(move) << '"';
      has_move = true;
    }
  }
  const auto state_started = diagnostic::PvFixture::NowMs();
  const auto result_state = diagnostic::PvFixture::ResultState(engine, node, max_bytes, post_digest);
  if (result_state_ms) {
    *result_state_ms = diagnostic::PvFixture::NowMs() - state_started;
  }
  os << "]" << result_state << metadata << "}";
  return os.str();
}
}  // namespace detail

using detail::FormatFixtureResult;
using detail::IsFixtureSfen;
using detail::PvOriginName;

// p99 しきい値導入時点で超過している既存関数 (複雑度=161, lines=454, statements=393)。分割は行わない。
// NOLINTNEXTLINE(readability-function-cognitive-complexity,readability-function-size)
bool KomoringHeights::ReplayPvFixture(const std::string& path,
                                      EngineOutputInterface& output,
                                      std::string* error,
                                      bool diagnostics,
                                      std::atomic_bool* replay_stop,
                                      const EngineOption* usi_option,
                                      bool final_continuation) {
  using diagnostic::FixtureIo;
  using diagnostic::PvFixture;
  const auto start = PvFixture::NowMs();
  // replayの診断設定は、現在のUSIオプションとSearchParameterFileから得る。
  static const DiagnosticSettings kNoDiagnostics;
  const DiagnosticSettings& diag = usi_option ? usi_option->diag : kNoDiagnostics;
  // 保存済みoption・予算の検証を省略せず、明示diagnostics時だけ読出しtraceを許す。
  if (!diagnostics && !PvFixture::DiagnosticsOff(diag)) {
    *error = "trace environment unsupported";
    return false;
  }
  std::ifstream input(path, std::ios::binary);
  std::uint64_t payload_size = 0;
  std::uint32_t file_version = 0;
  if (!input || !PvFixture::VerifyFile(input, &payload_size, error, &file_version)) {
    return false;
  }
  if (file_version == PvFixture::kTerminalVersion) {
    *error = "terminal (v6) fixture has no PV capture boundary; use user tt_load";
    return false;
  }
  // 診断の final は go mate で保存した wide pre-PV fixture を、go mate と同じ条件で根の短縮まで再生する。
  const bool mate_final = final_continuation && diagnostics;
  if (final_continuation &&
      ((mate_final ? file_version != PvFixture::kWidePreVersion : file_version != PvFixture::kHistoryVersion) ||
       Search::Limits.mate != 0 || Search::Limits.nodes != 0 || Search::Limits.depth != 0 || Search::Limits.infinite)) {
    *error = mate_final ? "diagnostic final continuation requires a wide pre-PV fixture"
                        : "final continuation requires a normal-go history fixture";
    return false;
  }
  FixtureIo io{nullptr, &input, payload_size};
  io.Require(io.String({}) == PvFixture::Layout(file_version), "io.String({}) == PvFixture::Layout(file_version)");
  const auto source_sha = io.String({}, 64);
  io.Require(source_sha.size() == 64, "source_sha.size() == 64");
  // 旧ABI tagの予約欄。過去fixtureは64文字を持つが、整合性はstate digest検証で確認するため値は使わない。
  io.String({}, 64);
  const auto captured_build = io.String({});
  auto engine = std::make_unique<KomoringHeights>();
  EngineOption option{};
  const auto old_pt = detail::tl_pt_values;
  const auto old_dfpn = detail::tl_dfpn_plus_parameters;
  const auto old_global = g_evaluation_parameters;
  const auto restore_parameters = Defer{[&] {
    detail::tl_pt_values = old_pt;
    detail::tl_dfpn_plus_parameters = old_dfpn;
    g_evaluation_parameters = old_global;
  }};
  InitEvaluationParameters(0);
  PvFixture::Options(io, option, file_version);
  if (final_continuation && !SupportsFinalPvReplay(option)) {
    *error = "final continuation unsupported saved options";
    return false;
  }
  // 保存形式は変えず、この再生のUSIオプションを適用する。
  if (usi_option) {
    option.enable_pv_length_first = usi_option->enable_pv_length_first;
    option.enable_pv_certified_repair = usi_option->enable_pv_certified_repair;
    option.pv_iteration_extend_max = usi_option->pv_iteration_extend_max;
    option.tca_reset_min_depth = usi_option->tca_reset_min_depth;
    option.enable_root_retsq_line = usi_option->enable_root_retsq_line;
    option.enable_improvement_proof_without_read = usi_option->enable_improvement_proof_without_read;
    option.diag = usi_option->diag;
  }
  PnDn pndn_factor = 1;
  if (const char* step_text = DiagnosticText(option.diag.pv_fixture_pndn_step)) {
    const auto step = std::strtoull(step_text, nullptr, 10);
    if (step == 0 || step > kPnDnStep || kPnDnStep % step != 0) {
      *error = "unsupported fixture pn/dn step";
      return false;
    }
    pndn_factor = static_cast<PnDn>(kPnDnStep / step);
    for (const auto& metadata : kDfpnParameterMetadata) {
      auto& value = detail::tl_dfpn_plus_parameters.*(metadata.member);
      value = PvFixture::ScalePnDn(value, pndn_factor);
    }
  }
  const auto pre_construction_elapsed = file_version == PvFixture::kPostVersion ? io.Integer(0) : 0;
  const auto final_elapsed = file_version == PvFixture::kPostVersion ? io.Integer(0) : 0;
  const auto final_plies = file_version == PvFixture::kPostVersion ? io.Integer(0, 4) : 0;
  if (file_version == PvFixture::kPostVersion) {
    io.Require(
        pre_construction_elapsed <= final_elapsed && final_elapsed < 86400000 && final_plies > 0 &&
            final_plies <= kMaxDepthFromRoot,
        "pre_construction_elapsed <= final_elapsed && final_elapsed < 86400000 && final_plies > 0 && final_plies <= "
        "kMaxDepthFromRoot");
  }
  const auto pt = detail::tl_pt_values;
  const auto dfpn = detail::tl_dfpn_plus_parameters;
  const auto sfen = io.String({}, 256);
  std::string history_sfen;
  std::vector<Move> history_moves;
  if (file_version == PvFixture::kHistoryVersion) {
    history_sfen = io.String({}, 256);
    const auto count = io.Integer(0, 4);
    io.Require(count <= diagnostic::FixtureHistory::kMaxMoves && IsFixtureSfen(history_sfen),
               "count <= diagnostic::FixtureHistory::kMaxMoves && IsFixtureSfen(history_sfen)");
    if (io.Good()) {
      history_moves.reserve(count);
      for (std::uint64_t i = 0; i < count && io.Good(); ++i) {
        const auto move = io.Integer(0, 4);
        io.Require(PvFixture::ValidMove(move) && move != MOVE_NONE && move != MOVE_NULL,
                   "PvFixture::ValidMove(move) && move != MOVE_NONE && move != MOVE_NULL");
        history_moves.push_back(static_cast<Move>(move));
      }
    }
  }
  const auto type = io.Integer(0, 1);
  const auto root_move = io.Integer(0, 4);
  const auto length = io.Integer(0, 4);
  const auto board = io.Integer(0);
  const auto path_key = io.Integer(0);
  const auto or_hand = io.Integer(0, 4);
  const auto and_hand = io.Integer(0, 4);
  const auto depth = io.Integer(0, 4);
  const auto color = io.Integer(0, 1);
  const auto expected_digest = io.Integer(0);
  if (file_version != PvFixture::kVersion && file_version != PvFixture::kHistoryVersion && !diagnostics &&
      (file_version != PvFixture::kRootPreVersion || depth != 0)) {
    *error = "wide fixture requires explicit diagnostics replay";
    return false;
  }
  io.Require(type <= 1 && length <= kMaxDepthFromRoot && color <= 1 &&
                 ((file_version == PvFixture::kRootPreVersion && depth == 0 && root_move == 0 &&
                   type == static_cast<unsigned>(NodeType::kOrNode)) ||
                  (file_version != PvFixture::kRootPreVersion && depth == 1)),
             "type <= 1 && length <= kMaxDepthFromRoot && color <= 1 && ((file_version == PvFixture::kRootPreVersion "
             "&& depth == 0 && root_move == 0 && type == static_cast<unsigned>(NodeType::kOrNode)) || (file_version != "
             "PvFixture::kRootPreVersion && depth == 1))");
  // 不正SFENをPosition::setへ渡さない。盤面・持駒・手番・手数を事前検証する。
  io.Require(IsFixtureSfen(sfen), "IsFixtureSfen(sfen)");
  if (!io.Good()) {
    *error = "invalid fixture metadata/options/SFEN: " + io.Failure();
    return false;
  }
  engine->Init(option);
  const detail::CountDropsScope count_drops_scope{!option.enable_pv_redundant_interposition};
  detail::tl_pt_values = pt;
  detail::tl_dfpn_plus_parameters = dfpn;
  std::vector<std::atomic_uint64_t> counts(option.threads);
  NodeCounters pointers;
  for (auto& count : counts) {
    pointers.push_back(&count);
  }
  std::atomic_bool local_stop{false};
  // restore中に届いたUSI stopも消さない。monitor復元とReplayWorkOnlyはこのatomicを上書きしない。
  auto& stop = replay_stop ? *replay_stop : local_stop;
  std::atomic_uint64_t reconstruction_nodes{0};
  Position empty_position;
  StateInfo state;
  diagnostic::FixtureHistory history;
  if (file_version == PvFixture::kHistoryVersion) {
    if (!history.Reconstruct(history_sfen, history_moves) ||
        history.PositionRef().sfen(history.PositionRef().game_ply()) != sfen) {
      *error = "invalid fixture history";
      return false;
    }
  } else {
    empty_position.set(sfen, &state, nullptr);
  }
  Position& position = file_version == PvFixture::kHistoryVersion ? history.PositionRef() : empty_position;
  position.set_nodes(&reconstruction_nodes);
  auto root_owner = std::make_unique<Node>(position, static_cast<NodeType>(type));
  Node& root = *root_owner;
  const Move move = static_cast<Move>(root_move);
  const MovePicker picker{root};
  const bool legal =
      std::any_of(picker.begin(), picker.end(), [move](const ExtMove& value) { return value.move == move; });
  if (!legal && depth != 0) {
    *error = "root move encoding/legal context mismatch";
    return false;
  }
  engine->NewSearch(position, output, pointers, stop);
  io.BeginSection();
  PvFixture::Table(io, *engine);
  PvFixture::Moves(io, engine->root_moves_);
  PvFixture::Frame(io, engine->search_cores_.front(), root);
  PvFixture::Core(io, engine->search_cores_.front());
  PvFixture::Nodes(io, *engine);
  const auto read_digest = io.Hash();
  const auto read_canonical_digest = io.CanonicalHash();
  const auto monitor_state = io.String({}, 4096, false);
  if (!io.Good() || io.Size() != payload_size) {
    *error = "invalid fixture state/layout: " +
             (io.Good() ? "trailing bytes at byte " + std::to_string(io.Size()) : io.Failure());
    return false;
  }
  const auto pre_digest_started = PvFixture::NowMs();
  const auto restored_digest = PvFixture::RestoredDigest(*engine, root);
  const auto pre_digest_ms = PvFixture::NowMs() - pre_digest_started;
  // 探索量欄を廃止する前の fixture は旧探索量を含む digest を持つため、読んだ byte 列の digest と照合する。
  // 復元の忠実さは、表の記録は `Table()` の中で、残りの欄はここで、探索量欄を除いて確認する。
  if (read_digest != expected_digest || restored_digest != read_canonical_digest) {
    *error = "restored state digest mismatch";
    return false;
  }
  if (depth != 0) {
    root.DoMove<kSkipRepetitionJudge>(move);
  }
  if (root.BoardKey() != board || root.GetPathKey() != path_key || root.OrHand() != or_hand ||
      root.AndHand() != and_hand || root.GetDepth() != static_cast<Depth>(depth) || root.OrColor() != color) {
    *error = "restored node/hash/history mismatch";
    return false;
  }
  if (pndn_factor != 1) {
    PvFixture::ScaleUnknownPnDn(engine->tt_, engine->root_moves_, engine->search_cores_.front(), pndn_factor);
  }
  const bool kept_in_place = engine->tt_.AdoptRestoredEntries();
  if (const char* spill_flags = DiagnosticText(option.diag.pv_fixture_spill_flags)) {
    if (!kept_in_place) {
      *error = "spill flags need the entry layout of this build";
      return false;
    }
    if (!PvFixture::RestoreSpillState(spill_flags, engine->tt_.GetRegularTable(), error)) {
      return false;
    }
  }
  std::istringstream monitor_input{monitor_state};
  FixtureIo restore{nullptr, &monitor_input};
  PvFixture::Monitor(restore, *engine->monitor_, file_version);
  if (!restore.Good() || restore.Size() != monitor_state.size()) {
    *error = "invalid monitor state: " +
             (restore.Good() ? "trailing bytes at byte " + std::to_string(restore.Size()) : restore.Failure());
    return false;
  }
  std::istringstream clock_input{monitor_state};
  FixtureIo clock_header{nullptr, &clock_input};
  const auto frozen_elapsed = clock_header.Integer(0);
  if (file_version == PvFixture::kPostVersion &&
      (engine->monitor_->StopReason() != 0 || frozen_elapsed != final_elapsed)) {
    *error = "post-final fixture stopped or inconsistent clock";
    return false;
  }
  // digest照合後だけ、捕捉時の古い時計を停止条件から外す。復元nodeは維持する。
  engine->monitor_->SetReplayWorkOnly(true);
  const int proof_plies = static_cast<int>(length + depth);
  // 根の frame は、構築の前に短い証明を探しても、最初の証明のまま残る。
  const auto root_view = engine->search_cores_.front().GetTopExpansion().GetView();
  const int first_proof_plies = mate_final && !root_view.Empty() && root_view.GetResult(0).Pn() == 0
                                    ? static_cast<int>(root_view.GetResult(0).GetProvenData().len.Len()) + 1
                                    : proof_plies;
  engine->AdaptConstructionToProof(first_proof_plies);
  position.set_nodes(&counts[0]);
  const auto loaded = PvFixture::NowMs();
  const auto validator = [&root](const MovesFromRoot& pv) { return ValidatePvSuffix(root, pv, nullptr); };
  const auto replay_start_elapsed = engine->monitor_->ElapsedMs();
  const auto pv_started = PvFixture::NowMs();
  std::optional<MovesFromRoot> suffix;
  const auto is_valid_fail_safe = [&root](const MovesFromRoot& pv) { return IsStrictValidPv(root, pv); };
  // 通常の探索と同じく、手順構築の間は証明をできるだけ残す。
  engine->tt_.SetKeepProven(true);
  PvWorkBudget::TotalScope total_budget_scope{engine->search_cores_.front().TotalPvNodes(),
                                              engine->search_cores_.front().PvTotalNodeLimit()};
  PvConstructionFlow flow{MateLen{static_cast<std::uint32_t>(length)}, validator};
  // 通常goの再生だけが通常goの完成PV作業上限を使う。mate_final は go mate と同じ設定にする。
  const bool normal_go_final = final_continuation && !mate_final;
  flow.request.final_restoring_loop_display = !normal_go_final && file_version != PvFixture::kRootPreVersion &&
                                              option.node_limit == std::numeric_limits<std::uint64_t>::max();
  flow.request.completed_pv_work_cap = normal_go_final;
  flow.request.shared_completed_node_end = final_continuation ? &engine->completed_pv_node_end_ : nullptr;
  if (mate_final) {
    if (proof_plies < first_proof_plies) {
      engine->search_cores_.front().MarkPrePvProofShortened();
    }
    // 根の返却則の読みで最短が決まれば、go mate は構築しない。再生では読まずに、決まらなかったものとする。
    engine->search_cores_.front().SetFirstRootReadUndecided(option.enable_root_retsq_line);
    // 読みが決まらない根では、go mate は最初の証明が長くなければ、構築の前に短い証明を探し終えている。
    if (option.enable_root_retsq_line && first_proof_plies < kLongProofMinPlies) {
      engine->proof_searched_root_move_ = move;
    }
    flow.ReserveForRootImprovement();
  }
  engine->PreparePvConstruction(engine->search_cores_.front(), root, flow, is_valid_fail_safe, true);
  const bool final_root_supported = detail::CanContinueFinalRootMove(engine->root_moves_, move);
  // 通常の探索と同じく、採用した完成 PV を info の pv へ出す。
  MovesFromRoot shown_pv;
  if (const auto root_index = engine->root_moves_.GetIndex(move)) {
    flow.request.on_progress = [&](const MovesFromRoot& candidate) {
      if (const auto shown = engine->ShowConstructedPv(root, move, *root_index, candidate, shown_pv)) {
        engine->reporter_->SetBestResult(*shown, true, move);
        engine->reporter_->OutputNodeState(NodeType::kOrNode);
      }
    };
  }
  suffix = ConstructPvInFlow(engine->search_cores_.front(), root, flow);
  if (mate_final) {
    flow.root_improvement_reserve.reset();
    if (suffix && flow.refinement_settled) {
      engine->pv_settled_moves_.insert(move);
    }
  }
  const auto& fail_safe_before_construction = flow.fail_safe_before_construction;
  if (fail_safe_before_construction && suffix) {
    // 初回構築が失敗して fallback の手順を改善段へ渡したかは、ConstructPv の診断行
    // `pv construction fallback seed` で分かる。ここでは返った手順が渡した手順のままかを記録する。
    engine->reporter_->RequestedStream() << "pv fail-safe seed: len=" << fail_safe_before_construction->size() + 1
                                         << " result_len=" << suffix->size() + 1
                                         << " same=" << flow.ReturnedFallbackSeed(*suffix);
  }
  if (!suffix && IsPvFailSafeEnabled(option)) {
    // 再生は構築失敗をそのまま報告する。通常の探索と同じ有限探索の予算で fallback が使えたかだけを観測し、
    // 結果は変えない。ConstructPv の前の手順が無効なら、通常の探索と同じく ConstructPv の後に作り直す。
    const auto& is_valid = is_valid_fail_safe;
    const bool before_construction = fail_safe_before_construction.has_value();
    std::uint64_t spent_nodes = 0;
    const auto fail_safe =
        before_construction ? fail_safe_before_construction
                            : ConstructLastResortFailSafePv(engine->search_cores_.front(), root,
                                                            MateLen{static_cast<std::uint32_t>(length)}, &spent_nodes);
    const bool fail_safe_valid = fail_safe && is_valid(*fail_safe);
    auto stream = engine->reporter_->RequestedStream();
    stream << "pv fail-safe probe: constructed=" << fail_safe.has_value() << " valid=" << fail_safe_valid
           << " len=" << (fail_safe ? fail_safe->size() + 1 : 0)
           << " source=" << (before_construction ? "before_construction" : "after_construction")
           << " used_nodes=" << spent_nodes;
    if (fail_safe) {
      const char* separator = " suffix=";
      for (const Move move : *fail_safe) {
        stream << separator << move;
        separator = ",";
      }
    }
  }
  engine->tt_.SetKeepProven(false);
  const auto finished = PvFixture::NowMs();
  if (diagnostics) {
    // 通常reporterの抑制設定とは独立した、再生終了後だけの観測値。
    sync_cout << "info string " << engine->search_cores_.front().PvStorageSummary() << sync_endl;
  }
  const bool valid = suffix && ValidatePvSuffix(root, *suffix, nullptr) &&
                     (file_version != PvFixture::kHistoryVersion || diagnostic::HistorySafePv(root, *suffix));
  const bool strict = suffix && valid && IsStrictPvTerminal(root, *suffix);
  const auto metadata =
      file_version == PvFixture::kPostVersion
          ? ",\"fixture_version\":2,\"capture_phase\":\"post_final\",\"pre_construction_elapsed_ms\":" +
                std::to_string(pre_construction_elapsed) +
                ",\"captured_final_elapsed_ms\":" + std::to_string(final_elapsed) +
                ",\"captured_final_plies\":" + std::to_string(final_plies) +
                ",\"replay_start_elapsed_ms\":" + std::to_string(replay_start_elapsed) +
                ",\"replay_continuation_allowance_ms\":" +
                std::to_string(std::max<TimePoint>(replay_start_elapsed, 10000))
      : (file_version == PvFixture::kWidePreVersion || file_version == PvFixture::kRootPreVersion)
          ? ",\"fixture_version\":" + std::to_string(file_version) +
                ",\"capture_phase\":\"pre_pv\",\"replay_start_elapsed_ms\":" + std::to_string(replay_start_elapsed) +
                ",\"replay_continuation_allowance_ms\":" +
                std::to_string(std::max<TimePoint>(replay_start_elapsed, 10000))
          : "";
  TimePoint result_state_ms{};
  std::uint64_t post_digest = 0;
  const auto result =
      FormatFixtureResult(*engine, root, suffix, flow.unused, valid, strict,
                          suffix ? PvOriginName(flow.fallback_pv_seeded, flow.repair_walk_pv_seeded) : "none",
                          PvFixture::MaxBytes(file_version), metadata, &result_state_ms,
                          file_version == PvFixture::kHistoryVersion, {}, &post_digest);
  // 結果JSONの post_digest と同じ状態なので、再計算せず流用する。時間は result_state_ms に含まれる。
  const TimePoint post_digest_ms = 0;
  const auto reporting_started = PvFixture::NowMs();
  const auto initial_nodes = engine->monitor_->NodeCount();
  engine->reporter_->RequestedStream() << result;
  if (final_continuation) {
    if (!suffix || !valid || root.GetDepth() != 1 || !root.HasReceiptSupportedHistory() ||
        engine->monitor_->ShouldStop(0, true)) {
      *error = "final continuation initial PV invalid or stopped";
      return false;
    }
    const auto child_hand = root.OrHand();
    root.UndoMove<kSkipRepetitionJudge>();
    auto& frame = engine->search_cores_.front().GetTopExpansion();
    const auto view = frame.GetView();
    const auto child_index = view.GetOrderIndex(move);
    const auto root_index = engine->root_moves_.GetIndex(move);
    // go mate が別の根の手から見つけた短い証明は、根の frame に無い。
    const bool proven_in_frame = mate_final || (child_index && view.GetResult(*child_index).Pn() == 0);
    if (!child_index || !root_index || !final_root_supported || !proven_in_frame ||
        root.GetNodeType() != NodeType::kOrNode || !root.HasReceiptSupportedHistory() ||
        !root.MovesFromStart().empty() || engine->monitor_->ShouldStop(0, true)) {
      *error = "final continuation unsupported root state";
      return false;
    }
    MovesFromRoot initial;
    initial.Push(move);
    for (const Move pv_move : *suffix) {
      initial.Push(pv_move);
    }
    const auto updated =
        tt::SearchResult::MakeProven(child_hand, MateLen{static_cast<std::uint32_t>(suffix->size())}, 0);
    engine->searched_moves_.insert(move);
    engine->root_moves_[*root_index].UpdateResult(updated);
    if (detail::ShouldStoreRootChildResult(mate_final, false)) {
      frame.Update(&engine->tt_, root, *child_index, updated);
    }
    engine->root_moves_[*root_index].Freeze(ToView(initial), updated);
    engine->best_move_ = ExtMove{move, 0};
    engine->best_child_result_ = updated;
    engine->reporter_->SetBestResult(updated, false, move);
    engine->pv_quality_ = engine->search_cores_.front().LastPvQuality();
    const bool skips_improvement = engine->SkipsRootPvImprovement();
    if (!skips_improvement) {
      // go mate の通常探索と同じく、根の短縮で通常goの完成PV作業上限を使わない。値は再生後に戻す。
      const auto old_mate = Search::Limits.mate;
      const auto restore_mate = Defer{[old_mate] { Search::Limits.mate = old_mate; }};
      if (mate_final) {
        Search::Limits.mate = 1;
      }
      engine->ImproveRootPv(root, 0);
    }
    engine->ShortenByReadback(root, 0);
    const auto selected = engine->root_moves_.GetIndex(engine->best_move_.move);
    if (!selected || !(skips_improvement || engine->root_pv_improvement_started_) ||
        engine->monitor_->ShouldStop(0, true) || !root.HasReceiptSupportedHistory()) {
      *error = "final continuation root improvement incomplete or stopped";
      return false;
    }
    const auto& selected_pv = engine->root_moves_[*selected].GetPV();
    std::optional<MovesFromRoot> final_pv{std::in_place, selected_pv.begin(), selected_pv.end()};
    const bool final_valid =
        !final_pv->empty() && ValidatePvSuffix(root, *final_pv, nullptr) && diagnostic::HistorySafePv(root, *final_pv);
    const bool final_strict = final_valid && IsStrictPvTerminal(root, *final_pv);
    PieceCount final_unused{};
    if (final_valid) {
      const auto scope = RollForwardScoped(root, Span<const Move>{&(*final_pv)[0], final_pv->size()});
      final_unused = Count(root.OrHand());
    }
    auto final_result = FormatFixtureResult(*engine, root, final_pv, final_unused, final_valid, final_strict, "none",
                                            PvFixture::MaxBytes(file_version), ",\"replay_phase\":\"final\"", nullptr,
                                            true, [&] { return !engine->monitor_->ShouldStop(0, true); });
    if (engine->monitor_->ShouldStop(0, true)) {
      *error = "final continuation stopped during validation";
      return false;
    }
    const std::string schema = "kh_pv_replay_result.v1";
    final_result.replace(final_result.find(schema), schema.size(), "kh_pv_replay_final.v1");
    engine->reporter_->RequestedStream() << final_result;
    if (mate_final) {
      engine->reporter_->RequestedStream() << "pv replay final quality exit=" << engine->pv_quality_.exit
                                           << " repair_budget_hit=" << engine->pv_quality_.repair_budget_hit;
    }
  }
  engine->reporter_->RequestedStream() << "pv replay restored_digest=" << expected_digest
                                       << " post_digest=" << post_digest << " load_ms=" << loaded - start << " pv_ms="
                                       << finished - loaded
                                       // 経過時間は診断出力だけ。探索枠や採用判断には戻さない。
                                       << " restore_ms=" << loaded - start - pre_digest_ms
                                       << " pre_digest_ms=" << pre_digest_ms
                                       << " pv_construct_ms=" << finished - pv_started
                                       << " result_state_ms=" << result_state_ms << " post_digest_ms=" << post_digest_ms
                                       << " post_validation_other_ms="
                                       << reporting_started - finished - result_state_ms - post_digest_ms
                                       << " replay_before_output_ms=" << reporting_started - start
                                       << " nodes=" << initial_nodes << " diagnostics=" << diagnostics
                                       << " captured_source=" << source_sha << " replay_source=" << KH_PV_SOURCE_SHA
                                       << " captured_build=" << captured_build;
  return true;
}

bool KomoringHeights::CapturePostPvFixture(const std::string& path, std::string* message) {
  using diagnostic::FixtureIo;
  using diagnostic::PvFixture;
  if (!fixture_post_state_ || fixture_post_state_->monitor_state.empty() || fixture_post_capture_attempted_ ||
      !monitor_ || monitor_->StopReason() != 0 || !best_child_result_ || best_child_result_->Pn() != 0 ||
      best_move_.move != fixture_post_state_->root_move || search_cores_.empty()) {
    *message = "no eligible natural final state or capture already attempted";
    return false;
  }
  Position position;
  StateInfo state;
  std::atomic_uint64_t reconstruction_nodes{0};
  position.set(fixture_root_.sfen, &state, nullptr);
  position.set_nodes(&reconstruction_nodes);
  Node node{position, GuessNodeType(position, option_.root_is_and_node_if_checked)};
  const auto move = fixture_post_state_->root_move;
  const MovePicker picker{node};
  if (std::none_of(picker.begin(), picker.end(), [move](const ExtMove& value) { return value.move == move; })) {
    *message = "post-final root move is not legal";
    return false;
  }
  node.DoMove<kSkipRepetitionJudge>(move);
  if (!PvFixture::Supported(*this, node, PvFixture::kPostVersion)) {
    *message = "unsupported post-final boundary/history/options/stop";
    return false;
  }
  // 終端時のclockと実効parameterを再採取せず、保持bytesをそのまま保存する。
  fixture_post_capture_attempted_ = true;
  const auto started = PvFixture::NowMs();
  const bool saved = PvFixture::Save(path, *this, node, fixture_post_state_->max_len, message, PvFixture::kPostVersion,
                                     fixture_post_state_->pre_construction_elapsed_ms,
                                     fixture_post_state_->final_elapsed_ms, fixture_post_state_->final_plies,
                                     &fixture_post_state_->option_state, &fixture_post_state_->monitor_state);
  *message += " phase=post_final pre_construction_elapsed_ms=" +
              std::to_string(fixture_post_state_->pre_construction_elapsed_ms) +
              " final_elapsed_ms=" + std::to_string(fixture_post_state_->final_elapsed_ms) +
              " final_plies=" + std::to_string(fixture_post_state_->final_plies) +
              " io_ms=" + std::to_string(PvFixture::NowMs() - started);
  return saved;
}

bool KomoringHeights::LoadTerminalFixture(const std::string& path, std::string* message) {
  diagnostic::PvFixture::TerminalInfo info;
  fixture_post_state_.reset();
  fixture_post_capture_attempted_ = false;
  if (!diagnostic::PvFixture::LoadTerminal(path, tt_, &info, message)) {
    return false;
  }
  // tt_stateが保存時のroot候補を表示できるよう、探索開始時と同じ記録へ戻す。
  root_moves_ = info.root_moves;
  fixture_root_.sfen = info.root_sfen;
  tt_prior_nodes_ = info.nodes;
  restored_nodes_ = info.nodes;
  *message = "ending=" + info.ending + " hash_mb=" + std::to_string(info.hash_mb) +
             " threads=" + std::to_string(info.threads) + " pv_interval=" + std::to_string(info.pv_interval_ms) +
             " nodes=" + std::to_string(info.nodes) + " elapsed_ms=" + std::to_string(info.elapsed_ms) +
             " stop_reason=" + std::to_string(info.stop_reason) + " bytes=" + std::to_string(info.file_bytes) +
             " source_sha=" + info.source_sha + " root_type=" + (info.root_type == NodeType::kOrNode ? "or" : "and") +
             " sfen " + info.root_sfen;
  return true;
}

std::vector<std::string> KomoringHeights::DescribeTtState(Position& pos, std::uint32_t max_plies) {
  std::vector<std::string> lines;
  if (tt_.PvIntegrityFailed()) {
    lines.emplace_back("tt_state error: tt integrity failed");
    return lines;
  }
  const auto value = [](const tt::SearchResult& result) {
    std::ostringstream oss;
    const auto state = result.GetNodeState();
    oss << "pn=" << result.Pn() << " dn=" << result.Dn() << " state="
        << (state == NodeState::kProven       ? "proven"
            : state == NodeState::kDisproven  ? "disproven"
            : state == NodeState::kRepetition ? "repetition"
                                              : "unknown")
        << " len=" << result.SearchedLen().Len();
    return oss.str();
  };
  const auto describe = [&value](const tt::SearchResult& result, bool hit) {
    return value(result) + " hit=" + (hit ? "1" : "0");
  };
  // TTに無い局面だけ評価関数が呼ばれる。初期値は使わず、未登録として表示する。
  bool miss = false;
  const auto lookup = [this, &miss](const Node& node) {
    miss = false;
    const auto result = tt_.Retrieve<LookupMode::kExactLen>(node,
                                                            [&miss] {
                                                              miss = true;
                                                              return std::pair<PnDn, PnDn>{1, 1};
                                                            })
                            .result;
    return std::make_pair(result, !miss);
  };
  Node n{pos, GuessNodeType(pos, option_.root_is_and_node_if_checked)};
  const auto [root, root_hit] = lookup(n);
  lines.push_back("tt_state root type=" + std::string{n.GetNodeType() == NodeType::kOrNode ? "or" : "and"} + " " +
                  describe(root, root_hit));
  // rootと探索中の子はTTに無いことがあるため、直前の探索または読み込んだfixtureのroot候補も示す。
  std::vector<std::pair<Move, tt::SearchResult>> root_results;
  if (pos.sfen(pos.game_ply()) == fixture_root_.sfen) {
    for (const auto& info : root_moves_) {
      std::ostringstream oss;
      oss << "tt_state root_move move=" << info.FirstMove() << ' ';
      if (const auto result = info.GetResult()) {
        oss << value(*result);
        root_results.emplace_back(info.FirstMove(), *result);
      } else {
        oss << "result=none";
      }
      oss << " pv";
      const auto& pv = info.GetPV();
      for (std::size_t i = 0; i < pv.size() && i < max_plies; ++i) {
        oss << ' ' << pv[i];
      }
      lines.push_back(oss.str());
    }
  }
  // OR局面はpn最小（同値ならdn最大）、AND局面はdn最小（同値ならpn最大）の子を辿る。
  const auto better = [](bool or_node, const tt::SearchResult& lhs, const tt::SearchResult& rhs) {
    const auto lhs_key = or_node ? std::make_pair(lhs.Pn(), lhs.Dn()) : std::make_pair(lhs.Dn(), lhs.Pn());
    const auto rhs_key = or_node ? std::make_pair(rhs.Pn(), rhs.Dn()) : std::make_pair(rhs.Dn(), rhs.Pn());
    return lhs_key.first < rhs_key.first || (lhs_key.first == rhs_key.first && lhs_key.second > rhs_key.second);
  };
  std::ostringstream line;
  line << "tt_state line";
  std::uint32_t plies = 0;
  std::string end = "max_plies";
  while (plies < max_plies) {
    const MovePicker picker{n};
    if (picker.size() == 0) {
      end = "no_moves";
      break;
    }
    const bool or_node = n.GetNodeType() == NodeType::kOrNode;
    std::optional<Move> best;
    tt::SearchResult best_result{};
    for (const auto& ext : picker) {
      if (n.RepetitionStartOrInferiorAfter(ext.move)) {
        if (plies == 0) {
          std::ostringstream child;
          child << "tt_state child move=" << ext.move << " repetition=1";
          lines.push_back(child.str());
        }
        continue;
      }
      n.DoMove(ext.move);
      const auto [result, hit] = lookup(n);
      n.UndoMove();
      if (plies == 0) {
        std::ostringstream child;
        child << "tt_state child move=" << ext.move << ' ' << describe(result, hit);
        lines.push_back(child.str());
      }
      if (hit && (!best || better(or_node, result, best_result))) {
        best = ext.move;
        best_result = result;
      }
    }
    // rootの初手はTTより探索のroot候補を優先する。探索中の子はTTに書き戻されていないことがある。
    if (plies == 0 && !root_results.empty()) {
      best.reset();
      for (const auto& [move, result] : root_results) {
        if (!best || better(or_node, result, best_result)) {
          best = move;
          best_result = result;
        }
      }
    }
    if (!best) {
      end = "tt_miss";
      break;
    }
    line << ' ' << *best << '(' << best_result.Pn() << '/' << best_result.Dn() << ')';
    n.DoMove(*best);
    ++plies;
  }
  while (n.GetDepth() > 0) {
    n.UndoMove();
  }
  line << " plies=" << plies << " end=" << end;
  lines.push_back(line.str());
  return lines;
}

}  // namespace komori::search
