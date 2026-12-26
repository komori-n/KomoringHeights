// Copyright 2026 komori-n
/**
 * @file pv_mate1_scan.cpp
 */

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <regex>
#include <sstream>
#include <string>
#include <vector>

#include <bitboard.h>
#include <misc.h>
#include <position.h>
#include <thread.h>
#include <usi.h>

#include "komori/diagnostic/fixture_history.hpp"
#include "komori/search/engine/final_pv_validation.hpp"
#include "komori/shogi/guess_node_type.hpp"

namespace {

std::vector<std::string> SplitMoves(const std::string& moves) {
  std::istringstream iss{moves};
  std::vector<std::string> out;
  std::string move;
  while (iss >> move) {
    out.push_back(move);
  }
  return out;
}

// USI::to_move() は resign などの盤面に適用できない手も返すので、合法手の一覧と照合する。
Move ToLegalMove(const Position& pos, const std::string& text) {
  const Move move = USI::to_move(pos, text);
  return MoveList<LEGAL_ALL>{pos}.contains(move) ? move : MOVE_NONE;
}

int ToInt(const char* value) {
  return static_cast<int>(std::strtol(value, nullptr, 10));
}

void Usage(std::ostream& os, const char* argv0) {
  os << "usage: " << argv0
     << " --sfen SFEN --moves \"MOVE...\" [--start-ply N] [--max-ply N]"
        " [--attack-parity 0|1] [--show N] [--details] [--defense-details]"
        " [--dump-ply N] [--dump-legal] [--probe-current] [--jsonl] "
        "[--verify-pv] [--certified-terminal] [--report-unused] [--root-and-if-checked] [--print-schema]\n";
}

void PrintSchema() {
  std::cout << "{\"schema\":\"kh_mate1_scan.schema.v1\",\"output\":\"text|jsonl\","
               "\"jsonl_types\":[\"dump\",\"legal\",\"legal_remaining\",\"summary\","
               "\"miss\",\"defense_summary\",\"defense\",\"remaining_misses\"],"
               "\"probe_current_schema\":\"kh_mate1_scan.v1\","
               "\"probe_current_fields\":[\"schema\",\"type\",\"sfen\",\"side_to_"
               "move\","
               "\"legal_count\",\"mate1_count\",\"mate1_moves\"],"
               "\"summary_fields\":[\"type\",\"attack_plies_checked\","
               "\"mate1_positions\",\"missed_mate1\"],"
               "\"miss_fields\":[\"type\",\"ply\",\"pv_move\",\"mate1_moves\","
               "\"remaining\",\"previous\",\"previous_sfen\",\"sfen\"],"
               "\"legal_fields\":[\"type\",\"ply\",\"move\",\"gives_check\","
               "\"child_mated\",\"child_legal\",\"child_mate1\",\"child_legal_"
               "moves\"],"
               "\"verify_pv\":\"Validate legal moves, checks, repetition, and strict mate; --certified-terminal also "
               "admits certified capture mate; --report-unused adds the terminal attacker hand count.\","
               "\"exit_codes\":{\"0\":\"Scan completed, or metadata mode "
               "completed.\","
               "\"2\":\"Command-line usage error.\",\"3\":\"Illegal move in "
               "--moves or invalid PV in verify mode.\"}}"
            << "\n";
}

struct DefenseSummary {
  std::string move;
  std::vector<std::string> mate1_moves;
};

void WriteJsonString(std::ostream& os, const std::string& value) {
  os << '"';
  for (const unsigned char ch : value) {
    switch (ch) {
      case '"':
        os << "\\\"";
        break;
      case '\\':
        os << "\\\\";
        break;
      case '\b':
        os << "\\b";
        break;
      case '\f':
        os << "\\f";
        break;
      case '\n':
        os << "\\n";
        break;
      case '\r':
        os << "\\r";
        break;
      case '\t':
        os << "\\t";
        break;
      default:
        if (ch < 0x20) {
          constexpr char kHex[] = "0123456789abcdef";
          os << "\\u00" << kHex[ch >> 4] << kHex[ch & 0x0f];
        } else {
          os << static_cast<char>(ch);
        }
        break;
    }
  }
  os << '"';
}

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
      mate_moves.push_back(to_usi_string(move));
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

std::vector<DefenseSummary> AnalyzeDefenseMoves(const std::string& sfen) {
  Position pos;
  StateInfo state;
  pos.set(sfen, &state, Threads[0]);

  std::vector<DefenseSummary> summaries;
  for (const auto& ext_move : MoveList<LEGAL_ALL>(pos)) {
    const Move move = ext_move.move;
    const bool gives_check = pos.gives_check(move);
    StateInfo child_state;
    pos.do_move(move, child_state, gives_check);
    summaries.push_back(DefenseSummary{to_usi_string(move), Mate1Moves(pos)});
    pos.undo_move(move);
  }

  std::sort(summaries.begin(), summaries.end(), [](const DefenseSummary& lhs, const DefenseSummary& rhs) {
    if (lhs.mate1_moves.empty() != rhs.mate1_moves.empty()) {
      return lhs.mate1_moves.empty();
    }
    if (lhs.mate1_moves.size() != rhs.mate1_moves.size()) {
      return lhs.mate1_moves.size() < rhs.mate1_moves.size();
    }
    return lhs.move < rhs.move;
  });
  return summaries;
}

void WriteCurrentMate1Json(Position& pos) {
  const auto mate1_moves = Mate1Moves(pos);
  std::cout << "{\"schema\":\"kh_mate1_scan.v1\",\"type\":\"mate1_scan\",\"sfen\":";
  WriteJsonString(std::cout, pos.sfen());
  std::cout << ",\"side_to_move\":";
  WriteJsonString(std::cout, pos.side_to_move() == BLACK ? "black" : "white");
  std::cout << ",\"legal_count\":" << CountLegalMoves(pos) << ",\"mate1_count\":" << mate1_moves.size()
            << ",\"mate1_moves\":";
  WriteJsonStringArray(std::cout, mate1_moves);
  std::cout << "}\n";
}

void DumpLegalMoves(Position& pos, int limit, bool jsonl, std::size_t ply) {
  int shown = 0;
  int legal_count = 0;
  for (const auto& ext_move : MoveList<LEGAL_ALL>(pos)) {
    const Move move = ext_move.move;
    ++legal_count;
    if (shown >= limit) {
      continue;
    }

    const bool gives_check = pos.gives_check(move);
    StateInfo child_state;
    pos.do_move(move, child_state, gives_check);
    const bool child_mated = pos.is_mated();
    const auto child_mate1_moves = Mate1Moves(pos);
    std::vector<std::string> child_legal_moves;
    for (const auto& child_ext_move : MoveList<LEGAL_ALL>(pos)) {
      child_legal_moves.push_back(to_usi_string(child_ext_move.move));
    }
    pos.undo_move(move);

    if (jsonl) {
      std::cout << "{\"type\":\"legal\",\"ply\":" << ply << ",\"move\":";
      WriteJsonString(std::cout, to_usi_string(move));
      std::cout << ",\"gives_check\":" << (gives_check ? "true" : "false")
                << ",\"child_mated\":" << (child_mated ? "true" : "false")
                << ",\"child_legal\":" << child_legal_moves.size() << ",\"child_mate1\":";
      WriteJsonStringArray(std::cout, child_mate1_moves);
      if (child_legal_moves.size() <= 4) {
        std::cout << ",\"child_legal_moves\":";
        WriteJsonStringArray(std::cout, child_legal_moves);
      }
      std::cout << "}\n";
    } else {
      std::cout << "  legal " << to_usi_string(move) << " gives_check=" << (gives_check ? 1 : 0)
                << " child_mated=" << (child_mated ? 1 : 0) << " child_legal=" << child_legal_moves.size()
                << " child_mate1=";
      if (child_mate1_moves.empty()) {
        std::cout << "-";
      } else {
        for (std::size_t i = 0; i < child_mate1_moves.size(); ++i) {
          if (i > 0) {
            std::cout << ",";
          }
          std::cout << child_mate1_moves[i];
        }
      }
      if (child_legal_moves.size() <= 4) {
        std::cout << " child_legal_moves=";
        if (child_legal_moves.empty()) {
          std::cout << "-";
        } else {
          for (std::size_t i = 0; i < child_legal_moves.size(); ++i) {
            if (i > 0) {
              std::cout << ",";
            }
            std::cout << child_legal_moves[i];
          }
        }
      }
      std::cout << "\n";
    }
    ++shown;
  }
  if (legal_count > limit) {
    if (jsonl) {
      std::cout << "{\"type\":\"legal_remaining\",\"ply\":" << ply << ",\"count\":" << legal_count - limit << "}\n";
    } else {
      std::cout << "  legal_remaining=" << legal_count - limit << "\n";
    }
  }
}

// NOLINTNEXTLINE(whitespace/comments)
}  // namespace

int main(int argc, char** argv) {
  std::string sfen;
  std::string moves_text;
  std::string history_text;
  bool history_supplied = false;
  bool verify_history = false;
  int start_ply = 0;
  int max_ply = -1;
  int attack_parity = 0;
  int show = 20;
  int dump_ply = -1;
  bool details = false;
  bool defense_details = false;
  bool dump_legal = false;
  bool probe_current = false;
  bool jsonl = false;
  bool print_schema = false;
  bool verify_pv = false;
  bool certified_terminal = false;
  bool report_unused = false;
  bool root_and_if_checked = false;

  for (int i = 1; i < argc; ++i) {
    const std::string arg{argv[i]};
    auto require_value = [&](const char* name) -> const char* {
      if (i + 1 >= argc) {
        std::cerr << "missing value for " << name << "\n";
        Usage(std::cerr, argv[0]);
        std::exit(2);
      }
      return argv[++i];
    };

    if (arg == "--sfen") {
      sfen = require_value("--sfen");
    } else if (arg == "--moves") {
      moves_text = require_value("--moves");
    } else if (arg == "--history") {
      history_text = require_value("--history");
      history_supplied = true;
    } else if (arg == "--verify-history") {
      verify_history = true;
    } else if (arg == "--start-ply") {
      start_ply = ToInt(require_value("--start-ply"));
    } else if (arg == "--max-ply") {
      max_ply = ToInt(require_value("--max-ply"));
    } else if (arg == "--attack-parity") {
      attack_parity = ToInt(require_value("--attack-parity"));
    } else if (arg == "--show") {
      show = ToInt(require_value("--show"));
    } else if (arg == "--dump-ply") {
      dump_ply = ToInt(require_value("--dump-ply"));
    } else if (arg == "--details") {
      details = true;
    } else if (arg == "--defense-details") {
      defense_details = true;
    } else if (arg == "--dump-legal") {
      dump_legal = true;
    } else if (arg == "--probe-current") {
      probe_current = true;
    } else if (arg == "--verify-pv") {
      verify_pv = true;
    } else if (arg == "--certified-terminal") {
      certified_terminal = true;
    } else if (arg == "--report-unused") {
      report_unused = true;
    } else if (arg == "--root-and-if-checked") {
      root_and_if_checked = true;
    } else if (arg == "--jsonl") {
      jsonl = true;
    } else if (arg == "--print-schema") {
      print_schema = true;
    } else if (arg == "--help" || arg == "-h") {
      Usage(std::cout, argv[0]);
      return 0;
    } else {
      std::cerr << "unknown argument: " << arg << "\n";
      Usage(std::cerr, argv[0]);
      return 2;
    }
  }

  if (print_schema) {
    PrintSchema();
    return 0;
  }

  if (sfen.empty() || (!probe_current && !verify_history && moves_text.empty()) ||
      (history_supplied && !verify_pv && !verify_history) || (attack_parity != 0 && attack_parity != 1)) {
    Usage(std::cerr, argv[0]);
    return 2;
  }

  const auto moves = SplitMoves(moves_text);
  const std::size_t scan_limit =
      max_ply < 0 ? moves.size() : std::min<std::size_t>(moves.size(), static_cast<std::size_t>(max_ply));

  CommandLine::init(argc, argv);
  USI::init(Options);
  Bitboards::init();
  Position::init();
  Threads.set(1);

  Position pos;
  const auto history = SplitMoves(history_text);
  if (history.size() > 4096) {
    std::cerr << "history too long\n";
    Threads.set(0);
    return 3;
  }
  std::vector<StateInfo> history_states(history.size() + 1);
  std::atomic_uint64_t history_nodes{0};
  pos.set(sfen, &history_states[0], Threads[0]);
  pos.set_nodes(&history_nodes);
  const std::regex usi_history{"([1-9][a-i][1-9][a-i]\\+?|[PLNSGBR]\\*[1-9][a-i])"};
  for (std::size_t i = 0; i < history.size(); ++i) {
    if (!std::regex_match(history[i], usi_history)) {
      std::cerr << "invalid history move\n";
      Threads.set(0);
      return 3;
    }
    const auto move = ToLegalMove(pos, history[i]);
    if (move == MOVE_NONE) {
      std::cerr << "illegal history move\n";
      Threads.set(0);
      return 3;
    }
    pos.do_move(move, history_states[i + 1]);
    if (const auto reason = komori::diagnostic::FourfoldReason(pos)) {
      std::cerr << "invalid history: " << reason << "\n";
      Threads.set(0);
      return 3;
    }
  }
  if (verify_history) {
    std::cout << "valid history " << pos.sfen(pos.game_ply()) << "\n";
    Threads.set(0);
    return 0;
  }

  if (verify_pv) {
    if (moves.empty() || moves.size() >= komori::kMaxDepthFromRoot) {
      std::cerr << "invalid PV length\n";
      Threads.set(0);
      return 3;
    }
    const auto type = komori::GuessNodeType(pos, root_and_if_checked);
    auto node = std::make_unique<komori::Node>(pos, type);
    komori::MovesFromRoot line;
    const std::regex usi_move{"([1-9][a-i][1-9][a-i]\\+?|[PLNSGBR]\\*[1-9][a-i])"};
    for (const auto& text : moves) {
      if (!std::regex_match(text, usi_move)) {
        std::cerr << "invalid USI move\n";
        Threads.set(0);
        return 3;
      }
      const Move move = ToLegalMove(pos, text);
      if (move == MOVE_NONE) {
        std::cerr << "illegal PV move\n";
        Threads.set(0);
        return 3;
      }
      line.Push(move);
      node->DoMove<komori::kSkipRepetitionJudge>(move);
      if (const auto reason = history_supplied ? komori::diagnostic::FourfoldReason(pos) : nullptr) {
        std::cerr << "invalid PV: " << reason << "\n";
        Threads.set(0);
        return 3;
      }
    }
    const auto actual_unused = komori::Count(node->OrHand());
    for (std::size_t i = 0; i < moves.size(); ++i) {
      node->UndoMove<komori::kSkipRepetitionJudge>();
    }
    std::string error;
    const auto terminal = komori::diagnostic::VerifyFinalPv(
        *node, line, certified_terminal, [&] { return !history_supplied || !komori::diagnostic::FourfoldReason(pos); },
        &error);
    using komori::diagnostic::FinalPvTerminal;
    if (terminal == FinalPvTerminal::kStrict) {
      std::cout << "valid strict mate\n";
    } else if (terminal == FinalPvTerminal::kImmediate) {
      std::cout << "valid certified capture mate immediate\n";
    } else if (terminal == FinalPvTerminal::kDescendingLongEffect) {
      std::cout << "valid certified capture mate descending_long_effect\n";
    } else if (terminal == FinalPvTerminal::kActualCaptureTree) {
      std::cout << "valid certified capture mate actual_capture_tree\n";
    } else if (terminal == FinalPvTerminal::kReturnRule) {
      std::cout << "valid certified capture mate return_rule\n";
    } else {
      std::cout << "invalid PV: " << error << "\n";
    }
    if (report_unused && terminal != FinalPvTerminal::kInvalid) {
      std::cout << "unused " << static_cast<unsigned>(actual_unused) << "\n";
    }
    Threads.set(0);
    return terminal == FinalPvTerminal::kStrict || terminal == FinalPvTerminal::kImmediate ||
                   terminal == FinalPvTerminal::kDescendingLongEffect ||
                   terminal == FinalPvTerminal::kActualCaptureTree || terminal == FinalPvTerminal::kReturnRule
               ? 0
               : 3;
  }

  std::vector<StateInfo> pv_states(moves.size() + 1);
  if (probe_current) {
    for (std::size_t ply = 0; ply < moves.size(); ++ply) {
      const Move move = ToLegalMove(pos, moves[ply]);
      if (move == MOVE_NONE) {
        std::cerr << "illegal_move ply=" << ply << " move=" << moves[ply] << "\n";
        Threads.set(0);
        return 3;
      }
      const bool gives_check = pos.gives_check(move);
      pos.do_move(move, pv_states[ply], gives_check);
    }
    WriteCurrentMate1Json(pos);
    Threads.set(0);
    return 0;
  }

  struct Miss {
    std::size_t ply;
    std::string pv_move;
    std::vector<std::string> mate_moves;
    std::string sfen;
    std::string previous_move;
    std::string previous_sfen;
    std::size_t remaining;
  };
  std::vector<Miss> misses;
  std::size_t checked = 0;
  std::size_t mate1_positions = 0;
  std::string previous_ply_sfen;

  for (std::size_t ply = 0; ply < scan_limit; ++ply) {
    const std::string current_sfen = pos.sfen();
    if (static_cast<int>(ply) == dump_ply) {
      if (jsonl) {
        std::cout << "{\"type\":\"dump\",\"ply\":" << ply << ",\"side_move\":";
        WriteJsonString(std::cout, moves[ply]);
        std::cout << ",\"sfen\":";
        WriteJsonString(std::cout, current_sfen);
        std::cout << "}\n";
      } else {
        std::cout << "dump ply=" << ply << " side_move=" << moves[ply] << " sfen=" << current_sfen << "\n";
      }
      if (dump_legal) {
        DumpLegalMoves(pos, show, jsonl, ply);
      }
    }
    const Move pv_move = ToLegalMove(pos, moves[ply]);
    if (pv_move == MOVE_NONE) {
      std::cerr << "illegal_pv_move ply=" << ply << " move=" << moves[ply] << "\n";
      Threads.set(0);
      return 3;
    }

    if (static_cast<int>(ply) >= start_ply && static_cast<int>(ply % 2) == attack_parity) {
      ++checked;
      std::vector<std::string> mate_moves = Mate1Moves(pos);

      if (!mate_moves.empty()) {
        ++mate1_positions;
        if (std::find(mate_moves.begin(), mate_moves.end(), moves[ply]) == mate_moves.end()) {
          const std::string previous_move = ply > 0 ? moves[ply - 1] : "";
          misses.push_back(
              Miss{ply, moves[ply], mate_moves, current_sfen, previous_move, previous_ply_sfen, moves.size() - ply});
        }
      }
    }

    const bool gives_check = pos.gives_check(pv_move);
    pos.do_move(pv_move, pv_states[ply], gives_check);
    previous_ply_sfen = current_sfen;
  }

  if (static_cast<std::size_t>(dump_ply) == scan_limit) {
    if (jsonl) {
      std::cout << "{\"type\":\"dump\",\"ply\":" << scan_limit << ",\"sfen\":";
      WriteJsonString(std::cout, pos.sfen());
      std::cout << "}\n";
    } else {
      std::cout << "dump ply=" << scan_limit << " sfen=" << pos.sfen() << "\n";
    }
    if (dump_legal) {
      DumpLegalMoves(pos, show, jsonl, scan_limit);
    }
  }

  if (jsonl) {
    std::cout << "{\"type\":\"summary\",\"attack_plies_checked\":" << checked
              << ",\"mate1_positions\":" << mate1_positions << ",\"missed_mate1\":" << misses.size() << "}\n";
  } else {
    std::cout << "attack_plies_checked=" << checked << " mate1_positions=" << mate1_positions
              << " missed_mate1=" << misses.size() << "\n";
  }
  for (std::size_t i = 0; i < misses.size() && static_cast<int>(i) < show; ++i) {
    if (jsonl) {
      std::cout << "{\"type\":\"miss\",\"ply\":" << misses[i].ply << ",\"pv_move\":";
      WriteJsonString(std::cout, misses[i].pv_move);
      std::cout << ",\"mate1_moves\":";
      WriteJsonStringArray(std::cout, misses[i].mate_moves);
      std::cout << ",\"remaining\":" << misses[i].remaining;
      if (details) {
        std::cout << ",\"previous\":";
        WriteJsonString(std::cout, misses[i].previous_move);
        if (!misses[i].previous_sfen.empty()) {
          std::cout << ",\"previous_sfen\":";
          WriteJsonString(std::cout, misses[i].previous_sfen);
        }
        std::cout << ",\"sfen\":";
        WriteJsonString(std::cout, misses[i].sfen);
      }
      std::cout << "}\n";
    } else {
      std::cout << "miss ply=" << misses[i].ply << " pv=" << misses[i].pv_move << " mate1=";
      for (std::size_t j = 0; j < misses[i].mate_moves.size(); ++j) {
        if (j > 0) {
          std::cout << ",";
        }
        std::cout << misses[i].mate_moves[j];
      }
      std::cout << "\n";
      if (details) {
        std::cout << "  previous=" << misses[i].previous_move << " remaining=" << misses[i].remaining << "\n";
        if (!misses[i].previous_sfen.empty()) {
          std::cout << "  previous_sfen=" << misses[i].previous_sfen << "\n";
        }
        std::cout << "  sfen=" << misses[i].sfen << "\n";
      }
    }
    if (details && defense_details && !misses[i].previous_sfen.empty()) {
      const auto defenses = AnalyzeDefenseMoves(misses[i].previous_sfen);
      std::size_t no_mate1_count = 0;
      for (const auto& defense : defenses) {
        if (defense.mate1_moves.empty()) {
          ++no_mate1_count;
        }
      }
      if (jsonl) {
        std::cout << "{\"type\":\"defense_summary\",\"miss_ply\":" << misses[i].ply
                  << ",\"defenses\":" << defenses.size() << ",\"no_child_mate1\":" << no_mate1_count << "}\n";
        for (std::size_t j = 0; j < defenses.size() && j < 12; ++j) {
          std::cout << "{\"type\":\"defense\",\"miss_ply\":" << misses[i].ply << ",\"move\":";
          WriteJsonString(std::cout, defenses[j].move);
          std::cout << ",\"child_mate1\":";
          WriteJsonStringArray(std::cout, defenses[j].mate1_moves);
          std::cout << "}\n";
        }
      } else {
        std::cout << "  defenses=" << defenses.size() << " no_child_mate1=" << no_mate1_count << "\n";
        for (std::size_t j = 0; j < defenses.size() && j < 12; ++j) {
          std::cout << "    defense " << defenses[j].move << " child_mate1=";
          if (defenses[j].mate1_moves.empty()) {
            std::cout << "-";
          } else {
            for (std::size_t k = 0; k < defenses[j].mate1_moves.size(); ++k) {
              if (k > 0) {
                std::cout << ",";
              }
              std::cout << defenses[j].mate1_moves[k];
            }
          }
          std::cout << "\n";
        }
      }
    }
  }
  if (misses.size() > static_cast<std::size_t>(show)) {
    if (jsonl) {
      std::cout << "{\"type\":\"remaining_misses\",\"count\":" << misses.size() - static_cast<std::size_t>(show)
                << "}\n";
    } else {
      std::cout << "remaining_misses=" << misses.size() - static_cast<std::size_t>(show) << "\n";
    }
  }

  Threads.set(0);
  return 0;
}
