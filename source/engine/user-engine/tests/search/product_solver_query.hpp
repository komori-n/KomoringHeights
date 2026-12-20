// Copyright 2026 komori-n
// 製品の memo_exact::ExactSolver(返却則)へ「cap 手以内の詰みがあるか」を 1 問ずつ問う。agent 用の CLI と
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
#include "komori/shogi/node.hpp"

namespace komori::search::memo_exact {

/// "yes"、"no"、"unknown"(返却局面の入れ子の打ち切りで不詰を示せない)、"cutoff"(読みの上限)、"error"(不正な手)。
inline std::string ProductVerdict(const std::string& sfen,
                                  const std::string& moves,
                                  int cap,
                                  bool product_prunes,
                                  std::uint64_t budget,
                                  std::chrono::milliseconds time_limit) {
  Position pos;
  StateInfo root_st;
  std::atomic_uint64_t nodes{0};
  pos.set(sfen, &root_st, Threads[0]);
  pos.set_nodes(&nodes);
  Node n{pos, pos.in_check() ? NodeType::kAndNode : NodeType::kOrNode};
  ExactSolver solver{budget, ExactSolver::Clock::now() + time_limit, Rule::kRetSq};
  solver.SetProductPrunes(product_prunes);
  solver.AddBaseBloom(n.BoardKey());
  std::istringstream iss{moves};
  std::string tok;
  while (iss >> tok) {
    const Move m = USI::to_move(n.Pos(), tok);
    if (m == MOVE_NONE || !MoveList<LEGAL_ALL>(n.Pos()).contains(m)) {
      return "error";
    }
    n.DoMove(m);
    solver.AddBaseBloom(n.BoardKey());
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
  return solver.Cutoffs() == 0 ? "no" : "unknown";
}

}  // namespace komori::search::memo_exact

#endif  // KOMORI_TESTS_SEARCH_PRODUCT_SOLVER_QUERY_HPP_
