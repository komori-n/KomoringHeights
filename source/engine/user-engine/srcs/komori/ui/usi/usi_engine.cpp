#include <algorithm>
#include <cstdlib>
#include <limits>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <thread.h>

#include "komori/search/engine/crash_context.hpp"
#include "komori/search/engine/komoring_heights.hpp"
#include "komori/search/params/thread_initialization.hpp"
#include "komori/search/pv/budget/work_budget.hpp"
#include "komori/shogi/guess_node_type.hpp"
#include "komori/shogi/typedefs.hpp"
#include "komori/tt/entry.hpp"
#include "komori/ui/usi/user_command_options.hpp"
#include "komori/ui/usi/usi_format.hpp"
#include "komori/ui/usi/usi_options.hpp"
#include "komori/ui/usi/usi_serializer.hpp"

#if defined(USER_ENGINE)

// USI プロセスの共有状態をコマンドごとに更新し、16 進エスケープの下位 4 bit を直接取り出す。
// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,cppcoreguidelines-avoid-non-const-global-variables)
namespace {
komori::search::KomoringHeights g_searcher;
komori::search::EngineOption g_option;
std::optional<komori::ui::usi::UsiSerializer> g_interface;
// USI側はmain完了待機後に書き、既存start_searchingのmutex/CVでmain workerへ公開する。
std::optional<komori::ui::usi::PvReplayOption> g_pending_replay;
komori::NodeType g_root_node_type = komori::NodeType::kOrNode;

using komori::ui::usi::FormatCrashLogOption;
using komori::ui::usi::Mate1ScanOption;
using komori::ui::usi::ParseMate1ScanOption;
using komori::ui::usi::WriteJsonString;

void WriteJsonStringArray(std::ostream& os, const std::vector<std::string>& values) {
  os << '[';
  for (std::size_t i = 0; i < values.size(); ++i) {
    if (i > 0) {
      os << ',';
    }
    WriteJsonString(os, values[i]);
  }
  os << ']';
}

std::vector<std::string> Mate1Moves(Position& pos) {
  std::vector<std::string> mate_moves;
  for (const auto& ext_move : MoveList<LEGAL_ALL>(pos)) {
    const Move move = ext_move.move;
    if (!pos.gives_check(move)) {
      continue;
    }

    StateInfo child_state;
    pos.do_move(move, child_state, true);
    const bool is_mate = pos.is_mated();
    pos.undo_move(move);
    if (is_mate) {
      mate_moves.push_back(USI::move(move));
    }
  }
  return mate_moves;
}

std::size_t CountLegalMoves(Position& pos) {
  std::size_t legal_moves = 0;
  for (const auto& ext_move : MoveList<LEGAL_ALL>(pos)) {
    (void)ext_move;
    ++legal_moves;
  }
  return legal_moves;
}

void WriteLegalMoveDiagnostics(std::ostream& os, Position& pos, std::uint32_t show) {
  os << '[';
  std::uint32_t shown = 0;
  for (const auto& ext_move : MoveList<LEGAL_ALL>(pos)) {
    if (shown >= show) {
      break;
    }

    const Move move = ext_move.move;
    const bool gives_check = pos.gives_check(move);
    StateInfo child_state;
    pos.do_move(move, child_state, gives_check);
    const bool child_mated = pos.is_mated();
    const auto child_legal = CountLegalMoves(pos);
    const auto child_mate1_moves = Mate1Moves(pos);
    pos.undo_move(move);

    if (shown > 0) {
      os << ',';
    }
    os << "{\"move\":";
    WriteJsonString(os, USI::move(move));
    os << ",\"gives_check\":" << (gives_check ? "true" : "false")
       << ",\"child_mated\":" << (child_mated ? "true" : "false") << ",\"child_legal\":" << child_legal
       << ",\"child_mate1\":";
    WriteJsonStringArray(os, child_mate1_moves);
    os << '}';
    ++shown;
  }
  os << ']';
}

std::string RunMate1Scan(Position& pos, const Mate1ScanOption& option) {
  const auto mate1_moves = Mate1Moves(pos);
  const auto legal_moves = CountLegalMoves(pos);
  const auto shown_legal_moves = std::min<std::size_t>(legal_moves, option.show);

  std::ostringstream os;
  os << R"({"schema":"kh_user_mate1_scan.v1","type":"mate1_scan","sfen":)";
  WriteJsonString(os, pos.sfen());
  os << ",\"side_to_move\":";
  WriteJsonString(os, pos.side_to_move() == BLACK ? "black" : "white");
  os << ",\"legal_count\":" << legal_moves << ",\"mate1_count\":" << mate1_moves.size() << ",\"mate1_moves\":";
  WriteJsonStringArray(os, mate1_moves);
  if (option.dump_legal) {
    os << ",\"shown_legal_count\":" << shown_legal_moves << ",\"legal_moves\":";
    WriteLegalMoveDiagnostics(os, pos, option.show);
  }
  os << '}';
  return os.str();
}

}  // namespace

void user_test(Position& pos, std::istringstream& is) {  // NOLINT(misc-use-internal-linkage)
  std::string command;
  is >> command;
  if (command == "pv_work_limits") {
    const auto* text = komori::search::DiagnosticText(g_option.diag.pv_work_limits);
    const komori::search::PvWorkBudget::Config config{text ? text : ""};
    sync_cout << "info string " << config.Json() << sync_endl;
  } else if (command == "mate1_scan") {
    Mate1ScanOption option;
    std::string error;
    if (!ParseMate1ScanOption(is, option, error)) {
      sync_cout << "info string mate1_scan error: " << error << sync_endl;
      return;
    }
    sync_cout << RunMate1Scan(pos, option) << sync_endl;
  } else if (command == "pv_capture_post") {
    std::string path, extra, message;
    if (!(is >> path) || (is >> extra)) {
      sync_cout << "info string pv_capture_post error: expected one path" << sync_endl;
      return;
    }
    if (!g_interface || !Threads.search_finished()) {
      sync_cout << "info string pv_capture_post error: search must be finished; use wait" << sync_endl;
      return;
    }
    const bool saved = g_searcher.CapturePostPvFixture(path, &message);
    sync_cout << "info string pv_capture_post " << (saved ? "saved " : "error: ") << message << sync_endl;
  } else if (command == "pv_replay") {
    komori::ui::usi::PvReplayOption option;
    std::string error;
    if (!komori::ui::usi::ParsePvReplayOption(is, option, error) || !g_interface || Threads.empty()) {
      sync_cout << "info string pv_replay error: " << (error.empty() ? "expected isready while idle" : error)
                << sync_endl;
      return;
    }
    // 通常goと同じidle待機を使い、plain is_searchingの非同期読取で判定しない。
    // busyな無限goには先にstopが必要。再生開始後はUSI loopへ戻り、新stop/quitを受信できる。
    Threads.main()->wait_for_search_finished();
    g_pending_replay = std::move(option);
    Threads.stop = false;
    Threads.main()->start_searching();
  } else if (command == "tt_dump") {
    std::string extra;
    if (is >> extra) {
      sync_cout << "info string tt_dump error: unexpected argument " << extra << sync_endl;
      return;
    }
    if (!g_interface) {
      sync_cout << "info string tt_dump error: isready has not completed" << sync_endl;
      return;
    }
    if (!Threads.search_finished()) {
      sync_cout << "info string tt_dump error: search is still running" << sync_endl;
      return;
    }
    if (!g_searcher.OutputTtDump(pos)) {
      sync_cout << "info string tt_dump error: search result is not available" << sync_endl;
    }
  } else if (command == "tt_load") {
    // isready後のidle時だけ受け付ける。読込後にisreadyを送るとTTは消える。
    std::string path, extra, message;
    if (!(is >> path) || (is >> extra)) {
      sync_cout << "info string tt_load error: expected one path" << sync_endl;
      return;
    }
    if (!g_interface || !Threads.search_finished()) {
      sync_cout << "info string tt_load error: expected isready while idle" << sync_endl;
      return;
    }
    const bool loaded = g_searcher.LoadTerminalFixture(path, &message);
    sync_cout << "info string tt_load " << (loaded ? "loaded " : "error: ") << message << sync_endl;
  } else if (command == "tt_state") {
    std::uint32_t max_plies = 32;
    std::string extra;
    if ((is >> std::ws, !is.eof() && !(is >> max_plies)) || (is >> extra)) {
      sync_cout << "info string tt_state error: expected [max_plies]" << sync_endl;
      return;
    }
    if (!g_interface || !Threads.search_finished()) {
      sync_cout << "info string tt_state error: expected isready while idle" << sync_endl;
      return;
    }
    for (const auto& line : g_searcher.DescribeTtState(pos, max_plies)) {
      sync_cout << "info string " << line << sync_endl;
    }
  } else {
    sync_cout << "info string user commands: mate1_scan [show N] [dump_legal 0|1|false|true]; tt_dump"
              << "; tt_load <path>; tt_state [max_plies]; pv_work_limits; pv_capture_post <path>; pv_replay"
              << sync_endl;
  }
}

void USI::extra_option(USI::OptionsMap& o) {
  komori::search::InstallCrashLogHandler();
  komori::ui::usi::InitializeMap(o);
}

void Search::init() {}

void Search::clear() {
  komori::search::SetCrashLogPhase("clear");
  Threads.main()->wait_for_search_finished();
  Threads.clear();

  std::vector<std::string> warnings;
  const auto maybe_option = komori::ui::usi::ParseEngineOption(Options, &warnings);
  for (const auto& warning : warnings) {
    sync_cout << "info string warning: " << warning << sync_endl;
  }
  if (maybe_option.has_value()) {
    g_option = *maybe_option;
  } else {
    sync_cout << "usi info ERROR! : Invalid option" << sync_endl;
    std::this_thread::sleep_for(std::chrono::seconds{1});
    std::terminate();
  }
  g_interface.emplace([](const std::string& str) { sync_cout << str << sync_endl; });
  g_searcher.Init(g_option);
  komori::search::SetCrashLogOption(FormatCrashLogOption(g_option, g_root_node_type));
}

// USI の isready 処理で Search::clear() が g_interface を初期化してから呼び出す。
// NOLINTBEGIN(bugprone-unchecked-optional-access)
void MainThread::search() {
  if (g_pending_replay) {
    const auto request = std::move(*g_pending_replay);
    g_pending_replay.reset();  // エラー復帰後も次の通常goへ再生要求を残さない。
    komori::search::SetCrashLogPhase("pv replay");
    sync_cout << "info string pv_replay phase=restore" << sync_endl;
    std::string error;
    auto replay_option = g_option;
    if (!komori::search::KomoringHeights::ReplayPvFixture(request.path, *g_interface, &error, request.diagnostics,
                                                          &Threads.stop, &replay_option, request.final_continuation)) {
      sync_cout << "info string pv_replay error: " << error << sync_endl;
    }
    komori::search::SetCrashLogPhase("idle");
    return;  // 通常goのslave起動・古いbestmoveのOnSearchEndを通さない。
  }
  komori::search::SetCrashLogPhase("main search start");
  komori::search::SetCrashLogRoot(rootPos.sfen(rootPos.game_ply()));
  komori::search::SetCrashLogPv("none");

  const bool started_by_go_mate = Search::Limits.mate != 0;
  g_interface->SetMateSearch(started_by_go_mate);

  std::vector<std::atomic_uint64_t*> node_counters;
  node_counters.reserve(Threads.size());
  for (Thread* th : Threads) {
    node_counters.push_back(&th->nodes);
  }

  g_root_node_type = komori::GuessNodeType(rootPos, g_option.root_is_and_node_if_checked);
  const auto node_limit = Search::Limits.nodes == 0 ? std::numeric_limits<std::uint64_t>::max() : Search::Limits.nodes;
  auto search_option = g_option;
  search_option.node_limit = node_limit;
  komori::search::SetCrashLogOption(FormatCrashLogOption(search_option, g_root_node_type));
  const bool is_invalid_root = (g_root_node_type == komori::NodeType::kAndNode && !rootPos.in_check());
  if (!is_invalid_root) {
    komori::search::SetCrashLogPhase("main search running");
    if (g_option.diag.pv_capture_version == "5") {
      g_searcher.SetFixtureHistory(Threads.main()->game_root_sfen, Threads.main()->moves_from_game_root);
    }
    g_searcher.NewSearch(rootPos, *g_interface, node_counters, Threads.stop, node_limit);
    Threads.start_searching();
    Thread::search();
    Threads.wait_for_search_finished();
    // 全threadの停止後だけTTを走査する。最終応答の後なので応答時間は変わらない。
    g_searcher.CaptureTerminalFixture();
  } else {
    sync_cout << "info string ERROR! : The root position is not valid" << sync_endl;
    komori::search::SearchState info{};
    info.node_state = komori::NodeState::kDisproven;
    g_interface->OutputResult(info, {});
  }

  while (!started_by_go_mate && !Threads.stop && Search::Limits.infinite) {
    Tools::sleep(1);
  }

  g_interface->OnSearchEnd();
  komori::search::SetCrashLogPhase("idle");
}
// NOLINTEND(bugprone-unchecked-optional-access)

void Thread::search() {
  komori::search::InitializeThread(id());
  komori::search::SetCrashLogPhase("thread search");
  g_searcher.Search(rootPos, id());
}
// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,cppcoreguidelines-avoid-non-const-global-variables)

#endif  // USER_ENGINE
