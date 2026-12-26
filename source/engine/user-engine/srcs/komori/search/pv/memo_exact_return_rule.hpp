#ifndef KOMORI_SEARCH_PV_MEMO_EXACT_RETURN_RULE_HPP_
#define KOMORI_SEARCH_PV_MEMO_EXACT_RETURN_RULE_HPP_

// 返却則の規則の値の計算。製品の solver(memo_exact_solver.hpp)と script/exact_memo_probe.cpp が共有する。
// 規則の修正はここだけに入れる。探索(表、枝刈り、3 値判定)は両者で別の実装である。
//
// L は応手の手数、r は升の合を取って駒を玉方へ返した局面の手数である。L > r の合がある升の合を無効合とし、r
// が基準以下なら 無駄合とする。空中の合(玉から 2
// 升以上離れ、玉方の利きが無い升の合)は、取って駒を持ったまま基準の手数以内に詰んでも 無駄合とする。基準 m は max(M,
// A)(下の ReturnRuleBase)から始め、m で除けない合が残る升のうち、残る合の L の最大が 最も小さい升を残して m をその L
// に上げる。L の最大が同じ升はどれを先に残しても m が同じ値になるので、結果は順番に 依らない。

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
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
  // 空中の合を同じ升で取り、攻方が駒を持ったまま CaptureQuestionLimit の手数以内に詰むか。呼び出し側が求める。
  bool cap_mate{false};
  // cap_mate をまだ求めていない。
  bool cap_unknown{false};
};

// 合でない応手と、空中の合でない有効合の L の最大 M。無効合の印は付けてあること。
inline int ReturnRuleValidBase(const std::vector<RetResp>& rs) {
  int m = 0;
  for (const auto& x : rs) {
    if (!x.inv && !x.air) {
      m = std::max(m, x.L);
    }
  }
  return m;
}

// 無効合の印を付け、空中の合の基準の初めの値 B = max(M, A) を返す。
inline int ReturnRuleBase(std::vector<RetResp>& rs) {
  for (auto& x : rs) {
    x.inv = false;
    for (const auto& o : rs) {
      x.inv = x.inv || (x.drop && o.drop && to_sq(o.move) == to_sq(x.move) && o.L > o.r);
    }
  }
  const int m = ReturnRuleValidBase(rs);
  int a = 0;
  for (const auto& x : rs) {
    if (x.drop && x.adjacent && (!x.inv || x.r > m)) {
      a = std::max(a, x.L);
    }
  }
  return std::max(m, a);
}

// 空中の合 x の捕獲の問いの手数。b は ReturnRuleBase を cap + 2 で抑えた値。
// L > b の合は、取る手が最短(L - 2 手)のときだけ、L より短い基準で除ける。
inline int CaptureQuestionLimit(const RetResp& x, int b, int cap) {
  return x.L <= b ? b : std::min(x.L - 2, std::max(b, cap));
}

// 基準 m より長い空中の合で、捕獲の問いのほかに m で除く理由が無いもの。
inline bool AirDropExceeds(const RetResp& x, int m) {
  return x.air && x.L > m && x.r > m;
}
// AirDropExceeds の合を基準 m で除けるかが、捕獲の問いで決まるか。
inline bool CaptureDecides(const RetResp& x, int m) {
  return x.L <= m + 2;
}

struct AirDropStep {
  int next{0};                         // 次の基準。残る合が無ければ 0
  std::optional<std::size_t> unknown;  // 未定の合のうち、残れば次の基準が m + 2 に変わるもの
};

// 基準 m の次の基準。cap_unknown の合は残らないものとして数える。
inline AirDropStep NextAirDropBase(const std::vector<RetResp>& rs, int m) {
  std::array<int, SQ_NB> longest{};
  for (const auto& x : rs) {
    if (AirDropExceeds(x, m) && !(CaptureDecides(x, m) && (x.cap_unknown || x.cap_mate))) {
      int& l = longest[to_sq(x.move)];
      l = std::max(l, x.L);
    }
  }
  AirDropStep step;
  for (const int l : longest) {
    if (l > 0 && (step.next == 0 || l < step.next)) {
      step.next = l;
    }
  }
  if (step.next == m + 2) {
    return step;
  }
  for (std::size_t i = 0; i < rs.size(); ++i) {
    const auto& x = rs[i];
    // 同じ升により長い合が残れば、この合が残っても升の L の最大は変わらない。
    if (x.cap_unknown && AirDropExceeds(x, m) && CaptureDecides(x, m) && longest[to_sq(x.move)] == 0) {
      step.unknown = i;
      break;
    }
  }
  return step;
}

// 定義どおりに無効合と無駄合の印を付け、残る応手の L の最大を返す。
inline int ReturnRuleValue(std::vector<RetResp>& rs) {
  const int b = ReturnRuleBase(rs);
  for (auto& x : rs) {
    x.futile = x.air && (x.L > b || x.cap_mate || (x.inv && x.r <= b));
  }
  for (int m = b;;) {
    const int next = NextAirDropBase(rs, m).next;
    if (next == 0) {
      break;
    }
    for (auto& x : rs) {
      if (AirDropExceeds(x, m) && x.L <= next && !(CaptureDecides(x, m) && x.cap_mate)) {
        x.futile = false;
      }
    }
    m = next;
  }
  int m2 = ReturnRuleValidBase(rs);
  for (const auto& x : rs) {
    if (x.air && !x.inv && !x.futile) {
      m2 = std::max(m2, x.L);
    }
  }
  int v = 0;
  for (auto& x : rs) {
    x.futile = x.futile || (!x.air && x.inv && x.r <= m2);
    if (!x.futile) {
      v = std::max(v, x.L);
    }
  }
  return v;
}

struct WithinAnswer {
  std::optional<bool> within;  // 値が cap 以下か。未定の捕獲の問いに依るなら空
  std::size_t ask{0};          // within が空のとき、次に求める合
};

// 値が cap 以下か。答えを決めない捕獲の問いは深い詰みの木を読む(v6 unsound rank 1194 の L <= cap の合の問いは
// 1 回で 1 億読み)ので、答えが決まるまでに要る問いだけを返す。
inline WithinAnswer ReturnRuleWithin(std::vector<RetResp> rs, int cap) {
  const int b = ReturnRuleBase(rs);
  if (b > cap) {
    // B より長い空中の合が残れば必ず cap を超えるので、残した空中の合どうしの比較は答えを変えない。
    // 未定の合は、L <= cap なら無駄合でない方が(M2 を上げるだけ)、L > cap なら無駄合の方が「はい」に寄せる。
    const auto value_if = [&](bool favorable) {
      auto known = rs;
      for (auto& x : known) {
        if (x.cap_unknown) {
          x.cap_mate = (x.L > cap) == favorable;
          x.cap_unknown = false;
        }
      }
      return ReturnRuleValue(known);
    };
    if (value_if(true) > cap) {
      return {false};
    }
    if (value_if(false) <= cap) {
      return {true};
    }
    // L > cap の合は「いいえ」で値を決めうるので先に問う。
    std::optional<std::size_t> ask;
    for (std::size_t i = 0; i < rs.size(); ++i) {
      const auto& x = rs[i];
      if (x.cap_unknown && (!x.inv || x.r > b) && (!ask || (x.L > cap && rs[*ask].L <= cap))) {
        ask = i;
      }
    }
    return {std::nullopt, *ask};
  }

  // 未定の合を残すと後の合が除けることも残ることもあるので、両側に置く代わりに、届きうる基準をすべて調べる。
  std::vector<bool> reachable(static_cast<std::size_t>(cap) + 1, false);
  bool can_fit = false;
  bool can_exceed = false;
  const auto reach = [&](int m) {
    if (m > cap) {
      can_exceed = true;
    } else {
      reachable[static_cast<std::size_t>(m)] = true;
    }
  };
  std::optional<std::size_t> ask;
  reach(b);
  for (int m = b; m <= cap; ++m) {
    if (!reachable[static_cast<std::size_t>(m)]) {
      continue;
    }
    const AirDropStep step = NextAirDropBase(rs, m);
    if (step.next == 0) {
      can_fit = true;
    } else {
      reach(step.next);
    }
    if (step.unknown) {
      ask = ask ? ask : step.unknown;
      reach(m + 2);
    }
  }
  if (!can_fit) {
    return {false};
  }
  if (can_exceed) {
    return {std::nullopt, *ask};
  }

  // 残る空中の合は cap 以下なので、値が cap を超えうるのは、空中の合でない無効合が M2 で除けないときだけである。
  const int valid = ReturnRuleValidBase(rs);
  bool need_m2 = false;
  for (const auto& x : rs) {
    if (x.drop && !x.air && x.L > cap && x.r > valid) {
      if (x.r > cap) {
        return {false};
      }
      need_m2 = true;
    }
  }
  if (!need_m2) {
    return {true};
  }
  for (std::size_t i = 0; i < rs.size(); ++i) {
    const auto& x = rs[i];
    if (x.cap_unknown && (x.L > b ? x.r > b : !x.inv && x.L > valid)) {
      return {std::nullopt, i};
    }
  }
  return {ReturnRuleValue(rs) <= cap};
}

// 値と無駄合の印を決めるのに要る、次の捕獲の問い。無ければ空。b は ReturnRuleBase を cap + 2 で抑えた値。
inline std::optional<std::size_t> NextMarkQuestion(const std::vector<RetResp>& rs, int b) {
  for (std::size_t i = 0; i < rs.size(); ++i) {
    const auto& x = rs[i];
    if (x.cap_unknown && x.L <= b && (!x.inv || x.r > b)) {
      return i;
    }
  }
  for (int m = b;;) {
    for (std::size_t i = 0; i < rs.size(); ++i) {
      if (rs[i].cap_unknown && AirDropExceeds(rs[i], m) && CaptureDecides(rs[i], m)) {
        return i;
      }
    }
    const int next = NextAirDropBase(rs, m).next;
    if (next == 0) {
      return std::nullopt;
    }
    m = next;
  }
}

}  // namespace komori::search::memo_exact

#endif  // KOMORI_SEARCH_PV_MEMO_EXACT_RETURN_RULE_HPP_
