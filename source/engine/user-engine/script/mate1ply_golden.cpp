// Copyright 2026 komori-n
/**
 * @file mate1ply_golden.cpp
 * @brief Mate::mate_1ply / Mate::mate_1ply_for_pv の golden データを作る・照合する補助ツール。
 *
 * 局面から 1 手詰の手を求めて `sfen<TAB>mate_1ply<TAB>mate_1ply_for_pv` の TSV にする。
 * 高速化の編集前に本ツールで golden を固定し、編集後の実装と全件一致するかを `check` で確かめる。
 *
 * サブコマンド:
 *   fuzz   --seed S --count N [--out FILE]   玉周辺に駒を密に置いた詰将棋風のランダム局面の SFEN を出す
 *   mutate --seed S --per N --in FILE [--out FILE]  既存局面を数手分いじった近傍局面の SFEN を出す
 *   eval   --in FILE [--out FILE]            SFEN 一覧から golden TSV を作る
 *   check  --in GOLDEN [--show N]            golden TSV を現在の実装で再計算して照合する
 *   stats  --in FILE                         SFEN 一覧の結果分類の件数を出す
 *   bench  --in FILE [--reps N] [--limit M]  先頭 M 局面に対する mate_1ply の ns/call を測る（診断用）
 *   select --in GOLDEN --per-class N --random R --seed S [--out FILE]
 *                                            大きな golden TSV から、結果の分類（手番×分類）ごとに N 件、
 *                                            mate_1ply と mate_1ply_for_pv が食い違う局面から N 件、無作為に R
 * 件を抜き出す
 */

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <unordered_set>
#include <vector>

#include <bitboard.h>
#include <mate/mate.h>
#include <misc.h>
#include <position.h>
#include <thread.h>
#include <usi.h>

namespace {

// 決定的な疑似乱数 (splitmix64)。プラットフォームによらず同じ列になる。
class Rng {
 public:
  explicit Rng(std::uint64_t seed) : state_{seed} {}

  std::uint64_t Next() {
    state_ += 0x9e3779b97f4a7c15ULL;
    std::uint64_t z = state_;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
  }
  /// [0, n) の一様乱数
  int Uniform(int n) { return static_cast<int>(Next() % static_cast<std::uint64_t>(n)); }
  /// [0, 1) の実数
  double Real() { return static_cast<double>(Next() >> 11) / 9007199254740992.0; }
  bool Chance(double p) { return Real() < p; }

 private:
  std::uint64_t state_;
};

constexpr int kNumSquares = 81;
constexpr int kHandTypes = 7;  // PAWN..GOLD (types.h の PieceType の 1..7)

// 駒種ごとの総数 (PAWN, LANCE, KNIGHT, SILVER, BISHOP, ROOK, GOLD)
constexpr std::array<int, kHandTypes + 1> kTotal = {0, 18, 4, 4, 4, 2, 2, 4};

/// 盤面と持駒を直接いじるための表現。`piece[sq]` は {色, 駒種(成りを含む, KING=8)}。
struct Board {
  struct Cell {
    bool exists = false;
    Color color = BLACK;
    int type = 0;  // PieceType の数値 (1..14)
  };
  std::array<Cell, kNumSquares> cell;
  std::array<std::array<int, kHandTypes + 1>, COLOR_NB> hand{};  // hand[color][PAWN..GOLD]
  Color stm = BLACK;

  static int Index(int file, int rank) { return file * 9 + rank; }  // file: 0=1筋, rank: 0=一段目
};

const char* kBaseLetters = " PLNSBRGK";  // 駒種 1..8

std::string ToSfen(const Board& b) {
  std::ostringstream os;
  for (int rank = 0; rank < 9; ++rank) {
    int empty = 0;
    for (int file = 8; file >= 0; --file) {
      const auto& c = b.cell[Board::Index(file, rank)];
      if (!c.exists) {
        ++empty;
        continue;
      }
      if (empty > 0) {
        os << empty;
        empty = 0;
      }
      const bool promoted = c.type > 8;
      const int base = promoted ? c.type - 8 : c.type;
      if (promoted) {
        os << '+';
      }
      char ch = kBaseLetters[base];
      if (c.color == WHITE) {
        ch = static_cast<char>(ch - 'A' + 'a');
      }
      os << ch;
    }
    if (empty > 0) {
      os << empty;
    }
    if (rank != 8) {
      os << '/';
    }
  }
  os << ' ' << (b.stm == BLACK ? 'b' : 'w') << ' ';
  bool any = false;
  // 手駒の並びは SFEN の慣習 (飛 角 金 銀 桂 香 歩) に合わせる
  constexpr int kOrder[] = {6, 5, 7, 4, 3, 2, 1};
  for (const Color c : {BLACK, WHITE}) {
    for (const int t : kOrder) {
      const int n = b.hand[c][t];
      if (n == 0) {
        continue;
      }
      any = true;
      if (n > 1) {
        os << n;
      }
      char ch = kBaseLetters[t];
      if (c == WHITE) {
        ch = static_cast<char>(ch - 'A' + 'a');
      }
      os << ch;
    }
  }
  if (!any) {
    os << '-';
  }
  os << " 1";
  return os.str();
}

Board FromPosition(const Position& pos) {
  Board b;
  b.stm = pos.side_to_move();
  for (int file = 0; file < 9; ++file) {
    for (int rank = 0; rank < 9; ++rank) {
      const Square sq = static_cast<Square>(file * 9 + rank);
      const Piece pc = pos.piece_on(sq);
      if (pc == NO_PIECE) {
        continue;
      }
      auto& c = b.cell[Board::Index(file, rank)];
      c.exists = true;
      c.color = color_of(pc);
      c.type = static_cast<int>(type_of(pc));
    }
  }
  for (const Color c : {BLACK, WHITE}) {
    for (int t = 1; t <= kHandTypes; ++t) {
      b.hand[c][t] = hand_count(pos.hand_of(c), static_cast<PieceType>(t));
    }
  }
  return b;
}

/// 駒数・二歩・行き場のない駒の静的な検査。
bool IsStaticallyValid(const Board& b) {
  std::array<int, kHandTypes + 1> count{};
  int kings[COLOR_NB] = {0, 0};
  for (int file = 0; file < 9; ++file) {
    int pawns[COLOR_NB] = {0, 0};
    for (int rank = 0; rank < 9; ++rank) {
      const auto& c = b.cell[Board::Index(file, rank)];
      if (!c.exists) {
        continue;
      }
      if (c.type == 15) {  // 成金は存在しないが、SFEN の "+G" は読めてしまう
        return false;
      }
      if (c.type == 8) {
        ++kings[c.color];
        continue;
      }
      const int base = c.type > 8 ? c.type - 8 : c.type;
      ++count[base];
      const int rel_rank = c.color == BLACK ? rank : 8 - rank;  // 0 が敵陣最奥
      if (c.type == 1) {
        if (++pawns[c.color] > 1 || rel_rank == 0) {
          return false;
        }
      } else if (c.type == 2 && rel_rank == 0) {
        return false;
      } else if (c.type == 3 && rel_rank <= 1) {
        return false;
      }
    }
  }
  if (kings[BLACK] != 1 || kings[WHITE] != 1) {
    return false;
  }
  for (const Color c : {BLACK, WHITE}) {
    for (int t = 1; t <= kHandTypes; ++t) {
      count[t] += b.hand[c][t];
    }
  }
  for (int t = 1; t <= kHandTypes; ++t) {
    if (count[t] > kTotal[t]) {
      return false;
    }
  }
  return true;
}

/// 1 手詰ルーチンの前提 (手番側に王手がかかっておらず、非手番側の玉に王手がかかっていない) を満たすか。
bool IsLegalForMate1(const std::string& sfen, Position& pos, StateInfo& si) {
  pos.set(sfen, &si, Threads.main());
  const Color us = pos.side_to_move();
  if (pos.in_check()) {
    return false;
  }
  return !pos.attackers_to(us, pos.king_square(~us));
}

constexpr int kRelevantFiles = 9;

bool IsOnBoard(int file, int rank) {
  return file >= 0 && file < kRelevantFiles && rank >= 0 && rank < 9;
}

/// 駒種の重み (PAWN..GOLD の素の駒, 成駒, 玉は別扱い)
int PickType(Rng& rng) {
  // 歩 香 桂 銀 角 飛 金 と 成香 成桂 成銀 馬 龍
  static const int kWeights[] = {0, 24, 8, 8, 12, 8, 8, 14, 0, 5, 1, 1, 3, 4, 4, 0};
  int total = 0;
  for (const int w : kWeights) {
    total += w;
  }
  int r = rng.Uniform(total);
  for (int t = 0; t < 16; ++t) {
    if (r < kWeights[t]) {
      return t;
    }
    r -= kWeights[t];
  }
  return 1;
}

Board RandomBoard(Rng& rng) {
  Board b;
  b.stm = rng.Chance(0.5) ? BLACK : WHITE;
  const Color us = b.stm;
  const Color them = ~us;

  // 玉方の玉の位置
  int kf = 0;
  int kr = 0;
  const int mode = rng.Uniform(100);
  if (mode < 40) {
    // 攻方の陣地側 (玉方の玉が居そうな 1〜4 段目)
    kf = rng.Uniform(9);
    const int r = rng.Uniform(4);
    kr = them == WHITE ? r : 8 - r;
  } else if (mode < 70) {
    // 盤の端・隅
    if (rng.Chance(0.5)) {
      kf = rng.Chance(0.5) ? 0 : 8;
      kr = rng.Uniform(9);
    } else {
      kr = rng.Chance(0.5) ? 0 : 8;
      kf = rng.Uniform(9);
    }
  } else {
    kf = rng.Uniform(9);
    kr = rng.Uniform(9);
  }
  b.cell[Board::Index(kf, kr)] = {true, them, 8};

  const double p_adj = 0.15 + 0.8 * rng.Real();
  const double p_near = 0.05 + 0.6 * rng.Real();
  const double p_far = 0.12 * rng.Real() * rng.Real();
  const double p_defender_adj = 0.35 + 0.45 * rng.Real();

  for (int file = 0; file < 9; ++file) {
    for (int rank = 0; rank < 9; ++rank) {
      if (file == kf && rank == kr) {
        continue;
      }
      const int dist = std::max(std::abs(file - kf), std::abs(rank - kr));
      double p = p_far;
      if (dist == 1) {
        p = p_adj;
      } else if (dist == 2) {
        p = p_near;
      }
      if (!rng.Chance(p)) {
        continue;
      }
      const double p_def = dist == 1 ? p_defender_adj : (dist == 2 ? 0.45 : 0.5);
      const Color color = rng.Chance(p_def) ? them : us;
      b.cell[Board::Index(file, rank)] = {true, color, PickType(rng)};
    }
  }

  // 攻方の玉。盤上のどこでもよいが、遠くに置く方が多い。
  for (int tries = 0; tries < 20; ++tries) {
    const int f = rng.Uniform(9);
    const int r = rng.Uniform(9);
    if (b.cell[Board::Index(f, r)].exists) {
      continue;
    }
    b.cell[Board::Index(f, r)] = {true, us, 8};
    break;
  }

  // 手駒。攻方は厚めに持つ。
  const double p_us_hand = 0.15 + 0.5 * rng.Real();
  const double p_them_hand = 0.15 * rng.Real();
  for (int t = 1; t <= kHandTypes; ++t) {
    if (rng.Chance(p_us_hand)) {
      b.hand[us][t] = 1 + rng.Uniform(t == 1 ? 4 : (t == 5 || t == 6 ? 2 : 3));
    }
    if (rng.Chance(p_them_hand)) {
      b.hand[them][t] = 1 + rng.Uniform(t == 1 ? 4 : 2);
    }
  }
  return b;
}

/// 既存の局面を 1〜3 箇所いじる。
Board MutateBoard(const Board& src, Rng& rng) {
  Board b = src;
  const int edits = 1 + rng.Uniform(3);
  for (int e = 0; e < edits; ++e) {
    const int kind = rng.Uniform(100);
    // 玉方の玉の近傍をよく触る
    int kf = 0;
    int kr = 0;
    for (int i = 0; i < kNumSquares; ++i) {
      if (b.cell[i].exists && b.cell[i].type == 8 && b.cell[i].color != b.stm) {
        kf = i / 9;
        kr = i % 9;
      }
    }
    auto pick_square = [&]() {
      if (rng.Chance(0.7)) {
        for (int tries = 0; tries < 20; ++tries) {
          const int f = kf + rng.Uniform(5) - 2;
          const int r = kr + rng.Uniform(5) - 2;
          if (IsOnBoard(f, r)) {
            return Board::Index(f, r);
          }
        }
      }
      return rng.Uniform(kNumSquares);
    };
    if (kind < 25) {
      // 駒を消す (玉は消さない)
      const int i = pick_square();
      if (b.cell[i].exists && b.cell[i].type != 8) {
        b.cell[i] = {};
      }
    } else if (kind < 50) {
      // 駒を足す
      const int i = pick_square();
      if (!b.cell[i].exists) {
        b.cell[i] = {true, rng.Chance(0.5) ? b.stm : ~b.stm, PickType(rng)};
      }
    } else if (kind < 65) {
      // 駒の持ち主を変える (玉は除く)
      const int i = pick_square();
      if (b.cell[i].exists && b.cell[i].type != 8) {
        b.cell[i].color = ~b.cell[i].color;
      }
    } else if (kind < 80) {
      // 駒を別の升へ動かす (玉は除く)
      const int i = pick_square();
      const int j = pick_square();
      if (b.cell[i].exists && b.cell[i].type != 8 && !b.cell[j].exists) {
        b.cell[j] = b.cell[i];
        b.cell[i] = {};
      }
    } else if (kind < 90) {
      // 駒種を変える (玉は除く)
      const int i = pick_square();
      if (b.cell[i].exists && b.cell[i].type != 8) {
        b.cell[i].type = PickType(rng);
      }
    } else {
      // 手駒を増減する
      const Color c = rng.Chance(0.7) ? b.stm : ~b.stm;
      const int t = 1 + rng.Uniform(kHandTypes);
      if (rng.Chance(0.5)) {
        ++b.hand[c][t];
      } else if (b.hand[c][t] > 0) {
        --b.hand[c][t];
      }
    }
  }
  return b;
}

std::string MoveText(Move m) {
  return m == MOVE_NONE ? std::string{"none"} : to_usi_string(m);
}

struct Mate1Result {
  Move mate_1ply = MOVE_NONE;
  Move for_pv = MOVE_NONE;
};

Mate1Result Evaluate(const Position& pos) {
  Mate1Result r;
  r.mate_1ply = Mate::mate_1ply(pos);
  r.for_pv = Mate::mate_1ply_for_pv(pos);
  return r;
}

std::ostream& OpenOut(const std::string& path, std::ofstream& file) {
  if (path.empty() || path == "-") {
    return std::cout;
  }
  file.open(path);
  if (!file) {
    std::cerr << "cannot open " << path << "\n";
    std::exit(3);
  }
  return file;
}

/// バッファを吐き出し、書き込みに失敗していれば非 0 を返す。
int FinishOut(std::ostream& out) {
  out.flush();
  if (!out) {
    std::cerr << "write failed\n";
    return 3;
  }
  return 0;
}

std::vector<std::string> ReadLines(const std::string& path) {
  std::ifstream in(path);
  if (!in) {
    std::cerr << "cannot open " << path << "\n";
    std::exit(3);
  }
  std::vector<std::string> lines;
  std::string line;
  while (std::getline(in, line)) {
    if (!line.empty() && line[0] != '#') {
      lines.push_back(line);
    }
  }
  return lines;
}

/// 結果の分類名。打ち・移動・成・取りを区別する。
std::string Classify(const Position& pos, Move m) {
  if (m == MOVE_NONE) {
    return "none";
  }
  std::string s;
  if (is_drop(m)) {
    s = std::string{"drop-"} + to_usi_string(m).substr(0, 1);
  } else {
    const PieceType pt = type_of(pos.piece_on(from_sq(m)));
    s = "move-" + std::to_string(static_cast<int>(pt));
    if (is_promote(m)) {
      s += "-promote";
    }
    if (pos.capture(m)) {
      s += "-capture";
    }
  }
  return s;
}

int CmdFuzz(const std::map<std::string, std::string>& opt) {
  Rng rng{std::stoull(opt.at("seed"))};
  const std::size_t count = std::stoull(opt.at("count"));
  std::ofstream file;
  std::ostream& out = OpenOut(opt.count("out") ? opt.at("out") : "", file);
  Position pos;
  StateInfo si;
  std::unordered_set<std::string> seen;
  std::size_t attempts = 0;
  while (seen.size() < count) {
    ++attempts;
    const Board b = RandomBoard(rng);
    if (!IsStaticallyValid(b)) {
      continue;
    }
    const std::string sfen = ToSfen(b);
    if (!IsLegalForMate1(sfen, pos, si)) {
      continue;
    }
    if (seen.insert(sfen).second) {
      out << sfen << '\n';
    }
  }
  std::cerr << "fuzz: " << seen.size() << " positions from " << attempts << " attempts\n";
  return FinishOut(out);
}

int CmdMutate(const std::map<std::string, std::string>& opt) {
  Rng rng{std::stoull(opt.at("seed"))};
  const int per = std::stoi(opt.at("per"));
  const auto src_lines = ReadLines(opt.at("in"));
  std::ofstream file;
  std::ostream& out = OpenOut(opt.count("out") ? opt.at("out") : "", file);
  Position pos;
  StateInfo si;
  std::unordered_set<std::string> seen;
  std::size_t produced = 0;
  for (const auto& line : src_lines) {
    pos.set(line, &si, Threads.main());
    const Board src = FromPosition(pos);
    int made = 0;
    for (int tries = 0; tries < per * 8 && made < per; ++tries) {
      const Board b = MutateBoard(src, rng);
      if (!IsStaticallyValid(b)) {
        continue;
      }
      const std::string sfen = ToSfen(b);
      if (!IsLegalForMate1(sfen, pos, si)) {
        continue;
      }
      if (seen.insert(sfen).second) {
        out << sfen << '\n';
        ++made;
        ++produced;
      }
    }
  }
  std::cerr << "mutate: " << produced << " positions from " << src_lines.size() << " sources\n";
  return FinishOut(out);
}

int CmdEval(const std::map<std::string, std::string>& opt) {
  const auto lines = ReadLines(opt.at("in"));
  std::ofstream file;
  std::ostream& out = OpenOut(opt.count("out") ? opt.at("out") : "", file);
  Position pos;
  StateInfo si;
  for (const auto& line : lines) {
    pos.set(line, &si, Threads.main());
    if (pos.in_check()) {
      std::cerr << "skip (in check): " << line << "\n";
      continue;
    }
    const auto r = Evaluate(pos);
    out << line << '\t' << MoveText(r.mate_1ply) << '\t' << MoveText(r.for_pv) << '\n';
  }
  return FinishOut(out);
}

int CmdCheck(const std::map<std::string, std::string>& opt) {
  const auto lines = ReadLines(opt.at("in"));
  if (lines.empty()) {
    std::cerr << "no positions in " << opt.at("in") << "\n";
    return 1;
  }
  const int show = opt.count("show") ? std::stoi(opt.at("show")) : 10;
  Position pos;
  StateInfo si;
  std::size_t bad = 0;
  for (const auto& line : lines) {
    std::istringstream iss{line};
    std::string sfen;
    std::string m1;
    std::string m2;
    std::getline(iss, sfen, '\t');
    std::getline(iss, m1, '\t');
    std::getline(iss, m2, '\t');
    pos.set(sfen, &si, Threads.main());
    const auto r = Evaluate(pos);
    const std::string a = MoveText(r.mate_1ply);
    const std::string b = MoveText(r.for_pv);
    if (a != m1 || b != m2) {
      if (static_cast<int>(bad) < show) {
        std::cout << "MISMATCH " << sfen << " expected " << m1 << "/" << m2 << " got " << a << "/" << b << "\n";
      }
      ++bad;
    }
  }
  std::cout << "checked " << lines.size() << " positions, mismatches " << bad << "\n";
  return bad == 0 ? 0 : 1;
}

int CmdStats(const std::map<std::string, std::string>& opt) {
  const auto lines = ReadLines(opt.at("in"));
  Position pos;
  StateInfo si;
  std::map<std::string, std::size_t> hist_a;
  std::map<std::string, std::size_t> hist_b;
  std::size_t differ = 0;
  for (const auto& line : lines) {
    std::string sfen = line.substr(0, line.find('\t'));
    pos.set(sfen, &si, Threads.main());
    if (pos.in_check()) {
      continue;
    }
    const auto r = Evaluate(pos);
    ++hist_a[Classify(pos, r.mate_1ply)];
    ++hist_b[Classify(pos, r.for_pv)];
    differ += r.mate_1ply != r.for_pv;
  }
  std::cout << "positions " << lines.size() << ", mate_1ply != for_pv " << differ << "\n";
  std::cout << "[mate_1ply]\n";
  for (const auto& [k, v] : hist_a) {
    std::cout << "  " << k << " " << v << "\n";
  }
  std::cout << "[mate_1ply_for_pv]\n";
  for (const auto& [k, v] : hist_b) {
    std::cout << "  " << k << " " << v << "\n";
  }
  return 0;
}

int CmdSelect(const std::map<std::string, std::string>& opt) {
  const auto lines = ReadLines(opt.at("in"));
  const std::size_t per_class = std::stoull(opt.at("per-class"));
  const std::size_t random_count = std::stoull(opt.at("random"));
  Rng rng{std::stoull(opt.at("seed"))};
  Position pos;
  StateInfo si;

  // バケットごとの reservoir sampling。値は lines の添字。
  struct Bucket {
    std::vector<std::size_t> picked;
    std::size_t seen = 0;
  };
  auto offer = [&](Bucket& bucket, std::size_t index, std::size_t capacity) {
    ++bucket.seen;
    if (bucket.picked.size() < capacity) {
      bucket.picked.push_back(index);
    } else {
      const std::size_t j = static_cast<std::size_t>(rng.Next() % bucket.seen);
      if (j < capacity) {
        bucket.picked[j] = index;
      }
    }
  };
  std::map<std::string, Bucket> buckets;
  Bucket random_bucket;
  for (std::size_t i = 0; i < lines.size(); ++i) {
    const std::string sfen = lines[i].substr(0, lines[i].find('\t'));
    pos.set(sfen, &si, Threads.main());
    const auto r = Evaluate(pos);
    const std::string color = pos.side_to_move() == BLACK ? "b" : "w";
    offer(buckets["m1:" + color + ":" + Classify(pos, r.mate_1ply)], i, per_class);
    offer(buckets["pv:" + color + ":" + Classify(pos, r.for_pv)], i, per_class);
    if (r.mate_1ply != r.for_pv) {
      offer(buckets["differ:" + color], i, per_class);
    }
    // 空き王手を兼ねる移動 (両王手を含む) で詰ませる手は少ないので別枠で集める。
    for (const Move m : {r.mate_1ply, r.for_pv}) {
      if (m != MOVE_NONE && !is_drop(m) && (pos.blockers_for_king(~pos.side_to_move()) & from_sq(m))) {
        offer(buckets["discovered:" + color + ":" + Classify(pos, m)], i, per_class);
      }
    }
    offer(random_bucket, i, random_count);
  }
  std::set<std::size_t> chosen(random_bucket.picked.begin(), random_bucket.picked.end());
  for (const auto& [name, bucket] : buckets) {
    chosen.insert(bucket.picked.begin(), bucket.picked.end());
  }
  std::ofstream file;
  std::ostream& out = OpenOut(opt.count("out") ? opt.at("out") : "", file);
  for (const std::size_t i : chosen) {
    out << lines[i] << '\n';
  }
  std::cerr << "select: " << chosen.size() << " of " << lines.size() << " lines, " << buckets.size() << " buckets\n";
  return FinishOut(out);
}

int CmdBench(const std::map<std::string, std::string>& opt) {
  auto lines = ReadLines(opt.at("in"));
  const std::size_t limit = opt.count("limit") ? std::stoull(opt.at("limit")) : 20000;
  const int reps = opt.count("reps") ? std::stoi(opt.at("reps")) : 200;
  if (lines.size() > limit) {
    lines.resize(limit);
  }
  std::vector<std::unique_ptr<StateInfo>> states;
  std::vector<std::unique_ptr<Position>> positions;
  for (const auto& line : lines) {
    states.push_back(std::make_unique<StateInfo>());
    positions.push_back(std::make_unique<Position>());
    positions.back()->set(line.substr(0, line.find('\t')), states.back().get(), Threads.main());
  }
  std::uint64_t checksum = 0;
  std::size_t calls = 0;
  const auto start = std::chrono::steady_clock::now();
  for (int r = 0; r < reps; ++r) {
    for (const auto& p : positions) {
      if (p->in_check()) {
        continue;
      }
      checksum += static_cast<std::uint64_t>(Mate::mate_1ply(*p));
      ++calls;
    }
  }
  const auto elapsed = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count();
  std::cout << "calls " << calls << " ns/call " << elapsed / static_cast<double>(calls) << " checksum " << checksum
            << "\n";
  return 0;
}

void Usage() {
  std::cerr << "usage: mate1ply_golden fuzz --seed S --count N [--out F]\n"
               "       mate1ply_golden mutate --seed S --per N --in F [--out F]\n"
               "       mate1ply_golden eval --in F [--out F]\n"
               "       mate1ply_golden check --in GOLDEN [--show N]\n"
               "       mate1ply_golden stats --in F\n"
               "       mate1ply_golden select --in GOLDEN --per-class N --random R --seed S [--out F]\n";
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    Usage();
    return 2;
  }
  const std::string cmd{argv[1]};
  std::map<std::string, std::string> opt;
  for (int i = 2; i + 1 < argc; i += 2) {
    const std::string key{argv[i]};
    if (key.rfind("--", 0) != 0) {
      Usage();
      return 2;
    }
    opt[key.substr(2)] = argv[i + 1];
  }

  CommandLine::init(argc, argv);
  USI::init(Options);
  Bitboards::init();
  Position::init();
  Threads.set(1);

  int rc = 2;
  if (cmd == "fuzz" && opt.count("seed") && opt.count("count")) {
    rc = CmdFuzz(opt);
  } else if (cmd == "mutate" && opt.count("seed") && opt.count("per") && opt.count("in")) {
    rc = CmdMutate(opt);
  } else if (cmd == "eval" && opt.count("in")) {
    rc = CmdEval(opt);
  } else if (cmd == "check" && opt.count("in")) {
    rc = CmdCheck(opt);
  } else if (cmd == "stats" && opt.count("in")) {
    rc = CmdStats(opt);
  } else if (cmd == "bench" && opt.count("in")) {
    rc = CmdBench(opt);
  } else if (cmd == "select" && opt.count("in") && opt.count("per-class") && opt.count("random") && opt.count("seed")) {
    rc = CmdSelect(opt);
  } else {
    Usage();
  }
  Threads.set(0);
  // check / stats / bench の出力と、--out を指定しない場合の出力をここで確かめる
  if (rc == 0) {
    rc = FinishOut(std::cout);
  }
  return rc;
}
