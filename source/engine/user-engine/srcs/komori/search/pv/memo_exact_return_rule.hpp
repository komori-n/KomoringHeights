#ifndef KOMORI_SEARCH_PV_MEMO_EXACT_RETURN_RULE_HPP_
#define KOMORI_SEARCH_PV_MEMO_EXACT_RETURN_RULE_HPP_

// 返却則の規則の値の計算。製品の solver(memo_exact_solver.hpp)と script/exact_memo_probe.cpp が共有する。
// 規則の修正はここだけに入れる。探索(表、枝刈り、3 値判定)は両者で別の実装である。

#include <algorithm>
#include <vector>

#include "komori/shogi/typedefs.hpp"

namespace komori::search::memo_exact {

// 返却則の判定に使う応手ごとの値。L は上限まで(超えれば上限 + 2)、r は cap まで(超えれば cap + 2)。
// cap 以下かを問うだけなら、この打ち切った値で定義どおりに計算した答えは正しい(超えた値どうしの比較が
// 答えを変えるのは、どちらにしても cap を超える応手が残るときだけである)。
struct RetResp {
  Move move;
  bool drop;
  bool air;
  bool adjacent;
  int L;
  int r;
  bool inv{false};
  bool futile{false};
};

// 定義どおりに無効合と無駄合の印を付け、残る応手の L の最大を返す。
inline int ReturnRuleValue(std::vector<RetResp>& rs) {
  for (auto& x : rs) {
    x.inv = false;
    for (const auto& o : rs) {
      x.inv = x.inv || (x.drop && o.drop && to_sq(o.move) == to_sq(x.move) && o.L > o.r);
    }
  }
  int m = 0;
  for (const auto& x : rs) {
    if (!x.inv && !x.air) {
      m = std::max(m, x.L);
    }
  }
  int a = 0;
  for (auto& x : rs) {
    x.futile = x.inv && x.r <= m;
    if (x.drop && x.adjacent && !x.futile) {
      a = std::max(a, x.L);
    }
  }
  int m2 = m;
  for (auto& x : rs) {
    if (x.air) {
      x.futile = x.futile || x.L <= std::max(m, a) + 2 || (x.inv && x.r <= std::max(m, a));
      if (!x.futile && !x.inv) {
        m2 = std::max(m2, x.L);
      }
    }
  }
  int v = 0;
  for (auto& x : rs) {
    x.futile = x.futile || (x.inv && x.r <= m2);
    if (!x.futile) {
      v = std::max(v, x.L);
    }
  }
  return v;
}

}  // namespace komori::search::memo_exact

#endif  // KOMORI_SEARCH_PV_MEMO_EXACT_RETURN_RULE_HPP_
