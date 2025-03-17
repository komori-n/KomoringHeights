#include "komoring_heights.hpp"
#include "path_keys.hpp"
#include "thread_initialization.hpp"
#include "typedefs.hpp"
#include "usi_support.hpp"

#if defined(USER_ENGINE)

namespace {
komori::KomoringHeights g_searcher;
std::optional<komori::UsiSerializer> g_usi_serializer;
komori::EngineOption g_option;
std::atomic_bool g_path_key_init_flag;

komori::NodeState g_search_result = komori::NodeState::kUnknown;
bool g_root_is_and_node_if_checked = false;
bool g_is_root_or_node = false;

/// 局面が OR node っぽいかどうかを調べる。困ったら OR node として処理する。
bool IsPosOrNode(const Position& root_pos) {
  const Color us = root_pos.side_to_move();
  const Color them = ~us;

  if (root_pos.king_square(us) == SQ_NB) {
    return true;
  } else if (root_pos.king_square(them) == SQ_NB) {
    return false;
  }

  if (root_pos.in_check() && g_root_is_and_node_if_checked) {
    return false;
  }
  return true;
}

enum class LoseKind {
  kTimeout,
  kNoMate,
  kMate,
};

void PrintResult(bool is_mate_search, LoseKind kind, const std::string& pv_moves = "resign") {
  if (is_mate_search) {
    switch (kind) {
      case LoseKind::kTimeout:
        sync_cout << "checkmate timeout" << sync_endl;
        break;
      case LoseKind::kNoMate:
        sync_cout << "checkmate nomate" << sync_endl;
        break;
      default:
        sync_cout << "checkmate " << pv_moves << sync_endl;
    }
  } else {
    // `KomoringHeights::Search()` 内で出力しているはずなので、ここでは何もする必要がない。
  }
}
}  // namespace

// USI拡張コマンド"user"が送られてくるとこの関数が呼び出される。実験に使ってください。
void user_test(Position& pos, std::istringstream& is) {}

// USIに追加オプションを設定したいときは、この関数を定義すること。
// USI::init()のなかからコールバックされる。
void USI::extra_option(USI::OptionsMap& o) {
  komori::InitializeMap(o);

  o["RootIsAndNodeIfChecked"] << Option(true);
}

// 起動時に呼び出される。時間のかからない探索関係の初期化処理はここに書くこと。
void Search::init() {}

// isreadyコマンドの応答中に呼び出される。時間のかかる処理はここに書くこと。
void Search::clear() {
  Threads.main()->wait_for_search_finished();
  Threads.clear();

  if (!g_path_key_init_flag) {
    g_path_key_init_flag = true;
    komori::PathKeyInit();
  }
  if (const auto maybe_engine_option = komori::ParseEngineOption(Options)) {
    g_option = *maybe_engine_option;
  } else {
    sync_cout << "usi info Error! : Invalid engine option" << sync_endl;
    std::this_thread::sleep_for(std::chrono::seconds(1));
    std::terminate();
  }
  g_root_is_and_node_if_checked = komori::ReadInteger<bool>(Options, "RootIsAndNodeIfChecked");

  g_usi_serializer.emplace([](const std::string& s) { sync_cout << s << sync_endl; });
  g_searcher.Init(g_option, &*g_usi_serializer);
}

// 探索開始時に呼び出される。
// この関数内で初期化を終わらせ、slaveスレッドを起動してThread::search()を呼び出す。
// そのあとslaveスレッドを終了させ、ベストな指し手を返すこと。
void MainThread::search() {
  // `go mate` で探索開始したときは true、`go` で探索開始したときは false
  const bool is_mate_search = Search::Limits.mate != 0;
  g_is_root_or_node = IsPosOrNode(rootPos);

  const komori::Node node{rootPos, g_is_root_or_node};
  g_searcher.NewSearch(node);
  Threads.start_searching();
  Thread::search();
  Threads.wait_for_search_finished();

  Move best_move = MOVE_NONE;
  if (g_search_result == komori::NodeState::kProven) {
    auto best_moves = g_searcher.BestMoves();
    PrintResult(is_mate_search, LoseKind::kMate, USI::move(best_moves));

    if (!best_moves.empty()) {
      best_move = best_moves[0];
    }
  } else {
    if (g_search_result == komori::NodeState::kDisproven || g_search_result == komori::NodeState::kRepetition) {
      PrintResult(is_mate_search, LoseKind::kNoMate);
    } else {
      PrintResult(is_mate_search, LoseKind::kTimeout);
    }
  }

  if (Search::Limits.mate == 0) {
    // "go infinite"に対してはstopが送られてくるまで待つ。
    while (!Threads.stop && Search::Limits.infinite) {
      Tools::sleep(1);
    }
    if (best_move == MOVE_NONE) {
      sync_cout << "bestmove resign" << sync_endl;
    } else {
      sync_cout << "bestmove " << best_move << sync_endl;
    }
    return;
  }
}

// 探索本体。並列化している場合、ここがslaveのエントリーポイント。
void Thread::search() {
  const komori::Node node{rootPos, g_is_root_or_node};
  komori::InitializeThread(id(), Threads.size());
  const auto result = g_searcher.Search(node);
  g_searcher.Stop();
  if (id() == 0) {
    g_search_result = result;
  }
}

#endif  // USER_ENGINE
