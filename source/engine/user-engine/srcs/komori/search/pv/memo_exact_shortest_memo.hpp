#ifndef KOMORI_SEARCH_PV_MEMO_EXACT_SHORTEST_MEMO_HPP_
#define KOMORI_SEARCH_PV_MEMO_EXACT_SHORTEST_MEMO_HPP_

#include <algorithm>
#include <limits>
#include <optional>

namespace komori::search::memo_exact {

/// 1局面の最短手数の読みの結果。返却則の読みは上限によらず同じ順に手数を 2 ずつ増やして進み、上限は打ち切る位置
/// だけを変えるので、上限の違う問いにも読み直さずに答えられる。上限で地平を決める kAirSqValid には使えない。
struct ShortestMemo {
  static constexpr int kUndecided = -2;

  /// 読み切った最短手数。まだ分からなければ -1。
  int shortest{-1};
  /// この手数以内に詰まないと読み切った上限。
  int no_mate_within{-1};
  /// この手数の段で読みが尽きたので、これ以上の上限の問いは同じ段で尽きる。
  int undecided_from{std::numeric_limits<int>::max()};

  /// 上限 `cap` の問いの答え(最短手数。詰まなければ -1、読み切れなければ kUndecided)。読む必要があれば nullopt。
  std::optional<int> Answer(int cap) const {
    if (shortest >= 0) {
      return cap >= shortest ? shortest : -1;
    }
    if (cap <= no_mate_within) {
      return -1;
    }
    if (cap >= undecided_from) {
      return kUndecided;
    }
    return std::nullopt;
  }

  void RecordShortest(int len) { shortest = len; }
  void RecordNoMate(int cap) { no_mate_within = std::max(no_mate_within, cap); }
  void RecordUndecided(int level) { undecided_from = std::min(undecided_from, level); }
};

}  // namespace komori::search::memo_exact

#endif  // KOMORI_SEARCH_PV_MEMO_EXACT_SHORTEST_MEMO_HPP_
