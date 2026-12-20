// Copyright 2026 komori-n
#pragma once

#include "komori/common/defer.hpp"
#include "komori/search/construct/port/retsq_oracle.hpp"
#include "komori/search/pv/memo_exact_solver.hpp"
#include "komori/search/pv/rule/validation.hpp"

namespace komori::diagnostic {

enum class FinalPvTerminal {
  kInvalid,
  kStrict,
  kImmediate,
  kDescendingLongEffect,
  kActualCaptureTree,
  kInvalidMoveInterposition,
  kReturnRule
};

/// 形の判定に当たらない終端を返却則の solver で読む上限(読みの回数)。
inline constexpr std::uint64_t kFinalPvReturnRuleReads = 200'000;

struct FinalPvOptions {
  int max_capture_pairs{search::kMaxCaptureTreePairs};
  std::uint64_t return_rule_reads{kFinalPvReturnRuleReads};
};

/// 手順を作った solver とは別の instance の返却則の solver で、終端の玉方の局面の値が 0 と読み切れるか。
inline bool IsReturnRuleTerminal(Node& node,
                                 const MovesFromRoot& line,
                                 const std::function<bool()>& consume,
                                 std::uint64_t reads) {
  std::size_t applied = 0;
  const auto rollback = Defer([&] {
    while (applied) {
      node.UndoMove();
      --applied;
    }
  });
  for (const auto move : line) {
    node.DoMove(move);
    ++applied;
  }
  if (node.GetNodeType() != NodeType::kAndNode || !node.Pos().in_check()) {
    return false;
  }
  search::RetSqOracle oracle{search::memo_exact::ExactSolver{
      reads, search::memo_exact::ExactSolver::Clock::time_point::max(), search::memo_exact::Rule::kRetSq}};
  oracle.Solver().SetStopCheck([&](std::uint64_t) { return !consume || !consume(); });
  const auto answer = oracle.Within(node, 0);
  return answer.IsMate() && !answer.budget_out;
}

inline FinalPvTerminal VerifyFinalPv(Node& node,
                                     const MovesFromRoot& line,
                                     bool allow_certified,
                                     const std::function<bool()>& consume,
                                     std::string* error,
                                     const FinalPvOptions& options = {}) {
  bool stopped = false;
  std::uint64_t calls = 0;
  constexpr std::uint64_t kMaxCalls = 50001;  // 初回の検証確認1回を含む。
  const auto step = [&] {
    stopped = stopped || calls++ >= kMaxCalls || !consume || !consume();
    return !stopped;
  };
  if (!step() || !search::ValidatePvSuffix(node, line, error)) {
    return FinalPvTerminal::kInvalid;
  }
  if (search::IsStrictPvTerminal(node, line)) {
    return step() ? FinalPvTerminal::kStrict : FinalPvTerminal::kInvalid;
  }
  if (search::HasInvalidMoveInterpositionTerminal(node, line)) {
    return step() ? FinalPvTerminal::kInvalidMoveInterposition : FinalPvTerminal::kInvalid;
  }
  search::PvCaptureTerminalStatus status;
  if (!allow_certified) {
    return FinalPvTerminal::kInvalid;
  }
  if (!search::HasCertifiedCaptureMateTerminal(node, line, step, &status) &&
      !search::HasActualCaptureTreeTerminal(node, line, step, &status, options.max_capture_pairs)) {
    if (stopped || !IsReturnRuleTerminal(node, line, consume, options.return_rule_reads)) {
      return FinalPvTerminal::kInvalid;
    }
    return step() ? FinalPvTerminal::kReturnRule : FinalPvTerminal::kInvalid;
  }
  switch (status.kind) {
    case search::PvCaptureTerminalKind::kImmediate:
      return FinalPvTerminal::kImmediate;
    case search::PvCaptureTerminalKind::kDescendingLongEffect:
      return FinalPvTerminal::kDescendingLongEffect;
    case search::PvCaptureTerminalKind::kActualCaptureTree:
      return FinalPvTerminal::kActualCaptureTree;
    default:
      return FinalPvTerminal::kInvalid;
  }
}
}  // namespace komori::diagnostic
