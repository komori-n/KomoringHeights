// Copyright 2026 komori-n
#pragma once

#include "komori/search/pv/rule/validation.hpp"

namespace komori::diagnostic {

enum class FinalPvTerminal {
  kInvalid,
  kStrict,
  kImmediate,
  kDescendingLongEffect,
  kActualCaptureTree,
  kInvalidMoveInterposition
};

inline FinalPvTerminal VerifyFinalPv(Node& node,
                                     const MovesFromRoot& line,
                                     bool allow_certified,
                                     const std::function<bool()>& consume,
                                     std::string* error) {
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
  if (!allow_certified || (!search::HasCertifiedCaptureMateTerminal(node, line, step, &status) &&
                           !search::HasActualCaptureTreeTerminal(node, line, step, &status))) {
    return FinalPvTerminal::kInvalid;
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
