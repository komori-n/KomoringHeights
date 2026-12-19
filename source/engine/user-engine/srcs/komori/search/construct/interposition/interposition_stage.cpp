#include "komori/search/construct/interposition/interposition_stage.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <tuple>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <vector>

#include "komori/search/construct/port/proof_cycle_repair.hpp"
#include "komori/search/construct/port/pv_construction_session.hpp"
#include "komori/search/pv/budget/stop_reason.hpp"
#include "komori/search/pv/budget/work_budget.hpp"
#include "komori/search/pv/byte_bounded_state_set.hpp"
#include "komori/search/pv/certificate/virtual_proof_ledger.hpp"
#include "komori/search/pv/resolve/resolve_mate_candidates.hpp"
#include "komori/search/pv/resolve/resolve_mate_lookup.hpp"

namespace komori::search {

namespace {
/// 打合 `drop` を同じ升で取る王手のうち、指手生成で最初のもの。無ければ MOVE_NONE。
Move FirstCheckingCapture(Node& n, Move drop) {
  const auto drop_scope = n.DoMoveScoped(drop);
  for (const auto& capture : MoveList<CHECKS_ALL>{n.Pos()}) {
    if (!is_drop(capture.move) && to_sq(capture.move) == to_sq(drop) && n.Pos().legal(capture.move) &&
        !n.RepetitionStartOrInferiorAfter(capture.move)) {
      return capture.move;
    }
  }
  return MOVE_NONE;
}

/// `except` 以外の、無効合の印の無い証明済みの応手の最長の手数。無ければ0。
MateLen LongestValidReplyLen(const std::vector<ResolveCandidate>& candidates, Move except) {
  MateLen longest = MateLen::Zero();
  for (const auto& candidate : candidates) {
    if (candidate.move != except && candidate.lookup.pn == 0 && !candidate.invalid_interposition) {
      longest = std::max(longest, candidate.lookup.len + 1);
    }
  }
  return longest;
}
}  // namespace

std::optional<MateLen> InterpositionStage::ReturnedMateWithinByFullWidth(Node& n,
                                                                         PieceType dropped_piece,
                                                                         MateLen max_len,
                                                                         PvConstructionSession& session) {
  auto& cache = session.interposition.virtual_capture_returned_mates;
  const std::uint64_t key = static_cast<std::uint64_t>(n.Pos().key()) ^
                            (static_cast<std::uint64_t>(dropped_piece) * 0x9e3779b97f4a7c15ULL) ^
                            (static_cast<std::uint64_t>(max_len.Len()) * 0xc2b2ae3d27d4eb4fULL);
  if (const auto it = cache.find(key); it != cache.end()) {
    return it->second;
  }
  const auto restore_hand = StealHandScoped(n, dropped_piece);
  // 全応手で数えた手数はメモ定義の手数の上界なので、ここで詰めば返した局面は max_len 以内に詰む。
  std::optional<MateLen> found;
  std::uint64_t budget = kPvSmallProbeLimit;
  for (int len = 2; len <= static_cast<int>(max_len.Len()) && budget > 0; len += 2) {
    const auto mate = ReadReturnedMate<ReturnedMateRead::kWithin>(n, len, budget);
    if (!mate) {
      break;
    }
    if (*mate) {
      found = MateLen{static_cast<std::uint32_t>(len)};
      break;
    }
  }
  cache.emplace(key, found);
  return found;
}

std::optional<MateLen> InterpositionStage::ReadReturnedMateAs(
    detail::ReturnedMateKind<ReturnedMateRead::kVirtualBlockerVariantLen>,
    Node& n,
    Square capturer_sq,
    Square dest,
    bool promote,
    PieceType dropped_piece,
    MateLen max_len,
    PvConstructionSession& session) {
  if (!detail::IsLegalVirtualCheckerVariant(n.Pos(), capturer_sq, dest, promote)) {
    return std::nullopt;
  }

  const Move move = detail::MakeVirtualCheckerMove(n.Pos(), capturer_sq, dest, promote);
  const auto move_scope = n.DoMoveScoped<kSkipRepetitionJudge>(move);

  if (!n.Pos().in_check()) {
    return std::nullopt;
  }

  if (MoveList<LEGAL_ALL>(n.Pos()).size() == 0) {
    return MateLen::Zero();
  }

  if (session.construction_active) {
    const auto entry = [&] {
      const auto hand_scope = StealHandScoped(n, dropped_piece);
      return core_.PvTt().LookupBestEntry(n);
    }();
    // PV 用の lookup が返す長い上界だけでは、通常TTにある短い独立証明を否定できない。
    if (entry) {
      if (entry->pn == 0 && entry->len <= max_len) {
        return entry->len;
      }
      // 新しい実捕獲依存の候補が無ければ、PV 用の lookup の値を優先する。
      // 長い詰みしか残っていなければ、短い詰みがTTから消えただけのことがあるので全応手で読み直す。
      if (!session.native_capture_tt_fallback) {
        return entry->pn == 0 ? ReturnedMateWithinByFullWidth(n, dropped_piece, max_len, session) : std::nullopt;
      }
    }
  }

  if (const auto len = core_.Tt().JudgeIfProvenWithout(n, dropped_piece); len && *len <= max_len) {
    return len;
  }
  return std::nullopt;
}

// 添字は盤上の Square であり、探索ホットパスに std::array::at() を追加しない。
// NOLINTBEGIN(cppcoreguidelines-pro-bounds-constant-array-index)
bool InterpositionStage::UpdateVirtualBlockerCaptureMateLen(Node& n,
                                                            Square capturer_sq,
                                                            Square dest,
                                                            PieceType dropped_piece,
                                                            MateLen max_len,
                                                            PvConstructionSession& session,
                                                            std::optional<MateLen>& shortest_len,
                                                            Move* selected_capture) {
  for (const bool promote : {false, true}) {
    if (const auto len = ReadReturnedMate<ReturnedMateRead::kVirtualBlockerVariantLen>(
            *this, n, capturer_sq, dest, promote, dropped_piece, max_len, session)) {
      if (!shortest_len || *len < *shortest_len) {
        shortest_len = *len;
        if (selected_capture) {
          *selected_capture = detail::MakeVirtualCheckerMove(n.Pos(), capturer_sq, dest, promote);
        }
      }
      if (*shortest_len == MateLen::Zero()) {
        return true;
      }
    }
  }
  return false;
}

std::optional<MateLen> InterpositionStage::ReadReturnedMateAs(
    detail::ReturnedMateKind<ReturnedMateRead::kVirtualBlockerLen>,
    Node& n,
    Move drop,
    MateLen max_len,
    PvConstructionSession& session,
    Move* selected_capture) {
  if (selected_capture) {
    *selected_capture = MOVE_NONE;
  }
  if (drop == MOVE_NONE) {
    return std::nullopt;
  }

  const auto checker_sq = TryGetCheckerSquare(n);
  if (!checker_sq) {
    return std::nullopt;
  }

  const Square dest = to_sq(drop);
  const PieceType dropped_piece = move_dropped_piece(drop);
  const auto drop_scope = n.DoMoveScoped<kSkipRepetitionJudge>(drop);
  std::optional<MateLen> shortest_len;

  if (UpdateVirtualBlockerCaptureMateLen(n, *checker_sq, dest, dropped_piece, max_len, session, shortest_len,
                                         selected_capture)) {
    return shortest_len;
  }

  Bitboard capturers = n.Pos().attackers_to(n.OrColor(), dest) & ~Bitboard(*checker_sq);
  while (capturers) {
    if (UpdateVirtualBlockerCaptureMateLen(n, capturers.pop(), dest, dropped_piece, max_len, session, shortest_len,
                                           selected_capture)) {
      return shortest_len;
    }
  }
  return shortest_len;
}

std::optional<LookupEntry> InterpositionStage::ReadValidReplyWithin(Node& n,
                                                                    const ResolveCandidate& reply,
                                                                    MateLen max_len,
                                                                    PvConstructionSession& session) {
  {
    const auto reply_scope = n.DoMoveScoped(reply.move);
    const auto proof = core_.SearchWithinNodes(n, kPvSmallProbeLimit, nullptr, max_len, /*explore_to_len=*/true);
    if (proof && proof->Pn() == 0 && proof->GetProvenData().len <= max_len) {
      core_.StoreTt(n, *proof);
    }
  }
  if (const auto entry = core_.PvTt().LookupBestEntryAfter(n, reply.move, /*resolved_from_protection=*/false);
      entry && entry->pn == 0 && entry->len <= max_len) {
    return entry;
  }
  if (core_.IsShortenStoppedOrMemoryLimitHit(session)) {
    return std::nullopt;
  }
  const auto reply_scope = n.DoMoveScoped(reply.move);
  // 有限探索は無駄合も応手として数えるので、無駄合を除くと縮む詰みは手順構築の短縮で探す(v6 unsound 3485 の 4h3h)。
  const auto shortened = RunNestedShorten(n, session, kPvSmallProbeLimit, kCaptureFreeShortenCallLimit, [&] {
    return core_.ShortenMateOr(n, max_len, reply.lookup.len, session.probe_thpn_max, session);
  });
  if (!shortened || shortened->entry.pn != 0 || shortened->entry.len > max_len) {
    return std::nullopt;
  }
  return shortened->entry;
}

// p99 しきい値導入時点で超過している既存関数 (複雑度=124, lines=250, statements=227)。分割は行わない。
// NOLINTNEXTLINE(readability-function-cognitive-complexity,readability-function-size)
void InterpositionStage::MarkInvalidInterpositions(Node& n,
                                                   std::vector<ResolveCandidate>& candidates,
                                                   PvConstructionSession& session) {
  for (auto& candidate : candidates) {
    candidate.invalid_interposition = false;
    candidate.invalid_drop = false;
    candidate.grouped_invalid_drop = false;
    candidate.grouped_proven_new = false;
    candidate.inferred_drop_mate = false;
    candidate.merge_interposition = false;
    candidate.virtual_capture_valid = false;
    candidate.adjacent_drop = false;
    candidate.air_drop = false;
    candidate.fixed_capture.reset();
  }

  if (!core_.RedundantInterpositionEnabled() || n.GetNodeType() != NodeType::kAndNode || candidates.empty()) {
    return;
  }

  // 仮の DoMove を2回行うので、深さ kMaxDepthFromRoot - 2 以上では st_info_ の範囲外へ書く。判定しない。
  if (n.GetDepth() + 2 >= kMaxDepthFromRoot) {
    return;
  }

  if (!TryGetCheckerSquare(n)) {
    return;
  }

  std::vector<std::tuple<std::size_t, Square, int>> drop_blocks;

  for (std::size_t i = 0; i < candidates.size(); ++i) {
    const ResolveCandidate& candidate = candidates[i];
    if (!IsInterposition(n, candidate.move)) {
      continue;
    }

    if (candidate.move_order_key.is_drop) {
      const auto distance = detail::InterpositionDistanceFromKing(n, candidate.move);
      if (distance) {
        drop_blocks.emplace_back(i, to_sq(candidate.move), *distance);
        candidates[i].adjacent_drop = *distance == 1;
        candidates[i].air_drop = *distance >= 2 && !detail::HasUnpinnedDefenderEffectTo(n, to_sq(candidate.move));
      }
    }
  }

  std::array<Move, SQ_NB> representative_drop{};
  std::array<MateLen, SQ_NB> max_virtual_len{};
  for (const auto& [drop_index, dest, distance] : drop_blocks) {
    const ResolveCandidate& candidate = candidates[drop_index];
    if (candidate.lookup.pn != 0) {
      continue;
    }

    if (detail::ClassifyDropInvalidity(n, candidate.move) == detail::DropInvalidity::kVirtualCapture) {
      representative_drop[dest] = candidate.move;
      max_virtual_len[dest] = std::max(max_virtual_len[dest], candidate.lookup.len + 1);
    }
  }

  std::array<bool, SQ_NB> virtual_checked{};
  std::array<std::optional<MateLen>, SQ_NB> virtual_mate_len{};
  std::array<Move, SQ_NB> virtual_capture{};
  std::array<bool, SQ_NB> retsq_checked{};
  std::array<std::optional<MateLen>, SQ_NB> retsq_mate_len{};
  std::array<Move, SQ_NB> retsq_capture{};

  for (const auto& [drop_index, dest, distance] : drop_blocks) {
    if (candidates[drop_index].lookup.pn != 0) {
      continue;
    }
    const MateLen candidate_len = candidates[drop_index].lookup.len + 1;
    // 玉方の利きがない距離2以上の打合は、形だけで無効合とする。
    // 玉の隣、玉方の利きがある升、cross-point候補は、取って取り駒を返した局面の詰みが候補長以下のときだけ無効合とする。
    bool invalid = distance >= 2;
    if (detail::ClassifyDropInvalidity(n, candidates[drop_index].move) == detail::DropInvalidity::kVirtualCapture) {
      if (!virtual_checked[dest]) {
        virtual_checked[dest] = true;
        virtual_mate_len[dest] = ReadReturnedMate<ReturnedMateRead::kVirtualBlockerLen>(
            *this, n, representative_drop[dest], max_virtual_len[dest], session, &virtual_capture[dest]);
      }
      const auto mate_len = virtual_mate_len[dest];
      invalid = mate_len && *mate_len <= candidate_len;
      // TT と全幅の読みは返却局面の無駄合も応手として数える上界で、返却則の r(s) より長いことがある。玉の隣の合は
      // 返却則の規則1(L > r(s) なら無効合)でも比べる(v6 unsound 2715 の 3c)。
      if (!invalid && distance == 1 && max_virtual_len[dest] > MateLen{2}) {
        if (!retsq_checked[dest]) {
          retsq_checked[dest] = true;
          retsq_mate_len[dest] = ReadReturnedMate<ReturnedMateRead::kRetSqVirtualBlockerLen>(
              *this, n, representative_drop[dest], max_virtual_len[dest] - 2, session, &retsq_capture[dest]);
        }
        if (retsq_mate_len[dest] && *retsq_mate_len[dest] + 2 <= candidate_len) {
          invalid = true;
          if (virtual_capture[dest] == MOVE_NONE) {
            virtual_capture[dest] = retsq_capture[dest];
          }
        }
      }
      candidates[drop_index].virtual_capture_valid = !invalid;
    }
    if (invalid) {
      candidates[drop_index].invalid_interposition = true;
      candidates[drop_index].invalid_drop = true;
    }
  }

  std::array<bool, SQ_NB> invalid_drop_square{};
  for (const auto& [index, dest, distance] : drop_blocks) {
    static_cast<void>(distance);
    if (candidates[index].invalid_drop && candidates[index].lookup.pn == 0) {
      invalid_drop_square[dest] = true;
    }
  }
  for (const auto& [index, dest, distance] : drop_blocks) {
    static_cast<void>(distance);
    auto& candidate = candidates[index];
    candidate.grouped_invalid_drop = invalid_drop_square[dest] && detail::IsGroupedInvalidDrop(n, candidate.move, dest);
    if (candidate.grouped_invalid_drop && candidate.lookup.pn == 0 &&
        !n.RepetitionStartOrInferiorAfter(candidate.move)) {
      candidate.grouped_proven_new = !candidate.invalid_interposition;
      candidate.invalid_interposition = true;
      candidate.invalid_drop = true;
    }
  }

  bool has_non_move_block_response = false;
  std::vector<std::size_t> move_block_excludes;

  for (std::size_t i = 0; i < candidates.size(); ++i) {
    const ResolveCandidate& candidate = candidates[i];
    const Move move = candidate.move;
    if (!IsInterposition(n, move)) {
      has_non_move_block_response = true;
      continue;
    }
    if (is_drop(move)) {
      has_non_move_block_response = has_non_move_block_response || !candidate.invalid_interposition;
      continue;
    }

    const tt::SearchResult result = MakeSearchResult(candidate.lookup);
    if (result.Pn() == 0 && !detail::IsValidMoveInterposition(n, move)) {
      move_block_excludes.push_back(i);
    }
  }

  // 返却則は移動合を無駄合にしないので、打合を判定し直す反復では打合の比較の基準に残す。印を付けると
  // 応手がすべて合の局面で基準が無くなり、無駄合の打合を除けない(v6 default rank 1947 の L*6f と S*5e)。
  const bool exclude_move_blocks = !has_non_move_block_response && !session.memo_exact_probe_active;
  const bool move_blocks_excluded = exclude_move_blocks && !move_block_excludes.empty();
  if (exclude_move_blocks) {
    for (const std::size_t i : move_block_excludes) {
      candidates[i].invalid_interposition = true;
      candidates[i].invalid_drop = false;
    }
  }

  // 総枠の残り4分の1で一局面の読取を抑える。未完了なら防御を残す。
  detail::FixedCaptureReadMeter fixed_capture_meter{session.limit_fixed_capture_reads,
                                                    session.stats.tt_witness_read_calls, session.tt_witness_read_limit};
  const auto consume_fixed_capture = [&] { return fixed_capture_meter.ConsumeRead(core_.ShouldStop()); };
  const auto consume_fixed_capture_entry = [&] { return fixed_capture_meter.ConsumeEntry(core_.ShouldStop()); };
  const auto read_fixed_capture = [&](const Node& current) -> std::optional<MateLen> {
    tt::PvLookup lookup{current.OrHand(), current.GetDepth()};
    const bool complete =
        core_.Tt().ForEachEntryBudgeted(current, consume_fixed_capture_entry,
                                        [&](const tt::Context& context, const tt::EntrySnapshot& entry, std::size_t) {
                                          lookup.Visit(entry, context.protection_generation);
                                          return true;
                                        });
    if (!complete) {
      return std::nullopt;
    }
    const auto entry = PickLookupEntry(current.OrHand(), lookup, false);
    return entry && entry->pn == 0 ? std::optional{entry->len} : std::nullopt;
  };
  for (auto& candidate : candidates) {
    if (!candidate.invalid_interposition || candidate.lookup.pn != 0) {
      continue;
    }
    const auto dest = to_sq(candidate.move);
    std::optional<Move> required_capture;
    if (virtual_checked[dest]) {
      if (virtual_capture[dest] == MOVE_NONE) {
        continue;
      }
      required_capture = virtual_capture[dest];
    }
    candidate.fixed_capture = ReadReturnedMate<ReturnedMateRead::kFixedCapture>(
        n, candidate.move, required_capture, read_fixed_capture, consume_fixed_capture);
  }

  // 同じ升に詰みの無効合があれば、他の合法な打合の詰みは個別に要求しない。
  // 実際に省くかは、その打合の合法な即捕獲後の手数で個別に比較する。
  for (const auto& [index, dest, distance] : drop_blocks) {
    static_cast<void>(distance);
    auto& candidate = candidates[index];
    if (!candidate.grouped_invalid_drop || candidate.lookup.pn == 0 || candidate.lookup.dn == 0) {
      continue;
    }
    std::optional<Move> required_capture;
    if (virtual_checked[dest]) {
      if (virtual_capture[dest] == MOVE_NONE) {
        continue;
      }
      required_capture = virtual_capture[dest];
    }
    candidate.fixed_capture = ReadReturnedMate<ReturnedMateRead::kFixedCapture>(
        n, candidate.move, required_capture, read_fixed_capture, consume_fixed_capture);
    if (candidate.fixed_capture) {
      candidate.invalid_interposition = true;
      candidate.invalid_drop = true;
      candidate.inferred_drop_mate = true;
      ++session.stats.inferred_drop_hits;
      if (core_.Reporter() && core_.Env().trace) {
        core_.Reporter()->DiagStream() << "pv inferred drop move=" << USI::move(candidate.move)
                                       << " pn=" << candidate.lookup.pn << " dn=" << candidate.lookup.dn
                                       << " path=" << n.GetPathKey()
                                       << " capture=" << USI::move(candidate.fixed_capture->capture);
      }
    }
  }

  MarkMergeInterpositions(n, candidates, drop_blocks, session);

  // 仮想捕獲は取り駒を返した局面の詰みを候補長と比べるだけなので、取った駒で詰みが2手縮む有効合(メモの例B)も
  // 無効合とする。玉の隣の升で、無効合とした打合がどれも取った駒で縮むと全幅探索で読み切れれば、有効合へ戻す。
  // 1つでも縮まない打合があれば、airsqv の同じ升のそろえ方に従い、その升の打合を全て無効合のまま残す。
  bool reverted = false;
  std::array<bool, SQ_NB> shortens_checked{};
  for (const auto& [index, dest, distance] : drop_blocks) {
    if (distance != 1 || shortens_checked[dest] || !candidates[index].invalid_drop ||
        candidates[index].lookup.pn != 0) {
      continue;
    }
    shortens_checked[dest] = true;
    const Square square = dest;
    const bool all_shorten = std::all_of(drop_blocks.begin(), drop_blocks.end(), [&](const auto& block) {
      const auto& other = candidates[std::get<0>(block)];
      return std::get<1>(block) != square || !other.invalid_drop || other.lookup.pn != 0 ||
             CapturedPieceShortensMate(n, other.move, other.lookup.len - 1);
    });
    if (!all_shorten) {
      continue;
    }
    for (const auto& [other_index, other_dest, other_distance] : drop_blocks) {
      static_cast<void>(other_distance);
      auto& candidate = candidates[other_index];
      if (other_dest != square || !candidate.invalid_drop || candidate.lookup.pn != 0) {
        continue;
      }
      candidate.invalid_interposition = false;
      candidate.invalid_drop = false;
      candidate.grouped_invalid_drop = false;
      candidate.grouped_proven_new = false;
      candidate.inferred_drop_mate = false;
      candidate.merge_interposition = false;
      candidate.fixed_capture.reset();
      reverted = true;
    }
  }

  // 返却則で無駄合と読んだ打合は、玉方の局面の返却則の値で除去を判定する。仮想捕獲で有効合とした打合も、
  // 読んだ捕獲で無効合の印を付ける。
  if (!session.retsq_futile_drops.empty()) {
    for (auto& candidate : candidates) {
      if (!is_drop(candidate.move) || candidate.lookup.pn != 0 ||
          !(candidate.virtual_capture_valid || (candidate.invalid_drop && candidate.fixed_capture))) {
        continue;
      }
      const auto it = session.retsq_futile_drops.find(detail::CaptureDependenceKey(n, candidate.move, MOVE_NONE));
      if (it == session.retsq_futile_drops.end()) {
        continue;
      }
      const auto [capture, and_len] = it->second;
      const MateLen upper = std::min(MateLen{and_len}, candidate.lookup.len + 1);
      if (candidate.fixed_capture) {
        candidate.fixed_capture->branch_upper = std::min(candidate.fixed_capture->branch_upper, upper);
      } else {
        candidate.fixed_capture = detail::FixedInterpositionCapture{capture, upper};
      }
      candidate.invalid_interposition = true;
      candidate.invalid_drop = true;
    }
  }
  // 形による印と仮想捕獲の比較は、取った駒で詰みが短くなるかを見ない。ProbeCaptureDependentDrops が確かめた
  // 打合と、返却則で残しても手数を延ばさないと読んだ打合は有効合へ戻す。
  if (!memo_.capture_dependent_drops.empty() || !session.retsq_kept_drop_len.empty()) {
    const auto capture_dependent = [&](const ResolveCandidate& c) {
      return memo_.capture_dependent_drops.count(detail::CaptureDependenceKey(n, c.move, c.fixed_capture->capture)) !=
             0;
    };
    // 返却則は L > r(s) の打合がある升の打合をすべて無効合とする。縮まない打合は捕獲後の上界が r(s) + 2 なので、
    // 手数がそれ以上の升では縮む打合も戻さない。戻すと基準 M に入り、長い打合を除く(v6 unsound 2665、4305)。
    std::array<bool, SQ_NB> long_drop_square{};
    for (const auto& candidate : candidates) {
      if (candidate.invalid_drop && candidate.lookup.pn == 0 && candidate.fixed_capture &&
          candidate.lookup.len + 1 >= candidate.fixed_capture->branch_upper && !capture_dependent(candidate)) {
        long_drop_square[to_sq(candidate.move)] = true;
      }
    }
    for (auto& candidate : candidates) {
      if (!candidate.invalid_drop || candidate.lookup.pn != 0 || !candidate.fixed_capture) {
        continue;
      }
      const auto kept = session.retsq_kept_drop_len.find(detail::CaptureDependenceKey(n, candidate.move, MOVE_NONE));
      if (kept != session.retsq_kept_drop_len.end() ||
          (!long_drop_square[to_sq(candidate.move)] && capture_dependent(candidate))) {
        if (kept != session.retsq_kept_drop_len.end()) {
          candidate.memo_valid_len = MateLen{kept->second};
        }
        candidate.invalid_interposition = false;
        candidate.invalid_drop = false;
        candidate.grouped_invalid_drop = false;
        candidate.grouped_proven_new = false;
        candidate.fixed_capture.reset();
        candidate.merge_interposition = false;
        reverted = true;
      }
    }
  }
  reverted |= RevertMergedDropsKeptByRetSq(n, candidates, session);
  // 打合が有効に戻ると、移動合の除外は前提を失う。
  if (reverted && move_blocks_excluded) {
    for (const std::size_t i : move_block_excludes) {
      candidates[i].invalid_interposition = false;
    }
  }
}
// NOLINTEND(cppcoreguidelines-pro-bounds-constant-array-index)

namespace {

/// 玉方の応手 `f` の後に、攻方が王手駒 o→t で指して到達する詰み局面。
struct MergeTarget {
  Key board_key;
  Hand or_hand;
};

/// 現局面(Q_sで玉方が応手した後)で、王手駒 s→t が `targets` のどれかと同一局面になるか。
bool MergesIntoTarget(Node& n, Square s, const std::vector<MergeTarget>& targets) {
  for (const auto& check : MoveList<LEGAL_ALL>(n.Pos())) {
    if (is_drop(check.move) || from_sq(check.move) != s || !n.Pos().gives_check(check.move)) {
      continue;
    }
    const auto check_scope = n.DoMoveScoped<kSkipRepetitionJudge>(check.move);
    const bool merged = std::any_of(targets.begin(), targets.end(), [&](const MergeTarget& target) {
      return target.board_key == n.BoardKey() && target.or_hand == n.OrHand();
    });
    if (merged) {
      return true;
    }
  }
  return false;
}

/// 現局面(Q_sで玉方が升 s2 へ打った後)で、王手駒 s→s2 が `accepted` のどちらかの駒になるか。
bool CapturesIntoAcceptedPiece(Node& n, Square s, Square s2, const std::array<Piece, 2>& accepted) {
  for (const auto& capture : MoveList<LEGAL_ALL>(n.Pos())) {
    if (is_drop(capture.move) || from_sq(capture.move) != s || to_sq(capture.move) != s2 ||
        !n.Pos().gives_check(capture.move)) {
      continue;
    }
    const auto capture_scope = n.DoMoveScoped<kSkipRepetitionJudge>(capture.move);
    const Piece after = n.Pos().piece_on(s2);
    if (after == accepted[0] || after == accepted[1]) {
      return true;
    }
  }
  return false;
}

/// T2並走検査の文脈。TT読取と、局面の組の訪問数の予算を持つ。
struct ReplayContext {
  std::function<std::optional<LookupEntry>(const Node&, Move)> lookup_after;
  std::function<bool()> consume;
  std::uint32_t visits_left{0};
};

constexpr std::uint32_t kReplayVisitBudget = 256;

/// 返却側 y の王手 `m` が、Q側 x の王手 `a` と「同じ手」か。ずれた王手駒(cx と cy)の移動は移動先と成・不成で比べる。
bool IsSameReplayMove(const Position& x, Move a, const Position& y, Move m, Square cx, Square cy) {
  if (is_drop(a) != is_drop(m) || to_sq(a) != to_sq(m)) {
    return false;
  }
  if (is_drop(a)) {
    return move_dropped_piece(a) == move_dropped_piece(m);
  }
  const bool same_from = from_sq(a) == from_sq(m) || (from_sq(a) == cx && from_sq(m) == cy);
  return same_from && is_promote(a) == is_promote(m) && x.piece_on(from_sq(a)) == y.piece_on(from_sq(m));
}

bool ReplayParallel(Node& x, Node& y, Square cx, Square cy, ReplayContext& ctx, int depth_left);

/// Q側 x の最短の王手(TTで証明済み)を列挙する。nullopt は予算切れ。
std::optional<std::vector<Move>> ShortestProvenChecks(Node& x, ReplayContext& ctx) {
  std::vector<std::pair<MateLen, Move>> proven;
  for (const auto& item : MoveList<LEGAL_ALL>(x.Pos())) {
    if (!x.Pos().gives_check(item.move)) {
      continue;
    }
    if (!ctx.consume()) {
      return std::nullopt;
    }
    const auto entry = ctx.lookup_after(x, item.move);
    if (entry && entry->pn == 0 && entry->repetition_start >= kMaxDepthFromRoot) {
      proven.emplace_back(entry->len, item.move);
      continue;
    }
    const auto scope = x.DoMoveScoped<kSkipRepetitionJudge>(item.move);
    if (MoveList<LEGAL_ALL>(x.Pos()).size() == 0) {
      proven.emplace_back(MateLen::Zero(), item.move);
    }
  }
  std::vector<Move> best;
  if (proven.empty()) {
    return best;
  }
  const MateLen shortest = std::min_element(proven.begin(), proven.end())->first;
  for (const auto& [len, move] : proven) {
    if (len == shortest) {
      best.push_back(move);
    }
  }
  return best;
}

/// x(Q側の実局面)と y(返却側の局面)が並走できるか。y の全応手が x でも合法で証明済みであり、
/// y の王手は x の最短の王手と同じ手で続く。同一局面になれば成立する。予算切れは不成立とする。
bool ReplayParallel(Node& x, Node& y, Square cx, Square cy, ReplayContext& ctx, int depth_left) {
  if (x.BoardKey() == y.BoardKey() && x.OrHand() == y.OrHand()) {
    return true;
  }
  if (depth_left <= 0 || ctx.visits_left == 0) {
    return false;
  }
  --ctx.visits_left;

  if (y.GetNodeType() == NodeType::kAndNode) {
    const MoveList<LEGAL_ALL> defenses{y.Pos()};
    const MoveList<LEGAL_ALL> x_defenses{x.Pos()};
    for (const auto& defense : defenses) {
      const Move f = defense.move;
      if ((!is_drop(f) && to_sq(f) == cy) || !x_defenses.contains(f) || !ctx.consume()) {
        return false;  // 王手駒を取り返せる、または Q側に無い応手。
      }
      const auto entry = ctx.lookup_after(x, f);
      if (!entry || entry->pn != 0 || entry->repetition_start < kMaxDepthFromRoot) {
        return false;
      }
      const auto x_scope = x.DoMoveScoped<kSkipRepetitionJudge>(f);
      const auto y_scope = y.DoMoveScoped<kSkipRepetitionJudge>(f);
      if (!ReplayParallel(x, y, cx, cy, ctx, depth_left - 1)) {
        return false;
      }
    }
    return true;
  }

  const auto checks = ShortestProvenChecks(x, ctx);
  if (!checks) {
    return false;
  }
  for (const Move a : *checks) {
    for (const auto& item : MoveList<LEGAL_ALL>(y.Pos())) {
      if (!y.Pos().gives_check(item.move) || !IsSameReplayMove(x.Pos(), a, y.Pos(), item.move, cx, cy)) {
        continue;
      }
      const auto x_scope = x.DoMoveScoped<kSkipRepetitionJudge>(a);
      const auto y_scope = y.DoMoveScoped<kSkipRepetitionJudge>(item.move);
      if (ReplayParallel(x, y, cx, cy, ctx, depth_left - 1)) {
        return true;
      }
    }
  }
  return false;
}

using DropBlocks = std::vector<std::tuple<std::size_t, Square, int>>;

/// 升ごとの打合が無駄合か(T1合流判定とT2並走検査)を、玉に近い升から順に調べる。
/// 一時的に `Node` を進めるが、呼び出しの前後で局面は元に戻る。
class MergeAnalysis {
 public:
  using LookupFn = std::function<std::optional<LookupEntry>(const Node&, Move)>;

  MergeAnalysis(Node& n,
                const std::vector<ResolveCandidate>& candidates,
                Square origin,
                std::function<bool()> consume,
                LookupFn lookup)
      : n_{n},
        candidates_{candidates},
        origin_{origin},
        king_{n.AndKingSquare()},
        consume_{std::move(consume)},
        replay_{std::move(lookup),
                [this] {
                  const bool ok = consume_();
                  budget_exhausted_ = budget_exhausted_ || !ok;
                  return ok;
                },
                kReplayVisitBudget} {
    for (auto& row : ok_piece_) {
      row.fill(NO_PIECE);
    }
  }

  /// 応手 f ごとの合流先を、Q の局面で先に求める。
  void CollectTargets() {
    targets_.assign(candidates_.size(), std::nullopt);
    for (std::size_t i = 0; i < candidates_.size(); ++i) {
      const ResolveCandidate& response = candidates_[i];
      if (is_drop(response.move)) {
        continue;
      }
      std::vector<MergeTarget> targets;
      if (response.lookup.pn == 0 && response.lookup.repetition_start >= kMaxDepthFromRoot &&
          !AppendTargets(response, targets)) {
        continue;
      }
      targets_[i] = std::move(targets);
    }
  }

  /// 玉に近い順の升について、まだ判定していない升を調べる。
  void ClassifySquares(const DropBlocks& ordered) {
    std::array<bool, SQ_NB> done{};
    for (const auto& [index, dest, distance] : ordered) {
      static_cast<void>(distance);
      const Square square = dest;
      if (done[square] || IsMerged(square)) {
        continue;
      }
      done[square] = true;
      if (n_.GetDepth() >= kMaxDepthFromRoot) {
        return;
      }
      ClassifySquare(square, candidates_[index].move);
    }
  }

  /// T1で合流しなかった応手があったか。あれば Q の複製を作って T2 を有効にする。
  [[nodiscard]] bool ReplayWanted() const { return replay_wanted_; }
  void EnableReplay() {
    position_.emplace();
    state_.emplace();
    position_->set(n_.Pos().sfen(), &*state_, nullptr);
    position_->set_nodes(&nodes_);
    node_.emplace(*position_, n_.GetNodeType(), n_.GetPathKey(), n_.GetDepth());
    replay_enabled_ = true;
  }

  [[nodiscard]] bool IsMerged(Square s) const { return ok_piece_[s][0] != NO_PIECE || ok_piece_[s][1] != NO_PIECE; }
  [[nodiscard]] bool Exhausted() const { return replay_.visits_left == 0 || budget_exhausted_; }

 private:
  // Q の応手 `response` の後で、王手駒 o→t の合流先を足す。予算切れなら false。
  bool AppendTargets(const ResolveCandidate& response, std::vector<MergeTarget>& targets) {
    const auto response_scope = n_.DoMoveScoped<kSkipRepetitionJudge>(response.move);
    for (const auto& check : MoveList<LEGAL_ALL>(n_.Pos())) {
      if (is_drop(check.move) || from_sq(check.move) != origin_ || !n_.Pos().gives_check(check.move)) {
        continue;
      }
      if (!replay_.consume()) {
        return false;
      }
      const auto entry = replay_.lookup_after(n_, check.move);
      const bool proven = entry && entry->pn == 0 && entry->repetition_start >= kMaxDepthFromRoot &&
                          entry->len + 1 <= response.lookup.len;
      const auto check_scope = n_.DoMoveScoped<kSkipRepetitionJudge>(check.move);
      if (proven || MoveList<LEGAL_ALL>(n_.Pos()).size() == 0) {
        targets.push_back({n_.BoardKey(), n_.OrHand()});
      }
    }
    return true;
  }

  // 升 s への打合 `drop` を、王手駒の成・不成の両方で取った局面を調べる。
  void ClassifySquare(Square s, Move drop) {
    const PieceType dropped_piece = move_dropped_piece(drop);
    const auto drop_scope = n_.DoMoveScoped<kSkipRepetitionJudge>(drop);
    for (const bool promote : {false, true}) {
      if (!detail::IsLegalVirtualCheckerVariant(n_.Pos(), origin_, s, promote)) {
        continue;
      }
      const auto capture_scope =
          n_.DoMoveScoped<kSkipRepetitionJudge>(detail::MakeVirtualCheckerMove(n_.Pos(), origin_, s, promote));
      const Piece checker_after = n_.Pos().piece_on(s);
      const auto restore = StealHandScoped(n_, dropped_piece);
      if (AllResponsesCovered(s)) {
        ok_piece_[s][promote ? 1 : 0] = checker_after;
      }
    }
  }

  // 現局面は Q_s(玉方手番、王手駒は s、持駒は Q と同じ)。
  bool AllResponsesCovered(Square s) {
    for (const auto& response : MoveList<LEGAL_ALL>(n_.Pos())) {
      if (!ResponseCovered(s, response.move)) {
        return false;
      }
    }
    return true;
  }

  bool ResponseCovered(Square s, Move f) {
    if (!is_drop(f) && to_sq(f) == s) {
      return false;  // 王手駒を取り返せる。
    }
    if (is_drop(f)) {
      // 手前の升への打合は、その升の判定で覆われていれば無駄合として許す。
      const Square s2 = to_sq(f);
      if (between_bb(king_, s).test(s2) && IsMerged(s2)) {
        const auto f_scope = n_.DoMoveScoped<kSkipRepetitionJudge>(f);
        if (CapturesIntoAcceptedPiece(n_, s, s2, ok_piece_[s2])) {
          return true;
        }
      }
      // 覆われない打合も、Q で王手駒以外の駒が取って詰む同じ打合と並走できれば覆われる(馬で取る有効合など)。
    }

    const auto found = std::find_if(candidates_.begin(), candidates_.end(),
                                    [&](const ResolveCandidate& item) { return item.move == f; });
    if (found == candidates_.end() || found->lookup.pn != 0) {
      return false;  // Q では合法でない新しい応手、または証明が無い応手。
    }
    const auto& targets = targets_[static_cast<std::size_t>(found - candidates_.begin())];
    const auto f_scope = n_.DoMoveScoped<kSkipRepetitionJudge>(f);
    if (targets && !targets->empty() && MergesIntoTarget(n_, s, *targets)) {
      return true;
    }
    if (!replay_enabled_ || !node_) {
      replay_wanted_ = !replay_enabled_;
      return false;
    }
    const auto x_scope = node_->DoMoveScoped<kSkipRepetitionJudge>(f);
    if (is_drop(f) && !CapturedByOtherPiece(*node_, to_sq(f))) {
      return false;
    }
    return ReplayParallel(*node_, n_, origin_, s, replay_, static_cast<int>(kPvRetryLimit));
  }

  // Q で打合 `s2` に対する最短の王手に、王手駒以外の駒による s2 の取りがあるか。
  // 王手駒で取る有効合(玉が取り返す等)は、取った駒が残る局面との差を並走で比べられないので対象外にする。
  bool CapturedByOtherPiece(Node& x, Square s2) {
    const auto checks = ShortestProvenChecks(x, replay_);
    return checks && std::any_of(checks->begin(), checks->end(),
                                 [&](Move a) { return !is_drop(a) && to_sq(a) == s2 && from_sq(a) != origin_; });
  }

  Node& n_;
  const std::vector<ResolveCandidate>& candidates_;
  Square origin_;
  Square king_;
  std::function<bool()> consume_;
  ReplayContext replay_;
  bool budget_exhausted_{false};
  bool replay_enabled_{false};
  bool replay_wanted_{false};
  std::vector<std::optional<std::vector<MergeTarget>>> targets_;
  // ok_piece_[s][promote]: 王手駒を s へ動かした(成/不成)局面が全応手とも覆われるとき、その駒。
  std::array<std::array<Piece, 2>, SQ_NB> ok_piece_{};
  std::atomic<std::uint64_t> nodes_{0};
  std::optional<Position> position_;
  std::optional<StateInfo> state_;
  std::optional<Node> node_;
};

}  // namespace

// T1合流判定とT2並走検査。単一の飛び駒の王手 Q に対し、升 s への打合 d を王手駒 x で取った局面から、
// 駒を玉方へ返した局面 Q_s を作る。Q_s の全応手が覆われているなら、s への打合は全駒種とも無駄合である。
// T1 は升ごとに静的な合流を判定し、T2 は合流しない枝を予算つきで並走して確かめる。
// 添字は盤上の Square であり、探索ホットパスに std::array::at() を追加しない。
// NOLINTBEGIN(cppcoreguidelines-pro-bounds-constant-array-index)
void InterpositionStage::MarkMergeInterpositions(Node& n,
                                                 std::vector<ResolveCandidate>& candidates,
                                                 const std::vector<std::tuple<std::size_t, Square, int>>& drop_blocks,
                                                 PvConstructionSession& session) {
  const auto checker_sq = TryGetCheckerSquare(n);
  // 攻方に玉がある局面(逆王手がありうる)は対象外にする。
  if (!checker_sq || drop_blocks.empty() || n.GetDepth() + 8 >= kMaxDepthFromRoot ||
      n.Pos().pieces(n.OrColor(), KING).pop_count() != 0) {
    return;
  }
  const auto is_proven = [](const ResolveCandidate& item) { return item.lookup.pn == 0; };
  // 合流先は応手の手数で決まるので、応手の証明が縮んだら判定し直す。応手の並びは呼出ごとに変わるので順によらない和をとる。
  std::uint64_t proven_lens_key = 0;
  for (const auto& candidate : candidates) {
    if (is_proven(candidate)) {
      proven_lens_key += (static_cast<std::uint64_t>(candidate.move) * 0x9e3779b97f4a7c15ULL) ^
                         (static_cast<std::uint64_t>(candidate.lookup.len.Len()) * 0xc2b2ae3d27d4eb4fULL);
    }
  }
  const bool has_proven_drop = std::any_of(drop_blocks.begin(), drop_blocks.end(), [&](const auto& block) {
    return is_proven(candidates[std::get<0>(block)]);
  });
  if (!has_proven_drop) {
    return;
  }
  const auto mark_candidates = [&](const std::bitset<SQ_NB>& merged_squares) {
    for (const auto& [index, dest, distance] : drop_blocks) {
      static_cast<void>(distance);
      auto& candidate = candidates[index];
      if (!is_proven(candidate) || !merged_squares.test(dest)) {
        continue;
      }
      candidate.merge_interposition = true;
      candidate.invalid_interposition = true;
      candidate.invalid_drop = true;
    }
  };
  const Key cache_key = n.GetKey();
  if (const auto cached = session.interposition.merge_cache.find(cache_key);
      cached != session.interposition.merge_cache.end() && cached->second.proven_lens_key == proven_lens_key) {
    mark_candidates(cached->second.merged_squares);
    return;
  }

  // T1/T2のTT読取は解析ごとの専用予算で数える。共有のtt_witness_read_*は消費しない。
  std::uint64_t merge_reads = 0;
  const auto consume = [&] {
    if (core_.ShouldStop() || merge_reads >= kPvSmallTableCapacity) {
      return false;
    }
    ++merge_reads;
    return true;
  };
  MergeAnalysis analysis{n, candidates, *checker_sq, consume, [this](const Node& node, Move move) {
                           return core_.PvTt().LookupBestEntryAfter(node, move, /*resolved_from_protection=*/false);
                         }};
  analysis.CollectTargets();

  // 玉に近い升から順に求める。
  auto ordered = drop_blocks;
  std::stable_sort(ordered.begin(), ordered.end(),
                   [](const auto& lhs, const auto& rhs) { return std::get<2>(lhs) < std::get<2>(rhs); });
  analysis.ClassifySquares(ordered);
  if (analysis.ReplayWanted() && !core_.ShouldStop()) {
    // T1で合流しなかった応手がある。T2で再判定する。
    analysis.EnableReplay();
    analysis.ClassifySquares(ordered);
  }

  std::bitset<SQ_NB> merged_squares;
  for (const auto& [index, dest, distance] : drop_blocks) {
    static_cast<void>(index);
    static_cast<void>(distance);
    if (analysis.IsMerged(dest)) {
      merged_squares.set(dest);
    }
  }
  mark_candidates(merged_squares);
  // 予算は解析ごとの専用なので、尽きた判定も同じ入力なら同じ結果になる。中断された解析だけ保存しない。
  if (!core_.ShouldStop()) {
    if (session.interposition.merge_cache.size() >= kPvTableCapacity) {
      session.interposition.merge_cache.clear();
    }
    session.interposition.merge_cache[cache_key] = MergeInterpositionCacheEntry{proven_lens_key, merged_squares};
  }
}
// NOLINTEND(cppcoreguidelines-pro-bounds-constant-array-index)

std::vector<Move> InterpositionStage::FindInferredDropSkips(Node& n,
                                                            const std::vector<ResolveCandidate>& candidates,
                                                            PvConstructionSession& session) {
  if (!core_.RedundantInterpositionEnabled() || n.GetNodeType() != NodeType::kAndNode) {
    return {};
  }
  bool has_pair = false;
  for (const auto& known : candidates) {
    if (!known.move_order_key.is_drop || known.lookup.pn != 0) {
      continue;
    }
    for (const auto& unknown : candidates) {
      if (unknown.move_order_key.is_drop && to_sq(unknown.move) == to_sq(known.move) && unknown.lookup.pn != 0 &&
          unknown.lookup.dn != 0) {
        has_pair = true;
        break;
      }
    }
    if (has_pair) {
      break;
    }
  }
  if (!has_pair) {
    return {};
  }
  auto classified = candidates;
  MarkInvalidInterpositions(n, classified, session);
  if (core_.ShouldStop()) {
    return {};
  }
  SortResolveCandidates(classified, PreferResolveMateAndCandidate);
  std::vector<Move> inferred;
  for (const auto& candidate : classified) {
    if (candidate.inferred_drop_mate) {
      inferred.push_back(candidate.move);
    }
  }
  RemoveRedundantInterpositions(classified, &session.stats);
  inferred.erase(std::remove_if(inferred.begin(), inferred.end(),
                                [&](Move move) {
                                  return std::any_of(classified.begin(), classified.end(),
                                                     [&](const auto& candidate) { return candidate.move == move; });
                                }),
                 inferred.end());
  return inferred;
}

bool InterpositionStage::ReadReturnedMateAs(detail::ReturnedMateKind<ReturnedMateRead::kCaptureFree>,
                                            Node& n,
                                            Move defense,
                                            Move capture,
                                            MateLen max_len,
                                            PvConstructionSession& session,
                                            std::optional<MateLen>* proven_len) {
  const auto defense_scope = n.DoMoveScoped(defense);
  const PieceType captured = raw_type_of(n.Pos().piece_on(to_sq(capture)));
  const auto capture_scope = n.DoMoveScoped(capture);
  if (!hand_exists(n.OrHand(), captured)) {
    return false;
  }
  const auto restore_hand = StealHandScoped(n, captured);
  const SearchThresholds thresholds{kInfiniteThreshold, kInfiniteThreshold};
  // 取った駒を除いた捕獲後局面の有限探索1回の局面数上限。
  const auto entry = core_.ProbeAndWithNodeLimit(n, max_len, thresholds, session, kPvSmallProbeLimit);
  const auto note_proven = [&](const auto& proven) {
    if (proven_len != nullptr && proven.pn == 0 && (!*proven_len || proven.len < **proven_len)) {
      *proven_len = proven.len;
    }
  };
  note_proven(entry);
  if (entry.pn == 0 && entry.len <= max_len) {
    return true;
  }
  if (entry.dn == 0) {
    return false;
  }
  // 有限探索は既存の長い証明を返すか、node上限で打ち切る。手順構築の短縮で max_len 手以内の詰みを探す。
  // この短縮には専用のsliceを使う。大きさは親sliceと同じ(親が無ければ局所の上限)にする。
  // 親sliceを共用すると、この短縮が親sliceを使い切って中断を立て、呼出元の短縮まで打ち切る。
  // 終わったら親sliceと中断状態を戻し、使った局面数と呼出数は親sliceの起点をずらして外す。
  // 入れ子の短縮は局所の上限で抑える。親と同じ大きさにすると、各段が計上から外れた大きなsliceを使い直す。
  // 最外の局所sliceの局面数は呼出数上限に見合う大きさにする。有限探索1回の上限では呼出数上限より先に尽きる。
  const bool nested = session.interposition.capture_free_shorten_nesting > 0;
  const std::uint64_t slice_nodes = session.shorten_slice && !nested ? session.shorten_slice->nodes
                                    : nested                         ? kPvSmallProbeLimit
                                                                     : kPvTableCapacity;
  const std::uint64_t slice_calls =
      session.shorten_slice && !nested ? session.shorten_slice->calls : kCaptureFreeShortenCallLimit;
  const auto shortened = RunNestedShorten(n, session, slice_nodes, slice_calls, [&] {
    return core_.ShortenMateAnd(n, max_len, session.probe_thpn_max, session);
  });
  if (shortened) {
    note_proven(shortened->entry);
  }
  return shortened && shortened->entry.pn == 0 && shortened->entry.len <= max_len;
}

template <typename Shorten>
std::optional<MateShortening> InterpositionStage::RunNestedShorten(Node& n,
                                                                   PvConstructionSession& session,
                                                                   std::uint64_t slice_nodes,
                                                                   std::uint64_t slice_calls,
                                                                   Shorten&& shorten) {
  const std::uint64_t started_nodes = core_.Monitor().NodeCount();
  const std::uint64_t started_calls = session.stats.shorten_search_calls;
  // 根の手順構築では、捕獲後局面の合駒も分類probeで除けるようにする。既に分類probeの範囲内なら広げない。
  // 入れ子の短縮では広げない。広げると各段が新しいsliceで同じ探索を繰り返し、深さだけで仕事量が決まる。
  const int previous_probe_depth = session.off_pv_interposition_probe_depth;
  if (session.root_construction && session.interposition.capture_free_shorten_nesting == 0 &&
      previous_probe_depth < n.GetDepth()) {
    session.off_pv_interposition_probe_depth = n.GetDepth() + kOffPvInterpositionProbePlies - 1;
  }
  ++session.interposition.capture_free_shorten_nesting;
  // slice_scope の破棄で親 slice が戻った後、この区間の消費を親 slice の起点から外す。
  const auto restore_nesting = Defer([&] {
    --session.interposition.capture_free_shorten_nesting;
    session.off_pv_interposition_probe_depth = previous_probe_depth;
    if (session.shorten_slice) {
      session.shorten_slice->start_nodes += core_.Monitor().NodeCount() - started_nodes;
      session.shorten_slice->start_calls += session.stats.shorten_search_calls - started_calls;
    }
  });
  const PvConstructionSession::ScopedShortenSlice slice_scope{
      session, PvWorkBudget::Share::Window(started_nodes, started_calls, slice_nodes, slice_calls)};
  return shorten();
}

bool InterpositionStage::ReadReturnedMateAs(detail::ReturnedMateKind<ReturnedMateRead::kAnyCaptureFree>,
                                            Node& n,
                                            Move drop,
                                            std::optional<Move> first_capture,
                                            MateLen max_len,
                                            PvConstructionSession& session) {
  if (!is_drop(drop) || !n.Pos().template pseudo_legal_s<true>(drop) || !n.Pos().legal(drop) ||
      n.RepetitionStartOrInferiorAfter(drop)) {
    return false;
  }
  // 固定捕獲の候補を先に調べ、残りは指手生成の順に調べる。
  std::vector<Move> captures;
  if (first_capture) {
    captures.push_back(*first_capture);
  }
  {
    const auto drop_scope = n.DoMoveScoped(drop);
    for (const auto& capture : MoveList<LEGAL_ALL>{n.Pos()}) {
      if (is_drop(capture.move) || to_sq(capture.move) != to_sq(drop) || capture.move == first_capture ||
          !n.Pos().gives_check(capture.move) || n.RepetitionStartOrInferiorAfter(capture.move)) {
        continue;
      }
      captures.push_back(capture.move);
    }
  }
  for (const Move capture : captures) {
    const auto known_len = [&]() -> std::optional<MateLen> {
      const auto drop_scope = n.DoMoveScoped(drop);
      const auto entry = core_.PvTt().LookupBestEntryAfter(n, capture, false);
      return entry && entry->pn == 0 ? std::optional{entry->len} : std::nullopt;
    }();
    std::optional<MateLen> proven_len;
    const bool capture_free =
        ReadReturnedMate<ReturnedMateRead::kCaptureFree>(*this, n, drop, capture, max_len, session, &proven_len);
    // 返した局面の証明は、持駒の優等で取った駒を持つ局面にも使われる。返却則では取った駒で別の合駒が
    // 無効合になって無駄合が有効合に変わり、取った駒を持つ局面のほうが長く詰むことがある。その打合は有効合へ戻す。
    const bool refuted =
        capture_free && ReadReturnedMate<ReturnedMateRead::kRetSqRefutesCaptured>(*this, n, drop, capture, max_len);
    // 上限を超えた返した局面の証明も TT に残り、取った駒を持つ局面の既知の長い証明を置き換える。その手数に詰むと
    // 返却則で確かめられなければ消す。置き換える既知の証明が無ければ、捕獲後に長く読んだ証明を失わないよう消さない。
    if (refuted || (!capture_free && proven_len && known_len && *proven_len < *known_len &&
                    !ReadReturnedMate<ReturnedMateRead::kRetSqConfirmsProof>(*this, n, drop, capture, *proven_len))) {
      InvalidateReturnedProof(n, drop, capture);
    }
    if (capture_free) {
      if (!refuted) {
        return true;
      }
      memo_.capture_dependent_drops.insert(detail::CaptureDependenceKey(n, drop, capture));
      return false;
    }
    if (core_.ShouldStop() || core_.IsShortenStoppedOrMemoryLimitHit(session)) {
      return false;
    }
  }
  return false;
}

bool InterpositionStage::ReadReturnedMateAs(detail::ReturnedMateKind<ReturnedMateRead::kRetSqRefutesCaptured>,
                                            Node& n,
                                            Move drop,
                                            Move capture,
                                            MateLen max_len) {
  // 読み数だけで打ち切るので、結果は局面と max_len で決まり経路によらない(memo_.capture_dependent_drops
  // も経路を見ない)。 反復ごとに解き直すと、読み切れない打合に毎回上限まで読む。
  const std::uint64_t cache_key = detail::CaptureDependenceKey(n, drop, capture) ^
                                  (static_cast<std::uint64_t>(max_len.Len()) * 0xff51afd7ed558ccdULL);
  if (const auto it = memo_.retsq_refutes_captured_mate_cache.find(cache_key);
      it != memo_.retsq_refutes_captured_mate_cache.end()) {
    return it->second;
  }
  // 読み切れない打合が多い局面では、再利用しても1探索で数百万読みを費やす。short1000 で有効合へ戻した判定は
  // 累積 200k 読みまでに出た。上限を超えたら判定せず、取った駒を使わない詰みをそのまま採る。
  // 上の判定に1探索で使う読み数の合計の上限。
  if (memo_.retsq_refutes_captured_mate_reads >= kPvStageLimit) {
    return false;
  }
  const bool refuted = [&] {
    const ReadNodesRollback rollback_nodes{core_};
    // 返した局面の詰みを取った駒を持つ局面へ流用してよいかを、返却則の厳密探索で確かめる読み数の上限。
    auto solver = core_.MakeMemoExactSolver(kPvProbeLimit, memo_exact::Rule::kRetSq);
    const auto count_reads = Defer([&] { memo_.retsq_refutes_captured_mate_reads += solver.TotalReads(); });
    int returned_len = -1;
    {
      const auto drop_scope = n.DoMoveScoped(drop);
      const auto capture_scope = n.DoMoveScoped(capture);
      memo_exact::ReturnPosition returned{n, move_dropped_piece(drop)};
      const auto add_returned_nodes =
          Defer([&] { core_.Monitor().AddRolledBack(returned.nodes.load(std::memory_order_relaxed)); });
      returned_len = solver.Shortest(*returned.node, static_cast<int>(max_len.Len()), /*ret_depth=*/1);
      if (returned_len < 0 || solver.Within(n, returned_len).ok) {
        return false;
      }
    }
    // 打合以外の応手が返却局面の手数以上かかれば、返却則ではこの打合は無駄合である。取った駒を持つ局面のほうが
    // 長く詰んでも、有効合へ戻すと返却則より長くなる。
    for (const auto& reply : MoveList<LEGAL_ALL>{n.Pos()}) {
      if (is_drop(reply.move) && IsInterposition(n, reply.move)) {
        continue;
      }
      const auto reply_scope = n.DoMoveScoped(reply.move);
      if (returned_len < 2 || !solver.Within(n, returned_len - 2).ok) {
        return false;
      }
    }
    return !solver.Exhausted() && solver.Cutoffs() == 0;
  }();
  memo_.retsq_refutes_captured_mate_cache.emplace(cache_key, refuted);
  return refuted;
}

bool InterpositionStage::CapturedPieceShortensMate(Node& n, Move drop, MateLen max_len) {
  return ReadCaptureShortening(n, drop, max_len, memo_.captured_piece_shortens_mate_reads).shortens;
}

InterpositionStage::CaptureShortening InterpositionStage::ReadCaptureShortening(Node& n,
                                                                                Move drop,
                                                                                MateLen max_len,
                                                                                std::uint64_t& reads) {
  // 全幅探索なので結果は局面と max_len で決まる。手順構築の回をまたいで同じ打合を読み直さない。
  const std::uint64_t cache_key = detail::CaptureDependenceKey(n, drop, MOVE_NONE) ^
                                  (static_cast<std::uint64_t>(max_len.Len()) * 0xff51afd7ed558ccdULL);
  if (const auto it = memo_.captured_piece_shortens_mate_cache.find(cache_key);
      it != memo_.captured_piece_shortens_mate_cache.end()) {
    return it->second;
  }
  if (reads >= kPvStageLimit) {
    return {};
  }
  const ReadNodesRollback rollback_nodes{core_};
  const PieceType captured = move_dropped_piece(drop);
  const auto drop_scope = n.DoMoveScoped(drop);
  std::vector<Move> captures;
  for (const auto& capture : MoveList<LEGAL_ALL>{n.Pos()}) {
    if (!is_drop(capture.move) && to_sq(capture.move) == to_sq(drop) && n.Pos().gives_check(capture.move) &&
        !n.RepetitionStartOrInferiorAfter(capture.move)) {
      captures.push_back(capture.move);
    }
  }
  // 全応手で数えた捕獲後の手数はメモ定義の T(P) の上界、合駒を省いた返却局面の手数は T(P返却) の下界である。
  // メモ定義は T(P) が最短の捕獲で判定するので、最短の捕獲のどれかで縮まなければ縮むとは言えない。
  std::optional<int> shortest_len;
  bool shortens = false;
  bool complete = true;
  for (const Move capture : captures) {
    const auto capture_scope = n.DoMoveScoped(capture);
    std::uint64_t budget = kPvSmallProbeLimit;
    const auto count_reads = Defer([&] { reads += kPvSmallProbeLimit - budget; });
    const int limit = shortest_len.value_or(static_cast<int>(max_len.Len()));
    int len = 0;
    // 初期値の false により、1度も読まないときは詰みなしとして次の捕獲へ進む。
    std::optional<bool> mate = false;
    for (; len <= limit; len += 2) {
      mate = ReadReturnedMate<ReturnedMateRead::kWithin>(n, len, budget);
      if (mate.value_or(true)) {
        break;
      }
    }
    // mate が空なら予算切れで、この捕獲の最短手数は分からない。
    complete = complete && mate.has_value();
    if (!mate.value_or(false)) {
      continue;
    }
    const auto restore_hand = StealHandScoped(n, captured);
    budget = kPvSmallProbeLimit;
    const auto returned_mate = ReadReturnedMate<ReturnedMateRead::kWithin>(n, len, budget, /*skip_blocks=*/true);
    const bool capture_shortens = returned_mate && !*returned_mate;
    // shortest_len があれば limit はその値なので、len < limit は最短を更新したことを表す。
    shortens = (!shortest_len || len < limit || shortens) && capture_shortens;
    shortest_len = len;
  }
  const CaptureShortening result{complete && shortens, shortest_len.value_or(-1)};
  memo_.captured_piece_shortens_mate_cache.emplace(cache_key, result);
  return result;
}

void InterpositionStage::InvalidateReturnedProof(Node& n, Move drop, Move capture) {
  const auto drop_scope = n.DoMoveScoped(drop);
  const PieceType captured = raw_type_of(n.Pos().piece_on(to_sq(capture)));
  const auto capture_scope = n.DoMoveScoped(capture);
  const auto hand_scope = StealHandScoped(n, captured);
  core_.InvalidateTtProven(n);
}

bool InterpositionStage::ReadReturnedMateAs(detail::ReturnedMateKind<ReturnedMateRead::kRetSqConfirmsProof>,
                                            Node& n,
                                            Move drop,
                                            Move capture,
                                            MateLen len) {
  const std::uint64_t cache_key =
      detail::CaptureDependenceKey(n, drop, capture) ^ (static_cast<std::uint64_t>(len.Len()) * 0xff51afd7ed558ccdULL);
  if (const auto it = memo_.retsq_confirms_returned_proof_cache.find(cache_key);
      it != memo_.retsq_confirms_returned_proof_cache.end()) {
    return it->second;
  }
  if (memo_.retsq_confirms_returned_proof_reads >= kPvStageLimit) {
    return false;
  }
  const bool confirmed = [&] {
    const ReadNodesRollback rollback_nodes{core_};
    auto solver = core_.MakeMemoExactSolver(kPvProbeLimit, memo_exact::Rule::kRetSq);
    const auto count_reads = Defer([&] { memo_.retsq_confirms_returned_proof_reads += solver.TotalReads(); });
    const auto drop_scope = n.DoMoveScoped(drop);
    const auto capture_scope = n.DoMoveScoped(capture);
    return solver.Within(n, static_cast<int>(len.Len())).ok;
  }();
  memo_.retsq_confirms_returned_proof_cache.emplace(cache_key, confirmed);
  return confirmed;
}

bool InterpositionStage::ReadReturnedMateAs(detail::ReturnedMateKind<ReturnedMateRead::kVirtualCaptureFree>,
                                            Node& n,
                                            Move drop,
                                            MateLen max_len,
                                            PvConstructionSession& session) {
  const auto checker_sq = TryGetCheckerSquare(n);
  if (!checker_sq || !is_drop(drop)) {
    return false;
  }
  const Square dest = to_sq(drop);
  std::array<Move, 2> captures{MOVE_NONE, MOVE_NONE};
  {
    const auto drop_scope = n.DoMoveScoped<kSkipRepetitionJudge>(drop);
    for (const bool promote : {false, true}) {
      if (!detail::IsLegalVirtualCheckerVariant(n.Pos(), *checker_sq, dest, promote)) {
        continue;
      }
      const Move capture = detail::MakeVirtualCheckerMove(n.Pos(), *checker_sq, dest, promote);
      if (n.Pos().gives_check(capture)) {
        captures[promote ? 1 : 0] = capture;
      }
    }
  }
  for (const Move capture : captures) {
    if (capture == MOVE_NONE) {
      continue;
    }
    if (ReadReturnedMate<ReturnedMateRead::kCaptureFree>(*this, n, drop, capture, max_len, session)) {
      return true;
    }
  }
  return false;
}

InterpositionStage::ReadNodesRollback::ReadNodesRollback(PvCorePort& core)
    : monitor_{core.Monitor()},
      thread_nodes_{monitor_.ThreadCounter(core.ThreadId())},
      started_nodes_{thread_nodes_->load(std::memory_order_relaxed)} {}

InterpositionStage::ReadNodesRollback::~ReadNodesRollback() {
  const std::uint64_t spent_nodes = thread_nodes_->load(std::memory_order_relaxed) - started_nodes_;
  thread_nodes_->fetch_sub(spent_nodes, std::memory_order_relaxed);
  monitor_.AddRolledBack(spent_nodes);
}

InterpositionStage::RetSqDropJudgment InterpositionStage::JudgeDropByRetSq(Node& n,
                                                                           Move drop,
                                                                           int cap,
                                                                           PvConstructionSession& session) {
  using Verdict = RetSqDropJudgment::Verdict;
  // 読み数だけで打ち切るので、結果は局面と cap で決まる(経路の千日手は見ない。memo_.capture_dependent_drops と同じ)。
  const std::uint64_t cap_key = static_cast<std::uint64_t>(cap) * 0xff51afd7ed558ccdULL;
  const std::uint64_t drop_key = detail::CaptureDependenceKey(n, drop, MOVE_NONE) ^ cap_key;
  if (const auto it = memo_.retsq_drop_cache.find(drop_key); it != memo_.retsq_drop_cache.end()) {
    return it->second;
  }
  if (session.memo_exact_reads >= PvWorkBudget::Default(PvLimit::kFallbackShortenNodes)) {
    return {};
  }
  const ReadNodesRollback rollback_nodes{core_};
  // 時間で打ち切ると結果が実行ごとに変わるので、読み数だけで打ち切る。
  auto solver = core_.MakeMemoExactSolver(kPvStageLimit, memo_exact::Rule::kRetSq);
  const auto count_reads = Defer([&] { session.memo_exact_reads += solver.TotalReads(); });
  const auto decided = [&] { return !solver.Exhausted() && solver.Cutoffs() == 0; };
  // 玉方の局面の値は打合ごとに変わらないので、同じ局面の打合で読み直さない。-2 は読み切れなかったことを表す。
  const std::uint64_t and_key = static_cast<std::uint64_t>(n.Pos().key()) ^ cap_key;
  auto and_it = memo_.retsq_and_len_cache.find(and_key);
  if (and_it == memo_.retsq_and_len_cache.end()) {
    const int len = solver.Shortest(n, cap);
    and_it = memo_.retsq_and_len_cache.emplace(and_key, decided() ? len : -2).first;
  }
  const int and_len = and_it->second;
  RetSqDropJudgment judgment{};
  // 値は残した応手の手数の最大なので、打合の手数が値を超えれば打合は残っていない(無駄合)。値以下なら、
  // 打合を残しても値は変わらない。返却則の空中の合の規則も含めて、この比較だけで決まる。
  if (and_len >= 2) {
    const auto drop_scope = n.DoMoveScoped(drop);
    const bool within = solver.Within(n, and_len - 1).ok;
    if (decided()) {
      judgment = {within ? Verdict::kKept : Verdict::kFutile, and_len};
    }
  }
  memo_.retsq_drop_cache.emplace(drop_key, judgment);
  return judgment;
}

std::optional<int> InterpositionStage::ReadReturnedMateAs(detail::ReturnedMateKind<ReturnedMateRead::kRetSqExceeds>,
                                                          Node& n,
                                                          Move capture,
                                                          PieceType captured,
                                                          int len,
                                                          PvConstructionSession& session) {
  if (session.memo_exact_reads >= PvWorkBudget::Default(PvLimit::kFallbackShortenNodes)) {
    return std::nullopt;
  }
  const auto capture_scope = n.DoMoveScoped(capture);
  auto solver = core_.MakeMemoExactSolver(kPvProbeLimit, memo_exact::Rule::kRetSq);
  const auto count_reads = Defer([&] { session.memo_exact_reads += solver.TotalReads(); });
  const int returned_len = [&] {
    memo_exact::ReturnPosition returned{n, captured};
    const int result = solver.Shortest(*returned.node, len, /*ret_depth=*/1);
    core_.Monitor().AddRolledBack(returned.nodes.load(std::memory_order_relaxed));
    return result;
  }();
  if (returned_len == -2 || solver.Exhausted() || solver.Cutoffs() != 0) {
    return std::nullopt;
  }
  if (returned_len == -1) {
    return len;
  }
  // 全応手で数えた len は T(P) の上界にすぎない。捕獲後の合が無駄合なら T(P) はもっと短く、len で比べると
  // 取った駒で縮む有効合を無効合と誤る(v3 short10000 rank 7809 の S*2h、T(P) = 6、T(P返却) = len = 8)。
  const int captured_len = solver.Shortest(n, returned_len - 2);
  if (captured_len < 0 || solver.Exhausted() || solver.Cutoffs() != 0) {
    return std::nullopt;
  }
  return captured_len;
}

InterpositionStage::CaptureDependence InterpositionStage::ReadCaptureDependence(
    Node& n,
    const ResolveCandidate& candidate,
    const std::vector<ResolveCandidate>& classified,
    MateLen max_len,
    PvConstructionSession& session) {
  const Move drop = candidate.move;
  const Move capture = candidate.fixed_capture->capture;
  const PieceType captured = move_dropped_piece(drop);
  // 全応手で数えた手数は返却則の手数の上界、合駒を全て省いた手数は下界になる。
  // 捕獲後の上界より、取り駒を返した局面の下界が長いときだけ取った駒が詰みを短くすると言える。
  std::optional<int> captured_len;
  bool dependent = false;
  {
    const auto drop_scope = n.DoMoveScoped(drop);
    // 取った駒で詰みが短くなるかを、TTを使わない全幅探索で調べる1局面あたりの局面数上限。
    std::uint64_t budget = kPvSmallProbeLimit;
    bool returned_needs_retsq = false;
    {
      const auto capture_scope = n.DoMoveScoped(capture);
      for (int len = 2; len <= static_cast<int>(max_len.Len()) && budget > 0; len += 2) {
        const auto mate = ReadReturnedMate<ReturnedMateRead::kWithin>(n, len, budget);
        if (!mate) {
          break;
        }
        if (*mate) {
          captured_len = len;
          break;
        }
      }
      // 有効合へ戻した打合はTTの手数で数える。それが捕獲後の上界より長いと、ANDの手数をかえって延ばす。
      if (captured_len && candidate.lookup.len <= MateLen{static_cast<std::uint32_t>(*captured_len + 1)}) {
        const auto restore_hand = StealHandScoped(n, captured);
        budget = kPvSmallProbeLimit;
        const auto returned_mate =
            ReadReturnedMate<ReturnedMateRead::kWithin>(n, *captured_len, budget, /*skip_blocks=*/true);
        dependent = returned_mate && !*returned_mate;
        if (returned_mate && *returned_mate) {
          // 下界は返した駒の合駒も省く。全応手の上界でも詰まなければ、合駒の有効性を返却則で決める。
          budget = kPvSmallProbeLimit;
          const auto returned_full = ReadReturnedMate<ReturnedMateRead::kWithin>(n, *captured_len, budget);
          returned_needs_retsq = returned_full && !*returned_full;
        }
      }
    }
    // 打合を判定し直す反復は KH の手順より短い詰みがあるときだけ始まるので、反復の外でも決める。決めないと、
    // KH の手順が返却則より短い局面で有効合を無駄合として除いてしまう(新桃花源 第1198手)。
    if (returned_needs_retsq) {
      // 有効合へ戻した打合は TT の手数で数える。TT の手数が捕獲の手順より長いと、戻しても他の応手の手数に
      // 届かない打合が AND の手数を延ばす(short1000 rank 507 の R*4d、TT で6手、捕獲で4手)。
      const auto retsq_captured_len =
          ReadReturnedMate<ReturnedMateRead::kRetSqExceeds>(*this, n, capture, captured, *captured_len, session);
      dependent =
          retsq_captured_len &&
          (candidate.lookup.len <= MateLen{static_cast<std::uint32_t>(*retsq_captured_len + 1)} ||
           MateLen{static_cast<std::uint32_t>(*retsq_captured_len + 2)} > LongestValidReplyLen(classified, drop));
    }
  }
  return {captured_len, dependent};
}

bool InterpositionStage::ProbeCaptureDependentDrops(Node& n,
                                                    const std::vector<ResolveCandidate>& all_candidates,
                                                    bool on_pv,
                                                    PvConstructionSession& session,
                                                    bool include_merged) {
  if (core_.IsShortenStoppedOrMemoryLimitHit(session)) {
    return false;
  }
  // 形だけの無効合の印は、取った駒で詰みが縮むかを見ない。分類probeの外の AND でも、除くと AND の手数が縮む
  // 形だけの打合は調べる。調べないと短い手数がTTに残り、親の AND がこの局面への応手を短く数える
  // (v3 short10000 rank 4326 の R*5d、T(P) = 2、T(P返却) = 4)。
  const auto is_static_drop = [&](const ResolveCandidate& candidate) {
    return candidate.lookup.pn == 0 &&
           detail::ClassifyDropInvalidity(n, candidate.move) == detail::DropInvalidity::kStatic;
  };
  if (!on_pv && std::none_of(all_candidates.begin(), all_candidates.end(), is_static_drop)) {
    return false;
  }
  // 除去済みの打合も調べるため、全応手を分類し直した複製を見る。
  auto classified = all_candidates;
  MarkInvalidInterpositions(n, classified, session);
  // 返却則の判定で玉方の局面の値を読む上限。TT の応手の手数は返却則より短いことがあるので、上界を超えて読む。
  const int retsq_cap = [&] {
    MateLen longest = MateLen::Zero();
    for (const auto& candidate : classified) {
      if (candidate.lookup.pn == 0) {
        longest = std::max(longest, candidate.lookup.len + 1);
      }
    }
    return static_cast<int>(longest.Len()) + kMemoExactProbeBeyondTtPlies;
  }();
  // 返却則の判定を session に残し、打合の分類が変わりうれば true を返す。
  const auto judge_by_retsq = [&](Move drop, Move capture) {
    using Verdict = RetSqDropJudgment::Verdict;
    const auto judgment = JudgeDropByRetSq(n, drop, retsq_cap, session);
    const std::uint64_t key = detail::CaptureDependenceKey(n, drop, MOVE_NONE);
    const auto len = static_cast<std::uint32_t>(judgment.len);
    if (judgment.verdict == Verdict::kKept) {
      session.retsq_futile_drops.erase(key);
      return session.retsq_kept_drop_len.insert_or_assign(key, len).second;
    }
    if (judgment.verdict != Verdict::kFutile) {
      return false;
    }
    session.retsq_kept_drop_len.erase(key);
    auto [it, inserted] = session.retsq_futile_drops.try_emplace(key, capture, len);
    if (!inserted && len >= it->second.second) {
      return false;
    }
    it->second.second = len;
    return true;
  };
  bool found_any = false;
  for (const auto& candidate : classified) {
    // 合流の印は升の全駒種を無駄合とするが、取った駒で詰みが縮む駒種は有効合になりうる。
    // 打合を判定し直す反復と include_merged では印を無視して判定し、有効合を戻せるようにする
    // (新桃花源 第1198手の 4f〜4h の銀・金・飛)。
    const bool skip_merged = candidate.merge_interposition && !session.memo_exact_probe_active && !include_merged;
    if (!candidate.invalid_drop || skip_merged || candidate.lookup.pn != 0 || !candidate.fixed_capture ||
        (candidate.virtual_capture_valid && session.retsq_judge_virtual_valid_drops)) {
      continue;
    }
    if (!on_pv &&
        (!is_static_drop(candidate) || candidate.lookup.len + 1 <= LongestValidReplyLen(classified, candidate.move))) {
      continue;
    }
    const Move drop = candidate.move;
    const Move capture = candidate.fixed_capture->capture;
    const std::uint64_t key = detail::CaptureDependenceKey(n, drop, capture);
    // 分類probeの外では、打合を判定し直す反復を始めたり厳密探索で決めたりせず、全幅探索だけで決める。最短の
    // 捕獲で T(P) を決めるので、印の捕獲だけでなく全ての捕獲で比べる(short1000 rank 320 の G*5f は、成らない
    // 捕獲では縮むが、最短の成る捕獲では縮まない)。
    if (!on_pv) {
      if (memo_.capture_dependent_drops.count(key) != 0) {
        continue;
      }
      const auto shortening =
          ReadCaptureShortening(n, drop, candidate.lookup.len - 1, memo_.static_drop_shortens_mate_reads);
      if (shortening.shortens &&
          (candidate.lookup.len <= MateLen{static_cast<std::uint32_t>(shortening.len + 1)} ||
           MateLen{static_cast<std::uint32_t>(shortening.len + 2)} > LongestValidReplyLen(classified, drop))) {
        memo_.capture_dependent_drops.insert(key);
        found_any = true;
      }
      continue;
    }
    const MateLen max_len = candidate.fixed_capture->branch_upper - 2;
    const std::uint64_t probe_key = key ^ (static_cast<std::uint64_t>(max_len.Len()) * 0xff51afd7ed558ccdULL);
    if (memo_.capture_dependent_drops.count(key) != 0 ||
        session.retsq_kept_drop_len.count(detail::CaptureDependenceKey(n, drop, MOVE_NONE)) != 0 ||
        !session.capture_dependence_probes.insert(probe_key).second) {
      continue;
    }
    if (session.capture_dependence_probes.size() > kPvSmallTableCapacity) {
      break;
    }
    // この全幅探索の局面数は短縮の予算から戻す。戻さないと、打合が見つからなくても短縮が早く打ち切られる。
    const ReadNodesRollback rollback_nodes{core_};
    const auto [captured_len, dependent] = ReadCaptureDependence(n, candidate, classified, max_len, session);
    // 上の全幅探索は合駒を全て数えるので、遠い無効合の先で上界と下界が離れると、どちらにも決まらない。
    // そこは返却則の厳密探索で決める。判定はこの構築の session だけに残す。memo_.capture_dependent_drops は
    // 構築をまたいで残り、他の構築で手数を持たない有効合になる。
    const int upper = captured_len.value_or(static_cast<int>(max_len.Len()));
    session.memo_exact_probe_undecided_drop |= !dependent && upper >= 2;
    if (session.memo_exact_probe_active && !dependent && upper >= 2) {
      found_any |= judge_by_retsq(drop, capture);
    }
    if (dependent) {
      memo_.capture_dependent_drops.insert(key);
      found_any = true;
    }
  }
  if (on_pv && session.memo_exact_probe_active && session.retsq_judge_virtual_valid_drops) {
    for (const auto& candidate : classified) {
      if (!candidate.virtual_capture_valid || candidate.lookup.pn != 0 || candidate.merge_interposition ||
          session.retsq_futile_drops.count(detail::CaptureDependenceKey(n, candidate.move, MOVE_NONE)) != 0) {
        continue;
      }
      // 仮想捕獲で有効合とした打合も、無駄合なら実際の捕獲で印を付ける。取れなければ返却則でも無駄合でない。
      const Move capture = FirstCheckingCapture(n, candidate.move);
      if (capture != MOVE_NONE) {
        found_any |= judge_by_retsq(candidate.move, capture);
      }
    }
  }
  return found_any;
}

bool InterpositionStage::ProbeInterpositionDrops(Node& n,
                                                 const std::vector<ResolveCandidate>& candidates,
                                                 const std::vector<ResolveCandidate>& all_candidates,
                                                 bool on_pv,
                                                 PvConstructionSession& session) {
  // 後の確認は all_candidates の写しを分類し直すので、前の確認の後に呼出側で分類し直さなくてよい。
  const bool virtual_capture_mate = core_.ProbeVirtualCaptureDrops(n, candidates, on_pv, session);
  const bool capture_dependent = ProbeCaptureDependentDrops(n, all_candidates, on_pv, session);
  return virtual_capture_mate || capture_dependent;
}

namespace {
using StateSet = std::unordered_set<PvValidationState, PvValidationStateHash>;

/// 専有TTの証明木を辿り、木の局面の詰みを通常TTへ写す。ORは写せる子を短い順に1つ、ANDは全ての子を写す。
/// 子を写し終えた局面だけを書くので、通常TTに書いた詰みは通常TTの中で辿れる。
class DetourProofExporter {
 public:
  DetourProofExporter(PvCorePort& main_core,
                      PvCorePort& private_core,
                      tt::TranspositionTable& private_tt,
                      Node& n,
                      std::uint64_t max_states,
                      std::uint64_t max_set_bytes = kDetourExportSetMaxBytes)
      : main_core_{main_core},
        private_core_{private_core},
        private_tt_{private_tt},
        n_{n},
        max_states_{max_states},
        sets_{max_set_bytes} {}

  bool Run() {
    if (!stops_.Empty() || ++states_ > max_states_) {
      return false;
    }
    const PvValidationState me{n_.BoardKey(), n_.OrHand()};
    const bool is_or = n_.GetNodeType() == NodeType::kOrNode;
    const auto children = detail::CollectProofChildren(private_core_, n_);
    bool ok = !children.broken && (is_or ? ExportAnyChild(children.moves) : ExportAllChildren(children.moves));
    // 1手詰めは先をTTへ保存しないことがあるので、通常TTの探索に任せる。
    if (!ok && is_or && FindMateInOneNearFirst(n_) != MOVE_NONE) {
      return Mark(kExported, me);
    }
    if (!ok) {
      Mark(kFailed, me);
      return false;
    }
    const auto result = private_tt_.Retrieve<LookupMode::kExactLen>(n_, MateLen::MaxLen()).result;
    if (result.Pn() == 0) {
      main_core_.StoreTt(n_, result);
      ++stored_;
    }
    return Mark(kExported, me);
  }

  std::uint64_t Stored() const { return stored_; }
  const PvStopReasons& Stops() const { return stops_; }
  std::uint64_t PeakSetBytes() const { return peak_set_bytes_; }

 private:
  bool ExportChild(Move move) {
    n_.DoMove(move);
    const bool ok = Run();
    n_.UndoMove();
    return ok;
  }

  bool ExportAnyChild(const std::vector<Move>& moves) {
    for (const Move move : moves) {
      const PvValidationState child{n_.BoardKeyAfter(move), n_.OrHandAfter(move)};
      if (sets_.Contains(kFailed, child) || n_.RepetitionStartOrInferiorAfter(move)) {
        continue;
      }
      if (sets_.Contains(kExported, child) || ExportChild(move)) {
        return true;
      }
    }
    return false;
  }

  bool ExportAllChildren(const std::vector<Move>& moves) {
    for (const Move move : moves) {
      const PvValidationState child{n_.BoardKeyAfter(move), n_.OrHandAfter(move)};
      if (sets_.Contains(kExported, child)) {
        continue;
      }
      if (sets_.Contains(kFailed, child) || n_.RepetitionStartOrInferiorAfter(move) || !ExportChild(move)) {
        return false;
      }
    }
    return true;
  }

  static constexpr std::size_t kExported = 0;
  static constexpr std::size_t kFailed = 1;

  /// 上限に達して足せないときは写し全体を打ち切る。足せないまま続けると同じ局面を繰り返し辿る。
  bool Mark(std::size_t set, const PvValidationState& state) {
    if (!sets_.Insert(set, state)) {
      stops_.Set(PvStopReason::kStateSetBytes);
      return false;
    }
    peak_set_bytes_ = std::max(peak_set_bytes_, sets_.Bytes());
    return true;
  }

  PvCorePort& main_core_;
  PvCorePort& private_core_;
  tt::TranspositionTable& private_tt_;
  Node& n_;
  std::uint64_t max_states_;
  std::uint64_t states_{0};
  std::uint64_t stored_{0};
  PvStopReasons stops_;
  std::uint64_t peak_set_bytes_{0};
  ByteBoundedStateSets<2> sets_;
};

/// OR `n` の通常TTの証明で、経路へ戻らない最も短い子。無ければ MOVE_NONE。
Move ShortestProofChild(PvCorePort& core, Node& n) {
  const auto children = detail::CollectProofChildren(core, n);
  if (children.broken) {
    return MOVE_NONE;
  }
  for (const Move move : children.moves) {
    if (!n.RepetitionStartOrInferiorAfter(move)) {
      return move;
    }
  }
  return MOVE_NONE;
}

struct ProvenDefenses {
  Move longest{MOVE_NONE};
  MateLen longest_len{MateLen::Zero()};
  Move second{MOVE_NONE};
  MateLen second_len{MateLen::Zero()};
  std::uint32_t proven{0};
};

/// AND `n` の通常TTで証明済みの応手のうち最長のものと次点。
ProvenDefenses LongestProvenDefense(PvCorePort& core, Node& n) {
  ProvenDefenses out;
  const ScopedPortExpansion scope{core, n, VisitState::kRevisited, MateLen::MaxLen()};
  const auto view = core.GetTopExpansion().GetView();
  for (std::uint32_t i = 0; i < view.Size(); ++i) {
    const auto result = view.GetResult(i);
    if (result.Pn() != 0) {
      continue;
    }
    const MateLen len = result.GetProvenData().len;
    ++out.proven;
    if (out.longest == MOVE_NONE || len > out.longest_len) {
      out.second = out.longest;
      out.second_len = out.longest == MOVE_NONE ? out.second_len : out.longest_len;
      out.longest = view.GetMove(i);
      out.longest_len = len;
    } else if (out.second == MOVE_NONE || len > out.second_len) {
      out.second = view.GetMove(i);
      out.second_len = len;
    }
  }
  return out;
}

MateLen ProvenLen(tt::TranspositionTable& tt, const Node& n) {
  const auto result = tt.Retrieve<LookupMode::kExactLen>(n, MateLen::MaxLen()).result;
  return result.Pn() == 0 ? result.GetProvenData().len : MateLen::MaxLen();
}
}  // namespace

DetourResolveStats InterpositionStage::ResolveInterpositionDetours(Node& n) {
  DetourResolveStats stats;
  // 64手差の応手を持てない短い詰みでは辿らない。辿るだけでも1手詰めの判定で node を使う。
  if (ProvenLen(core_.Tt(), n) <= MateLen{kWideDefenseMinGap}) {
    return stats;
  }
  auto budget = PvWorkBudget::Share::PerRun(PvWorkBudget::Get(PvLimit::kDetourNodes),
                                            PvWorkBudget::Get(PvLimit::kDetourSessionNodes));
  // 根から辿った手と、その後の局面。
  std::vector<Move> moves;
  std::vector<PvValidationState> path;
  StateSet on_path{{n.BoardKey(), n.OrHand()}};
  const auto unwind_to = [&](std::size_t len) {
    for (; path.size() > len; path.pop_back(), moves.pop_back()) {
      on_path.erase(path.back());
      n.UndoMove();
    }
  };
  const auto unwind = Defer([&] { unwind_to(0); });
  const auto push = [&](Move move) {
    n.DoMove(move);
    ++stats.walked;
    const PvValidationState state{n.BoardKey(), n.OrHand()};
    if (!on_path.insert(state).second) {
      n.UndoMove();
      return false;
    }
    moves.push_back(move);
    path.push_back(state);
    return true;
  };
  // 本線を辿り終えた後に、記録した順(本線の浅い順)に、分岐したANDまでの手順を戻して次点の応手から辿る。
  std::vector<std::vector<Move>> branches;
  std::size_t next_branch = 0;
  const auto resume_branch = [&] {
    while (next_branch < branches.size()) {
      const std::vector<Move>& line = branches[next_branch++];
      const auto common = std::mismatch(moves.begin(), moves.end(), line.begin(), line.end() - 1);
      unwind_to(static_cast<std::size_t>(common.first - moves.begin()));
      if (std::all_of(common.second, line.end(), push)) {
        ++stats.branches;
        return true;
      }
    }
    return false;
  };
  StateSet solved;
  // AND の次の手。迂回を解き直したときは、写した証明で応手の手数が変わるので同じ AND を引き直す(nullopt)。
  const auto next_of_and = [&]() -> std::optional<Move> {
    const auto [longest, longest_len, second, second_len, proven] = LongestProvenDefense(core_, n);
    if (longest == MOVE_NONE || n.RepetitionStartOrInferiorAfter(longest)) {
      return MOVE_NONE;
    }
    const PvValidationState after{n.BoardKeyAfter(longest), n.OrHandAfter(longest)};
    if (proven < 2 || solved.count(after) != 0) {
      return longest;
    }
    n.DoMove(longest);
    const Move capture = ShortestProofChild(core_, n);
    n.UndoMove();
    if (IsInterpositionDetour(n, longest, longest_len, second_len, capture)) {
      solved.insert(after);
      n.DoMove(longest);
      ResolveDetourAfterInterposition(n, budget, stats);
      n.UndoMove();
      return std::nullopt;
    }
    // 取られる合駒の枝は手順構築の短縮で縮みやすく、PVは次点の応手を通ることがある。
    // 次点の先にある迂回を見落とさないよう、次点も後で辿る(dificulu-05-kh1101 の ply 548)。
    if (branches.size() < kDetourMaxBranches && IsCapturedInterposition(n, longest, capture)) {
      branches.push_back(moves);
      branches.back().push_back(second);
    }
    return longest;
  };
  for (;;) {
    if (budget.NextNodeLimit() == 0 || n.GetDepth() + 1 >= kMaxDepthFromRoot || core_.ShouldStop()) {
      break;
    }
    Move next = MOVE_NONE;
    if (n.GetNodeType() == NodeType::kOrNode) {
      next = ShortestProofChild(core_, n);
    } else if (const auto move = next_of_and()) {
      next = *move;
    } else {
      continue;
    }
    if ((next == MOVE_NONE || !push(next)) && !resume_branch()) {
      break;
    }
  }
  return stats;
}

void InterpositionStage::ResolveDetourAfterInterposition(Node& n,
                                                         PvWorkBudget::Share& budget,
                                                         DetourResolveStats& stats) {
  const std::uint64_t node_limit = budget.NextNodeLimit();
  const MateLen main_len = ProvenLen(core_.Tt(), n);
  auto private_tt = std::make_unique<tt::TranspositionTable>();
  private_tt->Resize(kDetourResolveHashMb);
  private_tt->NewSearch();
  RootMoves private_moves;
  const auto private_core = core_.MakePrivateCore(*private_tt, private_moves);
  std::uint64_t spent = 0;
  const auto proof = private_core->SearchWithinNodes(n, node_limit, &spent, MateLen::MaxLen());
  budget.start_nodes += spent;
  stats.nodes += spent;
  ++stats.targets;
  // 解き直しは手順構築の作業枠の外で数え、その後の構築の作業量を変えない。
  PvWorkBudget::Exclude(spent);
  const bool shorter = proof && proof->Pn() == 0 && proof->GetProvenData().len < main_len;
  bool exported = false;
  std::uint64_t stored = 0;
  if (shorter) {
    ++stats.proven;
    private_tt->Store(n, *proof);
    DetourProofExporter exporter{core_, *private_core, *private_tt, n, node_limit};
    exported = exporter.Run();
    stored = exporter.Stored();
    stats.exported += exported ? 1 : 0;
    stats.stored += stored;
    stats.peak_set_bytes = std::max(stats.peak_set_bytes, exporter.PeakSetBytes());
    stats.set_byte_stops += exporter.Stops().Has(PvStopReason::kStateSetBytes) ? 1 : 0;
  }
}

}  // namespace komori::search
