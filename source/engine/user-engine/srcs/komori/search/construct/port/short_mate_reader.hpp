#ifndef KOMORI_SEARCH_CONSTRUCT_PORT_SHORT_MATE_READER_HPP_
#define KOMORI_SEARCH_CONSTRUCT_PORT_SHORT_MATE_READER_HPP_

#include <algorithm>
#include <cstdint>
#include <optional>

#include "komori/search/construct/port/proof_state_table.hpp"
#include "komori/search/construct/port/pv_core_port.hpp"
#include "komori/search/construct/port/retsq_oracle.hpp"
#include "komori/search/pv/memo_line.hpp"
#include "komori/search/pv/retsq_dfpn.hpp"
#include "komori/search/pv/rule/validation.hpp"
#include "komori/shogi/mate_len.hpp"
#include "komori/shogi/moves.hpp"
#include "komori/shogi/node.hpp"

namespace komori::search::detail {

/// 短い詰みのある局面を返却則の df-pn で見つけ、最短の手数を覚える。答えは経路に依らないので、どの手順でも使える。
class ShortMateReader {
 public:
  struct Limits {
    std::uint64_t quick_reads{0};  ///< 先に粗く調べるときの、1局面の読みの上限
    std::uint64_t reads{0};        ///< 1局面の読みの上限
    std::uint64_t total_reads{0};  ///< 読みの合計の上限
  };

  ShortMateReader(PvCorePort& core, const Limits& limits) : core_{core}, limits_{limits} {}

  /// `Discover` で見つけた、局面 `state`（OR）の最短の手数。
  std::optional<std::uint32_t> Known(const PvValidationState& state) const {
    const auto len = lens_.Find(state);
    return len && *len > MateLen::Zero() ? std::optional<std::uint32_t>{len->Len()} : std::nullopt;
  }

  /// `n`（OR）に `max_len` 手以内の詰みを探す。見つければ手数を覚えて true を返す。同じ局面は1度しか読まない。ただし、
  /// `quick` では読み切れなかった局面を、`quick` でない呼出しで読み直す。
  bool Discover(Node& n, std::uint32_t max_len, bool quick) {
    const PvValidationState state{n.BoardKey(), n.OrHand()};
    if (max_len == 0 || Exhausted() || !HasDepthRoom(n) || lens_.Find(state) || (quick && unsettled_.Find(state))) {
      return false;
    }
    const NodeRollback rollback_nodes{core_};
    auto& solver = Solver();
    solver.ResetBudget(std::min(quick ? limits_.quick_reads : limits_.reads, Remaining()),
                       memo_exact::RetSqDfpn::Clock::time_point::max());
    const int not_found = static_cast<int>(max_len) + 2;
    memo_exact::RetSqDfpn::LengthRange range{-1, not_found};
    const bool settled = solver.Settle(n, range, memo_exact::RetSqDfpn::Order::kShortestFirst);
    if (!settled && quick) {
      unsettled_.Put(state, MateLen::Zero());
      return false;
    }
    const bool found = settled && range.yes < not_found;
    lens_.Put(state, MateLen{found ? static_cast<std::uint32_t>(range.yes) : 0});
    found_ += found ? 1 : 0;
    return found;
  }

  /// `len` 手以内に詰む `n`（AND）から、駒の余らないものを優先して最短の手順を作る。読み切れなければ nullopt。
  std::optional<MovesFromRoot> ShortestLine(Node& n, std::uint32_t len) {
    if (!HasDepthRoom(n)) {
      return std::nullopt;
    }
    const NodeRollback rollback_nodes{core_};
    return memo_exact::FindShortestRetSqLine(Solver(), n, static_cast<int>(len), limits_.reads, limits_.reads,
                                             memo_exact::RetSqDfpn::Clock::time_point::max());
  }

  std::uint32_t Found() const { return found_; }
  std::uint64_t TotalReads() const { return solver_ ? solver_->TotalReads() : 0; }
  /// 読みの合計の上限に達し、以後は短い詰みを探さない。
  bool Exhausted() const { return Remaining() == 0; }

  /// 使う領域の概算（byte）。探索器の表は倍々に伸び、伸ばす間は新旧が同時にあるので、伸ばしきった大きさで数える。
  std::uint64_t Bytes() const { return kSolverTableBytes * 3 / 2 + lens_.Bytes() + unsettled_.Bytes(); }

 private:
  static constexpr std::uint64_t kSolverTableBytes = 16ULL << 20;

  /// 探索器が読みで進める深さの分だけ、手順の深さに余りがあるか。
  static bool HasDepthRoom(const Node& n) { return n.GetDepth() + memo_exact::DepthSet::kDepths < kMaxDepthFromRoot; }

  std::uint64_t Remaining() const { return limits_.total_reads - std::min(TotalReads(), limits_.total_reads); }

  memo_exact::RetSqDfpn& Solver() {
    if (!solver_) {
      solver_.emplace(nullptr, kSolverTableBytes);
      solver_->SetStopCheck([this](std::uint64_t /*reads*/) { return core_.ShouldStopShared(); });
    }
    return *solver_;
  }

  PvCorePort& core_;
  const Limits limits_;
  std::optional<memo_exact::RetSqDfpn> solver_;
  /// 読み終えた局面の最短の手数。見つからなかった局面は 0。
  ProofStateTable lens_;
  /// `quick` では読み切れなかった局面。
  ProofStateTable unsettled_;
  std::uint32_t found_{0};
};

}  // namespace komori::search::detail

#endif  // KOMORI_SEARCH_CONSTRUCT_PORT_SHORT_MATE_READER_HPP_
