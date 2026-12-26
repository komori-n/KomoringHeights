// Copyright 2026 komori-n
// Exact bounded solver for the memo definition of futile interposition (M, L(d), T(P), T(P_return)).
#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iostream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <bitboard.h>
#include <mate/mate.h>
#include <misc.h>
#include <position.h>
#include <sys/mman.h>
#include <thread.h>
#include <usi.h>

#include "komori/common/defer.hpp"
#include "komori/search/pv/memo_exact_return_rule.hpp"
#include "komori/search/pv/rule/redundant_interposition.hpp"
#include "komori/shogi/node.hpp"
#include "komori/shogi/path_keys.hpp"

namespace {

using komori::Defer;
using komori::IsInterposition;
using komori::Node;
using komori::NodeType;
using komori::TryGetCheckerSquare;
using komori::search::memo_exact::CaptureQuestionLimit;
using komori::search::memo_exact::NextMarkQuestion;
using komori::search::memo_exact::RetResp;
using komori::search::memo_exact::ReturnRuleBase;
using komori::search::memo_exact::ReturnRuleValue;
using komori::search::memo_exact::ReturnRuleWithin;

constexpr int kNoAncDep = 100000;
// 規則に依らない下界用: 玉方の打ちをすべて禁じる(--skip-drops)。raw mode だけで効く。
bool g_skip_drops = false;
// 無効合の判定で T(P) を探す地平(根からの手数)。--capture-mate-cap、無ければ --max-cap に根の深さを足す。
int g_capture_mate_horizon = 0;
// 無効合の判定を残す表の上限(--inv-limit)。上限に達した後の判定は残さず毎回計算するので、値は変わらない。
std::size_t g_inv_limit = std::size_t{1} << 22;
// 捕獲後に詰まないことの証明(NoMateProven)1回の読みの上限(--nomate-budget)。超えたら不明とする。
std::int64_t g_nomate_budget = 300;

// 無駄合の定義の試作(--rule)。kMemo は定義文書どおりで、ほかは比較用の候補。
// kDist: 無効合で L <= M + 2δ(δ は玉からの距離)。kGeom: kDist の候補に、玉方の利きの無い δ>=2 の合を足す。
// kKept: 無効合で L <= M + 2。M に、残した(無駄合でない)無効合の L も含める(L の昇順に決める)。
// kRet: 合はすべて候補。捕獲駒を返した局面が M 以内で詰めば無駄合。M は kKept と同じく残した合を含める。
// kSq: 同じ升の打合のどれかが無効合なら、その升の打合はすべて無効合とし、L をその無効合の L(最小)にそろえる。
// kAir: 空中の合(玉から2升以上離れ、玉方の利きが無い升の打合)は、L <= max(M, A) + 2 なら無駄合。
//       A は玉の隣の升への打合のうち無駄合でないものの L の最大。M は空中の合を除いて求める。
//       そのあと、残った空中の有効合も M に入れて、memo と同じ無効合の比較をやり直す。
// kAirSq: kSq と kAir を両方使う。
// kAirSqValid: kAirSq で、そろえるのを有効合だけにする。無効合は自分の L を保つ(駒の盤上の働きの差を数える)。
// kAirSqUp: kAirSq で、L が升の無効合の L(最小)以下の有効合だけをその L に上げる。ほかの合は memo のまま。
// kRetSq: 返却則。升の打合に L > r(升) があれば升ごと無効合、r <= M なら無駄合。
//         空中の合は L の小さい升から順に判定し、同じ升で取って駒を持ったまま基準の手数以内に詰めば無駄合。基準は
//         max(M, A) から始め、残した空中の合の L に上げる。
enum class Rule { kMemo, kDist, kGeom, kKept, kRet, kSq, kAir, kAirSq, kAirSqValid, kAirSqUp, kRetSq };
Rule g_rule = Rule::kMemo;

// --profile: piece-square 規則の処理ごとの時間を stderr に出す。入れ子では内側の処理に数える(self)。
// incl は、同じ組の処理が外側に無いときだけ数えた包含時間(組の間では重なる)。
class Profiler {
 public:
  enum Phase { kOther, kSqL, kSqInv, kOwnInv, kLongWithin, kWitness, kFallback, kClsL, kClsInv, kNum };
  enum Group { kGroupSq, kGroupFallback, kGroupNum };

  void Enter(Phase p) {
    const auto now = std::chrono::steady_clock::now();
    self_[stack_.back()] += now - last_;
    last_ = now;
    ++calls_[p];
    const int g = GroupOf(p);
    if (g >= 0 && depth_[g]++ == 0) {
      start_[g] = now;
    }
    stack_.push_back(p);
  }
  void Leave() {
    const auto now = std::chrono::steady_clock::now();
    const Phase p = stack_.back();
    self_[p] += now - last_;
    last_ = now;
    stack_.pop_back();
    const int g = GroupOf(p);
    if (g >= 0 && --depth_[g] == 0) {
      incl_[g] += now - start_[g];
    }
  }
  void Report() {
    Leave();
    static constexpr const char* kNames[kNum] = {"other",   "sq_L",     "sq_inv", "own_inv", "long_within",
                                                 "witness", "fallback", "cls_L",  "cls_inv"};
    std::cerr << "{\"profile\":{";
    for (int p = 0; p < kNum; ++p) {
      std::cerr << (p ? "," : "") << "\"" << kNames[p] << "\":[" << Ms(self_[p]) << "," << calls_[p] << "]";
    }
    std::cerr << "},\"incl_sq\":" << Ms(incl_[kGroupSq]) << ",\"incl_fallback\":" << Ms(incl_[kGroupFallback]) << "}\n";
  }

 private:
  static int GroupOf(Phase p) {
    switch (p) {
      case kSqL:
      case kSqInv:
      case kOwnInv:
        return kGroupSq;
      case kFallback:
        return kGroupFallback;
      default:
        return -1;
    }
  }
  static std::int64_t Ms(std::chrono::steady_clock::duration d) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(d).count();
  }

  std::vector<Phase> stack_{kOther};
  std::chrono::steady_clock::time_point last_{std::chrono::steady_clock::now()};
  std::array<std::chrono::steady_clock::duration, kNum> self_{};
  std::array<std::uint64_t, kNum> calls_{};
  std::array<int, kGroupNum> depth_{};
  std::array<std::chrono::steady_clock::time_point, kGroupNum> start_{};
  std::array<std::chrono::steady_clock::duration, kGroupNum> incl_{};
};
Profiler* g_prof = nullptr;

struct ProfScope {
  explicit ProfScope(Profiler::Phase p) {
    if (g_prof) {
      g_prof->Enter(p);
    }
  }
  ~ProfScope() {
    if (g_prof) {
      g_prof->Leave();
    }
  }
  ProfScope(const ProfScope&) = delete;
  ProfScope& operator=(const ProfScope&) = delete;
};

// 局面(盤面のキー)の集合の bloom。経路と、証明が依存した局面(Deps)の多いものに使う。詰みの再利用は、依存した
// 局面が今の経路と重ならないときに限る。数百局面の証明では 960 ビットの bit が埋まって経路と偽に重なり、詰みの
// 記録を読み直していたので、製品の返却則の solver(memo_exact_bloom.hpp)と同じ 4096 ビットにする。
class Bloom {
 public:
  static constexpr int kWords = 64;
  static constexpr int kBits = 64 * kWords;
  static Bloom Of(Key k) { return OfBit(IndexOf(k)); }
  static Bloom OfBit(int i) {
    Bloom b;
    b.w_[i / 64] = 1ULL << (i % 64);
    return b;
  }
  bool Test(int i) const { return ((w_[i / 64] >> (i % 64)) & 1U) != 0; }
  void Set(int i) { w_[i / 64] |= 1ULL << (i % 64); }
  void Reset(int i) { w_[i / 64] &= ~(1ULL << (i % 64)); }
  std::uint64_t Word(int i) const { return w_[i]; }
  void OrWord(int i, std::uint64_t w) { w_[i] |= w; }
  int Count() const {
    int c = 0;
    for (const std::uint64_t w : w_) {
      c += __builtin_popcountll(w);
    }
    return c;
  }
  template <typename F>
  void ForEachBit(F f) const {
    for (int i = 0; i < kWords; ++i) {
      for (std::uint64_t x = w_[i]; x != 0; x &= x - 1) {
        f(i * 64 + __builtin_ctzll(x));
      }
    }
  }
  Bloom& operator|=(const Bloom& o) {
    for (int i = 0; i < kWords; ++i) {
      w_[i] |= o.w_[i];
    }
    return *this;
  }
  friend Bloom operator|(Bloom a, const Bloom& b) { return a |= b; }
  bool Intersects(const Bloom& o) const {
    std::uint64_t x = 0;
    for (int i = 0; i < kWords; ++i) {
      x |= w_[i] & o.w_[i];
    }
    return x != 0;
  }
  static int IndexOf(Key k) {
    return static_cast<int>((static_cast<unsigned __int128>(k ^ (k >> 17)) * static_cast<unsigned>(kBits)) >> 64);
  }
  const std::array<std::uint64_t, kWords>& Words() const { return w_; }
  static Bloom FromWords(const std::array<std::uint64_t, kWords>& w) {
    Bloom b;
    b.w_ = w;
    return b;
  }

 private:
  std::array<std::uint64_t, kWords> w_{};
};

// 局面の 32 ビットの指紋。上位 12 ビットは Bloom の番号なので、指紋から bloom を作れる。最下位ビットは 1 にし、
// Deps の空きの 0 と区別する。
using Fingerprint = std::uint32_t;
constexpr int kFingerprintLowBits = 20;
static_assert(Bloom::kBits <= (1 << (32 - kFingerprintLowBits)));
inline Fingerprint FingerprintOf(Key k) {
  return static_cast<Fingerprint>(Bloom::IndexOf(k)) << kFingerprintLowBits |
         (static_cast<Fingerprint>(k) & ((1U << kFingerprintLowBits) - 1)) | 1U;
}
inline int BloomIndexOf(Fingerprint f) {
  return static_cast<int>(f >> kFingerprintLowBits);
}

// 証明が依存した局面。局面が kMaxKeys 以下なら指紋を並べ、それより多ければ bloom にする。詰みの記録を今の経路と
// 照合するとき、bloom は cap 2・3 の小さな証明でも偽に重なることが多い。指紋の並びなら偽の重なりは 2^-32 程度になる。
// 並びと bloom を同じ語に置く。表には DepsStore で詰めて置く。
class Deps {
 public:
  static constexpr int kMaxKeys = 2 * Bloom::kWords - 1;
  using Words = std::array<std::uint64_t, Bloom::kWords>;

  static Deps Of(Key k) {
    Deps d;
    d.Push(FingerprintOf(k));
    return d;
  }
  static Deps FromKeys(const Fingerprint* f, int n) {
    Deps d;
    for (int i = 0; i < n; ++i) {
      d.Push(f[i]);
    }
    return d;
  }
  static Deps FromBloom(const Bloom& b) {
    Deps d;
    d.w_ = b.Words();
    d.n_ = kOverflow;
    return d;
  }
  bool HasKeys() const { return n_ != kOverflow; }
  // 以下の 2 つは HasKeys() のときだけ使う。
  int Size() const { return n_; }
  Fingerprint At(int i) const { return static_cast<Fingerprint>(w_[i / 2] >> (32 * (i % 2))); }
  void OrInto(Bloom& b) const {
    if (HasKeys()) {
      for (int i = 0; i < n_; ++i) {
        b.Set(BloomIndexOf(At(i)));
      }
    } else {
      b |= Bloom::FromWords(w_);
    }
  }
  Deps& operator|=(const Deps& o) {
    if (!HasKeys() || !o.HasKeys()) {
      return ToBloomOr(o);
    }
    // 少ない方の指紋を多い方へ足す。
    if (o.n_ > n_) {
      Deps t = o;
      t.MergeKeys(*this);
      return *this = t;
    }
    MergeKeys(o);
    return *this;
  }
  friend Deps operator|(Deps a, const Deps& b) { return a |= b; }

 private:
  static constexpr std::uint8_t kOverflow = 0xff;

  void MergeKeys(const Deps& o) {
    for (int i = 0; i < o.n_; ++i) {
      const Fingerprint f = o.At(i);
      if ((sig_ & SigOf(f)) != 0 && Contains(f)) {
        continue;
      }
      if (n_ == kMaxKeys) {
        ToBloomOr(o);
        return;
      }
      Push(f);
    }
  }
  // 空きは 0 で、指紋は 0 にならないので、使っている語の全体を比べてよい。
  bool Contains(Fingerprint f) const {
    constexpr std::uint64_t kLo = 0xffffffffULL;
    const std::uint64_t hi = static_cast<std::uint64_t>(f) << 32;
    bool hit = false;
    for (int i = 0; i < (n_ + 1) / 2; ++i) {
      const std::uint64_t w = w_[i];
      hit |= ((w & kLo) == f) | ((w & ~kLo) == hi);
    }
    return hit;
  }
  // 指紋の 1 ビットの印。印が無ければ Contains を省ける。
  static std::uint32_t SigOf(Fingerprint f) { return 1U << ((f >> 1) & 31); }
  void Push(Fingerprint f) {
    w_[n_ / 2] |= static_cast<std::uint64_t>(f) << (32 * (n_ % 2));
    sig_ |= SigOf(f);
    ++n_;
  }
  Deps& ToBloomOr(const Deps& o) {
    Bloom b;
    OrInto(b);
    o.OrInto(b);
    w_ = b.Words();
    n_ = kOverflow;
    return *this;
  }

  Words w_{};
  std::uint32_t sig_{0};
  std::uint8_t n_{0};
};

// 表に残す Deps の置き場。多くは指紋が数個か bloom の bit が数個なので、指紋か bit の番号を並べ、bit の多い
// bloom だけ語を並べる。置き換えた記録の領域は表を捨てるまで残す。vector の伸長のように一時に 2 倍のメモリを
// 使わないよう、固定の大きさの塊に置き、記録は塊をまたがない。
class DepsStore {
 public:
  using Handle = std::uint32_t;

  Handle Add(Key tag, const Deps& d) {
    std::array<std::uint32_t, kMaxRecordWords> buf;
    int len = 0;
    buf[len++] = static_cast<std::uint32_t>(tag);
    buf[len++] = static_cast<std::uint32_t>(tag >> 32);
    if (d.HasKeys()) {
      buf[len++] = kKeys << kKindShift | static_cast<std::uint32_t>(d.Size());
      for (int i = 0; i < d.Size(); ++i) {
        buf[len++] = d.At(i);
      }
    } else {
      Bloom b;
      d.OrInto(b);
      const int count = b.Count();
      if (count < kDense) {
        buf[len++] = kSparse << kKindShift | static_cast<std::uint32_t>(count);
        int j = 0;
        b.ForEachBit([&](int i) {
          if (j % 2 == 0) {
            buf[len++] = static_cast<std::uint32_t>(i);
          } else {
            buf[len - 1] |= static_cast<std::uint32_t>(i) << 16;
          }
          ++j;
        });
      } else {
        buf[len++] = kDenseKind << kKindShift;
        for (const std::uint64_t w : b.Words()) {
          buf[len++] = static_cast<std::uint32_t>(w);
          buf[len++] = static_cast<std::uint32_t>(w >> 32);
        }
      }
    }
    return Push(buf.data(), len);
  }

  Key Tag(Handle h) const {
    const std::uint32_t* p = At(h);
    return static_cast<Key>(p[0]) | static_cast<Key>(p[1]) << 32;
  }
  bool HasKeys(Handle h) const { return Kind(At(h)) == kKeys; }
  // HasKeys(h) のときだけ使う。
  const Fingerprint* Keys(Handle h, int& n) const {
    const std::uint32_t* p = At(h);
    n = Count(p);
    return p + 3;
  }
  Deps Get(Handle h) const {
    const std::uint32_t* p = At(h);
    if (Kind(p) == kKeys) {
      return Deps::FromKeys(p + 3, Count(p));
    }
    Bloom b;
    OrInto(h, b);
    return Deps::FromBloom(b);
  }
  // 以下の 2 つは bloom の記録(!HasKeys(h))だけに使う。
  bool Intersects(Handle h, const Bloom& o) const {
    bool hit = false;
    Visit(h, [&](int i) { hit |= o.Test(i); }, [&](int i, std::uint64_t w) { hit |= (o.Word(i) & w) != 0; });
    return hit;
  }
  void OrInto(Handle h, Bloom& o) const {
    Visit(h, [&](int i) { o.Set(i); }, [&](int i, std::uint64_t w) { o.OrWord(i, w); });
  }
  std::size_t Bytes() const { return chunks_.size() * kChunkWords * sizeof(std::uint32_t); }

 private:
  static constexpr int kKindShift = 16;
  static constexpr std::uint32_t kKeys = 0;
  static constexpr std::uint32_t kSparse = 1;
  static constexpr std::uint32_t kDenseKind = 2;
  // bit の番号の並び(2 個で 1 語)が語の並び(2 * kWords 語)より長くならない bit の数。
  static constexpr int kDense = 4 * Bloom::kWords;
  static constexpr int kMaxRecordWords = 3 + 2 * Bloom::kWords;
  static constexpr int kChunkBits = 20;
  static constexpr std::size_t kChunkWords = std::size_t{1} << kChunkBits;
  static_assert(Bloom::kBits <= (1 << 16));
  static_assert(Deps::kMaxKeys + 3 <= kMaxRecordWords);

  static std::uint32_t Kind(const std::uint32_t* p) { return p[2] >> kKindShift; }
  static int Count(const std::uint32_t* p) { return static_cast<int>(p[2] & ((1U << kKindShift) - 1)); }
  const std::uint32_t* At(Handle h) const { return chunks_[h >> kChunkBits].get() + (h & (kChunkWords - 1)); }

  template <typename Sparse, typename Dense>
  void Visit(Handle h, Sparse sparse, Dense dense) const {
    const std::uint32_t* p = At(h);
    if (Kind(p) == kSparse) {
      const int n = Count(p);
      for (int j = 0; j < n; ++j) {
        sparse(static_cast<int>((p[3 + j / 2] >> (16 * (j % 2))) & 0xffffU));
      }
      return;
    }
    for (int i = 0; i < Bloom::kWords; ++i) {
      dense(i, static_cast<std::uint64_t>(p[3 + 2 * i]) | static_cast<std::uint64_t>(p[4 + 2 * i]) << 32);
    }
  }

  Handle Push(const std::uint32_t* buf, int len) {
    if (chunks_.empty() || used_ + static_cast<std::size_t>(len) > kChunkWords) {
      if (chunks_.size() >= (std::size_t{1} << (32 - kChunkBits))) {
        std::cerr << "DepsStore is full\n";
        std::abort();
      }
      chunks_.push_back(std::make_unique<std::uint32_t[]>(kChunkWords));
      used_ = 0;
    }
    const auto h = static_cast<Handle>((chunks_.size() - 1) << kChunkBits | used_);
    std::copy(buf, buf + len, chunks_.back().get() + used_);
    used_ += static_cast<std::size_t>(len);
    return h;
  }

  std::vector<std::unique_ptr<std::uint32_t[]>> chunks_;
  std::size_t used_{0};
};

// 駒種ごとの (先手, 後手) の枚数を、先手 + 後手 <= kTotal の三角形の番号に kWeight を掛けた値へ写す表。
// 総数を超える組は kBadHandPair で、和の上位 32 ビットに出る。
constexpr std::uint64_t kBadHandPair = std::uint64_t{1} << 40;
template <int kBits, int kTotal, std::uint32_t kWeight>
constexpr std::array<std::uint64_t, (1 << (2 * kBits))> HandPairTable() {
  std::array<std::uint64_t, (1 << (2 * kBits))> a{};
  std::uint32_t idx = 0;
  for (int b = 0; b < (1 << kBits); ++b) {
    for (int w = 0; w < (1 << kBits); ++w) {
      a[b << kBits | w] = b + w <= kTotal ? idx++ * kWeight : kBadHandPair;
    }
  }
  return a;
}

// 持駒 2 つと手番などの 3 ビット(flags)を 32 ビットに詰めた値。0 は使わない(TtTable の空き升の印)。
// 駒種ごとの (先手, 後手) の枚数は三角形に入る。その番号の混合基数にすると、全単射のまま持駒の 42 ビットが
// 29 ビットになる。基数の重みを表に掛けておき、乗算の依存の列を作らない。
std::uint32_t PackTtKey(std::uint32_t b_hand, std::uint32_t w_hand, std::uint32_t flags) {
  // 三角形の大きさは歩 190、香・桂・銀・金 15、角・飛 6。最後の 3 ビットは flags。
  constexpr std::uint32_t kR = 8;
  constexpr std::uint32_t kB = kR * 6;
  constexpr std::uint32_t kG = kB * 6;
  constexpr std::uint32_t kS = kG * 15;
  constexpr std::uint32_t kN = kS * 15;
  constexpr std::uint32_t kL = kN * 15;
  constexpr std::uint32_t kP = kL * 15;
  static_assert(std::uint64_t{kP} * 190 < (std::uint64_t{1} << 32));
  static constexpr auto kPawn = HandPairTable<5, 18, kP>();
  static constexpr auto kLance = HandPairTable<3, 4, kL>();
  static constexpr auto kKnight = HandPairTable<3, 4, kN>();
  static constexpr auto kSilver = HandPairTable<3, 4, kS>();
  static constexpr auto kGold = HandPairTable<3, 4, kG>();
  static constexpr auto kBishop = HandPairTable<2, 2, kB>();
  static constexpr auto kRook = HandPairTable<2, 2, kR>();
  const auto pair = [&](int shift, int bits) {
    const std::uint32_t mask = (1U << bits) - 1;
    return ((b_hand >> shift) & mask) << bits | ((w_hand >> shift) & mask);
  };
  const std::uint64_t sum = kPawn[pair(0, 5)] + kLance[pair(8, 3)] + kKnight[pair(12, 3)] + kSilver[pair(16, 3)] +
                            kBishop[pair(20, 2)] + kRook[pair(24, 2)] + kGold[pair(28, 3)];
  if ((sum >> 32) != 0) {
    std::cerr << "hands exceed the standard piece set\n";
    std::abort();
  }
  return static_cast<std::uint32_t>(sum) + flags + 1;
}

struct TtKey {
  TtKey(Key board_key_,
        std::uint32_t b_hand_,
        std::uint32_t w_hand_,
        std::uint8_t stm_,
        std::uint8_t or_color_,
        std::uint8_t mode_)
      : board_key{board_key_},
        b_hand{b_hand_},
        w_hand{w_hand_},
        stm{stm_},
        or_color{or_color_},
        mode{mode_},
        code{PackTtKey(b_hand_, w_hand_, static_cast<std::uint32_t>((stm_ << 2U) | (or_color_ << 1U) | mode_))} {}

  Key board_key;
  std::uint32_t b_hand;
  std::uint32_t w_hand;
  std::uint8_t stm;
  std::uint8_t or_color;
  std::uint8_t mode;
  // TtTable と YesIndex は同じキーを何度も引くので、作るときに 1 回だけ詰める。
  std::uint32_t code;

  bool operator==(const TtKey& o) const {
    return board_key == o.board_key && b_hand == o.b_hand && w_hand == o.w_hand && stm == o.stm &&
           or_color == o.or_color && mode == o.mode;
  }
};

struct TtKeyHash {
  std::size_t operator()(const TtKey& k) const noexcept {
    std::uint64_t h = k.board_key;
    h ^= static_cast<std::uint64_t>(k.b_hand) * 0x9e3779b97f4a7c15ULL;
    h ^= (static_cast<std::uint64_t>(k.w_hand) << 21) * 0xbf58476d1ce4e5b9ULL;
    h ^= static_cast<std::uint64_t>((k.stm << 4) | (k.or_color << 2) | k.mode) * 0x94d049bb133111ebULL;
    return static_cast<std::size_t>(h);
  }
};

// 16 B に詰める。キーは分割表が決める board_key の上位 8 ビットを除いて持つ(TtTable)。証明が依存した局面は
// 詰みの項目にだけ要るので、項目に持たず ExactSolver::yes_store_ に置く。1手詰の項目は記録を持たない
// (ExactSolver::StoreYes)。
// cap は 8 ビットに詰める(StoreNo・StoreYes で kMaxTtCap 以下を確かめる)。
struct TtEntry {
  static constexpr int kMaxTtCap = 253;
  static constexpr int kNoYes = 1000;

  static TtEntry Empty() {
    TtEntry e{};
    e.SetMaxNo(-1);
    e.min_yes = kNoYesRaw;
    e.SetBestMove(MOVE_NONE);
    return e;
  }
  int MaxNo() const { return static_cast<int>(max_no_plus1) - 1; }
  int MinYes() const { return min_yes == kNoYesRaw ? kNoYes : static_cast<int>(min_yes); }
  bool HasYes() const { return min_yes != kNoYesRaw; }
  void SetMaxNo(int cap) { max_no_plus1 = static_cast<std::uint64_t>(cap + 1); }
  void SetMinYes(int cap) { min_yes = static_cast<std::uint64_t>(cap); }
  Move BestMove() const { return static_cast<Move>(best_move); }
  // Move の上位 16 ビットは移動後の駒(5 ビット)なので、21 ビットで欠けずに入る。
  void SetBestMove(Move m) {
    if ((static_cast<std::uint32_t>(m) >> kMoveBits) != 0) {
      std::cerr << "move does not fit in the TT entry\n";
      std::abort();
    }
    best_move = static_cast<std::uint32_t>(m);
  }

  // TtTable が使う。board_key の下位 56 ビット。
  std::uint64_t board_lo : 56;
  std::uint64_t max_no_plus1 : 8;
  // TtTable が使う。PackTtKey の値で、0 は空き升。
  std::uint64_t key_code : 32;
  std::uint64_t min_yes : 8;
  std::uint64_t no_mate1 : 1;
  // 前回の置き換えの後に引かれたか(ExactSolver::Collect)。
  std::uint64_t used : 1;

 private:
  static constexpr int kMoveBits = 21;
  static constexpr std::uint64_t kNoYesRaw = 255;

  std::uint64_t best_move : kMoveBits;
};
static_assert(sizeof(TtEntry) == 16);

// Hand の各駒の枚数のビット(歩 5、香・桂・銀・金 3、角・飛 2)を隙間なく並べる。
std::uint64_t PackHand(std::uint32_t h) {
  return (h & 0x1fU) | ((h >> 8U) & 0x7U) << 5U | ((h >> 12U) & 0x7U) << 8U | ((h >> 16U) & 0x7U) << 11U |
         ((h >> 20U) & 0x3U) << 14U | ((h >> 24U) & 0x3U) << 16U | ((h >> 28U) & 0x7U) << 18U;
}

// TT。std::unordered_map は項目ごとの確保と鎖で 1 項目が約 90 B になり、TT 件数の上限より先にメモリが尽きていた。
// 開番地法で 1 項目を 16 B に詰める。
// 上限の件数ぶんを先に確保すると、軽い問題でも全ページに触れる。1 つの表を倍に伸ばすと古い表と新しい表を同時に持つ。
// そこでキーのハッシュの上位ビットで kShards 個の分割表に分け、件数に応じて分割表ごとに伸ばす(Grow)。
// ハッシュは board_key と PackTtKey の値から作り、上位 8 ビットで分割表を選ぶ。PackTtKey の値が同じなら、分割表が
// 同じことは board_key の上位 8 ビットが同じことと同値なので、升には下位 56 ビットだけを持つ。照合の結果は
// board_key と PackTtKey の値を全部比べるのと変わらない。
// 挿入と EraseIf で升を移すので、取った参照は次の挿入までしか使えない。
class TtTable {
 public:
  TtTable() = default;
  TtTable(const TtTable&) = delete;
  TtTable& operator=(const TtTable&) = delete;
  ~TtTable() {
    for (Shard& sh : shards_) {
      Unmap(sh.slots, sh.n_slots);
    }
  }

  std::size_t size() const { return size_; }
  std::size_t Bytes() const {
    std::size_t n = 0;
    for (const Shard& sh : shards_) {
      n += sh.n_slots;
    }
    return n * sizeof(TtEntry);
  }

  // 件数 n までは分割表を倍ずつ伸ばし、n 件が入る升数で止める。それを超えたら少しずつ伸ばす。
  void SetCapacity(std::size_t n) { shard_slot_limit_ = (n / kShards + 1) / 4 * 5 + 5; }

  const TtEntry* Find(const TtKey& k) const {
    const std::uint32_t code = k.code;
    const std::uint64_t lo = k.board_key & kLoMask;
    const std::uint64_t h = Hash(k.board_key, code);
    const Shard& sh = shards_[h >> kShardShift];
    if (sh.n_slots == 0) {
      return nullptr;
    }
    for (std::size_t i = Home(sh, h);; i = Next(sh, i)) {
      const TtEntry& s = sh.slots[i];
      if (s.key_code == 0) {
        return nullptr;
      }
      if (s.key_code == code && s.board_lo == lo) {
        return &s;
      }
    }
  }
  TtEntry* Find(const TtKey& k) { return const_cast<TtEntry*>(std::as_const(*this).Find(k)); }

  template <typename F>
  void ForEach(F f) {
    for (Shard& sh : shards_) {
      for (std::size_t i = 0; i < sh.n_slots; ++i) {
        if (sh.slots[i].key_code != 0) {
          f(sh.slots[i]);
        }
      }
    }
  }

  // pred が true の項目を消し、消した数を返す。pred は各項目に1回ずつ呼ばれ、残す項目を書き換えてよい。
  // 消した升へ後ろの項目を詰める(墓標を残さない)ので、詰めて来た項目はその升で pred に渡す。
  template <typename Pred>
  std::size_t EraseIf(Pred pred) {
    std::size_t erased = 0;
    for (std::size_t si = 0; si < kShards; ++si) {
      Shard& sh = shards_[si];
      if (sh.size == 0) {
        continue;
      }
      // 空き升の次から回れば、詰めて来る項目は必ずまだ見ていない升から来る。
      std::size_t start = 0;
      while (sh.slots[start].key_code != 0) {
        ++start;
      }
      std::size_t sh_erased = 0;
      std::size_t i = Next(sh, start);
      for (std::size_t n = 1; n < sh.n_slots; ++n) {
        while (sh.slots[i].key_code != 0 && pred(sh.slots[i])) {
          EraseAt(si, i);
          ++sh_erased;
        }
        i = Next(sh, i);
      }
      sh.size -= sh_erased;
      erased += sh_erased;
    }
    size_ -= erased;
    return erased;
  }

  TtEntry& operator[](const TtKey& k) {
    const std::uint32_t code = k.code;
    const std::uint64_t lo = k.board_key & kLoMask;
    const std::uint64_t h = Hash(k.board_key, code);
    const std::size_t si = h >> kShardShift;
    Shard& sh = shards_[si];
    if (sh.size + 1 > MaxLoad(sh.n_slots)) {
      Grow(si);
    }
    for (std::size_t i = Home(sh, h);; i = Next(sh, i)) {
      TtEntry& s = sh.slots[i];
      if (s.key_code == 0) {
        s = TtEntry::Empty();
        s.board_lo = lo;
        s.key_code = code;
        ++sh.size;
        ++size_;
        return s;
      }
      if (s.key_code == code && s.board_lo == lo) {
        return s;
      }
    }
  }

 private:
  static constexpr int kShardBits = 8;
  static constexpr std::size_t kShards = std::size_t{1} << kShardBits;
  static constexpr int kShardShift = 64 - kShardBits;
  static constexpr std::size_t kInitialSlots = 512;
  static constexpr std::uint64_t kLoMask = (std::uint64_t{1} << kShardShift) - 1;

  struct Shard {
    TtEntry* slots{nullptr};
    std::size_t n_slots{0};
    std::size_t size{0};
  };

  // 16 B の升はキャッシュ行に 4 つ入るので、load 4/5 でも 3/4 と時間が変わらず、TT が 1/16 小さくなる。
  static std::size_t MaxLoad(std::size_t n_slots) { return n_slots / 5 * 4; }
  static std::uint64_t Hash(Key board_key, std::uint32_t code) { return board_key ^ (code * 0x9e3779b97f4a7c15ULL); }
  // 升の項目のハッシュ。上位 8 ビットは分割表の番号そのものである。
  static std::uint64_t Hash(std::size_t si, const TtEntry& e) {
    return static_cast<std::uint64_t>(si) << kShardShift |
           ((e.board_lo ^ (e.key_code * 0x9e3779b97f4a7c15ULL)) & kLoMask);
  }
  // 上位ビットは分割表の選択に使ったので、残りのビットで升を選ぶ。升の数は 2 の冪とは限らない。
  static std::size_t Home(const Shard& sh, std::uint64_t h) {
    return static_cast<std::size_t>((static_cast<unsigned __int128>(h << kShardBits) * sh.n_slots) >> 64U);
  }
  static std::size_t Next(const Shard& sh, std::size_t i) { return i + 1 == sh.n_slots ? 0 : i + 1; }

  // 線形探査の後ろ詰めの削除。hole より後ろの項目で、本来の升から hole を通って来たものを hole へ移す。
  void EraseAt(std::size_t si, std::size_t hole) {
    Shard& sh = shards_[si];
    for (std::size_t j = Next(sh, hole); sh.slots[j].key_code != 0; j = Next(sh, j)) {
      const std::size_t h = Home(sh, Hash(si, sh.slots[j]));
      const bool home_in_gap = hole <= j ? (hole < h && h <= j) : (hole < h || h <= j);
      if (!home_in_gap) {
        sh.slots[hole] = sh.slots[j];
        hole = j;
      }
    }
    sh.slots[hole].key_code = 0;
  }

  static std::size_t MapBytes(std::size_t n_slots) { return (n_slots * sizeof(TtEntry) + 4095) & ~std::size_t{4095}; }

  // mmap の頁は 0 で埋まっていて、key_code が 0 の升は空きである。THP を頼むと TLB ミスと頁フォルトが減る。
  static TtEntry* Map(std::size_t n_slots) {
    void* const p = mmap(nullptr, MapBytes(n_slots), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
      std::cerr << "TT mmap failed\n";
      std::abort();
    }
    madvise(p, MapBytes(n_slots), MADV_HUGEPAGE);
    return static_cast<TtEntry*>(p);
  }
  static void Unmap(TtEntry* slots, std::size_t n_slots) {
    if (slots != nullptr) {
      munmap(slots, MapBytes(n_slots));
    }
  }

  // 新しい表へ写すと、伸ばすたびに表全体の頁を確保し直し、頁フォルトが増える。mremap で頁を引き継ぎ、項目を
  // scratch_ へ退避して古い升を 0 に戻してから入れ直す。新しく触れる頁は伸ばした分だけで、二重に持つのは
  // 分割表 1 つ分の項目(scratch_)だけになる。
  void Grow(std::size_t si) {
    Shard& sh = shards_[si];
    std::size_t n = sh.n_slots == 0 ? kInitialSlots : sh.n_slots * 2;
    if (sh.n_slots < shard_slot_limit_) {
      n = std::min(n, shard_slot_limit_);
    } else {
      n = sh.n_slots + std::max<std::size_t>(sh.n_slots / 8, kInitialSlots);
    }
    const bool reaches_cap = sh.n_slots < shard_slot_limit_ && n >= shard_slot_limit_;
    if (sh.slots == nullptr) {
      sh.slots = Map(n);
      sh.n_slots = n;
      shards_at_cap_ += reaches_cap ? 1 : 0;
      return;
    }
    scratch_.clear();
    scratch_.reserve(sh.size);
    for (std::size_t j = 0; j < sh.n_slots; ++j) {
      if (sh.slots[j].key_code != 0) {
        scratch_.push_back(sh.slots[j]);
      }
    }
    void* const p = mremap(sh.slots, MapBytes(sh.n_slots), MapBytes(n), MREMAP_MAYMOVE);
    if (p == MAP_FAILED) {
      std::cerr << "TT mremap failed\n";
      std::abort();
    }
    madvise(p, MapBytes(n), MADV_HUGEPAGE);
    std::memset(p, 0, sh.n_slots * sizeof(TtEntry));
    sh.slots = static_cast<TtEntry*>(p);
    sh.n_slots = n;
    for (const TtEntry& s : scratch_) {
      std::size_t i = Home(sh, Hash(si, s));
      while (sh.slots[i].key_code != 0) {
        i = Next(sh, i);
      }
      sh.slots[i] = s;
    }
    // 上限まで伸ばした後も scratch_ を持つと、その分だけ peak RSS が先に確保する表より増える。
    if (reaches_cap && ++shards_at_cap_ == kShards) {
      std::vector<TtEntry>().swap(scratch_);
    }
  }

  std::array<Shard, kShards> shards_{};
  std::size_t size_{0};
  std::size_t shard_slot_limit_{~std::size_t{0}};
  std::vector<TtEntry> scratch_;
  std::size_t shards_at_cap_{0};
};

// 詰みの項目から ExactSolver::yes_store_ の記録の位置を引く表。番号を TtEntry に持つと 16 B に収まらない。
// 記録を持つ項目は TT 件数の一部なので、別の表に置くほうが小さい。詰みの項目は捨てない(ExactSolver::Collect)
// ので、この表の項目も消さない。
class YesIndex {
 public:
  std::size_t Bytes() const { return slots_.size() * sizeof(Slot); }

  // k の番号。無ければ nullopt。
  std::optional<std::uint32_t> Find(const TtKey& k) const {
    if (slots_.empty()) {
      return std::nullopt;
    }
    const std::uint32_t code = k.code;
    for (std::size_t i = Home(k.board_key, code);; i = (i + 1) & mask_) {
      const Slot& s = slots_[i];
      if (s.code == 0) {
        return std::nullopt;
      }
      if (s.code == code && s.board_key == k.board_key) {
        return s.idx;
      }
    }
  }

  // k の位置を idx にする。前の位置を返し、無ければ nullopt。
  std::optional<std::uint32_t> Assign(const TtKey& k, std::uint32_t idx) {
    if (size_ + 1 > slots_.size() / 4 * 3) {
      Grow();
    }
    const std::uint32_t code = k.code;
    for (std::size_t i = Home(k.board_key, code);; i = (i + 1) & mask_) {
      Slot& s = slots_[i];
      if (s.code == 0) {
        s = Slot{k.board_key, code, idx};
        ++size_;
        return std::nullopt;
      }
      if (s.code == code && s.board_key == k.board_key) {
        return std::exchange(s.idx, idx);
      }
    }
  }
  std::size_t size() const { return size_; }

 private:
  struct Slot {
    Key board_key;
    // PackTtKey の値で、0 は空き升。
    std::uint32_t code;
    std::uint32_t idx;
  };

  std::size_t Home(Key board_key, std::uint32_t code) const {
    return static_cast<std::size_t>((board_key ^ (code * 0x9e3779b97f4a7c15ULL)) >> shift_);
  }
  void Grow() {
    std::vector<Slot> old(slots_.empty() ? 1024 : slots_.size() * 2);
    old.swap(slots_);
    mask_ = slots_.size() - 1;
    shift_ = 64 - __builtin_ctzll(slots_.size());
    for (const Slot& s : old) {
      if (s.code != 0) {
        std::size_t i = Home(s.board_key, s.code);
        while (slots_[i].code != 0) {
          i = (i + 1) & mask_;
        }
        slots_[i] = s;
      }
    }
  }

  std::vector<Slot> slots_;
  std::size_t size_{0};
  std::size_t mask_{0};
  int shift_{64};
};

// IsDropInvalidGeneral の結果の表。std::unordered_map は 1 項目が約 150 B で、重い問題では数百 MiB になっていた。
// 開番地法で 1 項目を 32 B に詰める。結果が依存した経路の局面(bloom)は、多くが数ビットなので、5 ビットまでは
// 番号を項目に並べ、それより多ければ DepsStore に置く。項目は消さない。
struct InvKey {
  TtKey key;
  int tp_cap;
  int eff_depth;
  int ret_depth;
};

class InvTable {
 public:
  class Slot {
   public:
    bool Inv() const { return (bits_ & kInvBit) != 0; }
    std::uint64_t RetBloom() const { return ret_bloom_; }

   private:
    friend class InvTable;
    Key board_key_;
    std::uint64_t bits_;
    std::uint64_t ret_bloom_;
    std::uint64_t path_;
  };
  static_assert(sizeof(Slot) == 32);

  std::size_t size() const { return size_; }
  std::size_t Bytes() const { return slots_.size() * sizeof(Slot) + overflow_.Bytes(); }

  const Slot* Find(const InvKey& k) const {
    const std::uint64_t bits = KeyBits(k);
    if (bits == 0 || slots_.empty()) {
      return nullptr;
    }
    for (std::size_t i = Home(k.key.board_key, bits);; i = Next(i)) {
      const Slot& s = slots_[i];
      if (s.bits_ == 0) {
        return nullptr;
      }
      if ((s.bits_ & ~kInvBit) == bits && s.board_key_ == k.key.board_key) {
        return &s;
      }
    }
  }

  bool PathIntersects(const Slot& s, const Bloom& b) const {
    if (Overflowed(s.path_)) {
      return overflow_.Intersects(OverflowHandle(s.path_), b);
    }
    for (int j = 0; j < PathCount(s.path_); ++j) {
      if (b.Test(PathBit(s.path_, j))) {
        return true;
      }
    }
    return false;
  }
  void OrPathInto(const Slot& s, Bloom& b) const {
    if (Overflowed(s.path_)) {
      overflow_.OrInto(OverflowHandle(s.path_), b);
      return;
    }
    for (int j = 0; j < PathCount(s.path_); ++j) {
      b.Set(PathBit(s.path_, j));
    }
  }

  // 同じキーがあれば何もしない。キーの値が項目に収まらなければ保存しない。
  void Insert(const InvKey& k, bool inv, const Bloom& path, std::uint64_t ret_bloom, std::size_t max_size) {
    const std::uint64_t bits = KeyBits(k);
    if (bits == 0) {
      return;
    }
    if (size_ + 1 > MaxLoad(slots_.size())) {
      Rehash(std::max<std::size_t>(std::min(slots_.size() * 2, max_size / 3 * 4 + 4), 1024));
    }
    for (std::size_t i = Home(k.key.board_key, bits);; i = Next(i)) {
      Slot& s = slots_[i];
      if (s.bits_ == 0) {
        s.board_key_ = k.key.board_key;
        s.bits_ = bits | (inv ? kInvBit : 0);
        s.ret_bloom_ = ret_bloom;
        s.path_ = PackPath(path);
        ++size_;
        return;
      }
      if ((s.bits_ & ~kInvBit) == bits && s.board_key_ == k.key.board_key) {
        return;
      }
    }
  }

 private:
  static constexpr int kIndexBits = 12;
  static_assert(Bloom::kBits <= (1 << kIndexBits));
  static constexpr int kInlineBits = 60 / kIndexBits;
  static constexpr std::uint64_t kOverflow = 7;
  static constexpr std::uint64_t kInvBit = 1ULL << 63U;

  // 持駒 42、手番など 3、ret_depth 4、tp_cap 6、eff_depth 7 ビットと、空き升と区別する 1 ビット。0 は収まらない。
  static std::uint64_t KeyBits(const InvKey& k) {
    if (k.tp_cap < 0 || k.tp_cap >= 64 || k.eff_depth < 0 || k.eff_depth >= 128 || k.ret_depth < 0 ||
        k.ret_depth >= 16) {
      return 0;
    }
    return PackHand(k.key.b_hand) | PackHand(k.key.w_hand) << 21U |
           static_cast<std::uint64_t>((k.key.stm << 2U) | (k.key.or_color << 1U) | k.key.mode) << 42U |
           static_cast<std::uint64_t>(k.ret_depth) << 45U | static_cast<std::uint64_t>(k.tp_cap) << 49U |
           static_cast<std::uint64_t>(k.eff_depth) << 55U | 1ULL << 62U;
  }
  // 下位 60 ビットに 12 ビットの番号を 5 個まで、上位 4 ビットに個数を置く。個数が kOverflow なら下位 32 ビットが
  // overflow_ の位置。
  std::uint64_t PackPath(const Bloom& b) {
    if (b.Count() > kInlineBits) {
      return kOverflow << 60U | overflow_.Add(0, Deps::FromBloom(b));
    }
    std::uint64_t v = 0;
    int c = 0;
    b.ForEachBit([&](int i) { v |= static_cast<std::uint64_t>(i) << (kIndexBits * c++); });
    return static_cast<std::uint64_t>(c) << 60U | v;
  }
  static_assert(kInlineBits < kOverflow);
  static bool Overflowed(std::uint64_t p) { return (p >> 60U) == kOverflow; }
  static DepsStore::Handle OverflowHandle(std::uint64_t p) { return static_cast<DepsStore::Handle>(p); }
  static int PathCount(std::uint64_t p) { return static_cast<int>(p >> 60U); }
  static int PathBit(std::uint64_t p, int j) {
    return static_cast<int>((p >> (kIndexBits * j)) & ((1U << kIndexBits) - 1));
  }

  static std::size_t MaxLoad(std::size_t n_slots) { return n_slots / 4 * 3; }
  std::size_t Home(Key board_key, std::uint64_t bits) const {
    const std::uint64_t h = board_key ^ (bits * 0x9e3779b97f4a7c15ULL);
    return static_cast<std::size_t>((static_cast<unsigned __int128>(h) * slots_.size()) >> 64U);
  }
  std::size_t Next(std::size_t i) const { return i + 1 == slots_.size() ? 0 : i + 1; }

  void Rehash(std::size_t n_slots) {
    std::vector<Slot> old(n_slots);
    old.swap(slots_);
    for (const Slot& s : old) {
      if (s.bits_ == 0) {
        continue;
      }
      std::size_t i = Home(s.board_key_, s.bits_ & ~kInvBit);
      while (slots_[i].bits_ != 0) {
        i = Next(i);
      }
      slots_[i] = s;
    }
  }

  std::vector<Slot> slots_;
  DepsStore overflow_;
  std::size_t size_{0};
};

// 玉方の局面の、打ち切りに依り千日手には依らない不詰の集合。鍵は局面、cap、深さ、root_id_ で、16 B の項目に
// 局面の盤面のキーと残りを混ぜた 64 ビットを持つ。
class CutNoTable {
 public:
  std::size_t size() const { return size_; }
  std::size_t Bytes() const { return slots_.size() * sizeof(Slot); }
  void Clear() {
    std::vector<Slot>{}.swap(slots_);
    size_ = 0;
  }

  bool Contains(const TtKey& k, int cap, int depth, Key root_id) const {
    if (size_ == 0) {
      return false;
    }
    const std::uint64_t tag = Tag(k, cap, depth, root_id);
    for (std::size_t i = Home(k.board_key, tag);; i = Next(i)) {
      const Slot& s = slots_[i];
      if (s.tag == 0) {
        return false;
      }
      if (s.tag == tag && s.board_key == k.board_key) {
        return true;
      }
    }
  }

  void Insert(const TtKey& k, int cap, int depth, Key root_id) {
    if (size_ + 1 > slots_.size() / 4 * 3) {
      Rehash(std::max<std::size_t>(slots_.size() * 2, 1024));
    }
    const std::uint64_t tag = Tag(k, cap, depth, root_id);
    for (std::size_t i = Home(k.board_key, tag);; i = Next(i)) {
      Slot& s = slots_[i];
      if (s.tag == 0) {
        s = Slot{k.board_key, tag};
        ++size_;
        return;
      }
      if (s.tag == tag && s.board_key == k.board_key) {
        return;
      }
    }
  }

 private:
  struct Slot {
    Key board_key;
    std::uint64_t tag;
  };
  static_assert(sizeof(Slot) == 16);

  static std::uint64_t Mix(std::uint64_t x) {
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
  }
  // 0 は空き升の印なので、最下位ビットを立てる。
  static std::uint64_t Tag(const TtKey& k, int cap, int depth, Key root_id) {
    const std::uint64_t ctx = static_cast<std::uint64_t>(k.code) | static_cast<std::uint64_t>(cap & 0xff) << 32U |
                              static_cast<std::uint64_t>(depth & 0xffff) << 40U;
    return Mix(root_id ^ Mix(ctx)) | 1U;
  }
  std::size_t Home(Key board_key, std::uint64_t tag) const {
    const std::uint64_t h = board_key ^ (tag * 0x9e3779b97f4a7c15ULL);
    return static_cast<std::size_t>((static_cast<unsigned __int128>(h) * slots_.size()) >> 64U);
  }
  std::size_t Next(std::size_t i) const { return i + 1 == slots_.size() ? 0 : i + 1; }

  void Rehash(std::size_t n_slots) {
    std::vector<Slot> old(n_slots);
    old.swap(slots_);
    for (const Slot& s : old) {
      if (s.tag == 0) {
        continue;
      }
      std::size_t i = Home(s.board_key, s.tag);
      while (slots_[i].tag != 0) {
        i = Next(i);
      }
      slots_[i] = s;
    }
  }

  std::vector<Slot> slots_;
  std::size_t size_{0};
};

void WriteJsonStr(std::ostream& os, const std::string& s) {
  os << '"';
  for (char c : s) {
    if (c == '"' || c == '\\') {
      os << '\\';
    }
    os << c;
  }
  os << '"';
}

__attribute__((noinline)) std::vector<Move> LegalMovesOrdered(Node& n) {
  const bool attack = n.GetNodeType() == NodeType::kOrNode;
  // 呼び出しごとの確保を避ける。LegalMovesOrdered は再入しないので共有してよい。
  static thread_local std::vector<std::pair<int, Move>> scored;
  scored.clear();
  const Square ksq = n.AndKingSquare();
  if (attack) {
    for (const auto& ext : MoveList<CHECKS_ALL>(n.Pos())) {
      const Move m = ext.move;
      if (!n.Pos().legal(m)) {
        continue;
      }
      int score = 0;
      if (!is_drop(m) && n.Pos().capture(m)) {
        score -= 400;
      }
      if (is_promote(m)) {
        score -= 200;
      }
      const int dist = komori::search::detail::SquareDistance(ksq, to_sq(m));
      score += dist * 20;
      if (is_drop(m)) {
        score += 30;
      }
      scored.emplace_back(score, m);
    }
  } else {
    for (const auto& ext : MoveList<LEGAL_ALL>(n.Pos())) {
      const Move m = ext.move;
      int score = 0;
      if (!is_drop(m) && from_sq(m) == ksq) {
        score -= 500;
        if (n.Pos().capture(m)) {
          score -= 200;
        }
      } else if (!is_drop(m) && n.Pos().capture(m)) {
        score -= 400;
      } else if (!is_drop(m)) {
        score -= 100;
      } else {
        const int dist = komori::search::detail::SquareDistance(ksq, to_sq(m));
        score += 100 + dist * 30;
      }
      scored.emplace_back(score, m);
    }
  }
  // 安定な挿入ソート。std::stable_sort は呼び出しごとに作業領域を確保し、その確保が目立っていた。
  for (std::size_t i = 1; i < scored.size(); ++i) {
    const auto cur = scored[i];
    std::size_t j = i;
    for (; j > 0 && scored[j - 1].first > cur.first; --j) {
      scored[j] = scored[j - 1];
    }
    scored[j] = cur;
  }
  std::vector<Move> out;
  out.reserve(scored.size());
  for (const auto& p : scored) {
    out.push_back(p.second);
  }
  return out;
}

// pos.sfen() と同じ文字列を s に書く。pos.sfen() は ostringstream を使い、返却局面を作る時間の大半を占めていた。
void WriteSfen(const Position& pos, std::string& s) {
  s.clear();
  for (Rank r = RANK_1; r <= RANK_9; ++r) {
    int empty = 0;
    for (File f = FILE_9; f >= FILE_1; --f) {
      const Piece pc = pos.piece_on(f | r);
      if (pc == NO_PIECE) {
        ++empty;
        continue;
      }
      if (empty != 0) {
        s += static_cast<char>('0' + empty);
        empty = 0;
      }
      s += USI_PIECE[pc * 2];
      if (const char c = USI_PIECE[pc * 2 + 1]; c != ' ') {
        s += c;
      }
    }
    if (empty != 0) {
      s += static_cast<char>('0' + empty);
    }
    if (r < RANK_9) {
      s += '/';
    }
  }
  s += pos.side_to_move() == WHITE ? " w " : " b ";
  constexpr PieceType kUsiHand[7] = {ROOK, BISHOP, GOLD, SILVER, KNIGHT, LANCE, PAWN};
  bool found = false;
  for (const Color c : {BLACK, WHITE}) {
    for (const PieceType pt : kUsiHand) {
      const int n = hand_count(pos.hand_of(c), pt);
      if (n == 0) {
        continue;
      }
      found = true;
      if (n != 1) {
        s += std::to_string(n);
      }
      s += PieceToCharBW[make_piece(c, pt)];
    }
  }
  s += found ? " " : "- ";
  s += std::to_string(pos.game_ply());
}

// 合を取った局面 p から、取った駒 pt を玉方の持駒へ返した局面(玉方の手番)。
class ReturnedNode {
 public:
  ReturnedNode(Node& p, PieceType pt) { Reset(p, pt); }
  ReturnedNode(const ReturnedNode&) = delete;
  ReturnedNode& operator=(const ReturnedNode&) = delete;

  // 局面を作り直す。Node は根(手を指していない状態)に戻っているときだけ使い回せる。
  void Reset(Node& p, PieceType pt) {
    p.Pos().steal_hand(pt);
    WriteSfen(p.Pos(), sfen_);
    p.Pos().give_hand(pt);
    pos_->set(sfen_, st_.get(), Threads[0]);
    pos_->set_nodes(&nodes_);
    if (!node_ || node_->GetDepth() != 0 || node_->OrColor() != ~pos_->side_to_move()) {
      node_ = std::make_unique<Node>(*pos_, NodeType::kAndNode);
    }
  }
  Node& Get() { return *node_; }

 private:
  std::string sfen_;
  std::unique_ptr<Position> pos_{std::make_unique<Position>()};
  std::unique_ptr<StateInfo> st_{std::make_unique<StateInfo>()};
  std::atomic_uint64_t nodes_{0};
  std::unique_ptr<Node> node_;
};

// ReturnedNode の置き場。Node は千日手の履歴表(512 KiB)を持ち、返却局面ごとに作ると、その初期化が
// airsqv の時間の約3割を占めていた。使い終わった返却局面を取っておき、次の返却局面に使い回す。
class ReturnedNodePool {
 public:
  class Lease {
   public:
    Lease(ReturnedNodePool& pool, Node& p, PieceType pt) : pool_{pool} {
      if (pool_.free_.empty()) {
        node_ = std::make_unique<ReturnedNode>(p, pt);
      } else {
        node_ = std::move(pool_.free_.back());
        pool_.free_.pop_back();
        node_->Reset(p, pt);
      }
    }
    ~Lease() { pool_.free_.push_back(std::move(node_)); }
    Lease(const Lease&) = delete;
    Lease& operator=(const Lease&) = delete;

    Node& Get() { return node_->Get(); }

   private:
    ReturnedNodePool& pool_;
    std::unique_ptr<ReturnedNode> node_;
  };

 private:
  std::vector<std::unique_ptr<ReturnedNode>> free_;
};

class ExactSolver {
 public:
  explicit ExactSolver(std::uint64_t budget, int timeout_ms = 6000)
      : budget_{budget}, deadline_{std::chrono::steady_clock::now() + std::chrono::milliseconds{timeout_ms}} {}

  bool Exhausted() const { return exhausted_; }
  bool TtFull() const { return tt_full_; }
  void SetTtLimit(std::size_t n) { tt_limit_ = n; }
  // TT が上限に達したら止めずに、価値の低い項目を捨てて続ける(Collect)。
  void SetTtReplace(bool on) { tt_replace_ = on; }
  // TT は件数 n が入る大きさまで、件数に応じて伸ばす。
  void SetTtCapacity(std::size_t n) { tt_.SetCapacity(n); }
  std::size_t TtSize() const { return tt_.size(); }
  std::uint64_t Reads() const { return reads_; }
  std::uint64_t InvHits() const { return inv_hits_; }
  std::uint64_t RetTtHits() const { return ret_tt_hits_; }
  std::size_t InvSize() const { return inv_tt_.size(); }
  void ReportCutNo(std::ostream& os) const {
    os << "\"cut_no\":{\"size\":" << cut_no_.size() << ",\"hits\":" << cut_no_hits_ << ",\"clears\":" << cut_no_clears_
       << "}";
  }
  // 詰みの記録の照合で、今の経路と重なって使えなかった数(指紋の並び、bloom の記録ごと)と、bloom は重なったが
  // 指紋の並びで使えた数。
  void ReportYesChecks(std::ostream& os) const {
    os << "\"yes_check\":{\"rejects\":" << yes_key_rejects_ + yes_bloom_rejects_
       << ",\"key_rejects\":" << yes_key_rejects_ << ",\"key_passes\":" << yes_key_passes_
       << ",\"key_records\":" << yes_key_records_ << "}";
  }
  int RootCap() const { return root_cap_; }
  std::size_t YesEntries() const { return yes_entries_; }
  void ReportReplace(std::ostream& os) const {
    os << "\"tt_gc\":" << gc_count_ << ",\"tt_evicted\":" << evicted_ << ",\"tt_gc_ms\":" << gc_ms_;
  }
  // --profile のメモリの内訳 [MiB]。
  void ReportMemory(std::ostream& os) const {
    constexpr double kMiB = 1 << 20;
    os << "\"mem_mib\":{\"tt\":" << static_cast<int>(tt_.Bytes() / kMiB)
       << ",\"yes_bloom\":" << static_cast<int>(yes_store_.Bytes() / kMiB)
       << ",\"yes_index\":" << static_cast<int>(yes_index_.Bytes() / kMiB)
       << ",\"inv\":" << static_cast<int>(inv_tt_.Bytes() / kMiB)
       << ",\"cut_no\":" << static_cast<int>(cut_no_.Bytes() / kMiB) << "},\"tt_size\":" << tt_.size()
       << ",\"yes_size\":" << yes_index_.size();
  }
  void AddBaseBloom(Key bk) {
    base_bloom_ |= BitOf(bk);
    base_keys_.push_back(FingerprintOf(bk));
    ResetPath();
  }
  void ResetBudget(std::uint64_t b, int timeout_ms = 4000) {
    budget_ = b;
    reads_ = 0;
    exhausted_ = false;
    tt_full_ = false;
    ResetPath();
    deadline_ = std::chrono::steady_clock::now() + std::chrono::milliseconds{timeout_ms};
  }

  // sure は、結果が打ち切り(地平、返却の入れ子、評価中の返却局面)に依らず証明できたこと。偽なら ok は「不明」。
  struct WithinResult {
    bool ok;
    int min_anc;
    Move best{MOVE_NONE};
    Deps deps;
    bool sure{false};
  };

  static Bloom BitOf(Key bk) { return Bloom::Of(bk); }

  // 不明の発生元。kUnkNoMateMate は地平の先に捕獲の詰みがあり、kUnkNoMateBudget は不詰の証明が予算切れ。
  enum UnknownKind { kUnkRetDepth, kUnkGuard, kUnkCutNo, kUnkNoMateMate, kUnkNoMateBudget, kUnkCached, kUnkNum };
  void Unknown(UnknownKind k) {
    ++cutoffs_;
    ++unknowns_[k];
  }
  void ReportUnknowns(std::ostream& os) const {
    static constexpr const char* kNames[kUnkNum] = {"ret_depth",      "ret_guard",     "cut_no",
                                                    "beyond_horizon", "nomate_budget", "cached"};
    os << "\"unknowns\":{";
    for (int k = 0; k < kUnkNum; ++k) {
      os << (k ? "," : "") << "\"" << kNames[k] << "\":" << unknowns_[k];
    }
    os << "},\"both\":{";
    static constexpr const char* kBothNames[kBothNum] = {"tries", "yes", "no", "unknown_l", "split", "many"};
    for (int k = 0; k < kBothNum; ++k) {
      os << (k ? "," : "") << "\"" << kBothNames[k] << "\":" << both_[k];
    }
    os << "},\"ret_cycles\":" << ret_cycles_;
  }
  // 不明の無効合を両方の値で試した回数と結果(ResolveUnknownInvalid)。
  enum BothKind { kBothTry, kBothYes, kBothNo, kBothUnknownL, kBothSplit, kBothMany, kBothNum };
  std::array<std::uint64_t, kBothNum> both_{};

  // 読みの根と根からの手順の識別子。同じなら千日手の履歴も同じ。
  Key PathId(const Node& n) const { return root_id_ ^ n.GetPathKey(); }
  // 根(返却局面など)から読む間、root_id_ をその根の局面と、結果に効く文脈(地平の深さ、返却の入れ子、
  // RetGuard で評価中の返却局面)で替える。
  struct RootIdScope {
    RootIdScope(ExactSolver& s, const Node& root, int ret_depth) : solver{s}, saved{s.root_id_} {
      auto mix = [](std::uint64_t x) {
        x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
        x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
        return x ^ (x >> 31);
      };
      std::uint64_t h =
          mix(TtKeyHash{}(solver.MakeKey(root, true)) ^ (static_cast<std::uint64_t>(solver.depth_offset_) << 32) ^
              static_cast<std::uint64_t>(ret_depth));
      for (const auto& [k, cap] : solver.ret_active_) {
        h = mix(h ^ TtKeyHash{}(k) ^ static_cast<std::uint64_t>(cap));
      }
      solver.root_id_ = h;
    }
    ~RootIdScope() { solver.root_id_ = saved; }
    RootIdScope(const RootIdScope&) = delete;
    RootIdScope& operator=(const RootIdScope&) = delete;
    ExactSolver& solver;
    Key saved;
  };

  // 返却局面は毎回新しい Node なので履歴では循環を検出できない。評価中の (キー, cap) を記録し、
  // 再び入ったら不明(打ち切りと同じ扱い)にする。返却則では不明にせず、千日手と同じく「その道では詰まない」とし
  // (cycle)、その結果に依る局面は、評価中の外側の返却局面を出るまで TT に保存しない。
  struct RetGuard {
    RetGuard(ExactSolver& s, const TtKey& k, int cap) : solver{s} {
      for (std::size_t i = 0; i < solver.ret_active_.size(); ++i) {
        const auto& a = solver.ret_active_[i];
        if (a.first == k && a.second == cap) {
          if (g_rule == Rule::kRetSq) {
            solver.cycle_low_ = std::min(solver.cycle_low_, i);
            ++solver.ret_cycles_;
            cycle = true;
          } else {
            solver.Unknown(kUnkGuard);
          }
          return;
        }
      }
      solver.ret_active_.emplace_back(k, cap);
      solver.inv_dep_ret_ |= RetBit(k);
      entered = true;
    }
    ~RetGuard() {
      if (entered) {
        solver.ret_active_.pop_back();
        if (solver.cycle_low_ >= solver.ret_active_.size()) {
          solver.cycle_low_ = kNoCycle;
        }
      }
    }
    RetGuard(const RetGuard&) = delete;
    RetGuard& operator=(const RetGuard&) = delete;
    ExactSolver& solver;
    bool entered{false};
    bool cycle{false};
  };
  static constexpr std::size_t kNoCycle = ~std::size_t{0};
  // 今読んでいる局面の部分木が循環で「詰まない」とした返却局面のうち、最も外側のものの ret_active_ の添字。
  // その返却局面の評価を終えるまで、部分木の結果は循環に依りうるので TT に残さない。
  std::size_t cycle_low_{kNoCycle};
  std::uint64_t ret_cycles_{0};
  bool CycleDependent() const { return cycle_low_ < ret_active_.size(); }

  // 予算、時間、TT の上限のどれかを超えたら exhausted_ を立てて false を返す。
  bool CountRead() {
    if (++reads_ > budget_ || ((reads_ & 4095) == 0 && (std::chrono::steady_clock::now() > deadline_ ||
                                                        (!tt_replace_ && tt_.size() > tt_limit_)))) {
      if (!tt_replace_ && tt_.size() > tt_limit_) {
        tt_full_ = true;
      }
      exhausted_ = true;
      return false;
    }
    return true;
  }

  // 3値の判定。打ち切り(cutoffs_ の増加)に触れた結果は不明とし、TT に残さない。証明できた結果を返すときは
  // cutoffs_ を戻すので、呼び出し側は cutoffs_ の増加だけで不明の子に依ったかを知る。
  // 不明の結果は、地平の残りが多い文脈か返却の入れ子が浅い文脈で出したものを、それ以下の文脈で使い回す(不明は何も
  // 主張しないので、使い回しても誤らない)。使い回さないと、不明の部分木を何度も読み直す。
  WithinResult Within(Node& n, int cap, bool memo_rule, int ret_depth = 0) {
    const std::uint64_t cut0 = cutoffs_;
    const UnkKey ukey{MakeKey(n, memo_rule), cap};
    const int rem = g_capture_mate_horizon - EffectiveDepth(n);
    if (const auto it = unknown_.find(ukey);
        it != unknown_.end() && rem <= it->second.rem && ret_depth >= it->second.ret_depth) {
      Unknown(kUnkCached);
      return {false, kNoAncDep, MOVE_NONE, {}};
    }
    // cycle_low_ はこの局面の部分木が触れた循環だけを表すようにし、兄弟の循環で保存を止めない。
    const std::size_t cycle_saved = std::exchange(cycle_low_, kNoCycle);
    WithinResult r = WithinBody(n, cap, memo_rule, ret_depth);
    cycle_low_ = std::min(cycle_low_, cycle_saved);
    if (r.sure || cutoffs_ == cut0) {
      cutoffs_ = cut0;
      r.sure = true;
    } else if (!exhausted_) {
      if (unknown_.size() >= tt_limit_ / 4) {
        unknown_.clear();
      }
      auto& u = unknown_[ukey];
      if (rem > u.rem || (rem == u.rem && ret_depth < u.ret_depth)) {
        u = UnkCtx{rem, ret_depth};
      }
    }
    return r;
  }
  struct UnkKey {
    TtKey key;
    int cap;
    bool operator==(const UnkKey& o) const { return key == o.key && cap == o.cap; }
  };
  struct UnkKeyHash {
    std::size_t operator()(const UnkKey& k) const noexcept {
      return TtKeyHash{}(k.key) ^ (static_cast<std::size_t>(k.cap) * 0x9e3779b97f4a7c15ULL);
    }
  };
  struct UnkCtx {
    int rem{-1000};
    int ret_depth{1000};
  };
  std::unordered_map<UnkKey, UnkCtx, UnkKeyHash> unknown_;

  WithinResult WithinBody(Node& n, int cap, bool memo_rule, int ret_depth) {
    if (!CountRead()) {
      return {false, 0, MOVE_NONE, {}};
    }
    if (ret_depth > RetDepthLimit()) {
      // 返却局面の入れ子の打ち切りは「不明」。この結果に依る不詰を TT に保存しない。
      Unknown(kUnkRetDepth);
      return {false, 0, MOVE_NONE, {}};
    }
    const std::uint64_t cut0 = cutoffs_;
    const int cur_depth = static_cast<int>(n.GetDepth());
    if (const auto rep = n.RepetitionStartOrInferior()) {
      return {false, static_cast<int>(*rep), MOVE_NONE, {}};
    }
    if (cap < 0) {
      return {false, kNoAncDep, MOVE_NONE, {}};
    }

    const Deps self_dep = Deps::Of(n.BoardKey());
    const bool attack = n.GetNodeType() == NodeType::kOrNode;
    const TtKey key = MakeKey(n, memo_rule);
    TtEntry* const it = tt_.Find(key);
    if (it != nullptr) {
      it->used = 1;
    }
    bool mate1_absent = false;
    if (attack) {
      if (cap == 0) {
        return {false, kNoAncDep, MOVE_NONE, {}};
      }
      // 経路に依らない不詰が保存済みなら、1手詰は千日手で除かれた手だけなので、1手詰の判定を省く。
      if (it != nullptr && cap <= it->MaxNo()) {
        return {false, kNoAncDep, MOVE_NONE, {}};
      }
      // 保存済みの1手詰は、同じ手を千日手で除かれていなければそのまま使い、1手詰の判定を省く。
      if (it != nullptr && it->MinYes() == 1 && !n.RepetitionStartOrInferiorAfter(it->BestMove())) {
        const Move m1 = it->BestMove();
        return {true, kNoAncDep, m1, self_dep | Deps::Of(n.BoardKeyAfter(m1))};
      }
      if (it == nullptr || !it->no_mate1) {
        mate1_absent = true;
        if (!n.Pos().in_check()) {
          const Move m1 = Mate::mate_1ply(n.Pos());
          if (m1 != MOVE_NONE && n.Pos().pseudo_legal_s<true>(m1) && n.Pos().legal(m1) && n.Pos().gives_check(m1)) {
            mate1_absent = false;
            if (!n.RepetitionStartOrInferiorAfter(m1)) {
              const Deps bl = self_dep | Deps::Of(n.BoardKeyAfter(m1));
              StoreYes(n, key, 1, m1, bl, true);
              return {true, kNoAncDep, m1, bl};
            }
          }
        }
      }
    }
    if (it != nullptr) {
      if (cap <= it->MaxNo()) {
        return {false, kNoAncDep, MOVE_NONE, {}};
      }
      // 1手詰は上で調べた。ここに来るのは、その手の後が千日手のときである。
      if (cap >= it->MinYes() && it->MinYes() != 1) {
        const DepsStore::Handle rec = *yes_index_.Find(key);
        if (yes_store_.Tag(rec) == PathId(n) || !OverlapsPath(rec)) {
          return {true, kNoAncDep, it->BestMove(), yes_store_.Get(rec)};
        }
      }
    }

    // 打ち切りの元(返却の入れ子の深さ、評価中の返却局面)は root_id_ が決める。同じ文脈(局面、cap、深さ、
    // root_id_)で打ち切りに依る不詰を出した玉方の局面は、読み直さずに不詰を返す。打ち切りとして数え、
    // 呼び出し側にも TT へ保存させない。
    if (!attack && memo_rule && cut_no_.Contains(key, cap, cur_depth, root_id_)) {
      ++cut_no_hits_;
      Unknown(kUnkCutNo);
      return {false, kNoAncDep, MOVE_NONE, {}};
    }

    auto moves = LegalMovesOrdered(n);
    if (moves.empty()) {
      const bool mated = !attack && n.Pos().in_check();
      return {mated, kNoAncDep, MOVE_NONE, self_dep};
    }

    // bloom の写しは 512 B なので、自分の bit だけを戻す。読みの途中で path_bloom_ を変える処理は元へ戻す。
    const int self_bit = BloomIndexOf(self_dep.At(0));
    const bool had_self_bit = path_bloom_.Test(self_bit);
    path_bloom_.Set(self_bit);
    path_keys_.push_back(self_dep.At(0));
    const auto restore_bloom = Defer([&] {
      if (!had_self_bit) {
        path_bloom_.Reset(self_bit);
      }
      path_keys_.pop_back();
    });

    if (attack) {
      int min_anc = kNoAncDep;
      Move hint = (it != nullptr) ? it->BestMove() : MOVE_NONE;
      if (hint != MOVE_NONE) {
        auto hit = std::find(moves.begin(), moves.end(), hint);
        if (hit != moves.end() && hit != moves.begin()) {
          std::rotate(moves.begin(), hit, hit + 1);
        }
      }
      // 不明の詰みは返さずに残りの手を読む。証明できた詰みがあれば、それだけで yes が決まる。
      std::optional<WithinResult> unsure_yes;
      for (const Move m : moves) {
        if (const auto rep = n.RepetitionStartOrInferiorAfter(m)) {
          min_anc = std::min(min_anc, static_cast<int>(*rep));
          continue;
        }
        const auto scope = n.DoMoveScoped(m);
        const auto child = Within(n, cap - 1, memo_rule, ret_depth);
        if (exhausted_) {
          return {false, 0, MOVE_NONE, {}};
        }
        if (child.ok && child.sure) {
          const Deps bl = self_dep | child.deps;
          StoreYes(n, key, cap, m, bl, true);
          return {true, kNoAncDep, m, bl, true};
        }
        if (child.ok && !unsure_yes) {
          unsure_yes = WithinResult{true, kNoAncDep, m, self_dep | child.deps};
        }
        min_anc = std::min(min_anc, child.min_anc);
      }
      if (unsure_yes) {
        return *unsure_yes;
      }
      if (min_anc >= cur_depth) {
        if (cutoffs_ == cut0) {
          StoreNo(key, cap);
        }
      }
      if (mate1_absent) {
        if (TtEntry* e = tt_.Find(key); e != nullptr) {
          e->no_mate1 = true;
        }
      }
      return {false, min_anc, MOVE_NONE, {}};
    }

    // AND局面 (raw)
    if (!memo_rule) {
      std::vector<Move> raw_moves;
      for (const Move e : moves) {
        if (!(g_skip_drops && is_drop(e))) {
          raw_moves.push_back(e);
        }
      }
      if (raw_moves.empty()) {
        // 打ちを禁じた制限局面で応手がなければ詰みとみなす(下界側に倒す)。
        return {true, kNoAncDep, MOVE_NONE, self_dep};
      }
      if (cap == 0) {
        return {false, kNoAncDep, MOVE_NONE, {}};
      }
      int min_anc = kNoAncDep;
      Deps union_bl = self_dep;
      for (const Move e : raw_moves) {
        const auto scope = n.DoMoveScoped(e);
        const auto child = Within(n, cap - 1, false);
        if (exhausted_) {
          return {false, 0, MOVE_NONE, {}};
        }
        min_anc = std::min(min_anc, child.min_anc);
        if (!child.ok) {
          if (child.min_anc >= cur_depth && (child.sure || cutoffs_ == cut0)) {
            StoreNo(key, cap);
          }
          return {false, child.min_anc, e, {}, child.sure};
        }
        union_bl |= child.deps;
      }
      StoreYes(n, key, cap, raw_moves.front(), union_bl, cutoffs_ == cut0);
      return {true, kNoAncDep, raw_moves.front(), union_bl};
    }

    // AND局面 (Memo rule)
    if (g_rule == Rule::kRetSq) {
      return WithinReturnAnd(n, cap, ret_depth, key, cur_depth, cut0, moves, self_dep);
    }
    if (IsPieceSquareRule()) {
      return WithinPieceSquareAnd(n, cap, ret_depth, key, cur_depth, cut0, moves, self_dep);
    }
    if (g_rule != Rule::kMemo) {
      return WithinVariantAnd(n, cap, ret_depth, key, cur_depth, cut0, moves, self_dep);
    }
    int min_anc = kNoAncDep;
    Deps union_bl = self_dep;
    std::vector<Move> drop_blocks;
    std::vector<Move> non_drops;
    for (const Move e : moves) {
      if (is_drop(e) && IsInterposition(n, e)) {
        drop_blocks.push_back(e);
      } else {
        non_drops.push_back(e);
      }
    }

    if (cap == 0 && !non_drops.empty()) {
      if (cutoffs_ == cut0) {
        StoreNo(key, 0);
      }
      return {false, kNoAncDep, non_drops.front(), {}};
    }

    // 非合は除かれないので、証明できた不詰が1つあれば不詰が決まる。不明の不詰は残りを読んでから返す。
    Move unsure_no = MOVE_NONE;
    int unsure_no_anc = kNoAncDep;
    for (const Move e : non_drops) {
      const auto scope = n.DoMoveScoped(e);
      const auto child = Within(n, cap - 1, true, ret_depth);
      if (exhausted_) {
        return {false, 0, MOVE_NONE, {}};
      }
      min_anc = std::min(min_anc, child.min_anc);
      if (!child.ok && child.sure) {
        if (child.min_anc >= cur_depth) {
          StoreNo(key, cap);
        }
        return {false, child.min_anc, e, {}, true};
      }
      if (!child.ok) {
        if (unsure_no == MOVE_NONE) {
          unsure_no = e;
        }
        unsure_no_anc = std::min(unsure_no_anc, child.min_anc);
        continue;
      }
      union_bl |= child.deps;
    }
    if (unsure_no != MOVE_NONE) {
      return {false, unsure_no_anc, unsure_no, {}};
    }

    if (drop_blocks.empty()) {
      StoreYes(n, key, cap, moves.front(), union_bl, cutoffs_ == cut0);
      return {true, kNoAncDep, moves.front(), union_bl};
    }

    int m_eq_cap_state = (cap == 0) ? 1 : -1;
    auto check_non_drop_reaches_cap = [&]() -> bool {
      if (m_eq_cap_state != -1) {
        return m_eq_cap_state == 1;
      }
      for (const Move e : non_drops) {
        if (cap == 2) {
          m_eq_cap_state = 1;
          return true;
        }
        const auto scope = n.DoMoveScoped(e);
        const auto shorter = Within(n, cap - 3, true, ret_depth);
        if (exhausted_) {
          return false;
        }
        min_anc = std::min(min_anc, shorter.min_anc);
        if (!shorter.ok) {
          m_eq_cap_state = 1;
          return true;
        }
      }
      m_eq_cap_state = 0;
      return false;
    };

    std::array<bool, SQ_NB> sq_covered{};
    std::array<bool, SQ_NB> sq_tried{};
    for (const Move d : drop_blocks) {
      const Square sq = to_sq(d);
      if (sq_tried[sq]) {
        continue;
      }
      sq_tried[sq] = true;
      if (cap == 0 || check_non_drop_reaches_cap()) {
        if (exhausted_) {
          return {false, 0, MOVE_NONE, {}};
        }
        const PieceType pt = move_dropped_piece(d);
        const auto d_scope = n.DoMoveScoped(d);
        for (const auto& cext : MoveList<CHECKS_ALL>(n.Pos())) {
          const Move x = cext.move;
          if (is_drop(x) || to_sq(x) != sq || !n.Pos().legal(x)) {
            continue;
          }
          if (n.RepetitionStartOrInferiorAfter(x)) {
            continue;
          }
          const auto x_scope = n.DoMoveScoped(x);
          ReturnedNodePool::Lease ret{ret_pool_, n, pt};
          Node& ret_node = ret.Get();
          const Bloom sub_saved = path_bloom_;
          path_bloom_ = Bloom{};
          const std::size_t sub_begin = std::exchange(path_begin_, path_keys_.size());
          WithinResult ret_res{false, 0, MOVE_NONE, {}};
          if (const RetGuard guard{*this, MakeKey(ret_node, true), cap}; guard.entered) {
            const ReturnDepthScope depth_scope{*this, n};
            const RootIdScope root_scope{*this, ret_node, ret_depth + 1};
            ret_res = Within(ret_node, cap, true, ret_depth + 1);
          }
          path_bloom_ = sub_saved;
          path_begin_ = sub_begin;
          if (exhausted_) {
            return {false, 0, MOVE_NONE, {}};
          }
          if (ret_res.ok) {
            sq_covered[sq] = true;
            union_bl |= ret_res.deps;
            break;
          }
        }
      }
      if (exhausted_) {
        return {false, 0, MOVE_NONE, {}};
      }
    }

    std::vector<Move> long_drops;
    std::vector<Move> unsure_long_drops;
    std::vector<Move> short_drops;
    for (const Move d : drop_blocks) {
      if (sq_covered[to_sq(d)]) {
        continue;
      }
      if (cap == 0) {
        long_drops.push_back(d);
        continue;
      }
      const auto scope = n.DoMoveScoped(d);
      const auto child = Within(n, cap - 1, true, ret_depth);
      if (exhausted_) {
        return {false, 0, MOVE_NONE, {}};
      }
      min_anc = std::min(min_anc, child.min_anc);
      if (child.ok) {
        short_drops.push_back(d);
        union_bl |= child.deps;
      } else if (child.sure) {
        long_drops.push_back(d);
      } else {
        unsure_long_drops.push_back(d);
      }
    }
    const std::size_t num_sure_long = long_drops.size();
    long_drops.insert(long_drops.end(), unsure_long_drops.begin(), unsure_long_drops.end());

    if (long_drops.empty()) {
      StoreYes(n, key, cap, moves.front(), union_bl, cutoffs_ == cut0);
      return {true, kNoAncDep, moves.front(), union_bl};
    }

    // 長い合は、L が cap+2 を超えるか有効合なら1つで不詰が決まる。cap-1 手の読みが不明だった合を後に回し、
    // 証明できた合で決まった不詰は、ほかの合の分類で出た不明に依らず証明済みとして返す。
    for (std::size_t i = 0; i < long_drops.size(); ++i) {
      const Move d = long_drops[i];
      {
        const auto scope = n.DoMoveScoped(d);
        const auto child_plus2 = Within(n, cap + 1, true, ret_depth);
        if (exhausted_) {
          return {false, 0, MOVE_NONE, {}};
        }
        min_anc = std::min(min_anc, child_plus2.min_anc);
        if (!child_plus2.ok) {
          if (min_anc >= cur_depth && (child_plus2.sure || cutoffs_ == cut0)) {
            StoreNo(key, cap);
          }
          return {false, min_anc, d, {}, child_plus2.sure};
        }
        union_bl |= child_plus2.deps;
      }
      int dep_inv = kNoAncDep;
      const std::uint64_t inv_cut0 = cutoffs_;
      const bool inv = IsDropInvalidGeneral(n, d, cap + 2, dep_inv, ret_depth);
      if (exhausted_) {
        return {false, 0, MOVE_NONE, {}};
      }
      min_anc = std::min(min_anc, dep_inv);
      if (!inv) {
        // L > cap と有効合の両方が証明できれば、cap+2 手の読みの成否に依らず不詰が決まる。
        const bool sure = i < num_sure_long && cutoffs_ == inv_cut0;
        if (min_anc >= cur_depth && (sure || cutoffs_ == cut0)) {
          StoreNo(key, cap);
        }
        return {false, min_anc, d, {}, sure};
      }
    }

    if (cap == 0) {
      StoreYes(n, key, 0, MOVE_NONE, union_bl, cutoffs_ == cut0);
      return {true, kNoAncDep, MOVE_NONE, union_bl};
    }

    bool has_M_eq_cap = check_non_drop_reaches_cap();
    if (exhausted_) {
      return {false, 0, MOVE_NONE, {}};
    }
    if (!has_M_eq_cap) {
      for (const Move d : short_drops) {
        bool reaches_cap = (cap == 2);
        if (!reaches_cap) {
          const auto scope = n.DoMoveScoped(d);
          const auto shorter = Within(n, cap - 3, true, ret_depth);
          if (exhausted_) {
            return {false, 0, MOVE_NONE, {}};
          }
          min_anc = std::min(min_anc, shorter.min_anc);
          reaches_cap = !shorter.ok;
        }
        if (reaches_cap) {
          int dep_inv = kNoAncDep;
          const bool inv = IsDropInvalidGeneral(n, d, cap + 2, dep_inv, ret_depth);
          if (exhausted_) {
            return {false, 0, MOVE_NONE, {}};
          }
          min_anc = std::min(min_anc, dep_inv);
          if (!inv) {
            has_M_eq_cap = true;
            break;
          }
        }
      }
    }

    if (has_M_eq_cap) {
      StoreYes(n, key, cap, moves.front(), union_bl, cutoffs_ == cut0);
      return {true, kNoAncDep, moves.front(), union_bl};
    }
    if (min_anc >= cur_depth) {
      if (cutoffs_ == cut0) {
        StoreNo(key, cap);
      }
    }
    return {false, min_anc, long_drops.front(), {}};
  }

  struct RespInfo {
    Move move{MOVE_NONE};
    bool block{false};
    int delta{1};
    int L{-1};
    bool cand{false};
    bool futile{false};
    bool air{false};
  };

  // n で e を指した後の L = 1 + T を [2, hi] で求める。hi を超えれば -1、打ち切りなら -2。
  int ExactL(Node& n, Move e, int hi, int ret_depth, int& min_anc, Deps& bl) {
    const auto scope = n.DoMoveScoped(e);
    for (int l = 2; l <= hi; l += 2) {
      const auto r = Within(n, l - 1, true, ret_depth);
      if (exhausted_) {
        return -2;
      }
      min_anc = std::min(min_anc, r.min_anc);
      if (r.ok) {
        bl |= r.deps;
        return l;
      }
    }
    return -1;
  }

  // 合 d を同じ升で取る王手 x のどれかについて、捕獲駒を返した局面が cap 以内で詰むか。
  bool ReturnedWithin(Node& n, Move d, int cap, int ret_depth) {
    const Square sq = to_sq(d);
    const PieceType pt = move_dropped_piece(d);
    const auto d_scope = n.DoMoveScoped(d);
    for (const auto& ext : MoveList<CHECKS_ALL>(n.Pos())) {
      const Move x = ext.move;
      if (is_drop(x) || to_sq(x) != sq || !n.Pos().legal(x) || n.RepetitionStartOrInferiorAfter(x)) {
        continue;
      }
      const auto x_scope = n.DoMoveScoped(x);
      ReturnedNodePool::Lease ret{ret_pool_, n, pt};
      Node& ret_node = ret.Get();
      const Bloom sub_saved = path_bloom_;
      path_bloom_ = Bloom{};
      const std::size_t sub_begin = std::exchange(path_begin_, path_keys_.size());
      bool ok = false;
      if (const RetGuard guard{*this, MakeKey(ret_node, true), cap}; guard.entered) {
        const ReturnDepthScope depth_scope{*this, n};
        const RootIdScope root_scope{*this, ret_node, ret_depth + 1};
        ok = Within(ret_node, cap, true, ret_depth + 1).ok;
      }
      path_bloom_ = sub_saved;
      path_begin_ = sub_begin;
      if (exhausted_) {
        return false;
      }
      if (ok) {
        return true;
      }
    }
    return false;
  }

  // 玉方の全応手の L と、g_rule による無駄合の判定を求める。非合の L が cap を超える、または合の L が
  // 無駄合になり得る上限を超えるなら、値は cap を超えるので false(打ち切りも false)。
  bool ClassifyAnd(Node& n, int cap, int ret_depth, std::vector<RespInfo>& out, int& min_anc, Deps& bl) {
    if (IsPieceSquareRule()) {
      return ClassifyPieceSquare(n, cap, ret_depth, out, min_anc, bl);
    }
    out.clear();
    const bool by_dist = g_rule == Rule::kDist || g_rule == Rule::kGeom;
    for (const Move e : LegalMovesOrdered(n)) {
      RespInfo r;
      r.move = e;
      r.block = is_drop(e) && IsInterposition(n, e);
      if (r.block) {
        r.delta = std::max(1, komori::search::detail::InterpositionDistanceFromKing(n, e).value_or(1));
      }
      const int hi = r.block ? cap + (by_dist ? 2 * r.delta : 2) : cap;
      r.L = ExactL(n, e, hi, ret_depth, min_anc, bl);
      if (r.L < 0) {
        return false;
      }
      out.push_back(r);
    }
    for (auto& r : out) {
      if (!r.block || g_rule == Rule::kRet) {
        r.cand = r.block;
        continue;
      }
      int dep = kNoAncDep;
      r.cand = IsDropInvalidGeneral(n, r.move, r.L, dep, ret_depth);
      if (exhausted_) {
        return false;
      }
      min_anc = std::min(min_anc, dep);
      if (!r.cand && g_rule == Rule::kGeom && r.delta >= 2) {
        r.cand = !komori::search::detail::HasUnpinnedDefenderEffectTo(n, to_sq(r.move));
      }
    }
    int m = 0;
    for (const auto& r : out) {
      if (!r.cand) {
        m = std::max(m, r.L);
      }
    }
    if (g_rule == Rule::kKept || g_rule == Rule::kRet) {
      std::vector<RespInfo*> cands;
      for (auto& r : out) {
        if (r.cand) {
          cands.push_back(&r);
        }
      }
      std::stable_sort(cands.begin(), cands.end(), [](const auto* a, const auto* b) { return a->L < b->L; });
      for (auto* r : cands) {
        if (g_rule == Rule::kKept) {
          r->futile = r->L <= m + 2;
        } else {
          r->futile = r->L <= m + 2 && ReturnedWithin(n, r->move, m, ret_depth);
          if (exhausted_) {
            return false;
          }
        }
        if (!r->futile) {
          m = std::max(m, r->L);
        }
      }
    } else {
      for (auto& r : out) {
        r.futile = r.cand && r.L <= m + (by_dist ? 2 * r.delta : 2);
      }
    }
    return true;
  }

  static bool IsPieceSquareRule() {
    return g_rule == Rule::kSq || g_rule == Rule::kAir || g_rule == Rule::kAirSq || g_rule == Rule::kAirSqValid ||
           g_rule == Rule::kAirSqUp;
  }
  static bool BySquare() {
    return g_rule == Rule::kSq || g_rule == Rule::kAirSq || g_rule == Rule::kAirSqValid || g_rule == Rule::kAirSqUp;
  }
  static bool ByAir() {
    return g_rule == Rule::kAir || g_rule == Rule::kAirSq || g_rule == Rule::kAirSqValid || g_rule == Rule::kAirSqUp;
  }
  // 升に無効合(L の最小 l_sq)があるとき、打合の規則の上の扱い。own_inv と own_l は合そのものの判定と L
  // (-1 は cap + 2 を超える)。l_rule に規則の L を返す。true なら無効合、false なら memo のまま。
  static bool SquareAligned(bool own_inv, int own_l, int l_sq, int& l_rule) {
    switch (g_rule) {
      case Rule::kAirSqValid:
        l_rule = own_inv ? own_l : l_sq;
        return true;
      case Rule::kAirSqUp:
        if (own_inv || own_l < 0 || own_l > l_sq) {
          l_rule = own_l;
          return own_inv;
        }
        l_rule = l_sq;
        return true;
      default:
        l_rule = l_sq;
        return true;
    }
  }
  // kSq と kAirSq は合そのものの判定と L を使わない。
  static bool SquareAlignNeedsOwn() { return g_rule == Rule::kAirSqValid || g_rule == Rule::kAirSqUp; }

  // kSq、kAir、kAirSq、kAirSqValid、kAirSqUp の分類。L は cap + 2 まで求め、超えた合は L =
  // -1(長い)とする。無駄合でない応手に L < 0 か L > cap があれば値は cap を超える。M と A はどちらも cap
  // 以下でなければ値が cap を超えるので、 無駄合のしきい値は cap + 2 以下になり、L を cap + 2
  // より先まで求める必要は無い。
  bool ClassifyPieceSquare(Node& n, int cap, int ret_depth, std::vector<RespInfo>& out, int& min_anc, Deps& bl) {
    out.clear();
    const bool by_air = ByAir();
    for (const Move e : LegalMovesOrdered(n)) {
      RespInfo r;
      r.move = e;
      r.block = is_drop(e) && IsInterposition(n, e);
      if (r.block) {
        r.delta = std::max(1, komori::search::detail::InterpositionDistanceFromKing(n, e).value_or(1));
        r.air = by_air && r.delta >= 2 && !komori::search::detail::HasUnpinnedDefenderEffectTo(n, to_sq(e));
      }
      {
        const ProfScope prof{Profiler::kClsL};
        r.L = ExactL(n, e, r.block ? cap + 2 : cap, ret_depth, min_anc, bl);
      }
      if (r.L == -2 || (r.L < 0 && !r.block)) {
        return false;
      }
      out.push_back(r);
    }
    for (auto& r : out) {
      // kAirSqValid は、升に無効合があれば長い合も有効合なら升の L に下げるので、長い合の判定も要る。
      if (!r.block || (r.L < 0 && g_rule != Rule::kAirSqValid)) {
        continue;
      }
      int dep = kNoAncDep;
      {
        const ProfScope prof{Profiler::kClsInv};
        r.cand = IsDropInvalidGeneral(n, r.move, r.L < 0 ? cap + 2 : r.L, dep, ret_depth);
      }
      if (exhausted_) {
        return false;
      }
      min_anc = std::min(min_anc, dep);
    }
    ApplyPieceSquareRule(out);
    return true;
  }

  // L と合そのものの判定(cand)が決まった応手に、升と空中の合の規則を当てて futile を決める。
  static void ApplyPieceSquareRule(std::vector<RespInfo>& out) {
    if (BySquare()) {
      std::array<int, SQ_NB> sq_l;
      sq_l.fill(-1);
      for (const auto& r : out) {
        const Square sq = to_sq(r.move);
        if (r.block && r.cand && r.L >= 0 && (sq_l[sq] < 0 || r.L < sq_l[sq])) {
          sq_l[sq] = r.L;
        }
      }
      for (auto& r : out) {
        if (r.block && sq_l[to_sq(r.move)] >= 0) {
          int l_rule = r.L;
          r.cand = SquareAligned(r.cand, r.L, sq_l[to_sq(r.move)], l_rule);
          r.L = l_rule;
        }
      }
    }
    int m = 0;
    for (const auto& r : out) {
      if (!r.cand && !r.air) {
        m = std::max(m, r.L);
      }
    }
    for (auto& r : out) {
      r.futile = r.cand && !r.air && r.L >= 0 && r.L <= m + 2;
    }
    int a = 0;
    for (const auto& r : out) {
      if (r.block && r.delta == 1 && !r.futile) {
        a = std::max(a, r.L);
      }
    }
    for (auto& r : out) {
      if (r.air) {
        r.futile = r.L >= 0 && r.L <= std::max(m, a) + 2;
      }
    }
    // 空中の合の規則は無駄合を足すだけにする。除かれずに残った空中の有効合も M に入れて、無効合を比べ直す。
    int m2 = m;
    for (const auto& r : out) {
      if (r.air && !r.cand && !r.futile) {
        m2 = std::max(m2, r.L);
      }
    }
    for (auto& r : out) {
      if (r.cand && !r.futile && r.L >= 0 && r.L <= m2 + 2) {
        r.futile = true;
      }
    }
  }

  // 返却則では返却局面の入れ子が cap を減らさない。循環は RetGuard が止めるので、上限はスタックを守るためだけにある。
  static int RetDepthLimit() { return g_rule == Rule::kRetSq ? 60 : 8; }

  // 打合 d の升 s の r(s) <= cap か。1 はい、0 いいえ、-1 不明、-2 打切。r(s) は打った駒の種類に依らない。
  int RetWithin(Node& n, Move d, int cap, int ret_depth, int& min_anc) {
    const Square sq = to_sq(d);
    const PieceType pt = move_dropped_piece(d);
    const auto d_scope = n.DoMoveScoped(d);
    bool unk = false;
    for (const auto& ext : MoveList<CHECKS_ALL>(n.Pos())) {
      const Move x = ext.move;
      if (is_drop(x) || to_sq(x) != sq || !n.Pos().legal(x)) {
        continue;
      }
      if (const auto rep = n.RepetitionStartOrInferiorAfter(x)) {
        min_anc = std::min(min_anc, static_cast<int>(*rep));
        continue;
      }
      const auto x_scope = n.DoMoveScoped(x);
      const TtKey rkey = ReturnedKey(n, pt);
      if (const TtEntry* e = tt_.Find(rkey); e != nullptr) {
        if (cap <= e->MaxNo()) {
          continue;
        }
        if (cap >= e->MinYes()) {
          return 1;
        }
      }
      const std::uint64_t c0 = cutoffs_;
      ReturnedNodePool::Lease ret{ret_pool_, n, pt};
      Node& ret_node = ret.Get();
      const Bloom sub_saved = path_bloom_;
      path_bloom_ = Bloom{};
      const std::size_t sub_begin = std::exchange(path_begin_, path_keys_.size());
      WithinResult r{false, kNoAncDep, MOVE_NONE, {}};
      if (const RetGuard guard{*this, rkey, cap}; guard.entered) {
        const ReturnDepthScope depth_scope{*this, n};
        const RootIdScope root_scope{*this, ret_node, ret_depth + 1};
        r = Within(ret_node, cap, true, ret_depth + 1);
      } else if (guard.cycle) {
        r.sure = true;
      }
      path_bloom_ = sub_saved;
      path_begin_ = sub_begin;
      if (exhausted_) {
        return -2;
      }
      if (r.ok && r.sure) {
        // 証明できた yes は、ほかの返却局面の不明に依らない。
        cutoffs_ = unk ? cutoffs_ : c0;
        return 1;
      }
      unk = unk || !r.sure;
    }
    return unk ? -1 : 0;
  }

  bool IsAirDrop(const Node& n, Move d, bool& adjacent) const {
    const int delta = std::max(1, komori::search::detail::InterpositionDistanceFromKing(n, d).value_or(1));
    adjacent = delta == 1;
    return delta >= 2 && !komori::search::detail::HasUnpinnedDefenderEffectTo(n, to_sq(d));
  }

  // 玉方の局面 n の応手ごとに、打ち切った L と r(どちらも cap まで、超えれば cap + 2)を求める。
  // false なら打ち切り(exhausted_)。only_within_cap なら、ReturnRuleWithin が決まった時点で捕獲の問いをやめ、
  // 残りを cap_unknown にする。
  bool CollectReturnValues(Node& n,
                           int cap,
                           int ret_depth,
                           int& min_anc,
                           Deps& bl,
                           std::vector<RetResp>& rs,
                           bool only_within_cap = false) {
    std::array<int, SQ_NB> r_sq;
    r_sq.fill(-1);
    for (const Move e : LegalMovesOrdered(n)) {
      RetResp x{e, is_drop(e) && IsInterposition(n, e), false, false, cap + 2, cap + 2};
      if (x.drop) {
        x.air = IsAirDrop(n, e, x.adjacent);
      }
      {
        const auto scope = n.DoMoveScoped(e);
        for (int l = 2; l <= cap; l += 2) {
          const auto c = Within(n, l - 1, true, ret_depth);
          if (exhausted_) {
            return false;
          }
          min_anc = std::min(min_anc, c.min_anc);
          if (c.ok) {
            bl |= c.deps;
            x.L = l;
            break;
          }
        }
      }
      if (x.drop) {
        int& r = r_sq[to_sq(e)];
        if (r < 0) {
          r = cap + 2;
          for (int c = 0; c <= cap; c += 2) {
            const int w = RetWithin(n, e, c, ret_depth, min_anc);
            if (w == -2) {
              return false;
            }
            if (w == 1) {
              r = c;
              break;
            }
          }
        }
        x.r = r;
      }
      rs.push_back(x);
    }
    // L > cap の値の区別が答えに効くのは、B > cap のときの L > r(s) > cap の空中の合だけである。B <= cap なら、
    // L > cap + 2 の合は捕獲の問いで無駄合にならないと決まる。L == cap + 2 の証明は読みの大半を占めうる
    // (v6 unsound rank 4834)ので、要るときだけ読む。
    if (only_within_cap && ReturnRuleBase(rs) > cap) {
      for (auto& x : rs) {
        if (!x.air || x.L <= cap || x.r <= cap) {
          continue;
        }
        const auto scope = n.DoMoveScoped(x.move);
        const auto c = Within(n, cap + 1, true, ret_depth);
        if (exhausted_) {
          return false;
        }
        min_anc = std::min(min_anc, c.min_anc);
        if (c.ok) {
          bl |= c.deps;
        } else {
          x.L = cap + 4;
        }
      }
    }
    for (auto& x : rs) {
      x.cap_unknown = x.air;
    }
    // L と r は打ち切った値なので B も打ち切られる。B > cap でも実装ごとの打ち切り方に依らないよう cap + 2 で抑える。
    const int b = std::min(ReturnRuleBase(rs), cap + 2);
    while (true) {
      std::optional<std::size_t> ask;
      if (!only_within_cap) {
        ask = NextMarkQuestion(rs, b);
      } else if (const auto answer = ReturnRuleWithin(rs, cap); !answer.within) {
        ask = answer.ask;
      }
      if (!ask) {
        return true;
      }
      auto& x = rs[*ask];
      const int w = CaptureMateWithin(n, x.move, CaptureQuestionLimit(x, b, cap), ret_depth, min_anc, bl);
      if (w == -2) {
        return false;
      }
      x.cap_mate = w == 1;
      x.cap_unknown = false;
    }
  }

  // 打合 d を同じ升で取り、攻方が駒を持ったまま cap 手以内に詰むか。1 はい、0 いいえ、-2 打切。
  // はいなら L(d) <= cap + 2 である。
  int CaptureMateWithin(Node& n, Move d, int cap, int ret_depth, int& min_anc, Deps& bl) {
    const Square sq = to_sq(d);
    const auto d_scope = n.DoMoveScoped(d);
    if (const auto rep = n.RepetitionStartOrInferior()) {
      min_anc = std::min(min_anc, static_cast<int>(*rep));
      return 0;
    }
    const Deps d_dep = Deps::Of(n.BoardKey());
    for (const auto& ext : MoveList<CHECKS_ALL>(n.Pos())) {
      const Move x = ext.move;
      if (is_drop(x) || to_sq(x) != sq || !n.Pos().legal(x)) {
        continue;
      }
      if (const auto rep = n.RepetitionStartOrInferiorAfter(x)) {
        min_anc = std::min(min_anc, static_cast<int>(*rep));
        continue;
      }
      const auto x_scope = n.DoMoveScoped(x);
      const auto w = Within(n, cap, true, ret_depth);
      if (exhausted_) {
        return -2;
      }
      min_anc = std::min(min_anc, w.min_anc);
      if (w.ok) {
        bl |= w.deps;
        bl |= d_dep;
        return 1;
      }
    }
    return 0;
  }

  // 玉方の局面は cap を超えた応手で読みを止めるので、後ろの応手は小さい cap で読まれないまま大きい cap で読まれる。
  // 直接読むと短い詰みがあっても長い詰みの木を広く読む(v6 unsound rank 379)ので、表の不詰の次の cap から順に読む。
  // 途中の cap の不明は結論に使わないので、cutoffs_ を戻して親の結果を不明にしない。
  WithinResult WithinDeepening(Node& n, int cap, int ret_depth) {
    int c = cap % 2;
    if (const TtEntry* const it = tt_.Find(MakeKey(n, true)); it != nullptr) {
      const int above = it->MaxNo() + 1;
      c = std::max(c, above + ((above - cap) & 1));
    }
    const std::uint64_t cut0 = cutoffs_;
    for (; c < cap; c += 2) {
      const auto r = Within(n, c, true, ret_depth);
      if (exhausted_ || (r.ok && r.sure)) {
        return r;
      }
      cutoffs_ = cut0;
    }
    return Within(n, cap, true, ret_depth);
  }

  // 返却則の玉方の局面。r(s) は升 s の打合を取って駒を返した局面の最短手数である。
  // 先に安い問い(合以外の応手の L、升ごとの r(s) <= cap)で決まる場合を除き、残りは CollectReturnValues の値から
  // 定義どおりに求める。
  WithinResult WithinReturnAnd(Node& n,
                               int cap,
                               int ret_depth,
                               const TtKey& key,
                               int cur_depth,
                               std::uint64_t cut0,
                               const std::vector<Move>& moves,
                               const Deps& self_dep) {
    int min_anc = kNoAncDep;
    Deps bl = self_dep;
    const WithinResult cut{false, 0, MOVE_NONE, {}};
    auto fail = [&](Move m, bool sure = false) -> WithinResult {
      if (min_anc >= cur_depth) {
        if (sure) {
          StoreNo(key, cap);
        } else {
          StoreAndNodeNo(key, cap, cur_depth, cut0);
        }
      }
      return {false, min_anc, m, {}, sure};
    };
    auto yes = [&]() -> WithinResult {
      StoreYes(n, key, cap, moves.front(), bl, cutoffs_ == cut0);
      return {true, kNoAncDep, moves.front(), bl};
    };
    // L(e) <= l か。1 はい、0 いいえ、-2 打切。
    auto len_le = [&](Move e, int l) -> int {
      const auto scope = n.DoMoveScoped(e);
      const auto r = WithinDeepening(n, l - 1, ret_depth);
      if (exhausted_) {
        return -2;
      }
      min_anc = std::min(min_anc, r.min_anc);
      if (r.ok) {
        bl |= r.deps;
      }
      return r.ok ? 1 : 0;
    };
    std::vector<Move> non_drops, drops;
    for (const Move e : moves) {
      (is_drop(e) && IsInterposition(n, e) ? drops : non_drops).push_back(e);
    }
    // 合以外の応手は無駄合にならないので、どれかが cap を超えれば値も超える。
    Move unsure_no = MOVE_NONE;
    for (const Move e : non_drops) {
      const auto scope = n.DoMoveScoped(e);
      const auto c = WithinDeepening(n, cap - 1, ret_depth);
      if (exhausted_) {
        return cut;
      }
      min_anc = std::min(min_anc, c.min_anc);
      if (!c.ok && c.sure) {
        return fail(e, true);
      }
      if (!c.ok) {
        unsure_no = e;
        continue;
      }
      bl |= c.deps;
    }
    if (unsure_no != MOVE_NONE) {
      return fail(unsure_no);
    }
    if (drops.empty()) {
      return yes();
    }
    // 合以外に L == cap の応手があれば M == cap なので、r(s) <= cap の升の打合は L <= cap か無駄合である。
    bool m_cap = cap <= 0;
    for (const Move e : non_drops) {
      if (m_cap || cap <= 2) {
        m_cap = true;
        break;
      }
      const int r = len_le(e, cap - 2);
      if (r == -2) {
        return cut;
      }
      m_cap = r == 0;
    }
    // 升ごとに、L > cap の打合が無駄合になりうるかを安い問いで調べる。M と A に依る升が残れば need_exact。
    std::array<bool, SQ_NB> seen{};
    bool need_exact = false;
    for (const Move d0 : drops) {
      const Square sq = to_sq(d0);
      if (seen[sq]) {
        continue;
      }
      seen[sq] = true;
      int rw = -3;
      if (m_cap) {
        rw = RetWithin(n, d0, cap, ret_depth, min_anc);
        if (rw == -2) {
          return cut;
        }
        if (rw == 1) {
          continue;
        }
      }
      bool adjacent = false;
      const bool air = IsAirDrop(n, d0, adjacent);
      for (const Move d : drops) {
        if (to_sq(d) != sq) {
          continue;
        }
        const int s = cap <= 0 ? 0 : len_le(d, cap);
        if (s == -2) {
          return cut;
        }
        if (s == 1) {
          continue;
        }
        if (rw == -3) {
          rw = RetWithin(n, d0, cap, ret_depth, min_anc);
          if (rw == -2) {
            return cut;
          }
        }
        if (rw == 1) {
          // 無効合。r(s) <= M かは M を求めないと決まらない(m_cap なら上で通している)。
          need_exact = true;
          break;
        }
        // r(s) > cap なので、無駄合になりうるのは同じ升で取って基準(max(M, A) か、残した空中の合の L)の手数以内に
        // 詰む空中の合だけである。L <= 基準 + 2 なので L == cap + 2 に限る。r(s) が不明なら cutoffs_
        // が増えているので、ここで返す no は 保存されない。
        if (!air) {
          return fail(d);
        }
        // 取って cap 手以内に詰めば L == cap + 2 なので、L を読む前に、答えに直接効く捕獲の問いを読む。L == cap + 2 の
        // 証明は同じ升で取る手のほかの王手まで読み、捕獲の問いより重い(v6 unsound rank 4834)。
        const int w = CaptureMateWithin(n, d, cap, ret_depth, min_anc, bl);
        if (w == -2) {
          return cut;
        }
        // M == cap のとき、L > cap の玉の隣の合は、r(s) > cap なら値が cap を超え、r(s) <= cap なら r(s) <= M の
        // 無効合で A に入らない。どちらでも max(M, A) == cap として決めてよく、取って cap 手以内に詰まなければ
        // この合が残る(無効合でも、r(s) > cap なので、これを無駄合にする M2 は値も cap を超えさせる)。
        if (w == 0 && m_cap) {
          return fail(d);
        }
        if (w == 0) {
          const int s2 = len_le(d, cap + 2);
          if (s2 == -2) {
            return cut;
          }
          if (s2 == 0) {
            return fail(d);
          }
        }
        need_exact = need_exact || !m_cap;
      }
    }
    if (!need_exact) {
      return yes();
    }
    std::vector<RetResp> rs;
    if (!CollectReturnValues(n, cap, ret_depth, min_anc, bl, rs, true)) {
      return cut;
    }
    if (ReturnRuleWithin(rs, cap).within == true) {
      return yes();
    }
    return fail(drops.front());
  }

  // 手順の復元用。値が rem の玉方の局面で、無駄合の応手を futile に返す。false なら打ち切り(exhausted_)。
  // 値が rem なので L > rem の打合はどれも無駄合(r(s) <= rem の無効合か、取って rem 手以内に詰む空中の合)であり、
  // L を rem で打ち切っても印は変わらない。
  bool ReturnFutileMoves(Node& n, int rem, std::vector<Move>& futile) {
    int anc = kNoAncDep;
    Deps bl;
    std::vector<RetResp> rs;
    if (!CollectReturnValues(n, rem, 0, anc, bl, rs)) {
      return false;
    }
    ReturnRuleValue(rs);
    for (const auto& x : rs) {
      if (x.futile) {
        futile.push_back(x.move);
      }
    }
    return true;
  }

  WithinResult WithinPieceSquareAnd(Node& n,
                                    int cap,
                                    int ret_depth,
                                    const TtKey& key,
                                    int cur_depth,
                                    std::uint64_t cut0,
                                    const std::vector<Move>& moves,
                                    const Deps& self_dep) {
    const WithinResult r = WithinPieceSquareAndFast(n, cap, ret_depth, key, cur_depth, cut0, moves, self_dep);
    if (exhausted_ || r.sure || cutoffs_ == cut0) {
      return r;
    }
    if (const auto both = ResolveUnknownInvalid(n, cap, ret_depth, key, cur_depth, moves, self_dep)) {
      return *both;
    }
    return exhausted_ ? WithinResult{false, 0, MOVE_NONE, {}} : r;
  }

  // ExactL の3値版。-2 は打ち切り、-3 は不明。
  int ExactLSure(Node& n, Move e, int hi, int ret_depth, int& min_anc, Deps& bl) {
    const auto scope = n.DoMoveScoped(e);
    auto probe = [&](int l) -> int {
      const std::uint64_t c0 = cutoffs_;
      const auto r = Within(n, l - 1, true, ret_depth);
      if (exhausted_) {
        return -2;
      }
      if (cutoffs_ != c0) {
        return -3;
      }
      min_anc = std::min(min_anc, r.min_anc);
      if (r.ok) {
        bl |= r.deps;
        return 1;
      }
      return 0;
    };
    // 上限で不明なら下を読まない。上限の結果は速い判定で読んだものを表から引けることが多い。
    if (hi >= 2) {
      const int top = probe(hi);
      if (top <= 0) {
        return top == 0 ? -1 : top;
      }
    }
    for (int l = 2; l < hi; l += 2) {
      const int r = probe(l);
      if (r < 0) {
        return r;
      }
      if (r == 1) {
        return l;
      }
    }
    return hi >= 2 ? hi : -1;
  }

  // 速い判定が不明に終わった玉方の局面で、全応手の L を証明できた値で求め、不明の無効合の判定だけを無効合と有効合の
  // 両方の値で試す。全組み合わせで結論が同じときだけ証明済みの結果を返す。L に不明があれば諦める(参照実装と同じ)。
  std::optional<WithinResult> ResolveUnknownInvalid(Node& n,
                                                    int cap,
                                                    int ret_depth,
                                                    const TtKey& key,
                                                    int cur_depth,
                                                    const std::vector<Move>& moves,
                                                    const Deps& self_dep) {
    constexpr std::size_t kMaxUnknownInvalid = 12;
    ++both_[kBothTry];
    int min_anc = kNoAncDep;
    Deps union_bl = self_dep;
    const bool by_air = ByAir();
    auto proven_no = [&](Move m) -> WithinResult {
      ++both_[kBothNo];
      if (min_anc >= cur_depth) {
        StoreNo(key, cap);
      }
      return {false, min_anc, m, {}, true};
    };
    std::vector<RespInfo> out;
    out.reserve(moves.size());
    for (const Move e : moves) {
      RespInfo r;
      r.move = e;
      r.block = is_drop(e) && IsInterposition(n, e);
      if (r.block) {
        r.delta = std::max(1, komori::search::detail::InterpositionDistanceFromKing(n, e).value_or(1));
        r.air = by_air && r.delta >= 2 && !komori::search::detail::HasUnpinnedDefenderEffectTo(n, to_sq(e));
      }
      r.L = ExactLSure(n, e, r.block ? cap + 2 : cap, ret_depth, min_anc, union_bl);
      if (r.L == -2) {
        return std::nullopt;
      }
      if (r.L == -3) {
        ++both_[kBothUnknownL];
        return std::nullopt;
      }
      if (r.L < 0 && !r.block) {
        return proven_no(e);
      }
      out.push_back(r);
    }
    std::vector<std::size_t> unknown_idx;
    for (std::size_t i = 0; i < out.size(); ++i) {
      auto& r = out[i];
      if (!r.block || (r.L < 0 && g_rule != Rule::kAirSqValid)) {
        continue;
      }
      int dep = kNoAncDep;
      const std::uint64_t c0 = cutoffs_;
      r.cand = IsDropInvalidGeneral(n, r.move, r.L < 0 ? cap + 2 : r.L, dep, ret_depth);
      if (exhausted_) {
        return std::nullopt;
      }
      min_anc = std::min(min_anc, dep);
      if (cutoffs_ != c0) {
        unknown_idx.push_back(i);
      }
    }
    if (unknown_idx.size() > kMaxUnknownInvalid) {
      ++both_[kBothMany];
      return std::nullopt;
    }
    int seen = 0;
    Move over = MOVE_NONE;
    std::vector<RespInfo> trial;
    for (std::uint32_t mask = 0; mask < (1U << unknown_idx.size()); ++mask) {
      trial = out;
      for (std::size_t k = 0; k < unknown_idx.size(); ++k) {
        trial[unknown_idx[k]].cand = ((mask >> k) & 1U) != 0;
      }
      ApplyPieceSquareRule(trial);
      const auto it = std::find_if(trial.begin(), trial.end(),
                                   [&](const RespInfo& r) { return !r.futile && (r.L < 0 || r.L > cap); });
      if (it == trial.end()) {
        seen |= 2;
      } else {
        seen |= 1;
        over = it->move;
      }
      if (seen == 3) {
        ++both_[kBothSplit];
        return std::nullopt;
      }
    }
    if (seen == 1) {
      return proven_no(over);
    }
    ++both_[kBothYes];
    StoreYes(n, key, cap, moves.front(), union_bl, true);
    return WithinResult{true, kNoAncDep, moves.front(), union_bl, true};
  }

  WithinResult WithinPieceSquareAndFast(Node& n,
                                        int cap,
                                        int ret_depth,
                                        const TtKey& key,
                                        int cur_depth,
                                        std::uint64_t cut0,
                                        const std::vector<Move>& moves,
                                        const Deps& self_dep) {
    int min_anc = kNoAncDep;
    Deps union_bl = self_dep;
    // sure: 証明できた不詰の非合 m だけで不詰が決まる(ほかの応手の不明に依らない)。
    auto fail = [&](Move m, bool sure = false) -> WithinResult {
      if (exhausted_) {
        return {false, 0, MOVE_NONE, {}};
      }
      if (min_anc >= cur_depth) {
        if (sure) {
          StoreNo(key, cap);
        } else {
          StoreAndNodeNo(key, cap, cur_depth, cut0);
        }
      }
      return {false, min_anc, m, {}, sure};
    };
    // 不明の不詰だった非合。証明できた不詰の非合を探して残りも読む。
    Move unsure_no = MOVE_NONE;
    // 規則は応手を除くか、升の打合の L を同じ升の無効合の L にそろえるだけなので、値は全応手の L の最大を超えない。
    // 全応手が cap 以内で詰めば分類を省ける。非合は除かれないので、cap を超えれば値も cap を超える。
    std::vector<Move> drops;
    std::vector<Move> long_drops;
    for (const Move e : moves) {
      const bool drop = is_drop(e) && IsInterposition(n, e);
      if (drop) {
        drops.push_back(e);
        continue;
      }
      const auto scope = n.DoMoveScoped(e);
      const auto child = Within(n, cap - 1, true, ret_depth);
      if (exhausted_) {
        return {false, 0, MOVE_NONE, {}};
      }
      min_anc = std::min(min_anc, child.min_anc);
      if (!child.ok && child.sure) {
        return fail(e, true);
      }
      if (!child.ok) {
        unsure_no = unsure_no == MOVE_NONE ? e : unsure_no;
        continue;
      }
      union_bl |= child.deps;
    }
    if (unsure_no != MOVE_NONE) {
      return fail(unsure_no);
    }
    for (const Move d : drops) {
      const auto scope = n.DoMoveScoped(d);
      const auto child = Within(n, cap - 1, true, ret_depth);
      if (exhausted_) {
        return {false, 0, MOVE_NONE, {}};
      }
      min_anc = std::min(min_anc, child.min_anc);
      if (child.ok) {
        union_bl |= child.deps;
      } else {
        long_drops.push_back(d);
      }
    }
    if (long_drops.empty()) {
      StoreYes(n, key, cap, moves.front(), union_bl, cutoffs_ == cut0);
      return {true, kNoAncDep, moves.front(), union_bl};
    }

    // 長い合(L > cap)ごとに、無駄合になるための M(または max(M, A))の条件を決める。
    const bool by_sq = BySquare();
    const bool by_air = ByAir();
    std::vector<std::pair<Move, bool>> inv_cache;
    // 計測用: drop_l と drop_invalid を square_inv_l から呼んだか。
    bool in_square = false;
    // square_inv_l が求めた打合の L(cap + 2 まで)。
    std::vector<std::pair<Move, int>> l_cache;
    auto drop_l = [&](Move d) -> int {
      for (const auto& [m, L] : l_cache) {
        if (m == d) {
          return L;
        }
      }
      const ProfScope prof{in_square ? Profiler::kSqL : Profiler::kOther};
      const int L = ExactL(n, d, cap + 2, ret_depth, min_anc, union_bl);
      if (L != -2) {
        l_cache.emplace_back(d, L);
      }
      return L;
    };
    // 打合 d が無効合か。-2 打切。
    auto drop_invalid = [&](Move d, int L) -> int {
      for (const auto& [m, inv] : inv_cache) {
        if (m == d) {
          return inv ? 1 : 0;
        }
      }
      int dep = kNoAncDep;
      const ProfScope prof{in_square ? Profiler::kSqInv : Profiler::kOwnInv};
      const bool inv = IsDropInvalidGeneral(n, d, L < 0 ? cap + 2 : L, dep, ret_depth);
      if (exhausted_) {
        return -2;
      }
      min_anc = std::min(min_anc, dep);
      inv_cache.emplace_back(d, inv);
      return inv ? 1 : 0;
    };
    // 升に無効合(L の最小 l_sq)がある打合 d の規則の上の扱い。-2 打切、0 有効合、1 無効合。l_rule に規則の L を返す。
    // 合そのものの判定は高いので、規則の L と扱いが変わるときだけ求める。cand_unused なら扱いは要らない。
    auto aligned = [&](Move d, int own_l, int l_sq, bool cand_unused, int& l_rule) -> int {
      const bool need_inv = g_rule == Rule::kAirSqValid ? (own_l < 0 || own_l > l_sq) : own_l > l_sq && !cand_unused;
      int own_inv = 0;
      if (need_inv) {
        own_inv = drop_invalid(d, own_l);
        if (own_inv < 0) {
          return -2;
        }
      } else if (g_rule == Rule::kAirSqValid || (own_l >= 0 && own_l <= l_sq)) {
        // l_sq 以下の L は無効合でも有効合でも l_sq にそろう(l_sq は無効合の L の最小)。
        l_rule = l_sq;
        return 1;
      }
      return SquareAligned(own_inv == 1, own_l, l_sq, l_rule) ? 1 : 0;
    };
    // 升ごとの無効合の L の最小。-1 は未計算、-3 は無効合が無い。
    std::array<int, SQ_NB> sq_inv_l;
    sq_inv_l.fill(-1);
    auto square_inv_l = [&](Square sq) -> int {
      if (sq_inv_l[sq] != -1) {
        return sq_inv_l[sq];
      }
      in_square = true;
      const auto leave = Defer([&] { in_square = false; });
      std::vector<std::pair<int, Move>> ls;
      for (const Move d : drops) {
        if (to_sq(d) != sq) {
          continue;
        }
        const int L = drop_l(d);
        if (L == -2) {
          return -2;
        }
        if (L >= 0) {
          ls.emplace_back(L, d);
        }
      }
      std::stable_sort(ls.begin(), ls.end(), [](const auto& x, const auto& y) { return x.first < y.first; });
      sq_inv_l[sq] = -3;
      for (const auto& [L, d] : ls) {
        const int inv = drop_invalid(d, L);
        if (inv < 0) {
          return -2;
        }
        if (inv == 1) {
          sq_inv_l[sq] = L;
          break;
        }
      }
      return sq_inv_l[sq];
    };
    bool need_m = false;
    bool need_ma = false;
    for (const Move d : long_drops) {
      const int delta = std::max(1, komori::search::detail::InterpositionDistanceFromKing(n, d).value_or(1));
      const bool air = by_air && delta >= 2 && !komori::search::detail::HasUnpinnedDefenderEffectTo(n, to_sq(d));
      if (by_sq) {
        const int l_sq = square_inv_l(to_sq(d));
        if (l_sq == -2) {
          return {false, 0, MOVE_NONE, {}};
        }
        if (l_sq >= 0) {
          int l_rule = l_sq;
          bool cand = true;
          if (SquareAlignNeedsOwn()) {
            const int own_l = drop_l(d);
            if (own_l == -2) {
              return {false, 0, MOVE_NONE, {}};
            }
            const int c = aligned(d, own_l, l_sq, air, l_rule);
            if (c < 0) {
              return {false, 0, MOVE_NONE, {}};
            }
            cand = c == 1;
          }
          if (l_rule >= 0 && l_rule <= cap) {
            continue;
          }
          // 空中の合は有効合でも L <= max(M, A) + 2 なら無駄合。空中でない有効合は除かれない。
          if (l_rule < 0 || (!cand && !air)) {
            return fail(d);
          }
          (air ? need_ma : need_m) = true;
          continue;
        }
      }
      bool within2 = false;
      {
        const ProfScope prof{Profiler::kLongWithin};
        const auto scope = n.DoMoveScoped(d);
        const auto r = Within(n, cap + 1, true, ret_depth);
        if (exhausted_) {
          return {false, 0, MOVE_NONE, {}};
        }
        min_anc = std::min(min_anc, r.min_anc);
        within2 = r.ok;
        if (r.ok) {
          union_bl |= r.deps;
        }
      }
      if (!within2) {
        return fail(d);
      }
      if (air) {
        need_ma = true;
        continue;
      }
      if (by_sq) {
        // 升に無効合が無いので、この合も有効合。
        return fail(d);
      }
      int dep = kNoAncDep;
      const bool inv = IsDropInvalidGeneral(n, d, cap + 2, dep, ret_depth);
      if (exhausted_) {
        return {false, 0, MOVE_NONE, {}};
      }
      min_anc = std::min(min_anc, dep);
      if (!inv) {
        return fail(d);
      }
      need_m = true;
    }
    // 長い合が無駄合になる条件は M >= cap(または max(M, A) >= cap)。候補が無くても M = 0 なので、cap <= 0
    // なら成り立つ。
    bool witness = (!need_m && !need_ma) || cap <= 0;
    const ProfScope prof_witness{Profiler::kWitness};
    // 非合に L == cap があれば M >= cap。
    for (const Move e : moves) {
      if (witness) {
        break;
      }
      if (is_drop(e) && IsInterposition(n, e)) {
        continue;
      }
      if (cap == 2) {
        witness = true;
        break;
      }
      const auto scope = n.DoMoveScoped(e);
      const auto r = Within(n, cap - 3, true, ret_depth);
      if (exhausted_) {
        return {false, 0, MOVE_NONE, {}};
      }
      min_anc = std::min(min_anc, r.min_anc);
      witness = !r.ok;
    }
    // 非合に無ければ、L == cap の空中でない打合を見る。有効合(kSq では升に無効合が無い)なら M >= cap。
    // max(M, A) だけが要るときは、玉の隣の無効合で L == cap のものも、M <= cap - 4 なら無駄合でないので A >= cap。
    auto drop_reaches = [&](Move d, int l) -> int {
      if (l <= 2) {
        return 1;
      }
      const auto scope = n.DoMoveScoped(d);
      const auto r = Within(n, l - 3, true, ret_depth);
      if (exhausted_) {
        return -2;
      }
      min_anc = std::min(min_anc, r.min_anc);
      return r.ok ? 0 : 1;
    };
    auto is_air = [&](Move d, int& delta) {
      delta = std::max(1, komori::search::detail::InterpositionDistanceFromKing(n, d).value_or(1));
      return by_air && delta >= 2 && !komori::search::detail::HasUnpinnedDefenderEffectTo(n, to_sq(d));
    };
    // 打合 d の規則の上の扱い。-2 打切、0 有効合(M に入る)、1 無効合。l_rule に規則の L を返す(kSq は升の無効合の L)。
    auto drop_cand = [&](Move d, int raw_l, int& l_rule) -> int {
      l_rule = raw_l;
      if (by_sq) {
        const int l_sq = square_inv_l(to_sq(d));
        if (l_sq == -2) {
          return -2;
        }
        if (l_sq < 0) {
          return 0;
        }
        if (!SquareAlignNeedsOwn()) {
          l_rule = l_sq;
          return 1;
        }
        // raw_l は L の下界のことがあるので、L を求め直す。
        const int own_l = drop_l(d);
        if (own_l == -2) {
          return -2;
        }
        return aligned(d, own_l, l_sq, false, l_rule);
      }
      int dep = kNoAncDep;
      const bool inv = IsDropInvalidGeneral(n, d, raw_l, dep, ret_depth);
      if (exhausted_) {
        return -2;
      }
      min_anc = std::min(min_anc, dep);
      return inv ? 1 : 0;
    };
    bool adj_inv_at_cap = false;
    for (const Move d : drops) {
      if (witness) {
        break;
      }
      int delta = 1;
      if (is_air(d, delta) || std::find(long_drops.begin(), long_drops.end(), d) != long_drops.end()) {
        continue;
      }
      const int reaches = drop_reaches(d, cap);
      if (reaches < 0) {
        return {false, 0, MOVE_NONE, {}};
      }
      if (reaches == 0) {
        continue;
      }
      int l_rule = cap;
      const int c = drop_cand(d, cap, l_rule);
      if (c == -2) {
        return {false, 0, MOVE_NONE, {}};
      }
      if (c == 0) {
        witness = true;
      } else if (delta == 1 && l_rule == cap) {
        adj_inv_at_cap = true;
      }
    }
    if (!witness) {
      // L == cap の空中の有効合が残れば M を上げうる。まれなので、そのときは全応手を分類して決める。
      bool air_valid_at_cap = false;
      for (const Move d : drops) {
        int delta = 1;
        if (!is_air(d, delta) || std::find(long_drops.begin(), long_drops.end(), d) != long_drops.end()) {
          continue;
        }
        const int reaches = drop_reaches(d, cap);
        if (reaches < 0) {
          return {false, 0, MOVE_NONE, {}};
        }
        if (reaches == 0) {
          continue;
        }
        int l_rule = cap;
        const int c = drop_cand(d, cap, l_rule);
        if (c == -2) {
          return {false, 0, MOVE_NONE, {}};
        }
        if (c == 0) {
          air_valid_at_cap = true;
          break;
        }
      }
      if (air_valid_at_cap) {
        std::vector<RespInfo> infos;
        const ProfScope prof{Profiler::kFallback};
        if (!ClassifyPieceSquare(n, cap, ret_depth, infos, min_anc, union_bl)) {
          return exhausted_ ? WithinResult{false, 0, MOVE_NONE, {}} : fail(long_drops.front());
        }
        for (const auto& r : infos) {
          if (!r.futile && (r.L < 0 || r.L > cap)) {
            return fail(r.move);
          }
        }
        StoreYes(n, key, cap, moves.front(), union_bl, cutoffs_ == cut0);
        return {true, kNoAncDep, moves.front(), union_bl};
      }
    }
    if (!witness && !need_m && adj_inv_at_cap) {
      // M <= cap - 4 か。M に入るのは非合と、空中でない有効合。候補が無ければ M = 0 なので、cap < 4 では成り立たない。
      bool m_high =
          cap < 4 ||
          (cap == 4 &&
           std::any_of(moves.begin(), moves.end(), [&](Move e) { return !(is_drop(e) && IsInterposition(n, e)); }));
      for (const Move e : moves) {
        if (m_high) {
          break;
        }
        if (is_drop(e) && IsInterposition(n, e)) {
          continue;
        }
        const auto scope = n.DoMoveScoped(e);
        const auto r = Within(n, cap - 5, true, ret_depth);
        if (exhausted_) {
          return {false, 0, MOVE_NONE, {}};
        }
        min_anc = std::min(min_anc, r.min_anc);
        m_high = !r.ok;
      }
      for (const Move d : drops) {
        if (m_high || cap - 2 < 2) {
          break;
        }
        int delta = 1;
        if (is_air(d, delta) || std::find(long_drops.begin(), long_drops.end(), d) != long_drops.end()) {
          continue;
        }
        const int reaches = drop_reaches(d, cap - 2);
        if (reaches < 0) {
          return {false, 0, MOVE_NONE, {}};
        }
        if (reaches == 0) {
          continue;
        }
        int l_rule = cap - 2;
        const int c = drop_cand(d, cap - 2, l_rule);
        if (c == -2) {
          return {false, 0, MOVE_NONE, {}};
        }
        m_high = c == 0;
      }
      witness = !m_high;
    }
    if (!witness) {
      return fail(long_drops.front());
    }
    StoreYes(n, key, cap, moves.front(), union_bl, cutoffs_ == cut0);
    return {true, kNoAncDep, moves.front(), union_bl};
  }

  WithinResult WithinVariantAnd(Node& n,
                                int cap,
                                int ret_depth,
                                const TtKey& key,
                                int cur_depth,
                                std::uint64_t cut0,
                                const std::vector<Move>& moves,
                                const Deps& self_dep) {
    int min_anc = kNoAncDep;
    Deps union_bl = self_dep;
    // sure: 証明できた不詰の非合 m だけで不詰が決まる(ほかの応手の不明に依らない)。
    auto fail = [&](Move m, bool sure = false) -> WithinResult {
      if (exhausted_) {
        return {false, 0, MOVE_NONE, {}};
      }
      if (min_anc >= cur_depth) {
        if (sure) {
          StoreNo(key, cap);
        } else {
          StoreAndNodeNo(key, cap, cur_depth, cut0);
        }
      }
      return {false, min_anc, m, {}, sure};
    };
    // 不明の不詰だった非合。証明できた不詰の非合を探して残りも読む。
    Move unsure_no = MOVE_NONE;
    const bool by_dist = g_rule == Rule::kDist || g_rule == Rule::kGeom;
    std::vector<Move> non_drops;
    std::vector<Move> drops;
    std::vector<Move> long_drops;
    for (const Move e : moves) {
      if (is_drop(e) && IsInterposition(n, e)) {
        drops.push_back(e);
        continue;
      }
      non_drops.push_back(e);
      const auto scope = n.DoMoveScoped(e);
      const auto child = Within(n, cap - 1, true, ret_depth);
      if (exhausted_) {
        return {false, 0, MOVE_NONE, {}};
      }
      min_anc = std::min(min_anc, child.min_anc);
      if (!child.ok && child.sure) {
        return fail(e, true);
      }
      if (!child.ok) {
        unsure_no = unsure_no == MOVE_NONE ? e : unsure_no;
        continue;
      }
      union_bl |= child.deps;
    }
    if (unsure_no != MOVE_NONE) {
      return fail(unsure_no);
    }
    // 非合に L == cap があれば M >= cap。返却局面が cap 以内で詰む升の合は、短いか L == cap+2 の無効合なので
    // どの規則でも値を cap より大きくしない(返却局面は駒種によらず升ごとに同じ)。
    int nondrop_at_cap = cap == 0 ? 1 : -1;
    std::array<int, SQ_NB> sq_covered{};
    for (const Move d : drops) {
      const Square sq = to_sq(d);
      if (sq_covered[sq] == 0) {
        sq_covered[sq] = 2;
        if (nondrop_at_cap < 0) {
          nondrop_at_cap = 0;
          for (const Move e : non_drops) {
            const auto scope = n.DoMoveScoped(e);
            const auto r = Within(n, cap - 3, true, ret_depth);
            if (exhausted_) {
              return {false, 0, MOVE_NONE, {}};
            }
            min_anc = std::min(min_anc, r.min_anc);
            if (!r.ok) {
              nondrop_at_cap = 1;
              break;
            }
          }
        }
        if (nondrop_at_cap == 1) {
          const bool cov = ReturnedWithin(n, d, cap, ret_depth);
          if (exhausted_) {
            return {false, 0, MOVE_NONE, {}};
          }
          if (cov) {
            sq_covered[sq] = 1;
          }
        }
      }
      if (sq_covered[sq] == 1) {
        continue;
      }
      const auto scope = n.DoMoveScoped(d);
      const auto child = Within(n, cap - 1, true, ret_depth);
      if (exhausted_) {
        return {false, 0, MOVE_NONE, {}};
      }
      min_anc = std::min(min_anc, child.min_anc);
      if (child.ok) {
        union_bl |= child.deps;
        continue;
      }
      long_drops.push_back(d);
    }
    if (long_drops.empty()) {
      StoreYes(n, key, cap, moves.front(), union_bl, cutoffs_ == cut0);
      return {true, kNoAncDep, moves.front(), union_bl};
    }

    // 長い合は候補でなければ値が cap を超える。M に求める下限 need を先に決め、非合で足りれば全応手の分類を省く。
    int need = 0;
    for (const Move d : long_drops) {
      const int delta = std::max(1, komori::search::detail::InterpositionDistanceFromKing(n, d).value_or(1));
      const int extra = by_dist ? 2 * delta : 2;
      int L = -1;
      {
        const auto scope = n.DoMoveScoped(d);
        for (int l = cap + 2; l <= cap + extra; l += 2) {
          const auto r = Within(n, l - 1, true, ret_depth);
          if (exhausted_) {
            return {false, 0, MOVE_NONE, {}};
          }
          min_anc = std::min(min_anc, r.min_anc);
          if (r.ok) {
            union_bl |= r.deps;
            L = l;
            break;
          }
        }
      }
      if (L < 0) {
        return fail(d);
      }
      bool cand = g_rule == Rule::kRet;
      if (!cand && g_rule == Rule::kGeom && delta >= 2) {
        cand = !komori::search::detail::HasUnpinnedDefenderEffectTo(n, to_sq(d));
      }
      if (!cand) {
        int dep = kNoAncDep;
        cand = IsDropInvalidGeneral(n, d, L, dep, ret_depth);
        if (exhausted_) {
          return {false, 0, MOVE_NONE, {}};
        }
        min_anc = std::min(min_anc, dep);
      }
      if (!cand) {
        return fail(d);
      }
      need = std::max(need, L - extra);
    }

    bool witness = need <= 0;
    for (const Move e : non_drops) {
      if (witness) {
        break;
      }
      const auto scope = n.DoMoveScoped(e);
      const auto r = Within(n, need - 3, true, ret_depth);
      if (exhausted_) {
        return {false, 0, MOVE_NONE, {}};
      }
      min_anc = std::min(min_anc, r.min_anc);
      witness = !r.ok;
    }
    if (witness && g_rule == Rule::kRet) {
      for (const Move d : long_drops) {
        if (!ReturnedWithin(n, d, cap, ret_depth)) {
          witness = false;
          break;
        }
      }
      if (exhausted_) {
        return {false, 0, MOVE_NONE, {}};
      }
    }
    if (!witness && g_rule == Rule::kRet) {
      std::vector<RespInfo> infos;
      if (!ClassifyAnd(n, cap, ret_depth, infos, min_anc, union_bl)) {
        return fail(MOVE_NONE);
      }
      for (const auto& r : infos) {
        if (!r.futile && r.L > cap) {
          return fail(r.move);
        }
      }
    } else if (!witness && g_rule != Rule::kKept) {
      // M は候補でない応手の L の最大。L >= need の短い合に候補でないものがあればよい。
      for (const Move d : moves) {
        if (!(is_drop(d) && IsInterposition(n, d)) ||
            std::find(long_drops.begin(), long_drops.end(), d) != long_drops.end()) {
          continue;
        }
        bool reaches = false;
        {
          const auto scope = n.DoMoveScoped(d);
          const auto r = Within(n, need - 3, true, ret_depth);
          if (exhausted_) {
            return {false, 0, MOVE_NONE, {}};
          }
          min_anc = std::min(min_anc, r.min_anc);
          reaches = !r.ok;
        }
        if (!reaches) {
          continue;
        }
        const int delta = std::max(1, komori::search::detail::InterpositionDistanceFromKing(n, d).value_or(1));
        if (g_rule == Rule::kGeom && delta >= 2 && !komori::search::detail::HasUnpinnedDefenderEffectTo(n, to_sq(d))) {
          continue;
        }
        int dep = kNoAncDep;
        const bool inv = IsDropInvalidGeneral(n, d, cap, dep, ret_depth);
        if (exhausted_) {
          return {false, 0, MOVE_NONE, {}};
        }
        min_anc = std::min(min_anc, dep);
        if (!inv) {
          witness = true;
          break;
        }
      }
      if (!witness) {
        return fail(long_drops.front());
      }
    } else if (!witness) {
      // kKept: need == cap。L == cap で残る応手があるか。非合と有効合は残り、無効合は M_before <= L-4 なら残る。
      // K(l) = NC(l) or (CD(l) and not NC(l-2) and not K(l-2))。上で非合の L >= cap は無いと分かっている。
      std::vector<std::pair<Move, int>> levels;  // 非合と短い合の L
      for (const Move e : moves) {
        if (std::find(long_drops.begin(), long_drops.end(), e) != long_drops.end()) {
          continue;
        }
        const int L = ExactL(n, e, cap, ret_depth, min_anc, union_bl);
        if (L < 0) {
          return exhausted_ ? WithinResult{false, 0, MOVE_NONE, {}} : fail(e);
        }
        levels.emplace_back(e, L);
      }
      // nc[l]/cd[l]: 0 未計算、1 あり、2 なし
      std::vector<int> nc(cap + 3, 0);
      std::vector<int> cd(cap + 3, 0);
      auto classify_level = [&](int l) -> bool {
        if (l < 2 || nc[l] != 0) {
          return true;
        }
        nc[l] = 2;
        cd[l] = 2;
        for (const auto& [e, L] : levels) {
          if (L != l) {
            continue;
          }
          if (!(is_drop(e) && IsInterposition(n, e))) {
            nc[l] = 1;
            continue;
          }
          int dep = kNoAncDep;
          const bool inv = IsDropInvalidGeneral(n, e, l, dep, ret_depth);
          if (exhausted_) {
            return false;
          }
          min_anc = std::min(min_anc, dep);
          (inv ? cd[l] : nc[l]) = 1;
        }
        return true;
      };
      // l の昇順に K を決める。K(l) は l 未満だけに依る。
      int lo = cap;
      while (lo >= 2) {
        if (!classify_level(lo)) {
          return {false, 0, MOVE_NONE, {}};
        }
        if (nc[lo] == 1 || cd[lo] != 1) {
          break;
        }
        lo -= 2;
      }
      bool k_prev = false;  // K(lo - 2) は使わない(lo で鎖が切れる)
      bool nc_prev = false;
      for (int l = std::max(lo, 2); l <= cap; l += 2) {
        if (!classify_level(l)) {
          return {false, 0, MOVE_NONE, {}};
        }
        const bool k = nc[l] == 1 || (cd[l] == 1 && !nc_prev && !k_prev);
        nc_prev = nc[l] == 1;
        k_prev = k;
      }
      witness = cap >= 2 && k_prev;
      if (!witness) {
        return fail(long_drops.front());
      }
    }
    StoreYes(n, key, cap, moves.front(), union_bl, cutoffs_ == cut0);
    return {true, kNoAncDep, moves.front(), union_bl};
  }

  // Shortest の 1 段(cap だけ)を根として呼ぶ。
  // 根の cap を小さい順に読む。小さい cap で証明した攻方の詰みの手(TT の最善手)を大きい cap で先に読むので、
  // cap だけを読むより読みが減る(v6 unsound 4773 の25手以内の問いは、TT の上限 4e7 件で止まっていたのが
  // 約3,000万読みで答えが出る)。cap より小さい cap の詰みは cap 以内の詰みなので、証明できた詰みで止める。
  WithinResult WithinRoot(Node& n, int cap) {
    const RootIdScope root_scope{*this, n, 0};
    WithinResult res{false, kNoAncDep, MOVE_NONE, {}};
    for (int c = cap % 2; c <= cap; c += 2) {
      root_cap_ = c;
      res = Within(n, c, true);
      if (exhausted_ || (res.ok && res.sure)) {
        break;
      }
    }
    return res;
  }

  int Shortest(Node& n, int max_cap, bool memo_rule, Move* best_out = nullptr, int ret_depth = 0) {
    const RootIdScope root_scope{*this, n, ret_depth};
    const bool attack = n.GetNodeType() == NodeType::kOrNode;
    const int start = attack ? 1 : 0;
    for (int cap = start; cap <= max_cap; cap += 2) {
      if (ret_depth == 0) {
        root_cap_ = cap;
      }
      const auto res = Within(n, cap, memo_rule, ret_depth);
      if (g_prof != nullptr && ret_depth == 0) {
        // 根の cap ごとの進み(打ち切りの内訳に使う)。
        std::cerr << "{\"root_cap\":" << cap << ",\"ok\":" << (res.ok ? "true" : "false")
                  << ",\"exhausted\":" << (exhausted_ ? "true" : "false") << ",\"reads\":" << reads_
                  << ",\"tt_size\":" << tt_.size() << ",\"yes_size\":" << yes_index_.size() << ",";
        ReportReplace(std::cerr);
        std::cerr << "}\n";
      }
      if (exhausted_) {
        return -2;
      }
      if (res.ok) {
        if (best_out) {
          *best_out = res.best;
        }
        return cap;
      }
    }
    return -1;
  }

  // 根の最短手数の3値版。lower は証明できた下界(lower 未満の cap はすべて不詰と証明済み)、upper は証明できた
  // 詰みの最小の cap(無ければ -1)。lower == upper なら値が決まる。upper が無く lower > max_cap なら上限外。
  struct ShortestBounds {
    int lower;
    int upper;
    Move best{MOVE_NONE};
  };
  ShortestBounds ShortestProven(Node& n, int max_cap, bool memo_rule) {
    const RootIdScope root_scope{*this, n, 0};
    const bool attack = n.GetNodeType() == NodeType::kOrNode;
    ShortestBounds b{attack ? 1 : 0, -1};
    bool lower_open = true;
    for (int cap = b.lower; cap <= max_cap; cap += 2) {
      root_cap_ = cap;
      const auto res = Within(n, cap, memo_rule);
      if (exhausted_) {
        return b;
      }
      if (res.sure && res.ok) {
        b.upper = cap;
        b.best = res.best;
        return b;
      }
      lower_open = lower_open && res.sure;
      if (lower_open) {
        b.lower = cap + 2;
      }
    }
    return b;
  }

  // 定義は T(P) に上限を置かない。最短の続きに捕獲が無い合(T(P) > L(d)-2)も無効合になりうるので、
  // L(d)-2 ではなく根からの地平まで探し、地平までに捕獲の詰みが無ければ不明とする。地平を局面ごとの固定の手数に
  // すると、T(P) の探索の中の合でまた同じ手数を読み、入れ子が際限なく深くなる。
  bool IsDropInvalidGeneral(Node& n, Move d, int max_L_cap, int& min_anc, int ret_depth = 0) {
    if (ret_depth > 8) {
      Unknown(kUnkRetDepth);
      return false;
    }
    const auto d_scope = n.DoMoveScoped(d);
    const int tp_cap = std::max(max_L_cap - 2, g_capture_mate_horizon - EffectiveDepth(n));
    // 同じ AND 局面は cap を変えて何度も分類し直すので、同じ合の判定を繰り返す。経路と返却局面の入れ子に依らない
    // 結果だけを残し、TT の詰みと同じく、依存した局面(bloom)が今の経路と重なれば計算し直す。
    // 表には打ち切りに依らない結果だけを残す。その結果は地平と入れ子の深さに依らないので、キーに入れない。
    const InvKey ikey{MakeKey(n, true), 0, 0, 0};
    if (const auto* it = inv_tt_.Find(ikey); it != nullptr) {
      if (!inv_tt_.PathIntersects(*it, path_bloom_) && (it->RetBloom() & ActiveRetBloom()) == 0) {
        ++inv_hits_;
        inv_tt_.OrPathInto(*it, inv_dep_path_);
        inv_dep_ret_ |= it->RetBloom();
        return it->Inv();
      }
    }
    const Bloom saved_path = std::exchange(inv_dep_path_, Bloom{});
    const std::uint64_t saved_ret = std::exchange(inv_dep_ret_, 0);
    const std::uint64_t cut0 = cutoffs_;
    bool path_free = true;
    const bool inv = DropInvalidAfter(n, to_sq(d), move_dropped_piece(d), tp_cap, min_anc, ret_depth, path_free);
    if (!exhausted_ && path_free && cutoffs_ == cut0 && inv_tt_.size() < g_inv_limit) {
      inv_tt_.Insert(ikey, inv, inv_dep_path_, inv_dep_ret_, g_inv_limit);
    }
    inv_dep_path_ |= saved_path;
    inv_dep_ret_ |= saved_ret;
    return inv;
  }

 private:
  static constexpr int kNoMateMaxPly = 64;
  std::unordered_set<TtKey, TtKeyHash> nomate_;
  std::unordered_set<TtKey, TtKeyHash> nomate_failed_;
  std::int64_t nm_left_{0};
  int nm_limit_{0};
  bool nm_limit_hit_{false};

  // IsDropInvalidGeneral の本体。n は合を打った局面。path_free は結果が今の経路の千日手に依らないか。
  bool DropInvalidAfter(Node& n, Square sq, PieceType pt, int tp_cap, int& min_anc, int ret_depth, bool& path_free) {
    std::vector<Move> captures;
    for (const auto& ext : MoveList<CHECKS_ALL>(n.Pos())) {
      const Move x = ext.move;
      if (is_drop(x) || to_sq(x) != sq || !n.Pos().legal(x)) {
        continue;
      }
      if (const auto rep = n.RepetitionStartOrInferiorAfter(x)) {
        min_anc = std::min(min_anc, static_cast<int>(*rep));
        path_free = false;
        continue;
      }
      inv_dep_path_ |= BitOf(n.BoardKeyAfter(x));
      captures.push_back(x);
    }
    // 捕獲ごとに T(P) を求めると詰まない捕獲を上限まで読むので、手数ごとに全捕獲を調べ、最短の捕獲で止める。
    for (int tp = 0; tp <= tp_cap && !captures.empty(); tp += 2) {
      bool found = false;
      for (const Move x : captures) {
        const auto x_scope = n.DoMoveScoped(x);
        const auto r = Within(n, tp, true, ret_depth);
        if (exhausted_) {
          return false;
        }
        if (!r.ok) {
          path_free = path_free && r.min_anc >= static_cast<int>(n.GetDepth());
          continue;
        }
        r.deps.OrInto(inv_dep_path_);
        found = true;
        int tret = -1;
        if (const auto by_tt = ReturnedShortestByTt(ReturnedKey(n, pt), tp, ret_depth + 1)) {
          tret = *by_tt;
        } else {
          ReturnedNodePool::Lease ret{ret_pool_, n, pt};
          Node& ret_node = ret.Get();
          const Bloom sub_saved = path_bloom_;
          path_bloom_ = Bloom{};
          const std::size_t sub_begin = std::exchange(path_begin_, path_keys_.size());
          // 返却局面の探索は今の経路を持たないので、その中の判定が依存した局面は経路と比べない。
          const Bloom dep_saved = inv_dep_path_;
          if (const RetGuard guard{*this, MakeKey(ret_node, true), tp}; guard.entered) {
            const ReturnDepthScope depth_scope{*this, n};
            tret = Shortest(ret_node, tp, true, nullptr, ret_depth + 1);
          }
          path_bloom_ = sub_saved;
          path_begin_ = sub_begin;
          inv_dep_path_ = dep_saved;
        }
        if (exhausted_) {
          return false;
        }
        if (tret == tp) {
          return true;
        }
      }
      if (found) {
        return false;
      }
    }
    // 地平までに捕獲の詰みが無い。T(P) = ∞ は手数を増やしても示せないので、手数の上限の無い不詰の証明が
    // すべての捕獲で立つときだけ有効合とし、それ以外は不明とする。
    for (const Move x : captures) {
      const auto x_scope = n.DoMoveScoped(x);
      int anc = kNoAncDep;
      if (!NoMateProven(n, anc)) {
        Unknown(nm_left_ <= 0 ? kUnkNoMateBudget : kUnkNoMateMate);
        return false;
      }
      path_free = path_free && anc >= static_cast<int>(n.GetDepth());
    }
    return false;
  }

  // 玉方手番の局面 n が、手数に依らず詰まないことを示す。玉方は合駒以外の応手だけを使う(合駒は無駄合として除かれうる
  // が、ほかの応手は除かれない)。千日手と劣等局面に戻る手は攻方の失敗とする(最短手数が手順に沿って減り続けることに
  // 反する)。予算(--nomate-budget)を使い切るか詰みが見つかれば false。min_anc は依存した経路上の局面の深さ。
  // 追い回しの長い手順に入り込まないよう、手数の上限を浅い方から広げる。上限に当たった枝は失敗として別の応手を試す。
  bool NoMateProven(Node& n, int& min_anc) {
    const TtKey key = MakeKey(n, true);
    if (nomate_failed_.count(key) != 0) {
      nm_left_ = 0;
      return false;
    }
    nm_left_ = g_nomate_budget;
    const int base_depth = static_cast<int>(n.GetDepth());
    for (const int limit : {4, 8, 12, 16, 24, 32, 48, kNoMateMaxPly}) {
      nm_limit_ = base_depth + limit;
      nm_limit_hit_ = false;
      int anc = kNoAncDep;
      if (NoMateAnd(n, anc)) {
        min_anc = std::min(min_anc, anc);
        return true;
      }
      if (exhausted_ || nm_left_ <= 0 || !nm_limit_hit_) {
        break;
      }
    }
    if (nm_limit_hit_) {
      nm_left_ = 0;
    }
    if (!exhausted_) {
      nomate_failed_.insert(key);
    }
    return false;
  }

  bool NoMateAnd(Node& n, int& min_anc) {
    for (const Move r : LegalMovesOrdered(n)) {
      if (is_drop(r)) {
        continue;
      }
      if (const auto rep = n.RepetitionStartOrInferiorAfter(r)) {
        min_anc = std::min(min_anc, static_cast<int>(*rep));
        return true;
      }
      const auto scope = n.DoMoveScoped(r);
      int anc = kNoAncDep;
      if (NoMateOr(n, anc)) {
        min_anc = std::min(min_anc, anc);
        return true;
      }
      if (exhausted_ || nm_left_ <= 0) {
        return false;
      }
    }
    return false;
  }

  bool NoMateOr(Node& n, int& min_anc) {
    if (--nm_left_ < 0 || !CountRead()) {
      return false;
    }
    const TtKey key = MakeKey(n, true);
    if (nomate_.count(key) != 0) {
      return true;
    }
    if (const TtEntry* e = tt_.Find(key); e != nullptr && e->HasYes()) {
      return false;
    }
    if (!n.Pos().in_check()) {
      const Move m1 = Mate::mate_1ply(n.Pos());
      if (m1 != MOVE_NONE && n.Pos().pseudo_legal_s<true>(m1) && n.Pos().legal(m1) && n.Pos().gives_check(m1)) {
        return false;
      }
    }
    const int depth = static_cast<int>(n.GetDepth());
    const auto checks = LegalMovesOrdered(n);
    if (!checks.empty() && depth >= nm_limit_) {
      nm_limit_hit_ = true;
      return false;
    }
    int anc = kNoAncDep;
    for (const Move c : checks) {
      if (const auto rep = n.RepetitionStartOrInferiorAfter(c)) {
        anc = std::min(anc, static_cast<int>(*rep));
        continue;
      }
      const auto scope = n.DoMoveScoped(c);
      if (!NoMateAnd(n, anc)) {
        return false;
      }
    }
    if (anc >= depth) {
      nomate_.insert(key);
    }
    min_anc = std::min(min_anc, anc);
    return true;
  }

  // MakeKey(ReturnedNode(p, pt), true) と同じ。盤面と手番は p のままで、pt が攻方から玉方の持駒へ移る。
  TtKey ReturnedKey(const Node& p, PieceType pt) const {
    Hand us_hand = p.Pos().hand_of(p.Us());
    Hand them_hand = p.Pos().hand_of(~p.Us());
    add_hand(us_hand, pt);
    sub_hand(them_hand, pt);
    const Hand black = p.Us() == BLACK ? us_hand : them_hand;
    const Hand white = p.Us() == BLACK ? them_hand : us_hand;
    return TtKey{
        p.BoardKey(),
        static_cast<std::uint32_t>(black),
        static_cast<std::uint32_t>(white),
        static_cast<std::uint8_t>(p.Us()),
        static_cast<std::uint8_t>(~p.Us()),
        1,
    };
  }

  // 返却局面は経路を持たない玉方の根なので、Within は千日手にも経路の bloom にも当たらない。TT の項目だけで
  // RetGuard と Shortest の結果が決まれば局面を作らずに返し、reads_、cutoffs_、inv_dep_ret_ も同じだけ進める。
  // 決まらなければ何も変えずに nullopt を返す。
  std::optional<int> ReturnedShortestByTt(const TtKey& key, int tp, int ret_depth) {
    for (const auto& a : ret_active_) {
      if (a.first == key && a.second == tp) {
        Unknown(kUnkGuard);
        ++ret_tt_hits_;
        return -1;
      }
    }
    int yes_cap = -1;
    if (ret_depth <= 8) {
      TtEntry* const it = tt_.Find(key);
      if (it == nullptr) {
        return std::nullopt;
      }
      it->used = 1;
      for (int cap = 0; cap <= tp; cap += 2) {
        if (cap <= it->MaxNo()) {
          continue;
        }
        if (cap < it->MinYes()) {
          return std::nullopt;
        }
        yes_cap = cap;
        break;
      }
    }
    ++ret_tt_hits_;
    inv_dep_ret_ |= RetBit(key);
    for (int cap = 0; cap <= tp; cap += 2) {
      if (!CountRead()) {
        return -2;
      }
      if (ret_depth > 8) {
        Unknown(kUnkRetDepth);
      } else if (cap == yes_cap) {
        return cap;
      }
    }
    return -1;
  }

  static std::uint64_t RetBit(const TtKey& k) {
    const std::uint64_t h = TtKeyHash{}(k);
    return 1ULL << ((h ^ (h >> 17)) & 63U);
  }
  std::uint64_t ActiveRetBloom() const {
    std::uint64_t b = 0;
    for (const auto& a : ret_active_) {
      b |= RetBit(a.first);
    }
    return b;
  }

  // 返却局面は深さ 0 の新しい Node なので、地平は取った局面 P の深さから数える。
  struct ReturnDepthScope {
    ReturnDepthScope(ExactSolver& s, const Node& p) : solver{s}, saved{s.depth_offset_} {
      solver.depth_offset_ = solver.EffectiveDepth(p);
    }
    ~ReturnDepthScope() { solver.depth_offset_ = saved; }
    ReturnDepthScope(const ReturnDepthScope&) = delete;
    ReturnDepthScope& operator=(const ReturnDepthScope&) = delete;
    ExactSolver& solver;
    int saved;
  };
  int EffectiveDepth(const Node& n) const { return static_cast<int>(n.GetDepth()) + depth_offset_; }

  int depth_offset_{0};
  std::vector<std::pair<TtKey, int>> ret_active_;
  InvTable inv_tt_;
  // 計算中の IsDropInvalidGeneral の結果が依存した経路の局面と、入った返却局面の bloom。
  Bloom inv_dep_path_;
  std::uint64_t inv_dep_ret_{0};
  std::uint64_t inv_hits_{0};
  std::uint64_t ret_tt_hits_{0};
  TtKey MakeKey(const Node& n, bool memo_rule) const {
    return TtKey{
        n.BoardKey(),
        static_cast<std::uint32_t>(n.Pos().hand_of(BLACK)),
        static_cast<std::uint32_t>(n.Pos().hand_of(WHITE)),
        static_cast<std::uint8_t>(n.Us()),
        static_cast<std::uint8_t>(n.OrColor()),
        static_cast<std::uint8_t>(memo_rule ? 1 : 0),
    };
  }

  static void CheckTtCap(int cap) {
    if (cap < 0 || cap > TtEntry::kMaxTtCap) {
      std::cerr << "cap " << cap << " does not fit in the TT entry\n";
      std::abort();
    }
  }

  // 千日手に依らない玉方の不詰を、打ち切りが無ければ TT に、あれば打ち切りに依る不詰の表に残す。表は TT の上限の
  // 1/4 件に達したら空にする。
  void StoreAndNodeNo(const TtKey& key, int cap, int depth, std::uint64_t cut0) {
    if (cutoffs_ == cut0) {
      StoreNo(key, cap);
      return;
    }
    if (cut_no_.size() >= tt_limit_ / 4) {
      cut_no_.Clear();
      ++cut_no_clears_;
    }
    cut_no_.Insert(key, cap, depth, root_id_);
  }

  void StoreNo(const TtKey& key, int cap) {
    if (CycleDependent()) {
      return;
    }
    CheckTtCap(cap);
    MakeRoomFor(key);
    auto& e = tt_[key];
    e.used = 1;
    if (cap > e.MaxNo()) {
      e.SetMaxNo(cap);
    }
  }

  // 1手詰の証明が依るのは、その手の後が千日手でないことだけである。Within はそれを千日手の判定で直接調べるので、
  // 記録を作らない。詰みの項目の 7〜9 割が 1手詰なので、記録のメモリが数分の 1 になる。
  // cap が記録と同じなら、記録が経路との照合で弾かれて読み直した証明である。今の経路で読み直すときに照合せずに
  // 使えるよう、置き換える。不明の詰み(!proven)は残さない。地平に依らない値だけを残すので、TT のキーに地平は要らない。
  void StoreYes(const Node& n, const TtKey& key, int cap, Move m, const Deps& deps, bool proven) {
    if (!proven || CycleDependent()) {
      return;
    }
    CheckTtCap(cap);
    MakeRoomFor(key);
    auto& e = tt_[key];
    e.used = 1;
    if (cap > e.MinYes()) {
      return;
    }
    if (!e.HasYes()) {
      ++yes_entries_;
    }
    if (cap != 1) {
      // 置き換えた記録の領域は残る。
      const DepsStore::Handle rec = yes_store_.Add(PathId(n), deps);
      if (const auto old = yes_index_.Assign(key, rec)) {
        yes_key_records_ -= yes_store_.HasKeys(*old);
      }
      yes_key_records_ += deps.HasKeys();
    }
    e.SetMinYes(cap);
    e.SetBestMove(m);
  }

  void ResetPath() {
    path_bloom_ = base_bloom_;
    path_keys_ = base_keys_;
    path_begin_ = 0;
  }

  // 記録の証明が依存した局面が今の経路にあるか。指紋の並びを持つ記録は、bloom が重なった指紋だけを経路と照合する。
  bool OverlapsPath(DepsStore::Handle rec) {
    if (!yes_store_.HasKeys(rec)) {
      const bool hit = yes_store_.Intersects(rec, path_bloom_);
      yes_bloom_rejects_ += hit;
      return hit;
    }
    int n_keys = 0;
    const Fingerprint* keys = yes_store_.Keys(rec, n_keys);
    const auto path_first = path_keys_.begin() + static_cast<std::ptrdiff_t>(path_begin_);
    bool bloom_hit = false;
    for (int i = 0; i < n_keys; ++i) {
      if (!path_bloom_.Test(BloomIndexOf(keys[i]))) {
        continue;
      }
      bloom_hit = true;
      if (std::find(path_first, path_keys_.end(), keys[i]) != path_keys_.end()) {
        ++yes_key_rejects_;
        return true;
      }
    }
    yes_key_passes_ += bloom_hit;
    return false;
  }

  void MakeRoomFor(const TtKey& key) {
    if (tt_replace_ && tt_.size() >= tt_limit_ && tt_.Find(key) == nullptr) {
      Collect();
    }
  }

  // TT を上限の kKeepRatio まで減らす。捨てるのは不詰の項目だけで、詰みの項目は残す。
  // 不詰は経路と打ち切りに依らない結果だけを保存しているので、捨てても読み直せば同じ不詰になる。詰みは、
  // 返却の入れ子の打ち切りなどで読み直すと証明できない文脈があるので捨てない。
  // 前回の Collect の後に引かれていない項目を先に、その中では cap の小さい(読み直しの安い)順に捨てる。
  void Collect() {
    const auto t0 = std::chrono::steady_clock::now();
    constexpr int kKeepScore = 511;
    const auto score = [](const TtEntry& e) {
      return e.HasYes() ? kKeepScore : static_cast<int>(e.used) * 256 + std::clamp(e.MaxNo(), 0, 255);
    };
    std::array<std::size_t, kKeepScore + 1> hist{};
    tt_.ForEach([&](TtEntry& e) { ++hist[score(e)]; });
    const std::size_t keep = static_cast<std::size_t>(static_cast<double>(tt_limit_) * kKeepRatio);
    std::size_t to_erase = tt_.size() > keep ? tt_.size() - keep : 0;
    int thr = 0;
    while (thr + 1 < kKeepScore && hist[thr] < to_erase) {
      to_erase -= hist[thr];
      ++thr;
    }
    // 境目の組は、キーの混ぜた値で選ぶ。表の前から順に捨てると、残る項目が表の後ろに偏り、探査の列が伸びる。
    const std::uint64_t thr_frac =
        hist[thr] == 0 ? 0 : static_cast<std::uint64_t>(std::min(to_erase, hist[thr]) * 65536.0 / hist[thr]) + 1;
    const std::uint64_t salt = (gc_count_ + 1) * 0xd6e8feb86659fd93ULL;
    evicted_ += tt_.EraseIf([&](TtEntry& e) {
      const int sc = score(e);
      if (sc < thr || (sc == thr && (MixBits(e.board_lo ^ e.key_code ^ salt) >> 48) < thr_frac)) {
        return true;
      }
      e.used = 0;
      return false;
    });
    ++gc_count_;
    if (tt_.size() > (keep + tt_limit_) / 2) {
      // 捨てられる項目が尽きた。読み直しの繰り返しで進まなくなるので、置き換えをやめて上限で止める。
      tt_replace_ = false;
    }
    gc_ms_ += std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
  }

  static std::uint64_t MixBits(std::uint64_t x) {
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
  }
  static constexpr double kKeepRatio = 0.75;

  std::uint64_t budget_;
  std::chrono::steady_clock::time_point deadline_;
  std::uint64_t reads_{0};
  Bloom base_bloom_;
  Bloom path_bloom_;
  // path_bloom_ の局面の指紋。返却局面の読みは経路を持たないので、path_begin_ より前を見ない。
  std::vector<Fingerprint> base_keys_;
  std::vector<Fingerprint> path_keys_;
  std::size_t path_begin_{0};
  std::uint64_t yes_key_rejects_{0};
  std::uint64_t yes_bloom_rejects_{0};
  std::uint64_t yes_key_passes_{0};
  bool exhausted_{false};
  bool tt_full_{false};
  std::uint64_t cutoffs_{0};
  std::array<std::uint64_t, kUnkNum> unknowns_{};
  std::size_t tt_limit_{~std::size_t{0}};
  bool tt_replace_{false};
  TtTable tt_;
  std::uint64_t gc_count_{0};
  std::uint64_t evicted_{0};
  std::int64_t gc_ms_{0};
  int root_cap_{-1};
  // 詰みの記録(証明が依存した局面)。タグは証明を求めた経路(PathId)で、同じ経路で読み直すなら証明はその経路の
  // 千日手を避けているので、依存した局面を今の経路と照合せずに使える。
  DepsStore yes_store_;
  YesIndex yes_index_;
  std::size_t yes_key_records_{0};
  std::size_t yes_entries_{0};
  // PathId の根の部分。Shortest と返却局面の読みで設定する。Within を直接呼ぶ使い方は 1 つの Node の系列だけを
  // 読むので、0 のままでよい。
  Key root_id_{0};
  CutNoTable cut_no_;
  std::uint64_t cut_no_hits_{0};
  std::uint64_t cut_no_clears_{0};
  ReturnedNodePool ret_pool_;
};

// T_memo の出力。証明できた値、上限外の証明は -1、不明(証明できた上下の限界が離れる)は -3。
int ShortestValue(const ExactSolver::ShortestBounds& b, int max_cap) {
  if (b.upper >= 0) {
    return b.lower == b.upper ? b.upper : -3;
  }
  return b.lower > max_cap ? -1 : -3;
}

int SelfTest() {
  struct Ex {
    const char* label;
    const char* sfen;
    int T_rule;
  };
  const std::array<Ex, 5> exs{{
      {"A", "7l1/7l1/7n1/6R1k/7Pp/nn5p1/ssg5N/bss6/rbg6 w 2GP2l14p 1", 4},
      {"B", "7nl/9/5+P1n1/6R1k/7Pp/5RPL1/nns2L1p1/sss6/bb7 w L4g13p 1", 6},
      {"C", "9/7gl/7n1/6R1k/7Pp/7p1/nn1g4N/ssss5/rbbg5 w G3l15p 1", 2},
      {"D", "7nl/9/5+P1n1/6R1k/7Pp/5RPp1/gn1g1L2N/bsss5/gbsg5 w Ll13p 1", 8},
      // 応手がすべて無駄合(M の候補が無く M = 0)。
      {"BS-Q", "7bk/9/7PP/7+P1/9/9/9/1B7/9 w 2r4g4s4n4l15p 4", 0},
  }};
  // 地平は例の手数より十分深くし、値がすべて証明できることも確かめる。
  g_capture_mate_horizon = 10;
  ExactSolver solver{5000000, 10000};
  for (const auto& ex : exs) {
    auto pos = std::make_unique<Position>();
    auto st = std::make_unique<StateInfo>();
    std::atomic_uint64_t nodes{0};
    pos->set(ex.sfen, st.get(), Threads[0]);
    pos->set_nodes(&nodes);
    auto n = std::make_unique<Node>(*pos, NodeType::kAndNode);
    const int trule = ShortestValue(solver.ShortestProven(*n, 10, true), 10);
    if (trule != ex.T_rule) {
      std::cerr << "FAIL " << ex.label << " T_rule=" << trule << " expected=" << ex.T_rule << "\n";
      return 1;
    }
    std::cout << "PASS " << ex.label << " T_rule=" << trule << " reads=" << solver.Reads() << "\n";
    // WithinRoot の結論が Shortest と食い違わない: T 以上で yes、T-2 以下で no(T < 0 は Shortest の cap 外)。
    if (trule >= 0) {
      for (int cap = 0; cap <= 10; cap += 2) {
        ExactSolver w{5000000, 10000};
        const auto r = w.WithinRoot(*n, cap);
        const bool yes = r.ok;
        if (w.Exhausted() || !r.sure || yes != (cap >= trule)) {
          std::cerr << "FAIL " << ex.label << " within cap=" << cap << " yes=" << yes << " T_rule=" << trule << "\n";
          return 1;
        }
      }
    }
  }
  // 置き換えで値が変わらないことの確認。TT の上限を、詰みの項目に不詰の項目の半分を足した件数にして解き直す。
  for (const auto& ex : exs) {
    auto pos = std::make_unique<Position>();
    auto st = std::make_unique<StateInfo>();
    std::atomic_uint64_t nodes{0};
    pos->set(ex.sfen, st.get(), Threads[0]);
    pos->set_nodes(&nodes);
    auto n = std::make_unique<Node>(*pos, NodeType::kAndNode);
    ExactSolver full{5000000, 10000};
    full.ShortestProven(*n, 10, true);
    const std::size_t n_yes = full.YesEntries();
    ExactSolver small{5000000, 10000};
    small.SetTtLimit(n_yes + std::max<std::size_t>(1, (full.TtSize() - n_yes) / 2));
    small.SetTtReplace(true);
    const int trule = ShortestValue(small.ShortestProven(*n, 10, true), 10);
    if (trule != ex.T_rule) {
      std::cerr << "FAIL " << ex.label << " (replace) T_rule=" << trule << " expected=" << ex.T_rule << "\n";
      return 1;
    }
    std::cout << "PASS " << ex.label << " (replace) T_rule=" << trule << " reads=" << small.Reads() << " ";
    small.ReportReplace(std::cout);
    std::cout << "\n";
  }
  return 0;
}

struct LineConstructor {
  std::uint64_t budget = 0;
  int timeout_ms = 0;
  std::size_t tt_limit = 0;
  bool tt_replace = false;
  int visits_left = 20000;
  std::string note;
  std::vector<std::string> line;
  std::vector<Key> path_keys;

  // n から残り rem 手の手順を深さ優先で復元する。途中で行き止まりなら手を戻して別の候補を試す。
  // 根の最短手数を支えた手が、1手ずつの局所判定では選べないことがあるため。
  bool Construct(Node& n, int rem) {
    if (rem == 0) {
      return true;
    }
    if (--visits_left < 0) {
      if (note.empty()) {
        note = "backtrack limit";
      }
      return false;
    }
    // そのつど新しい探索器を使う。TT の否定が経路依存で、探索後の TT を再利用すると手を引き直せないことがある。
    auto sv = std::make_unique<ExactSolver>(budget, timeout_ms);
    sv->SetTtLimit(tt_limit);
    sv->SetTtReplace(tt_replace);
    for (const Key k : path_keys) {
      sv->AddBaseBloom(k);
    }
    // m を指して残りを復元する。1 成功、0 次の候補へ、-1 打ち切り。
    auto descend = [&](Move m) -> int {
      const auto sc = n.DoMoveScoped(m);
      line.push_back(USI::move(m));
      path_keys.push_back(n.BoardKey());
      std::string saved = note;
      note.clear();
      if (Construct(n, rem - 1)) {
        return 1;
      }
      const bool fatal = !note.empty() && note.rfind("budget", 0) == 0;
      if (note.empty()) {
        note = saved;
      }
      line.pop_back();
      path_keys.pop_back();
      return fatal || note == "backtrack limit" ? -1 : 0;
    };
    const bool atk = n.GetNodeType() == NodeType::kOrNode;
    std::vector<Move> cands;
    if (atk) {
      // 攻方: 子が rem-1 手以内で詰む手。残りの手の判定は高いので、見つけたらすぐ先へ進む。
      bool found = false;
      for (const Move m : LegalMovesOrdered(n)) {
        if (n.RepetitionStartOrInferiorAfter(m)) {
          continue;
        }
        bool ok = false;
        {
          const auto sc = n.DoMoveScoped(m);
          sv->ResetBudget(budget, timeout_ms);
          ok = sv->Within(n, rem - 1, true).ok;
          if (sv->Exhausted()) {
            note = "budget exhausted while choosing attacker move";
            return false;
          }
        }
        if (!ok) {
          continue;
        }
        found = true;
        const int r = descend(m);
        if (r != 0) {
          return r == 1;
        }
      }
      if (!found && note.empty()) {
        note = "attacker move not found";
      }
      return false;
    } else {
      // 玉方: 子の最短が rem-1 になる応手。打合の駒は無駄合でないものだけ。
      const auto moves = LegalMovesOrdered(n);
      bool classified = false;
      std::vector<ExactSolver::RespInfo> infos;
      std::vector<Move> ret_futile;
      for (int pass = 0; pass < 2; ++pass) {
        for (const Move e : moves) {
          const bool drop_block = is_drop(e) && IsInterposition(n, e);
          if ((pass == 0) == drop_block) {
            continue;
          }
          bool reaches = rem == 1;
          if (!reaches) {
            const auto sc = n.DoMoveScoped(e);
            sv->ResetBudget(budget, timeout_ms);
            const auto shorter = sv->Within(n, rem - 3, true);
            reaches = !sv->Exhausted() && !shorter.ok;
            if (reaches) {
              sv->ResetBudget(budget, timeout_ms);
              const auto within = sv->Within(n, rem - 1, true);
              reaches = !sv->Exhausted() && within.ok;
            }
          }
          if (sv->Exhausted()) {
            note = "budget exhausted while choosing defender move";
            return false;
          }
          if (!reaches) {
            continue;
          }
          if (drop_block && g_rule == Rule::kRetSq) {
            if (!classified) {
              classified = true;
              sv->ResetBudget(budget, timeout_ms);
              if (!sv->ReturnFutileMoves(n, rem, ret_futile)) {
                note = "budget exhausted while checking interposition";
                return false;
              }
            }
            if (std::find(ret_futile.begin(), ret_futile.end(), e) != ret_futile.end()) {
              continue;
            }
          } else if (drop_block && g_rule != Rule::kMemo) {
            if (!classified) {
              classified = true;
              int dep = kNoAncDep;
              Deps bl;
              sv->ResetBudget(budget, timeout_ms);
              const bool ok = sv->ClassifyAnd(n, rem, 0, infos, dep, bl);
              if (sv->Exhausted()) {
                note = "budget exhausted while checking interposition";
                return false;
              }
              if (!ok) {
                infos.clear();
              }
            }
            const auto it = std::find_if(infos.begin(), infos.end(), [&](const auto& r) { return r.move == e; });
            if (it == infos.end() || it->futile) {
              continue;
            }
          } else if (drop_block) {
            int dep = kNoAncDep;
            sv->ResetBudget(budget, timeout_ms);
            const bool inv = sv->IsDropInvalidGeneral(n, e, rem + 1, dep);
            if (sv->Exhausted()) {
              note = "budget exhausted while checking interposition";
              return false;
            }
            if (inv) {
              continue;
            }
          }
          cands.push_back(e);
        }
      }
      if (cands.empty() && note.empty()) {
        note = "defender move not found";
      }
    }
    for (const Move m : cands) {
      const int r = descend(m);
      if (r != 0) {
        return r == 1;
      }
    }
    return false;
  }
};

// メモ定義の手順を復元する。復元できた分だけ返す(途中で止まったら note に理由を書く)。n は変わらない。
std::vector<std::string> ReconstructLine(Node& n,
                                         int t_memo,
                                         std::uint64_t budget,
                                         int timeout_ms,
                                         std::size_t tt_limit,
                                         std::string& note,
                                         bool tt_replace = false) {
  LineConstructor b;
  b.budget = budget;
  b.timeout_ms = timeout_ms;
  b.tt_limit = tt_limit;
  b.tt_replace = tt_replace;
  b.path_keys.push_back(n.BoardKey());
  const bool ok = b.Construct(n, t_memo);
  note = b.note;
  if (ok) {
    note.clear();
  } else if (b.line.empty() && note.empty()) {
    note = "line not found";
  }
  return b.line;
}

template <class T>
bool ParseNumber(const char* text, T& value) {
  const char* const end = text + std::strlen(text);
  const auto result = std::from_chars(text, end, value);
  return result.ec == std::errc{} && result.ptr == end;
}

// Position::set() は入力を検査せず、壊れた SFEN では盤の外へ書くことがあるので、先に確かめる。
// 回帰局面に駒が1組を超えるものがあるので、駒数は持駒の桁あふれを防ぐ先後ごとの上限だけを調べる。
bool IsValidSfen(const std::string& sfen) {
  std::istringstream iss{sfen};
  std::vector<std::string> parts;
  for (std::string token; iss >> token;) {
    parts.push_back(token);
  }
  if (parts.size() < 3 || parts.size() > 4 || (parts[1] != "b" && parts[1] != "w")) {
    return false;
  }
  int ply = 0;
  if (parts.size() == 4 && (!ParseNumber(parts[3].c_str(), ply) || ply < 0)) {
    return false;
  }

  const std::string kPieces = "PLNSGBRK";
  constexpr std::array<int, 7> kMaxInHand{18, 4, 4, 4, 4, 2, 2};
  std::array<int, 16> in_hand{};
  std::array<int, 2> kings{};
  auto piece_index = [&](char c) {
    return kPieces.find(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
  };

  int rows = 1;
  int columns = 0;
  bool promoted = false;
  for (const char c : parts[0]) {
    if (c == '/') {
      if (columns != 9 || promoted) {
        return false;
      }
      ++rows;
      columns = 0;
      continue;
    }
    if (c == '+') {
      if (promoted) {
        return false;
      }
      promoted = true;
      continue;
    }
    if (c >= '1' && c <= '9') {
      if (promoted) {
        return false;
      }
      columns += c - '0';
    } else {
      const auto i = piece_index(c);
      // 金と玉は成れない。
      if (i == std::string::npos || (promoted && (i == 4 || i == 7))) {
        return false;
      }
      if (i == 7 && ++kings[std::islower(static_cast<unsigned char>(c)) ? 1 : 0] > 1) {
        return false;
      }
      promoted = false;
      ++columns;
    }
    if (columns > 9) {
      return false;
    }
  }
  if (rows != 9 || columns != 9 || promoted) {
    return false;
  }

  if (parts[2] == "-") {
    return true;
  }
  int amount = 0;
  for (const char c : parts[2]) {
    if (c >= '0' && c <= '9') {
      amount = amount * 10 + (c - '0');
      if (amount == 0 || amount > 18) {
        return false;
      }
      continue;
    }
    const auto i = piece_index(c);
    if (i == std::string::npos || i == 7) {
      return false;
    }
    int& count = in_hand[i + (std::islower(static_cast<unsigned char>(c)) ? 8 : 0)];
    count += amount == 0 ? 1 : amount;
    if (count > kMaxInHand[i]) {
      return false;
    }
    amount = 0;
  }
  return amount == 0;
}

// 詰ます相手の玉が無い局面と、手番側が玉を取れる局面は、答えに意味が無い。
bool IsSearchablePosition(const Position& pos) {
  const Color us = pos.side_to_move();
  const Square their_king = pos.king_square(~us);
  if (their_king == SQ_NB) {
    return pos.in_check();
  }
  return !pos.effected_to(us, their_king);
}

}  // namespace

int main(int argc, char* argv[]) {
  CommandLine::init(argc, argv);
  USI::init(Options);
  Bitboards::init();
  Position::init();
  komori::PathKeyInit();
  Threads.set(1);

  std::string sfen;
  std::string moves_str;
  std::string mode = "analyze-and";
  std::vector<std::string> targets;
  int max_cap = 12;
  int capture_mate_cap = -1;
  std::uint64_t budget = 2000000;
  int timeout_ms = 2500;
  std::optional<int> within_cap;
  bool self_test = false;
  bool profile = false;
  std::size_t tt_limit = ~std::size_t{0};
  bool tt_replace = false;

  auto reject = [](const std::string& message) {
    std::cerr << message << "\n";
    Threads.set(0);
    return 2;
  };

  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    bool ok = true;
    if (a == "--self-test") {
      self_test = true;
    } else if (a == "--profile") {
      profile = true;
    } else if (a == "--sfen" && i + 1 < argc) {
      sfen = argv[++i];
    } else if (a == "--moves" && i + 1 < argc) {
      moves_str = argv[++i];
    } else if (a == "--target" && i + 1 < argc) {
      targets.push_back(argv[++i]);
    } else if (a == "--mode" && i + 1 < argc) {
      mode = argv[++i];
    } else if (a == "--cap" && i + 1 < argc) {
      int cap = 0;
      ok = ParseNumber(argv[++i], cap);
      within_cap = cap;
    } else if (a == "--max-cap" && i + 1 < argc) {
      ok = ParseNumber(argv[++i], max_cap);
    } else if (a == "--capture-mate-cap" && i + 1 < argc) {
      ok = ParseNumber(argv[++i], capture_mate_cap);
    } else if (a == "--budget" && i + 1 < argc) {
      ok = ParseNumber(argv[++i], budget);
    } else if (a == "--tt-limit" && i + 1 < argc) {
      ok = ParseNumber(argv[++i], tt_limit);
    } else if (a == "--tt-replace") {
      tt_replace = true;
    } else if (a == "--inv-limit" && i + 1 < argc) {
      ok = ParseNumber(argv[++i], g_inv_limit);
    } else if (a == "--rule" && i + 1 < argc) {
      const std::string r = argv[++i];
      if (r == "memo") {
        g_rule = Rule::kMemo;
      } else if (r == "dist") {
        g_rule = Rule::kDist;
      } else if (r == "geom") {
        g_rule = Rule::kGeom;
      } else if (r == "kept") {
        g_rule = Rule::kKept;
      } else if (r == "ret") {
        g_rule = Rule::kRet;
      } else if (r == "sq") {
        g_rule = Rule::kSq;
      } else if (r == "air") {
        g_rule = Rule::kAir;
      } else if (r == "airsq") {
        g_rule = Rule::kAirSq;
      } else if (r == "airsqv") {
        g_rule = Rule::kAirSqValid;
      } else if (r == "airsqup") {
        g_rule = Rule::kAirSqUp;
      } else if (r == "retsq") {
        g_rule = Rule::kRetSq;
      } else {
        return reject("unknown --rule " + r);
      }
    } else if (a == "--nomate-budget" && i + 1 < argc) {
      ok = ParseNumber(argv[++i], g_nomate_budget);
    } else if (a == "--skip-drops") {
      g_skip_drops = true;
    } else if (a == "--timeout-ms" && i + 1 < argc) {
      ok = ParseNumber(argv[++i], timeout_ms);
    } else {
      return reject("unknown argument or missing value: " + a);
    }
    if (!ok) {
      return reject("invalid number for " + a + ": " + argv[i]);
    }
  }

  constexpr std::array<const char*, 7> kModes{"analyze-and", "check-def",     "classify",    "node-info",
                                              "shortest",    "shortest-line", "shortest-raw"};
  if (mode != "within" && std::find(kModes.begin(), kModes.end(), mode) == kModes.end()) {
    return reject("unknown --mode " + mode);
  }
  if (mode == "within" && !within_cap) {
    return reject("--mode within needs --cap");
  }

  Profiler profiler;
  if (profile) {
    g_prof = &profiler;
  }
  const auto report_profile = Defer([&] {
    if (g_prof) {
      g_prof->Report();
    }
  });
  if (self_test) {
    const int rc = SelfTest();
    Threads.set(0);
    return rc;
  }

  Position pos;
  StateInfo root_st;
  std::atomic_uint64_t nodes{0};
  if (!IsValidSfen(sfen)) {
    std::cerr << "invalid --sfen: " << sfen << "\n";
    Threads.set(0);
    return 2;
  }
  pos.set(sfen, &root_st, Threads[0]);
  pos.set_nodes(&nodes);
  if (!IsSearchablePosition(pos)) {
    std::cerr << "invalid position: " << sfen << "\n";
    Threads.set(0);
    return 2;
  }

  const NodeType root_type = pos.in_check() ? NodeType::kAndNode : NodeType::kOrNode;
  auto root_node_ptr = std::make_unique<Node>(pos, root_type);
  Node& n = *root_node_ptr;

  ExactSolver solver{budget, timeout_ms};
  solver.AddBaseBloom(n.BoardKey());
  std::vector<Key> path_keys{n.BoardKey()};
  std::istringstream iss{moves_str};
  std::string mv_tok;
  while (iss >> mv_tok) {
    const Move m = USI::to_move(n.Pos(), mv_tok);
    if (m == MOVE_NONE || !MoveList<LEGAL_ALL>(n.Pos()).contains(m)) {
      std::cerr << "Illegal move: " << mv_tok << "\n";
      Threads.set(0);
      return 2;
    }
    n.DoMove(m);
    solver.AddBaseBloom(n.BoardKey());
    path_keys.push_back(n.BoardKey());
  }
  g_capture_mate_horizon = static_cast<int>(n.GetDepth()) + (capture_mate_cap >= 0 ? capture_mate_cap : max_cap);

  if (mode == "node-info") {
    // 局面の SFEN と合法手(玉方は全合法手、攻方は合法王手)を出す。打ちと合駒(IsInterposition)の印付き。
    const bool attack = n.GetNodeType() == NodeType::kOrNode;
    std::cout << "{\"sfen\":";
    WriteJsonStr(std::cout, n.Pos().sfen());
    std::cout << ",\"node_type\":\"" << (attack ? "or" : "and") << "\",\"moves\":[";
    bool first = true;
    auto emit = [&](Move m) {
      if (!first) {
        std::cout << ",";
      }
      first = false;
      std::cout << "{\"move\":";
      WriteJsonStr(std::cout, USI::move(m));
      std::cout << ",\"drop\":" << (is_drop(m) ? "true" : "false")
                << ",\"block\":" << (!attack && IsInterposition(n, m) ? "true" : "false") << "}";
    };
    if (attack) {
      for (const auto& ext : MoveList<CHECKS_ALL>(n.Pos())) {
        if (n.Pos().legal(ext.move)) {
          emit(ext.move);
        }
      }
    } else {
      for (const auto& ext : MoveList<LEGAL_ALL>(n.Pos())) {
        emit(ext.move);
      }
    }
    std::cout << "]}\n";
    Threads.set(0);
    return 0;
  }

  if (mode == "shortest-raw") {
    // memo 規則を使わない最短値。--skip-drops なら規則に依らない下界、なしなら全合法応手の上界。
    Move best_raw = MOVE_NONE;
    const int t_raw = solver.Shortest(n, max_cap, false, &best_raw);
    std::cout << "{\"sfen\":";
    WriteJsonStr(std::cout, n.Pos().sfen());
    std::cout << ",\"skip_drops\":" << (g_skip_drops ? "true" : "false") << ",\"T_raw\":" << t_raw
              << ",\"exhausted\":" << (solver.Exhausted() ? "true" : "false") << ",\"best_move\":";
    WriteJsonStr(std::cout, best_raw == MOVE_NONE ? "" : USI::move(best_raw));
    std::cout << ",\"reads\":" << solver.Reads() << "}\n";
    Threads.set(0);
    return 0;
  }

  if (tt_limit != ~std::size_t{0} && (mode == "shortest" || mode == "shortest-line" || mode == "within")) {
    solver.SetTtLimit(tt_limit);
    solver.SetTtReplace(tt_replace);
    // 件数の判定は読み 4096 回ごとなので、上限を少し超えて入る。
    solver.SetTtCapacity(tt_limit + tt_limit / 64 + 65536);
  }

  if (mode == "shortest-line") {
    // 最短手数 T と、メモ定義の手順(攻方は最短、玉方は有効な応手のうち最長)を 1 本求める。
    const auto bounds = solver.ShortestProven(n, max_cap, true);
    const Move best_memo = bounds.best;
    const int t_memo = ShortestValue(bounds, max_cap);
    const bool ex_memo = solver.Exhausted();
    const bool tt_full = solver.TtFull();
    const auto reads_memo = solver.Reads();
    std::vector<std::string> line;
    std::string note;
    if (t_memo > 0) {
      line = ReconstructLine(n, t_memo, budget, timeout_ms, tt_limit, note, tt_replace);
    }
    std::cout << "{\"sfen\":";
    WriteJsonStr(std::cout, sfen);
    std::cout << ",\"T_memo\":" << t_memo << ",\"T_lower\":" << bounds.lower << ",\"T_upper\":" << bounds.upper
              << ",\"exhausted_memo\":" << (ex_memo ? "true" : "false")
              << ",\"tt_full\":" << (tt_full ? "true" : "false") << ",\"best_move\":";
    // 手順の再構成は別の同値最短手を選ぶことがあるので、best_move は出力する line の先頭に合わせる。
    WriteJsonStr(std::cout, !line.empty() ? line.front() : best_memo == MOVE_NONE ? "" : USI::move(best_memo));
    std::cout << ",\"reads\":" << reads_memo << ",\"tt_size\":" << solver.TtSize() << ",";
    solver.ReportReplace(std::cout);
    std::cout << ",";
    solver.ReportUnknowns(std::cout);
    std::cout << ",\"line\":[";
    for (std::size_t i = 0; i < line.size(); ++i) {
      if (i) {
        std::cout << ",";
      }
      WriteJsonStr(std::cout, line[i]);
    }
    std::cout << "],\"line_note\":";
    WriteJsonStr(std::cout, note);
    std::cout << "}\n";
    Threads.set(0);
    return 0;
  }

  if (mode == "check-def") {
    // 返却則の検査。玉方の局面で、応手ごとの L と升の r を別々に最短手数として求め、定義どおりに計算した値
    // (ReturnRuleValue)を Within の値と比べる。same、DIFF、unknown(どれかの値が証明できない)、cutoff、skip。
    if (g_rule != Rule::kRetSq || n.GetNodeType() != NodeType::kAndNode) {
      std::cerr << "check-def needs --rule retsq and a defender node\n";
      Threads.set(0);
      return 2;
    }
    const int v = ShortestValue(solver.ShortestProven(n, max_cap, true), max_cap);
    std::string res = "skip";
    int dv = -9;
    std::vector<RetResp> rs;
    auto value_of = [&](Node& c, int cap, int big) {
      const int t = ShortestValue(solver.ShortestProven(c, cap, true), cap);
      return t == -3 ? -3 : t < 0 ? big : t;
    };
    bool unknown = false;
    if (v >= 0) {
      std::array<int, SQ_NB> r_sq;
      r_sq.fill(-1);
      for (const Move e : LegalMovesOrdered(n)) {
        RetResp x{e, is_drop(e) && IsInterposition(n, e), false, false, v + 4, v + 2};
        if (x.drop) {
          x.air = solver.IsAirDrop(n, e, x.adjacent);
        }
        {
          const auto sc = n.DoMoveScoped(e);
          const int t = value_of(n, v + 1, v + 3);
          unknown = unknown || t == -3;
          x.L = t + 1;
        }
        if (x.drop) {
          int& r = r_sq[to_sq(e)];
          if (r < 0) {
            r = v + 2;
            const auto ds = n.DoMoveScoped(e);
            for (const auto& cext : MoveList<CHECKS_ALL>(n.Pos())) {
              const Move c = cext.move;
              if (is_drop(c) || to_sq(c) != to_sq(e) || !n.Pos().legal(c) || n.RepetitionStartOrInferiorAfter(c)) {
                continue;
              }
              const auto cs = n.DoMoveScoped(c);
              ReturnedNode ret{n, move_dropped_piece(e)};
              const int t = value_of(ret.Get(), v, v + 2);
              unknown = unknown || t == -3;
              r = std::min(r, t < 0 ? r : t);
            }
          }
          x.r = r;
        }
        rs.push_back(x);
      }
      const int b = std::min(ReturnRuleBase(rs), v + 2);
      for (auto& x : rs) {
        const int limit = CaptureQuestionLimit(x, b, v);
        if (!x.air || x.L > limit + 2) {
          continue;
        }
        const auto ds = n.DoMoveScoped(x.move);
        for (const auto& cext : MoveList<CHECKS_ALL>(n.Pos())) {
          const Move c = cext.move;
          if (is_drop(c) || to_sq(c) != to_sq(x.move) || !n.Pos().legal(c) || n.RepetitionStartOrInferiorAfter(c)) {
            continue;
          }
          const auto cs = n.DoMoveScoped(c);
          const int t = value_of(n, limit, limit + 2);
          unknown = unknown || t == -3;
          if (t >= 0 && t <= limit) {
            x.cap_mate = true;
            break;
          }
        }
      }
      dv = ReturnRuleValue(rs);
      res = solver.Exhausted() ? "cutoff" : unknown ? "unknown" : dv == v ? "same" : "DIFF";
    } else if (v == -3) {
      res = solver.Exhausted() ? "cutoff" : "unknown";
    }
    std::cout << "{\"res\":\"" << res << "\",\"v\":" << v << ",\"dv\":" << dv << ",\"resp\":[";
    for (std::size_t i = 0; i < rs.size(); ++i) {
      const auto& x = rs[i];
      std::cout << (i ? "," : "") << "{\"move\":\"" << USI::move(x.move) << "\",\"L\":" << x.L;
      if (x.drop) {
        std::cout << ",\"r\":" << x.r << ",\"inv\":" << (x.inv ? "true" : "false")
                  << ",\"air\":" << (x.air ? "true" : "false") << ",\"cap_mate\":" << (x.cap_mate ? "true" : "false");
      }
      std::cout << ",\"futile\":" << (x.futile ? "true" : "false") << "}";
    }
    std::cout << "],\"reads\":" << solver.Reads() << "}\n";
    Threads.set(0);
    return 0;
  }

  if (mode == "within") {
    // WithinRoot(n, cap) を呼ぶ。yes(cap 手以内の詰みがある)、no(無い)、unknown(地平や返却の入れ子の
    // 打ち切りに依り証明できない)、cutoff(予算・時間・TT 件数の打ち切り)。yes と no は地平に依らない。
    // 根の手番と偶奇が合わない cap は 1 手小さくする(Shortest が踏む cap と同じ偶奇にそろえる)。
    const bool attack = n.GetNodeType() == NodeType::kOrNode;
    int cap = *within_cap;
    if (cap >= 0 && (cap % 2 == 1) != attack) {
      --cap;
    }
    std::string verdict = "no";
    if (cap >= (attack ? 1 : 0)) {
      const auto res = solver.WithinRoot(n, cap);
      verdict = solver.Exhausted() ? "cutoff" : !res.sure ? "unknown" : res.ok ? "yes" : "no";
    }
    if (g_prof) {
      std::cerr << "{";
      solver.ReportYesChecks(std::cerr);
      std::cerr << ",";
      solver.ReportMemory(std::cerr);
      std::cerr << "}\n";
    }
    std::cout << "{\"sfen\":";
    WriteJsonStr(std::cout, n.Pos().sfen());
    std::cout << ",\"cap\":" << *within_cap << ",\"eff_cap\":" << cap << ",\"verdict\":\"" << verdict << "\""
              << ",\"tt_full\":" << (solver.TtFull() ? "true" : "false") << ",\"reads\":" << solver.Reads()
              << ",\"tt_size\":" << solver.TtSize() << ",";
    solver.ReportUnknowns(std::cout);
    std::cout << "}\n";
    Threads.set(0);
    return 0;
  }

  if (mode == "shortest") {
    const auto bounds = solver.ShortestProven(n, max_cap, true);
    const Move best_memo = bounds.best;
    const int t_memo = ShortestValue(bounds, max_cap);
    const bool ex_memo = solver.Exhausted();
    const bool tt_full = solver.TtFull();
    const auto reads_memo = solver.Reads();
    if (g_prof) {
      std::cerr << "{\"inv_hits\":" << solver.InvHits() << ",\"inv_size\":" << solver.InvSize()
                << ",\"ret_tt_hits\":" << solver.RetTtHits() << ",";
      solver.ReportCutNo(std::cerr);
      std::cerr << ",";
      solver.ReportYesChecks(std::cerr);
      std::cerr << ",";
      solver.ReportMemory(std::cerr);
      std::cerr << "}\n";
    }
    std::cout << "{\"sfen\":";
    WriteJsonStr(std::cout, n.Pos().sfen());
    std::cout << ",\"node_type\":\"" << (n.GetNodeType() == NodeType::kOrNode ? "or" : "and") << "\""
              << ",\"T_memo\":" << t_memo << ",\"T_lower\":" << bounds.lower << ",\"T_upper\":" << bounds.upper
              << ",\"exhausted_memo\":" << (ex_memo ? "true" : "false")
              << ",\"tt_full\":" << (tt_full ? "true" : "false") << ",\"best_move\":";
    WriteJsonStr(std::cout, best_memo == MOVE_NONE ? "" : USI::move(best_memo));
    std::cout << ",\"reads\":" << reads_memo << ",\"root_cap\":" << solver.RootCap()
              << ",\"tt_size\":" << solver.TtSize() << ",";
    solver.ReportReplace(std::cout);
    std::cout << ",";
    solver.ReportUnknowns(std::cout);
    std::cout << "}\n";
    Threads.set(0);
    return 0;
  }

  if (n.GetNodeType() != NodeType::kAndNode) {
    std::cerr << "Target position is not an AND node\n";
    Threads.set(0);
    return 2;
  }

  if (mode == "classify") {
    // --rule の値で、玉方の各応手の L、合の捕獲ごとの T(P) と T(P返却)、規則の無効合・無駄合の判定を出す。
    // TT の結果は経路に依るので、値ごとに新しい探索器を使う。
    auto fresh = [&]() {
      auto s = std::make_unique<ExactSolver>(budget, timeout_ms);
      for (const Key k : path_keys) {
        s->AddBaseBloom(k);
      }
      return s;
    };
    const int t_and = fresh()->Shortest(n, max_cap, true);
    std::vector<ExactSolver::RespInfo> infos;
    int dep = kNoAncDep;
    Deps bl;
    const bool classified = fresh()->ClassifyAnd(n, max_cap - 2, 0, infos, dep, bl);
    std::cout << "{\"sfen\":";
    WriteJsonStr(std::cout, n.Pos().sfen());
    std::cout << ",\"T\":" << t_and << ",\"classified\":" << (classified ? "true" : "false") << ",\"replies\":[";
    bool first = true;
    for (const Move e : LegalMovesOrdered(n)) {
      std::cout << (first ? "" : ",") << "{\"move\":";
      first = false;
      WriteJsonStr(std::cout, USI::move(e));
      const bool blk = is_drop(e) && IsInterposition(n, e);
      int L = -1;
      {
        const auto e_scope = n.DoMoveScoped(e);
        const int ct = fresh()->Shortest(n, max_cap - 1, true);
        L = ct >= 0 ? ct + 1 : ct;
      }
      std::cout << ",\"block\":" << (blk ? "true" : "false") << ",\"L\":" << L;
      const auto it = std::find_if(infos.begin(), infos.end(), [&](const auto& r) { return r.move == e; });
      if (it != infos.end()) {
        std::cout << ",\"rule_L\":" << it->L << ",\"air\":" << (it->air ? "true" : "false")
                  << ",\"cand\":" << (it->cand ? "true" : "false") << ",\"futile\":" << (it->futile ? "true" : "false");
      }
      if (blk) {
        std::cout << ",\"captures\":[";
        const PieceType pt = move_dropped_piece(e);
        const auto e_scope = n.DoMoveScoped(e);
        bool cfirst = true;
        for (const auto& cext : MoveList<CHECKS_ALL>(n.Pos())) {
          const Move x = cext.move;
          if (is_drop(x) || to_sq(x) != to_sq(e) || !n.Pos().legal(x) || n.RepetitionStartOrInferiorAfter(x)) {
            continue;
          }
          const auto x_scope = n.DoMoveScoped(x);
          const int tp = fresh()->Shortest(n, max_cap, true);
          ReturnedNode ret{n, pt};
          Node& ret_node = ret.Get();
          const int tret = fresh()->Shortest(ret_node, max_cap, true);
          std::cout << (cfirst ? "" : ",") << "{\"x\":";
          cfirst = false;
          WriteJsonStr(std::cout, USI::move(x));
          std::cout << ",\"T_P\":" << tp << ",\"T_P_return\":" << tret << "}";
        }
        std::cout << "]";
      }
      std::cout << "}";
    }
    std::cout << "]}\n";
    Threads.set(0);
    return 0;
  }

  const auto checker_sq = TryGetCheckerSquare(n);
  const Square ksq = n.AndKingSquare();

  struct CapInfo {
    std::string x;
    int tp;
    int tret;
  };
  struct ReplyInfo {
    Move raw_move{MOVE_NONE};
    std::string move;
    std::string kind;
    int dist{-1};
    bool def_eff{false};
    bool cross{false};
    int L_memo{-1};
    bool L_le_M{false};
    bool is_drop_block{false};
    bool is_target{false};
    std::vector<CapInfo> caps;
    bool invalid_memo{false};
    bool evaluated_invalid{false};
  };

  std::vector<ReplyInfo> replies;
  for (const auto& ext : MoveList<LEGAL_ALL>(n.Pos())) {
    const Move e = ext.move;
    ReplyInfo info;
    info.raw_move = e;
    info.move = USI::move(e);
    info.is_target = std::find(targets.begin(), targets.end(), info.move) != targets.end();
    const bool blk = IsInterposition(n, e);
    if (is_drop(e)) {
      if (blk) {
        info.is_drop_block = true;
        const auto d = komori::search::detail::InterpositionDistanceFromKing(n, e);
        info.dist = d.value_or(-1);
        info.kind = (info.dist == 1) ? "drop_adjacent" : "drop_far";
        info.def_eff = komori::search::detail::HasUnpinnedDefenderEffectTo(n, to_sq(e));
        info.cross = komori::search::detail::MayNeedCrossPointCheck(n, to_sq(e));
      } else {
        info.kind = "drop_other";
      }
    } else if (from_sq(e) == ksq) {
      info.kind = "king_move";
    } else if (checker_sq && to_sq(e) == *checker_sq) {
      info.kind = "capture_checker";
    } else if (blk) {
      info.kind = "move_interpose";
      const auto d = komori::search::detail::InterpositionDistanceFromKing(n, e);
      info.dist = d.value_or(-1);
      info.def_eff = komori::search::detail::HasUnpinnedDefenderEffectTo(n, to_sq(e), from_sq(e));
    } else {
      info.kind = "piece_move";
    }
    replies.push_back(std::move(info));
  }

  int M_memo = 0;
  bool M_exact = true;
  std::string M_witness;

  auto eval_drop_captures = [&](ReplyInfo& info) {
    const Move e = info.raw_move;
    const Square sq = to_sq(e);
    const PieceType pt = move_dropped_piece(e);
    const auto e_scope = n.DoMoveScoped(e);
    int best_tp = 1000;
    int best_tret = 1000;
    bool has_cap = false;
    bool any_exhausted = false;
    for (const auto& cext : MoveList<CHECKS_ALL>(n.Pos())) {
      const Move x = cext.move;
      if (is_drop(x) || to_sq(x) != sq || !n.Pos().legal(x)) {
        continue;
      }
      if (n.RepetitionStartOrInferiorAfter(x)) {
        continue;
      }
      CapInfo ci;
      ci.x = USI::move(x);
      const auto x_scope = n.DoMoveScoped(x);
      solver.ResetBudget(budget, timeout_ms);
      ci.tp = solver.Shortest(n, max_cap, true);
      if (ci.tp == -2) {
        any_exhausted = true;
      }
      {
        ReturnedNode ret{n, pt};
        Node& ret_node = ret.Get();
        solver.ResetBudget(budget, timeout_ms);
        const int ret_cap = info.is_target ? max_cap : (ci.tp >= 0 ? ci.tp : max_cap);
        ci.tret = solver.Shortest(ret_node, ret_cap, true);
        if (ci.tret == -2) {
          any_exhausted = true;
        }
      }
      if (ci.tp >= 0 && (!has_cap || ci.tp < best_tp || (ci.tp == best_tp && ci.tret == ci.tp))) {
        has_cap = true;
        best_tp = ci.tp;
        best_tret = ci.tret;
      }
      info.caps.push_back(ci);
    }
    info.evaluated_invalid = !any_exhausted;
    info.invalid_memo = has_cap && best_tp >= 0 && best_tret == best_tp;
  };

  for (auto& info : replies) {
    if (info.is_drop_block) {
      continue;
    }
    solver.ResetBudget(budget, timeout_ms);
    const auto e_scope = n.DoMoveScoped(info.raw_move);
    const int ct = solver.Shortest(n, max_cap - 1, true);
    info.L_memo = (ct >= 0) ? (ct + 1) : ct;
    info.evaluated_invalid = true;
    info.invalid_memo = false;
    if (info.L_memo < 0) {
      M_exact = false;
    } else if (info.L_memo > M_memo) {
      M_memo = info.L_memo;
      M_witness = info.move;
    }
  }

  // Group non-target drops by square: if P_return(sq, x) mates in <= M_memo - 2 (or M_memo), check fast!
  std::array<bool, SQ_NB> sq_cannot_raise_M{};
  if (M_memo >= 2) {
    std::array<bool, SQ_NB> sq_checked{};
    for (const auto& info : replies) {
      if (!info.is_drop_block) {
        continue;
      }
      const Square sq = to_sq(info.raw_move);
      if (sq_checked[sq]) {
        continue;
      }
      sq_checked[sq] = true;
      const PieceType pt = move_dropped_piece(info.raw_move);
      const auto e_scope = n.DoMoveScoped(info.raw_move);
      for (const auto& cext : MoveList<CHECKS_ALL>(n.Pos())) {
        const Move x = cext.move;
        if (is_drop(x) || to_sq(x) != sq || !n.Pos().legal(x) || n.RepetitionStartOrInferiorAfter(x)) {
          continue;
        }
        const auto x_scope = n.DoMoveScoped(x);
        ReturnedNode ret{n, pt};
        Node& ret_node = ret.Get();
        solver.ResetBudget(budget, timeout_ms);
        // If T(P_return) <= M_memo: then for EVERY drop d on sq, T(P) <= T(P_return) <= M_memo.
        // Either T(P) < T(P_return) <= M_memo => T(P) <= M_memo - 2 => L(d) <= M_memo (cannot raise M!),
        // OR T(P) == T(P_return) => d is INVALID (excluded from M!).
        // Either way, NO drop on sq can EVER raise M above M_memo!!
        const auto r = solver.Within(ret_node, M_memo, true);
        if (!solver.Exhausted() && r.ok) {
          sq_cannot_raise_M[sq] = true;
          break;
        }
      }
    }
  }

  for (auto& info : replies) {
    if (!info.is_drop_block) {
      continue;
    }
    if (!info.is_target && sq_cannot_raise_M[to_sq(info.raw_move)]) {
      info.L_le_M = true;
      continue;
    }
    if (!info.is_target && M_memo >= 2) {
      solver.ResetBudget(budget, timeout_ms);
      const auto e_scope = n.DoMoveScoped(info.raw_move);
      const auto within_M = solver.Within(n, M_memo - 1, true);
      if (!solver.Exhausted() && within_M.ok) {
        info.L_le_M = true;
        continue;
      }
    }
    eval_drop_captures(info);
    if (info.is_target || !info.invalid_memo) {
      solver.ResetBudget(budget, timeout_ms);
      const auto e_scope = n.DoMoveScoped(info.raw_move);
      const int ct = solver.Shortest(n, max_cap - 1, true);
      info.L_memo = (ct >= 0) ? (ct + 1) : ct;
      if (!info.invalid_memo) {
        if (!info.evaluated_invalid || info.L_memo < 0) {
          M_exact = false;
        } else if (info.L_memo > M_memo) {
          M_memo = info.L_memo;
          M_witness = info.move;
        }
      }
    }
  }

  std::cout << "{\"sfen\":";
  WriteJsonStr(std::cout, n.Pos().sfen());
  std::cout << ",\"max_cap\":" << max_cap << ",\"M_memo\":" << M_memo << ",\"M_exact\":" << (M_exact ? "true" : "false")
            << ",\"M_witness\":";
  WriteJsonStr(std::cout, M_witness);
  std::cout << ",\"replies\":[";
  for (std::size_t i = 0; i < replies.size(); ++i) {
    const auto& r = replies[i];
    if (i > 0) {
      std::cout << ",";
    }
    const bool redundant = r.invalid_memo && M_exact && r.L_memo >= 0 && (r.L_memo <= M_memo + 2);
    std::cout << "{\"move\":";
    WriteJsonStr(std::cout, r.move);
    std::cout << ",\"kind\":";
    WriteJsonStr(std::cout, r.kind);
    std::cout << ",\"dist\":" << r.dist << ",\"def_eff\":" << (r.def_eff ? "true" : "false")
              << ",\"cross\":" << (r.cross ? "true" : "false") << ",\"L_memo\":" << r.L_memo
              << ",\"L_le_M\":" << (r.L_le_M ? "true" : "false")
              << ",\"evaluated_invalid\":" << (r.evaluated_invalid ? "true" : "false")
              << ",\"invalid_memo\":" << (r.invalid_memo ? "true" : "false")
              << ",\"redundant_memo\":" << (redundant ? "true" : "false") << ",\"captures\":[";
    for (std::size_t j = 0; j < r.caps.size(); ++j) {
      if (j > 0) {
        std::cout << ",";
      }
      const auto& c = r.caps[j];
      std::cout << "{\"x\":";
      WriteJsonStr(std::cout, c.x);
      std::cout << ",\"T_P\":" << c.tp << ",\"T_P_return\":" << c.tret << "}";
    }
    std::cout << "]}";
  }
  std::cout << "]}\n";

  Threads.set(0);
  return 0;
}
