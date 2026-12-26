// Copyright 2026 komori-n
// 製品の返却則の探索器(深さ優先と df-pn)へ「cap 手以内の詰みがあるか」を 1 問ずつ問う。agent 用の CLI と
// solver_cross_check_test.cpp が共有し、exact_memo_probe の `--mode within` と同じ verdict を返す。
#ifndef KOMORI_TESTS_SEARCH_PRODUCT_SOLVER_QUERY_HPP_
#define KOMORI_TESTS_SEARCH_PRODUCT_SOLVER_QUERY_HPP_

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <sstream>
#include <string>

#include <position.h>
#include <thread.h>
#include <usi.h>

#include "komori/search/pv/memo_exact_solver.hpp"
#include "komori/search/pv/memo_line.hpp"
#include "komori/search/pv/retsq_dfpn.hpp"
#include "komori/shogi/node.hpp"

namespace komori::search::memo_exact {

/// "yes"、"no"、"unknown"(返却局面の入れ子の打ち切りで不詰を示せない)、"cutoff"(読みの上限)、"error"(不正な手)。
template <typename Solver>
std::string AskVerdict(Solver& solver, const std::string& sfen, const std::string& moves, int cap) {
  Position pos;
  StateInfo root_st;
  std::atomic_uint64_t nodes{0};
  pos.set(sfen, &root_st, Threads[0]);
  pos.set_nodes(&nodes);
  Node n{pos, pos.in_check() ? NodeType::kAndNode : NodeType::kOrNode};
  detail::AddToLinePath(solver, n);
  std::istringstream iss{moves};
  std::string tok;
  while (iss >> tok) {
    const Move m = USI::to_move(n.Pos(), tok);
    if (m == MOVE_NONE || !MoveList<LEGAL_ALL>(n.Pos()).contains(m)) {
      return "error";
    }
    n.DoMove(m);
    detail::AddToLinePath(solver, n);
  }
  const bool attack = n.GetNodeType() == NodeType::kOrNode;
  if (cap >= 0 && (cap % 2 == 1) != attack) {
    --cap;
  }
  if (cap < (attack ? 1 : 0)) {
    return "no";
  }
  // exact_memo_probe の WithinRoot と同じく、小さい cap から順に深める。
  for (int c = cap % 2; c <= cap; c += 2) {
    const auto res = solver.Within(n, c);
    if (solver.Exhausted()) {
      return "cutoff";
    }
    if (res.ok) {
      return "yes";
    }
  }
  return solver.Settled() ? "no" : "unknown";
}

inline std::string ProductVerdict(const std::string& sfen,
                                  const std::string& moves,
                                  int cap,
                                  bool product_prunes,
                                  std::uint64_t budget,
                                  std::chrono::milliseconds time_limit) {
  ExactSolver solver{budget, ExactSolver::Clock::now() + time_limit};
  solver.SetProductPrunes(product_prunes);
  return AskVerdict(solver, sfen, moves, cap);
}

inline std::string DfpnVerdict(const std::string& sfen,
                               const std::string& moves,
                               int cap,
                               std::uint64_t budget,
                               std::chrono::milliseconds time_limit) {
  RetSqDfpn solver;
  solver.ResetBudget(budget, RetSqDfpn::Clock::now() + time_limit);
  return AskVerdict(solver, sfen, moves, cap);
}

}  // namespace komori::search::memo_exact

#endif  // KOMORI_TESTS_SEARCH_PRODUCT_SOLVER_QUERY_HPP_
