#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <limits>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <emscripten/emscripten.h>
#include <emscripten/eventloop.h>

#include "bitboard.h"
#include "evaluate.h"
#include "komori/shogi/guess_node_type.hpp"
#include "misc.h"
#include "position.h"
#include "search.h"
#include "thread.h"
#include "usi.h"

// These entry points are shared with the native USI loop in source/usi.cpp.
void is_ready_cmd(Position&, StateListPtr&);
void position_cmd(Position&, std::istringstream&, StateListPtr&);
void setoption_cmd(std::istringstream&);
void go_cmd(const Position&, std::istringstream&, StateListPtr&, bool);

namespace {
constexpr std::size_t kMaxCommandBytes = 65536;
constexpr std::size_t kMaxPendingCommands = 256;
// 公開するUSIオプションの範囲。wasm/engine.jsonとMakefileのメモリ設定と揃える(tests/python/test_wasm_module_options.py)。
// 置換表は1回の連続確保なので、wasm32の最大メモリ(4 GiB)から探索スタックなどの余裕を引いた値を上限にする。
constexpr std::uint64_t kHashMinMb = 16;
constexpr std::uint64_t kHashDefaultMb = 256;
constexpr std::uint64_t kHashMaxMb = 2000;
// pthread poolは8本で、Threads=nのときの常駐pthreadは制御・タイマーの2本とn本の探索threadである。
constexpr std::uint64_t kThreadsMax = 4;

bool number(const std::string& text, std::uint64_t low, std::uint64_t high) {
  std::uint64_t value = 0;
  const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
  return !text.empty() && result.ec == std::errc{} && result.ptr == text.data() + text.size() && value >= low &&
         value <= high;
}

std::vector<std::string> words(const std::string& text) {
  std::istringstream input{text};
  std::vector<std::string> result;
  for (std::string token; input >> token;) {
    result.push_back(std::move(token));
  }
  return result;
}

bool is_stop_command(const std::string& line) {
  const auto start = line.find_first_not_of(" \t\v\f");
  if (start == std::string::npos) {
    return false;
  }
  const auto end = line.find_first_of(" \t\v\f", start);
  return line.compare(start, end - start, "stop") == 0 || line.compare(start, end - start, "gameover") == 0;
}

// Validate the layout before Position::set(), which assumes trusted SFEN input.
bool valid_sfen(const std::vector<std::string>& parts) {
  if (parts.size() < 6 || parts[1] != "sfen" || (parts[3] != "b" && parts[3] != "w") || !number(parts[5], 1, 1000000)) {
    return false;
  }
  constexpr const char* kPieces = "PLNSGBRK";
  constexpr std::array<int, 8> kMaximum{18, 4, 4, 4, 4, 2, 2, 2};
  std::array<int, 8> counts{};
  std::array<int, 2> kings{};
  int rows = 1, columns = 0;
  bool promoted = false;
  for (const char c : parts[2]) {
    if (c == '/') {
      if (columns != 9 || promoted || rows == 9) {
        return false;
      }
      ++rows;
      columns = 0;
    } else if (c >= '1' && c <= '9') {
      if (promoted) {
        return false;
      }
      columns += c - '0';
    } else if (c == '+') {
      if (promoted) {
        return false;
      }
      promoted = true;
    } else {
      const auto index = std::string{kPieces}.find(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
      if (index == std::string::npos || (promoted && (index == 4 || index == 7))) {
        return false;
      }
      if (++counts[index] > kMaximum[index]) {
        return false;
      }
      if (index == 7 && ++kings[std::islower(static_cast<unsigned char>(c)) ? 1 : 0] > 1) {
        return false;
      }
      promoted = false;
      ++columns;
    }
    if (columns > 9) {
      return false;
    }
  }
  if (rows != 9 || columns != 9 || promoted) {
    return false;
  }
  if (parts[4] != "-") {
    std::array<bool, 16> seen{};
    unsigned amount = 0;
    for (char c : parts[4]) {
      if (c >= '0' && c <= '9') {
        if (amount > 18 || (amount == 0 && c == '0')) {
          return false;
        }
        amount = amount * 10 + c - '0';
        continue;
      }
      const auto index = std::string{kPieces}.find(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
      if (index == std::string::npos || index == 7 || amount > 18) {
        return false;
      }
      const auto key = index + (std::islower(static_cast<unsigned char>(c)) ? 8 : 0);
      if (seen[key]) {
        return false;
      }
      seen[key] = true;
      counts[index] += amount ? amount : 1;
      if (counts[index] > kMaximum[index]) {
        return false;
      }
      amount = 0;
    }
    if (amount) {
      return false;
    }
  }
  return parts.size() == 6 || parts[6] == "moves";
}

bool valid_move_text(const std::string& move) {
  if (move.size() != 4 && move.size() != 5) {
    return false;
  }
  const auto square = [](char file, char rank) { return file >= '1' && file <= '9' && rank >= 'a' && rank <= 'i'; };
  if (!square(move[2], move[3])) {
    return false;
  }
  if (move[1] == '*') {
    return move.size() == 4 && std::string{"PLNSGBR"}.find(move[0]) != std::string::npos;
  }
  return square(move[0], move[1]) && (move.size() == 4 || move[4] == '+');
}

bool valid_position(const std::vector<std::string>& parts) {
  std::size_t moves_index;
  Position test_position;
  StateList test_states(1);
  if (parts.size() >= 2 && parts[1] == "startpos") {
    if (parts.size() > 2 && parts[2] != "moves") {
      return false;
    }
    test_position.set_hirate(&test_states.back(), Threads.main());
    moves_index = 3;
  } else {
    if (!valid_sfen(parts)) {
      return false;
    }
    const std::string sfen = parts[2] + " " + parts[3] + " " + parts[4] + " " + parts[5];
    test_position.set(sfen, &test_states.back(), Threads.main());
    moves_index = 7;
  }
  const Color opposite = ~test_position.side_to_move();
  const Square opposite_king = test_position.king_square(opposite);
  if (opposite_king != SQ_NB && test_position.effected_to(test_position.side_to_move(), opposite_king)) {
    return false;
  }
  if (parts.size() > moves_index + 10000) {
    return false;
  }
  for (std::size_t i = moves_index; i < parts.size(); ++i) {
    if (!valid_move_text(parts[i])) {
      return false;
    }
    const Move move = USI::to_move(test_position, parts[i]);
    if (move == MOVE_NONE || move == MOVE_NULL || move == MOVE_RESIGN || move == MOVE_WIN ||
        (!is_drop(move) && type_of(test_position.piece_on(to_sq(move))) == KING)) {
      return false;
    }
    test_states.emplace_back();
    test_position.do_move(move, test_states.back());
  }
  const auto node_type = komori::GuessNodeType(test_position, true);
  const Color defender =
      node_type == komori::NodeType::kAndNode ? test_position.side_to_move() : ~test_position.side_to_move();
  return test_position.king_square(defender) != SQ_NB &&
         (node_type != komori::NodeType::kAndNode || test_position.in_check());
}

bool valid_go(const std::vector<std::string>& parts) {
  bool has_btime = false, has_wtime = false;
  for (std::size_t i = 1; i < parts.size(); ++i) {
    if (parts[i] == "infinite") {
      continue;
    }
    if (parts[i] == "mate") {
      if (i != 1 || ++i >= parts.size() || (parts[i] != "infinite" && !number(parts[i], 1, INT32_MAX))) {
        return false;
      }
      continue;
    }
    if (parts[i] == "nodes") {
      if (++i >= parts.size() || !number(parts[i], 0, INT64_MAX)) {
        return false;
      }
      continue;
    }
    if (parts[i] == "movetime") {
      if (++i >= parts.size() || !number(parts[i], 1, INT32_MAX)) {
        return false;
      }
      continue;
    }
    if (parts[i] == "btime" || parts[i] == "wtime" || parts[i] == "binc" || parts[i] == "winc" ||
        parts[i] == "byoyomi") {
      if (parts[i] == "btime") {
        has_btime = true;
      } else if (parts[i] == "wtime") {
        has_wtime = true;
      }
      if (++i >= parts.size() || !number(parts[i], 0, INT32_MAX)) {
        return false;
      }
      continue;
    }
    return false;
  }
  return has_btime == has_wtime;
}

// KH uses mate/movetime as its wall-clock limits; preserve normal USI clock bounds.
struct ClockLimit {
  std::string command;
  std::optional<std::uint64_t> milliseconds;
};

ClockLimit with_clock_limit(const std::string& line, const std::vector<std::string>& parts, Color side) {
  bool clock = false, explicit_limit = false;
  std::optional<std::uint64_t> explicit_milliseconds;
  std::uint64_t remaining[2]{}, increment[2]{}, byoyomi = 0;
  for (std::size_t i = 1; i < parts.size(); ++i) {
    // Mate searches retain the native final-PV grace policy.
    if (parts[i] == "mate") {
      return {line, std::nullopt};
    }
    if (parts[i] == "movetime") {
      explicit_limit = true;
      const auto& value = parts[++i];
      if (value != "infinite") {
        std::uint64_t ms = 0;
        std::from_chars(value.data(), value.data() + value.size(), ms);
        if (ms > 0) {
          explicit_milliseconds = ms;
        }
      }
      break;
    }
    if (parts[i] == "infinite") {
      explicit_limit = true;
      break;
    }
    if (parts[i] == "nodes") {
      ++i;
      continue;
    }
    const auto& key = parts[i];
    std::uint64_t value = 0;
    const auto& text = parts[++i];
    std::from_chars(text.data(), text.data() + text.size(), value);
    clock = true;
    if (key == "btime") {
      remaining[BLACK] = value;
    } else if (key == "wtime") {
      remaining[WHITE] = value;
    } else if (key == "binc") {
      increment[BLACK] = value;
    } else if (key == "winc") {
      increment[WHITE] = value;
    } else if (key == "byoyomi") {
      byoyomi = value;
    }
  }
  if (!clock || explicit_limit) {
    return {line, explicit_milliseconds};
  }
  const auto available = remaining[side] + increment[side] + byoyomi;
  const auto target = increment[side] + byoyomi + remaining[side] / 30;
  const auto limit = std::min<std::uint64_t>(INT32_MAX, std::max<std::uint64_t>(1, std::min(available, target)));
  return {line + " movetime " + std::to_string(limit), limit};
}

class Adapter {
 public:
  Adapter() : worker_{[this] { run(); }}, timer_worker_{[this] { run_timer(); }} {
    worker_.detach();
    timer_worker_.detach();
  }

  bool command(const std::string& line) {
    const auto tokens = words(line);
    if (tokens.empty() || line.find_first_of("\r\n") != std::string::npos) {
      return false;
    }
    // The dispatcher may be waiting for an earlier search; stop must remain responsive.
    if (tokens[0] == "stop" || tokens[0] == "quit" || tokens[0] == "gameover") {
      Threads.stop = true;
    }
    std::lock_guard<std::mutex> lock{mutex_};
    if (closing_) {
      return false;
    }
    // Repeat after locking so a concurrent search start cannot erase the only stop signal.
    if (tokens[0] == "stop" || tokens[0] == "quit" || tokens[0] == "gameover") {
      Threads.stop = true;
    }
    if (tokens[0] == "quit") {
      closing_ = true;
      queue_.clear();
    } else if (tokens[0] == "stop" || tokens[0] == "gameover") {
      // Keep a slot for one ordered stop after an already queued go.
      if (queue_.size() >= kMaxPendingCommands) {
        return true;
      }
    } else if (queue_.size() >= kMaxPendingCommands - 1) {
      return false;
    }
    queue_.push_back(line);
    cv_.notify_one();
    return true;
  }

 private:
  void cancel_timer() {
    std::lock_guard<std::mutex> lock{timer_mutex_};
    ++timer_generation_;
    deadline_.reset();
    timer_cv_.notify_one();
  }

  void arm_timer(std::chrono::steady_clock::time_point start, std::optional<std::uint64_t> milliseconds) {
    std::lock_guard<std::mutex> lock{timer_mutex_};
    ++timer_generation_;
    deadline_ =
        milliseconds
            ? std::optional{start +
                            std::chrono::milliseconds{static_cast<std::chrono::milliseconds::rep>(*milliseconds)}}
            : std::nullopt;
    timer_cv_.notify_one();
  }

  void run_timer() {
    std::unique_lock<std::mutex> lock{timer_mutex_};
    for (;;) {
      timer_cv_.wait(lock, [this] { return deadline_.has_value(); });
      const auto generation = timer_generation_;
      const auto deadline = *deadline_;
      if (timer_cv_.wait_until(lock, deadline, [this, generation] { return timer_generation_ != generation; })) {
        continue;
      }
      deadline_.reset();
      Threads.stop = true;
    }
  }

  void run() {
    char name[] = "kh";
    char* argv[] = {name, nullptr};
    CommandLine::init(1, argv);
    USI::init(Options);
    Options["USI_Hash"].overwrite(USI::Option(kHashDefaultMb, kHashMinMb, kHashMaxMb));
    Options["Threads"].overwrite(USI::Option(1, 1, kThreadsMax));
    Bitboards::init();
    Position::init();
    Search::init();
    Threads.set(1);
    Eval::init();
    Position position;
    StateListPtr states{new StateList(1)};
    bool ready = false;
    bool position_valid = false;
    while (true) {
      std::string line;
      {
        std::unique_lock<std::mutex> lock{mutex_};
        cv_.wait(lock, [this] { return !queue_.empty(); });
        line = std::move(queue_.front());
        queue_.pop_front();
      }
      auto args = words(line);
      if (args.empty()) {
        continue;
      }
      const auto& command = args[0];
      if (command == "quit") {
        Threads.stop = true;
        break;
      }
      if (command == "stop" || command == "gameover") {
        Threads.stop = true;
        continue;
      }
      if (command == "usi") {
        sync_cout << engine_info() << "option name USI_Hash type spin default " << kHashDefaultMb << " min "
                  << kHashMinMb << " max " << kHashMaxMb << "\n"
                  << "option name Threads type spin default 1 min 1 max " << kThreadsMax << "\n"
                  << "option name USI_Ponder type check default false\n"
                  << "option name MultiPV type spin default 1 min 1 max 1\n"
                  << "option name NodesLimit type spin default 0 min 0 max 2147483647\n"
                  << "option name PvInterval type spin default 1000 min 0 max 2147483647\n"
                  << "usiok" << sync_endl;
        continue;
      }
      if (command == "isready") {
        Threads.main()->wait_for_search_finished();
        is_ready_cmd(position, states);
        ready = true;
        position_valid = false;
        continue;
      }
      if (command == "usinewgame") {
        continue;
      }
      if (command == "setoption") {
        Threads.main()->wait_for_search_finished();
        if (args.size() != 5 || args[1] != "name" || args[3] != "value") {
          sync_cout << "info string invalid setoption" << sync_endl;
          continue;
        }
        const auto& key = args[2];
        const auto& value = args[4];
        const bool ok =
            (key == "USI_Ponder" && value == "false") || (key == "USI_Hash" && number(value, kHashMinMb, kHashMaxMb)) ||
            (key == "Threads" && number(value, 1, kThreadsMax)) || (key == "MultiPV" && number(value, 1, 1)) ||
            ((key == "NodesLimit" || key == "PvInterval") && number(value, 0, INT32_MAX));
        if (!ok) {
          sync_cout << "info string unsupported or invalid option" << sync_endl;
          continue;
        }
        if (key == "USI_Ponder") {
          continue;  // Unsupported pondering remains disabled.
        }
        std::istringstream input{line};
        std::string consumed_command;
        input >> consumed_command;
        setoption_cmd(input);
        continue;
      }
      if (command == "position") {
        Threads.main()->wait_for_search_finished();
        position_valid = ready && valid_position(args);
        if (!position_valid) {
          sync_cout << "info string invalid position" << sync_endl;
          continue;
        }
        std::istringstream input{line};
        std::string consumed_command;
        input >> consumed_command;
        position_cmd(position, input, states);
        Threads.main()->last_position_cmd_string = line;
        continue;
      }
      if (command == "go") {
        // A terminal response belongs to the preceding go until it has finished.
        Threads.main()->wait_for_search_finished();
        if (!ready || !position_valid || !valid_go(args)) {
          sync_cout << "info string invalid go or position" << sync_endl;
          if (args.size() > 1 && args[1] == "mate") {
            sync_cout << "checkmate timeout" << sync_endl;
          } else {
            sync_cout << "bestmove resign" << sync_endl;
          }
          continue;
        }
        Threads.main()->last_go_cmd_string = line;
        const auto limit = with_clock_limit(line, args, position.side_to_move());
        cancel_timer();
        const auto start = std::chrono::steady_clock::now();
        std::istringstream input{limit.command};
        std::string consumed_command;
        input >> consumed_command;
        go_cmd(position, input, states, false);
        {
          // start_thinking() clears Threads.stop. Preserve stops already queued behind
          // a command that may wait for this search to finish.
          std::lock_guard<std::mutex> lock{mutex_};
          if (closing_ || std::any_of(queue_.begin(), queue_.end(), is_stop_command)) {
            Threads.stop = true;
          }
        }
        arm_timer(start, limit.milliseconds);
        continue;
      }
      sync_cout << "info string unsupported command" << sync_endl;
    }
  }

  std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<std::string> queue_;
  bool closing_ = false;
  std::mutex timer_mutex_;
  std::condition_variable timer_cv_;
  std::uint64_t timer_generation_ = 0;
  std::optional<std::chrono::steady_clock::time_point> deadline_;
  std::thread worker_;
  std::thread timer_worker_;
};
}  // namespace

extern "C" EMSCRIPTEN_KEEPALIVE int kh_command(const char* text) {
  if (!text) {
    return 0;
  }
  const auto length = strnlen(text, kMaxCommandBytes + 1);
  if (length > kMaxCommandBytes) {
    return 0;
  }
  static const bool runtime_kept_alive = (emscripten_runtime_keepalive_push(), true);
  (void)runtime_kept_alive;
  static Adapter* adapter = new Adapter;
  return adapter->command(std::string{text, length}) ? 1 : 0;
}
