#include "komori/search/engine/komoring_heights_root_retsq.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <utility>

#include <search.h>

#include "komori/common/defer.hpp"
#include "komori/search/construct/port/retsq_oracle.hpp"
#include "komori/search/engine/final_pv_validation.hpp"
#include "komori/search/engine/komoring_heights.hpp"
#include "komori/search/expansion/local_expansion.hpp"
#include "komori/search/monitor/search_monitor.hpp"
#include "komori/search/pv/budget/proof_limits.hpp"
#include "komori/search/pv/budget/work_budget.hpp"
#include "komori/search/pv/line_readback.hpp"
#include "komori/search/pv/memo_line.hpp"
#include "komori/search/pv/rule/validation.hpp"
#include "komori/shogi/mate_len.hpp"
#include "komori/shogi/moves.hpp"
#include "komori/shogi/node.hpp"
#include "komori/tt/search_result.hpp"

namespace komori::search {
using detail::kReadOffImprovementProofMaxNodes;
using detail::kRootRetSqLineExit;
using detail::kShorterProofNodeFactor;
using detail::ReadDeadline;
using detail::RootBoundLine;
using detail::RootRetSqRead;
using detail::VerifyUsiMatePv;

namespace {

// 総枠で止まった後の構築し直しで、短い証明を探す予算の下限。
constexpr std::uint64_t kRebuildShorterProofMinNodes = 4'000'000;
// 短い証明の探索で、続けるかを確かめる間隔。
constexpr std::uint64_t kShorterProofSliceNodes = 200'000;
// 短い証明の探索が TT の取消しの記録に使う領域の上限。根の読みの表と合わせて 1 GB を超えないようにする。
constexpr std::uint64_t kShorterProofUndoBytes = 384ULL * 1024 * 1024;
// 駒の余らない手順を探す読みの上限。多くは数百読みで見つかるが、df-pn が最短を少ない読みで決めた根では、使える答えが
// 表に少なく、30万読みを超えることがある。
constexpr std::uint64_t kZeroUnusedLineReads = 500'000;

/// `go mate` の手順構築の期限。期限の無い探索では max。
ReadDeadline PvReadDeadline(const SearchMonitor& monitor) {
  const TimePoint deadline = detail::CalcPvDeadline(Search::Limits);
  if (deadline == std::numeric_limits<TimePoint>::max()) {
    return ReadDeadline::max();
  }
  const TimePoint remaining = std::max<TimePoint>(0, deadline - monitor.ElapsedMs());
  return monitor.Now() + std::chrono::milliseconds{remaining};
}

bool HasThreefoldPosition(const Position& pos) {
  std::map<std::pair<Key, Key>, int> counts;
  for (const auto* state = pos.state(); state; state = state->previous) {
    if (++counts[{state->board_key(), state->hand_key()}] >= 3) {
      return true;
    }
  }
  return false;
}

bool CanReadRoot(const EngineOption& option, const Position& pos) {
  return option.enable_root_retsq_line && !HasThreefoldPosition(pos) && !IsPvFastPathEnabled(option);
}

/// 手順が検査に落ちた理由。通れば nullptr を返し、`unused` に余る攻方の持駒の数を入れる。
const char* RejectRootLine(Node& n, const MovesFromRoot& line, std::optional<std::uint32_t>* unused = nullptr) {
  return !ValidatePvSuffix(n, line, nullptr) ? "invalid"
         : VerifyUsiMatePv(
               n, line, [] { return true; }, unused) == diagnostic::FinalPvTerminal::kInvalid
             ? "not_mate"
             : nullptr;
}

/// 根の最短手数を読んだ結果。
struct RootLengthRead {
  int max_len;
  std::uint64_t limit;
  std::uint64_t reads;
  int len;    ///< 最短手数。`max_len` 手以内に詰まなければ -1、読みが尽きたら -2
  int floor;  ///< 最短手数の下界
};

/// `read` で最短手数が決まっていれば、手順を取り出して検査する。取り出しは `deadline` まで、駒が余るときに同じ手数で
/// 駒の余らない手順を探す読みは `zero_unused_deadline` まで行う。後者が無ければ、その手順は探さない。
template <typename Solver>
RootRetSqRead FinishRootRead(Solver& solver,
                             Node& n,
                             const char* solver_name,
                             const RootLengthRead& read,
                             ReadDeadline deadline,
                             std::optional<ReadDeadline> zero_unused_deadline) {
  const bool exhausted = read.len == -2;
  RootRetSqRead result;
  result.exhausted_floor = exhausted ? std::optional{read.floor} : std::nullopt;
  result.undecided = exhausted && solver.TotalReads() >= kPvStageLimit;
  auto reads = solver.TotalReads();
  const auto count_reads = [&] { return solver.TotalReads() - std::exchange(reads, solver.TotalReads()); };
  const bool settled = read.len > 0 && solver.Settled();
  if (settled) {
    result.line = memo_exact::ExtractRetSqShortestLine(solver, n, read.len, kPvStageLimit, deadline);
  }
  std::optional<std::uint32_t> unused;
  const char* const rejected = exhausted      ? "exhausted"
                               : read.len < 0 ? "longer_than_proof"
                               : !settled     ? "cutoffs"
                               : !result.line ? "not_extracted"
                                              : RejectRootLine(n, *result.line, &unused);
  std::ostringstream diag;
  diag << "root retsq line: max_len=" << read.max_len << " solver=" << solver_name << " limit=" << read.limit
       << " len=" << read.len << " reads=" << read.reads << " floor=" << read.floor
       << " result=" << (rejected ? rejected : "adopted") << " extract_reads=" << count_reads();
  if (rejected) {
    result.line.reset();
  } else if (zero_unused_deadline && *unused != 0) {
    const auto found =
        memo_exact::FindRetSqZeroUnusedLine(solver, n, read.len, kZeroUnusedLineReads, *zero_unused_deadline);
    const char* const not_found = found ? RejectRootLine(n, *found) : solver.Settled() ? "none" : "exhausted";
    diag << " unused=" << *unused << " zero_unused=" << (not_found ? not_found : "adopted")
         << " zero_unused_reads=" << count_reads();
    if (!not_found) {
      result.line = found;
    }
  }
  result.diag = diag.str();
  return result;
}

/// 根を深さ優先の探索器で `max_len` 手以内まで読む。`limit` は `oracle` の読みの上限。
RootRetSqRead ReadRootByDfs(RetSqOracle& oracle,
                            Node& n,
                            int max_len,
                            std::uint64_t limit,
                            ReadDeadline deadline,
                            std::optional<ReadDeadline> zero_unused_deadline) {
  auto& solver = oracle.Solver();
  const int len = oracle.Shortest(n, max_len).len;
  // 入れ子の打切りがあれば、読んだ手数にも詰みが残りうる。
  const int floor = oracle.AnyCutOff() ? 0 : solver.ShortestFloor();
  return FinishRootRead(solver, n, "dfs", {max_len, limit, solver.TotalReads(), len, floor}, deadline,
                        zero_unused_deadline);
}

}  // namespace

ReadDeadline detail::HalfwayToPvDeadline(const SearchMonitor& monitor) {
  const auto deadline = PvReadDeadline(monitor);
  const auto now = monitor.Now();
  return deadline == ReadDeadline::max() ? deadline : now + (deadline - now) / 2;
}

detail::RootDfpnRead::RootDfpnRead(SearchCore& core, const RootDfpnReads& limits)
    : core_{core}, limits_{limits}, solver_{core.SharedPvMemoryBudget()} {
  solver_.SetClock([this] { return core_.Monitor().Now(); });
  solver_.SetStopCheck([this](std::uint64_t /*reads*/) {
    core_.TickBlockingProgress();
    return core_.ShouldStopShared();
  });
}

RootRetSqRead detail::RootDfpnRead::Read(Node& n, int proof_len, ReadDeadline deadline) {
  using Order = memo_exact::RetSqDfpn::Order;
  // 最初の証明は最短よりずっと長いことがあるので、1 回目は短い手数から問う。2 回目は、短い証明の探索が TT に残した
  // 証明と不詰を使えるので、長い手数から問う方が早く決まる。ただし、手数を伸ばすと読みが急に増える根では、最短より長い
  // 手数の問いだけで読みが尽きるので、1 回目の途中の問いから続ける。
  const auto reads = solver_.TotalReads();
  const bool first = reads == 0;
  std::uint64_t limit = first ? limits_.first : limits_.second;
  const bool from_shortest = first || RootReadsGrowFast(solver_.Answered().last, solver_.Answered().earlier);
  solver_.UseKnowledge(core_.Tt(), core_.LengthBounds());
  solver_.ResetBudget(limit, deadline);
  proof_len_ = proof_len;
  range_.yes = std::min(range_.yes, proof_len);
  bool settled = solver_.Settle(n, range_, from_shortest ? Order::kShortestFirst : Order::kLongestFirst);
  // 短い手数から問うて尽きた読みは、証明より短い詰みを示していない。長い手数から少しだけ問えば示せる根がある。期限か停止で
  // 切れた読みは続けない。
  if (!first && from_shortest && !settled && solver_.TotalReads() - reads > limit) {
    const std::uint64_t extra = std::min(limit, kRootLongestFirstReads);
    solver_.ResetBudget(extra, deadline);
    settled = solver_.Settle(n, range_, Order::kLongestFirst);
    limit += extra;
  }
  return FinishRootRead(
      solver_, n, "dfpn",
      {proof_len, limit, solver_.TotalReads() - reads, settled ? range_.yes : -2, range_.Floor(n.GetNodeType())},
      deadline, PvReadDeadline(core_.Monitor()));
}

RootBoundLine detail::RootDfpnRead::ExtractBoundLine(Node& n, ReadDeadline deadline) {
  if (range_.yes >= proof_len_) {
    return {};
  }
  const auto reads = solver_.TotalReads();
  RootBoundLine bound{memo_exact::ExtractRetSqBoundLine(solver_, n, range_.yes, deadline), {}};
  // 無駄合しか無い玉方の根は 0 手で詰むと示すが、出力する手が無い。
  const char* const rejected = !bound.line || bound.line->empty() ? "not_extracted" : RejectRootLine(n, *bound.line);
  std::ostringstream diag;
  diag << "root bound line: proof_len=" << proof_len_ << " bound=" << range_.yes
       << " len=" << (bound.line ? static_cast<int>(bound.line->size()) : -1)
       << " result=" << (rejected ? rejected : "held") << " reads=" << solver_.TotalReads() - reads;
  bound.diag = diag.str();
  if (rejected) {
    bound.line.reset();
  }
  return bound;
}

detail::RootFloorRead detail::RootDfpnRead::ReadFloor(Node& n, int len, ReadDeadline deadline) {
  solver_.UseKnowledge(core_.Tt(), core_.LengthBounds());
  solver_.ResetBudget(limits_.first, deadline);
  const auto reads = solver_.TotalReads();
  const auto answer = solver_.Within(n, len);
  RootFloorRead read;
  if (solver_.Settled()) {
    read.floor = answer.ok ? 0 : answer.len + 1;
    read.reply = answer.ok ? MOVE_NONE : answer.best;
  }
  std::ostringstream diag;
  diag << "root floor read: len=" << len << " floor=" << read.floor.value_or(0) << " reply=" << read.reply << " result="
       << (!read.floor        ? "exhausted"
           : *read.floor == 0 ? "mate"
                              : "longer")
       << " reads=" << solver_.TotalReads() - reads;
  read.diag = diag.str();
  return read;
}

// 返却則の探索器は根より前の履歴を見ない。手順内の再登場は探索器が落とすので、根より前に3回現れた局面へ戻って
// 4回目の千日手になる場合だけ判定がずれる。そのような局面が根までの棋譜にあれば読まない。
bool KomoringHeights::AdoptRootRetSqLine(Node& n,
                                         std::uint32_t thread_id,
                                         int proof_len,
                                         ReadDeadline deadline,
                                         std::optional<detail::RootDfpnRead>& dfpn) {
  if (!CanReadRoot(option_, n.Pos())) {
    return false;
  }
  const SearchMonitor::PvPhaseScope pv_phase{*monitor_};
  // 構築と同じく go の時間では止めない。時計を無視しない間は停止の確認が間引かれ、外部 stop
  // も読みの終わりまで届かない。
  IgnorePvClock();
  auto& core = search_cores_[thread_id];
  const NodeRollback rollback_nodes{core};
  RootRetSqRead read;
  RootBoundLine bound;
  if (proof_len >= kLongProofMinPlies) {
    const std::uint64_t limit = option_.diag.root_retsq_reads.value_or(kPvStageLimit);
    RetSqOracle oracle{core, limit};
    // 根の読みには、構築中の読みの上限を割る数を当てない。
    oracle.ResetBudget(limit);
    oracle.Solver().SetDeadline(deadline);
    read = ReadRootByDfs(oracle, n, proof_len, limit, deadline, PvReadDeadline(*monitor_));
  } else {
    const bool first = !dfpn;
    if (first) {
      const auto& reads = option_.diag.root_retsq_reads;
      // 前の go の node 数まで数えると、続けて解いた軽い問題を重いとみなし、読みが足りなくなる。
      const RootProofSize proof{proof_len, restored_nodes_ + monitor_->NodeCount()};
      dfpn.emplace(core, reads ? RootDfpnReads{*reads, *reads} : RootDfpnReadLimits(proof));
    }
    read = dfpn->Read(n, proof_len, deadline);
    if (!first || !read.exhausted_floor) {
      if (!read.line && option_.multi_pv == 1) {
        bound = dfpn->ExtractBoundLine(n, detail::HalfwayToPvDeadline(*monitor_));
      }
      // 続きは読まないので、表のメモリを構築へ空ける。
      dfpn.reset();
    }
  }
  reporter_->DiagStream() << read.diag;
  if (!bound.diag.empty()) {
    reporter_->DiagStream() << bound.diag;
  }
  root_bound_line_ = std::move(bound.line);
  core.SetFirstRootReadUndecided(read.undecided);
  root_retsq_floor_ = read.exhausted_floor;
  if (!read.line || !root_moves_.GetIndex((*read.line)[0])) {
    return false;
  }
  FreezeRootLine(n, *read.line, kRootRetSqLineExit);
  return true;
}

// 返却則で読み切った手数は、玉方の根の値を決める応手の手数より短いことの証拠になる。手順は根に選ばれないので、
// 構築で縮めずに返却則の最短手順をそのまま使う。読みが尽きたり打ち切られたりしたら、従来の構築へ進む。
std::optional<MovesFromRoot> KomoringHeights::ReadShorterReplyRetSqLine(Node& n,
                                                                        std::uint32_t thread_id,
                                                                        MateLen proven_len,
                                                                        bool* no_shorter) {
  *no_shorter = false;
  const int max_len = longest_constructed_reply_ ? static_cast<int>(longest_constructed_reply_->Len()) - 2 : 0;
  if (max_len < 1 || static_cast<int>(proven_len.Len()) <= max_len || HasThreefoldPosition(n.Pos())) {
    return std::nullopt;
  }
  const SearchMonitor::PvPhaseScope pv_phase{*monitor_};
  IgnorePvClock();
  const NodeRollback rollback_nodes{search_cores_[thread_id]};
  RetSqOracle oracle{search_cores_[thread_id], kPvStageLimit};
  auto read = ReadRootByDfs(oracle, n, max_len, kPvStageLimit, ReadDeadline::max(), std::nullopt);
  reporter_->DiagStream() << "shorter reply " << read.diag;
  *no_shorter = !read.line && oracle.Within(n, max_len).IsNoMate();
  return std::move(read.line);
}

ReadDeadline KomoringHeights::ExtendPvDeadline(int reserve_divisor) {
  const TimePoint elapsed = monitor_->ElapsedMs();
  const TimePoint remaining = std::max<TimePoint>(0, detail::CalcSearchTimeLimit(Search::Limits) - elapsed);
  const TimePoint extension = remaining - remaining / reserve_divisor;
  monitor_->SetPvDeadline(elapsed + extension);
  // 前の期限で止まった印も消える。
  monitor_->SetClockIgnored(true);
  return monitor_->Now() + std::chrono::milliseconds{extension};
}

// 証明の手数が長い応手を構築し残して止まると、最善の手順は最長と限らない。構築の前に根を読んで応手の順を変えると、
// 期限に余裕があるときの手順も変わりうるので、止まった後にだけ読む。外部 stop の後は、読みが停止を見る前に
// 決まったときだけ確かめられる。
bool KomoringHeights::ConfirmLongestReply(Node& n, std::uint32_t thread_id) {
  if ((monitor_->StopReason() & (kTimeLimit | kThreadsStop)) == 0) {
    return true;
  }
  const bool can_read = CanReadRoot(option_, n.Pos());
  auto& core = search_cores_[thread_id];
  const auto best_len = [this] { return static_cast<int>(best_child_result_->GetProvenData().len.Len()) + 1; };
  int floor = root_retsq_floor_.value_or(0);
  while (FindLongerUnsearchedReply(n, thread_id, MOVE_NONE)) {
    if (!can_read) {
      return false;
    }
    detail::RootFloorRead read;
    {
      const SearchMonitor::PvPhaseScope pv_phase{*monitor_};
      const NodeRollback rollback_nodes{core};
      // 読みが尽きたら返せる手順がなくなるので、構築より多くの時間を渡す。
      const auto deadline = ExtendPvDeadline(4);
      const std::uint64_t limit = option_.diag.root_retsq_reads.value_or(kPvStageLimit);
      read = detail::RootDfpnRead{core, {limit, 0}}.ReadFloor(n, best_len(), deadline);
    }
    reporter_->DiagStream() << read.diag << " elapsed=" << monitor_->ElapsedMs();
    if (read.floor == 0) {
      return true;
    }
    floor = std::max(floor, read.floor.value_or(0));
    if (best_len() >= floor || monitor_->IsExternalStopRequested()) {
      return false;
    }
    const auto [move, result] = *FindLongerUnsearchedReply(n, thread_id, read.reply);
    ExtendPvDeadline(2);
    HandleFinalizedChild(n, move, result, core.GetTopExpansion(), thread_id, move.move == read.reply);
  }
  return !best_child_result_ || best_child_result_->Pn() != 0 || best_len() >= floor;
}

void KomoringHeights::FreezeRootLine(Node& n, const MovesFromRoot& line, const char* exit) {
  const Move move = line[0];
  searched_moves_.insert(move);
  ++proven_root_move_count_;
  root_retsq_line_move_ = move;
  pv_quality_ = {};
  pv_quality_.exit = exit;
  pv_quality_.origin = exit;
  ShowRootLine(n, line);
  reporter_->UserStream() << "constructed the mate sequence starting with " << move << ": " << line.size()
                          << " plies from the exact shortest-mate search";
}

void KomoringHeights::ShowRootLine(Node& n, const MovesFromRoot& line) {
  const Move move = line[0];
  const auto root_index = root_moves_.GetIndex(move);
  tt::SearchResult result{};
  {
    const auto scope = n.DoMoveScoped(move);
    result = tt::SearchResult::MakeProven(n.OrHand(), MateLen{line.size() - 1}, 0);
  }
  root_moves_[*root_index].Freeze(ToView(line), result);
  best_child_result_ = result;
  best_move_ = ExtMove{move, 0};
  reporter_->SetBestResult(result, false, move);
}

// 構築は証明より長い手順を縮めて、この手順より短くすることがある。先に採って構築を省かず、構築を終えてから比べる。
// 採らなくても、構築した手順が最終検証に落ちたらもう一度比べるので、手順を残す。
void KomoringHeights::AdoptRootBoundLine(Node& n) {
  if (!root_bound_line_ || !root_moves_.GetIndex((*root_bound_line_)[0])) {
    return;
  }
  const auto shown = root_moves_.GetIndex(best_move_.move);
  const bool constructed =
      shown && best_child_result_ && best_child_result_->Pn() == 0 && pv_failed_moves_.count(best_move_.move) == 0;
  const std::size_t constructed_len = constructed ? root_moves_[*shown].GetPV().size() : 0;
  const bool adopts = !constructed || root_bound_line_->size() < constructed_len;
  reporter_->DiagStream() << "root bound line: constructed=" << constructed_len << " bound=" << root_bound_line_->size()
                          << " result=" << (adopts ? "adopted" : "not_shorter");
  if (!adopts) {
    return;
  }
  const MovesFromRoot line = *std::exchange(root_bound_line_, std::nullopt);
  const Move move = line[0];
  pv_failed_moves_.erase(move);
  pv_fallback_moves_.erase(move);
  ShowRootLine(n, line);
  pv_quality_.origin = "root_retsq_bound";
  fixture_post_state_.reset();
  reporter_->UserStream() << "constructed the mate sequence starting with " << move << ": " << line.size()
                          << " plies from the unfinished shortest-mate search";
}

void KomoringHeights::ShortenByReadback(Node& n, std::uint32_t thread_id) {
  const auto root_index = root_moves_.GetIndex(best_move_.move);
  if (!root_index || root_retsq_line_move_ != MOVE_NONE || monitor_->ShouldStop(thread_id, true)) {
    return;
  }
  // 短い証明の根は、構築の前に返却則で読んである。メモ定義の証明が残る TT は、長い手順の応手を示すのに使えない。
  if (root_proof_plies_ < kLongProofMinPlies || tt_.MemoDefinitionProofsMayRemain() || HasThreefoldPosition(n.Pos())) {
    return;
  }
  const auto& shown = root_moves_[*root_index].GetPV();
  const MovesFromRoot line{shown.begin(), shown.end()};
  const SearchMonitor::PvPhaseScope pv_phase{*monitor_};
  IgnorePvClock();
  auto& core = search_cores_[thread_id];
  const NodeRollback rollback_nodes{core};
  const auto deadline = PvReadDeadline(*monitor_);
  const auto started = monitor_->ElapsedMs();
  memo_exact::LineReadback readback{n, tt_, core.SharedPvMemoryBudget(), [this, &core, deadline] {
                                      core.TickBlockingProgress();
                                      return core.ShouldStopShared() || monitor_->Now() >= deadline;
                                    }};
  const auto shorter = readback.Shorten(line);
  const char* const rejected = !shorter                               ? "not_shortened"
                               : !root_moves_.GetIndex((*shorter)[0]) ? "unlisted_root_move"
                                                                      : RejectRootLine(n, *shorter);
  const auto elapsed_ms = monitor_->ElapsedMs() - started;
  reporter_->DiagStream() << "pv readback: from=" << line.size() << " to=" << (shorter ? shorter->size() : line.size())
                          << " result=" << (rejected ? rejected : "adopted") << " reads=" << readback.TotalReads()
                          << " elapsed=" << elapsed_ms;
  if (rejected) {
    return;
  }
  ShowRootLine(n, *shorter);
  pv_quality_.origin = "line_readback";
  fixture_post_state_.reset();
  reporter_->UserStream() << "constructed the mate sequence starting with " << best_move_.move << ": "
                          << shorter->size() << " plies in " << elapsed_ms << " ms";
}

bool detail::SearchMateOrRollback(SearchCore& core,
                                  Node& n,
                                  MateLen len,
                                  std::uint64_t node_limit,
                                  const std::function<bool()>& give_up,
                                  std::uint64_t* spent) {
  const auto before = core.MarkTtWriteUndo();
  *spent = 0;
  while (*spent < node_limit && !give_up()) {
    const std::uint64_t slice = std::min(node_limit - *spent, kShorterProofSliceNodes);
    std::uint64_t slice_spent = 0;
    const auto result =
        core.SearchWithinNodes(n, slice, &slice_spent, len, /*explore_to_len=*/true, kShorterProofUndoBytes);
    *spent += slice_spent;
    if (result && result->Pn() == 0) {
      core.CommitTtWriteUndoTo(before);
      return true;
    }
    // 不詰と分かったか、node 数以外の理由で止まった。
    if (!result || result->IsFinal() || slice_spent < slice) {
      break;
    }
  }
  core.RollbackTtWriteUndoTo(before);
  return false;
}

std::optional<std::pair<ExtMove, tt::SearchResult>> KomoringHeights::SearchShorterRootProof(
    Node& n,
    std::uint32_t thread_id,
    LocalExpansion& local_expansion,
    MateLen initial_len,
    std::uint64_t node_budget,
    ReadDeadline deadline) {
  constexpr std::uint64_t kMinNodes = 10'000;
  const std::uint64_t budget = std::max(kMinNodes, node_budget);
  // 証明探索は全体の node の 1% に満たない一方、手順構築の費用は最初の証明の長さと形で桁が変わる。
  // 手順構築と同じく時計では止めず、node 予算だけで有界にする。
  IgnorePvClock();
  // 見つからなければ元の証明から PV を作るので、元の証明を追い出さない。
  tt_.SetKeepProven(true);
  const auto restore_keep_proven = Defer{[this] { tt_.SetKeepProven(false); }};
  // 手数の上限つき探索は根の手に「上限内で不詰」を記録する。根の PV 改善はこれを不詰と区別できず、
  // その手の短い詰みを捨てるので、根の手の情報は探索前へ戻す。
  const auto root_snapshot = root_moves_.ToSnapshot();
  const auto restore_root_moves = Defer{[this, &root_snapshot] { root_moves_.Restore(root_snapshot); }};
  // 手数の上限つき探索は、上限内で詰まない枝の pn/dn と読んだ手数を未解決 entry に残す。手順構築の短縮 probe は
  // これに導かれて長い証明を返し、受けを縮め損ねる。確定した詰み・不詰だけを残して戻す。
  SearchCore& core = search_cores_[thread_id];
  core.BeginTtWriteUndo();
  const auto rollback_unknown = Defer{[this] { tt_.RollbackWriteUndoUnlessFinal(); }};
  // どの回も同じ根からの探索なので、前の回で覚えた下界を次の回で使える。
  const auto keep_length_bounds = core.KeepLengthBounds();

  const ExpansionView view = local_expansion.GetView();
  std::optional<std::pair<ExtMove, tt::SearchResult>> best;
  MateLen best_len = initial_len;
  std::uint64_t spent = 0;
  std::uint64_t found_spent = 0;
  std::uint32_t rounds = 0;
  while (best_len >= MateLen{2} && spent < budget) {
    // 子の詰み手数は偶数なので、2 手短い子の証明を root の手数 best_len - 1 以内で探す。
    const MateLen root_len{best_len.Len() - 1};
    const int root_plies = static_cast<int>(root_len.Len());
    // 返却則の最短は実長の最短以下なので、返却則の下界より短い証明は無い。
    if (root_retsq_floor_ && root_plies < *root_retsq_floor_) {
      break;
    }
    const auto round_limit =
        ShorterProofRoundLimit(budget - spent, found_spent, !root_retsq_floor_ || root_plies == *root_retsq_floor_);
    const auto past_deadline = [&] { return monitor_->Now() >= deadline; };
    std::uint64_t round_spent = 0;
    const bool proven = detail::SearchMateOrRollback(core, n, root_len, round_limit, past_deadline, &round_spent);
    spent += round_spent;
    ++rounds;
    if (!proven) {
      break;
    }
    found_spent += round_spent;
    std::optional<std::pair<ExtMove, tt::SearchResult>> found;
    for (std::uint32_t i = 0; i < view.Size(); ++i) {
      const Move move = view.GetMove(i);
      if (pv_failed_moves_.count(move) > 0) {
        continue;
      }
      const auto child = tt_.RetrieveAfter<LookupMode::kExactLen>(n, move, root_len).result;
      if (child.Pn() == 0 && child.GetProvenData().len < best_len &&
          (!found || child.GetProvenData().len < found->second.GetProvenData().len)) {
        found.emplace(view.GetExtMove(i), child);
      }
    }
    if (!found) {
      break;
    }
    best = found;
    best_len = found->second.GetProvenData().len;
  }
  reporter_->DiagStream() << "pre pv proof: from=" << initial_len << " to=" << best_len
                          << " root_move=" << (best ? best->first.move : MOVE_NONE) << " rounds=" << rounds
                          << " budget=" << budget << " found_nodes=" << found_spent << " pre_nodes=" << spent
                          << " nodes=" << monitor_->NodeCount();
  return best;
}

void KomoringHeights::SearchShorterRootProofOnYield(Node& n,
                                                    Move move,
                                                    std::uint32_t thread_id,
                                                    LocalExpansion& local_expansion,
                                                    MateLen constructed_child_len) {
  if (constructed_child_len < MateLen{2} || monitor_->ShouldStop(thread_id, true)) {
    return;
  }
  yield_proof_searched_ = true;
  n.UndoMove<kSkipRepetitionJudge>();
  const auto redo = Defer{[&n, move] { n.DoMove<kSkipRepetitionJudge>(move); }};
  const auto shorter = SearchShorterRootProof(
      n, thread_id, local_expansion, constructed_child_len,
      std::min(monitor_->NodeCount() * kShorterProofNodeFactor, kReadOffImprovementProofMaxNodes),
      detail::HalfwayToPvDeadline(*monitor_));
  reporter_->DiagStream() << "pv construction yield: root_move=" << move
                          << " constructed_child=" << constructed_child_len
                          << " shorter_root_move=" << (shorter ? shorter->first.move : MOVE_NONE)
                          << " nodes=" << monitor_->NodeCount();
}

// 構築の前の探索を常に行うと、探索が縮めた証明の根の手が最初の証明から構築した手順より長くなる回帰がある
// (short1000 #90、scan112)。総枠で止まった手順だけを、見つけた短い証明からの手順と比べる。
bool KomoringHeights::RebuildFromShorterRootProof(Node& n, std::uint32_t thread_id) {
  if (!deferred_pre_pv_proof_nodes_ || pre_pv_proof_attempted_ || !pv_total_budget_scope_ || !best_child_result_ ||
      best_child_result_->Pn() != 0 || monitor_->ShouldStop(thread_id, true)) {
    return false;
  }
  auto& core = search_cores_[thread_id];
  if (!PvWorkBudget::TotalExhausted(core.TotalPvNodes())) {
    return false;
  }
  pre_pv_proof_attempted_ = true;
  // 尽きた総枠のままでは探索がすぐ止まる。構築し直す手には新しい総枠を使う。
  pv_total_budget_scope_.reset();
  // 先の構築の完成鎖に阻まれて子の証明が残らないと、根を証明しても根の手を選べない。構築し直す間に切ると、
  // 残した証明を完成鎖の重複として消す。
  tt_.SetKeepProofShorterThanChain(true);
  const auto restore_keep_shorter = Defer{[this] { tt_.SetKeepProofShorterThanChain(false); }};
  const std::uint64_t budget =
      std::max(*deferred_pre_pv_proof_nodes_ * kShorterProofNodeFactor, kRebuildShorterProofMinNodes);
  const auto shorter =
      SearchShorterRootProof(n, thread_id, core.GetTopExpansion(), best_child_result_->GetProvenData().len, budget,
                             detail::HalfwayToPvDeadline(*monitor_));
  // 同じ根の手を構築し直すと、失敗したときに総枠で止まった手順の表示を上書きする。
  if (!shorter || shorter->first.move == best_move_.move) {
    return false;
  }
  const Move move = shorter->first.move;
  reporter_->DiagStream() << "pv rebuild after total budget stop: root_move=" << move
                          << " expected_child=" << shorter->second.GetProvenData().len;
  const auto prior_result = *best_child_result_;
  const auto prior_move = best_move_;
  const auto prior_quality = pv_quality_;
  core.MarkPrePvProofShortened();
  HandleFinalizedChild(n, shorter->first, shorter->second, core.GetTopExpansion(), thread_id);
  if (best_move_.move == move && pv_failed_moves_.count(move) == 0 && pv_fallback_moves_.count(move) == 0) {
    return true;
  }
  // 構築し直した手順が短くないか、検査済みの手順でなければ、総枠で止まった手順を返す。
  best_child_result_ = prior_result;
  best_move_ = prior_move;
  pv_quality_ = prior_quality;
  reporter_->SetBestResult(prior_result, false, prior_move.move);
  return false;
}
}  // namespace komori::search
