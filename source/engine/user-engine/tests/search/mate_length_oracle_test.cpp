// 9手以下の詰み問題で、KH の手数を exact_memo_probe の核(メモ定義の厳密な最短手数探索)と比べる。
//
// 問題は short1000 のうち、KH の手数・DB 手数・probe の最短手数が一致するもの。
// KH が詰みを延ばしたり、probe の核が壊れたりすると、どちらの手数も固定値と合わなくなって落ちる。
#include <atomic>
#include <memory>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>
#include <search.h>

#include "komori/search/engine/komoring_heights.hpp"
#include "komori/ui/usi/usi_options.hpp"
#include "test_lib.hpp"

// probe は main を持つ単体ツールなので、名前を変えて同じ翻訳単位に取り込む(正本は script/ に1つだけ置く)。
// -Werror では通らない未使用の引数・field があるため、この取り込みの間だけ警告を止める。
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-parameter"
#pragma clang diagnostic ignored "-Wunused-private-field"
#define main exact_memo_probe_main
#include "../../script/exact_memo_probe.cpp"
#undef main
#pragma clang diagnostic pop

namespace komori::search {
namespace {

struct OracleCase {
  int rank;
  int plies;
  const char* sfen;
};

// short1000 のうち、KH の手数・DB 手数・exact_memo_probe のメモ定義の最短手数が一致する9手以下の問題。
constexpr OracleCase kCases[] = {
    {5, 7, "6kg1/5g3/7B1/5SN2/9/9/9/9/7L1 b N2rb2g3s2n3l18p 1"},
    {11, 5, "9/8+B/9/9/9/9/9/3p5/k1NN5 b RSrb4g3s2n4l17p 1"},
    {13, 9, "9/9/9/9/9/2B6/5S3/4gR3/4k4 b rb3g3s4n4l18p 1"},
    {45, 7, "9/5+S3/9/5S1k1/9/8+N/6N2/9/5R2L b r2b4g2s2n3l18p 1"},
    {59, 9, "9/9/6P2/5+B2k/8g/7G1/7+N1/9/7R1 b rb2g4s3n4l17p 1"},
    {60, 5, "2+Ps5/k2G5/9/9/9/9/4+B4/9/9 b RLrb3g3s4n3l17p 1"},
    {98, 5, "9/9/6+L1+L/R3B3g/6B1k/9/9/9/9 b r3g4s4n2l18p 1"},
    {114, 5, "9/2+R6/9/9/9/9/9/9/kB7 b BGr3g4s4n4l18p 1"},
    {129, 7, "+B8/9/9/9/9/5+R3/6+Sg1/7k1/9 b rb3g3s4n4l18p 1"},
    {152, 5, "k8/2S6/8R/9/9/9/9/9/9 b Lr2b4g3s4n3l18p 1"},
    {167, 9, "5+R3/9/9/7S1/6g2/7kB/5B3/9/9 b r3g3s4n4l18p 1"},
    {177, 5, "9/3R5/9/9/9/9/6S2/3S3G1/5k3 b Brb3g2s4n4l18p 1"},
    {187, 9, "9/9/9/+R4RS2/6ks1/9/9/5G3/9 b 2b3g2s4n4l18p 1"},
    {238, 9, "9/9/6+R2/9/9/9/9/9/6SLk b r2b4g3s4n3l18p 1"},
    {252, 7, "9/9/9/9/6+B2/5+B3/9/9/4k+p3 b RSr4g3s4n4l17p 1"},
    {270, 7, "9/2s+B2R2/pk7/9/9/9/2N6/9/9 b Grb3g3s3n4l17p 1"},
    {288, 9, "9/9/9/9/9/9/2+R2+SS1+P/6k2/8B b rb4g2s4n4l17p 1"},
    {307, 7, "4+R4/9/9/9/5+B3/9/5G3/9/6Sk1 b rb3g3s4n4l18p 1"},
    {337, 9, "9/3R5/9/9/9/4B+L3/2S4+L1/4Sk3/9 b rb4g2s4n2l18p 1"},
    {385, 9, "9/9/9/9/9/2S6/2G6/k8/2B6 b RSrb3g2s4n4l18p 1"},
};

struct ResultOutput : EngineOutputInterface {
  std::optional<SearchState> state;
  std::size_t pv_size{};

  void operator()(const SearchState&, const MultiPVInfo&) override {}
  void operator()(const SearchState&, std::string_view) override {}
  void OutputResult(const SearchState& s, MovesFromRootView pv) override {
    state = s;
    pv_size = pv.size();
  }
  void SetMateSearch(bool) override {}
};

// KH の go mate infinite で得た手順の手数。詰みを証明できなければ -1。
// 時計の期限で手順構築が切れると負荷で手数が変わるので、期限を無くし node・work 上限だけで打ち切る。
// `root_retsq_line` が false なら、証明直後の返却則の読みを使わずに構築した手順の手数を返す。
int KhPlies(const char* sfen, bool root_retsq_line = true, bool redundant_interposition = true) {
  const auto saved = Search::Limits;
  Search::Limits = Search::LimitsType{};
  Search::Limits.mate = INT32_MAX;
  Position pos;
  StateInfo state_info;
  auto& nodes = ResetSearchNodes();
  pos.set(sfen, &state_info, Threads[0]);
  // 利用者が受け取る既定の USI 設定(手順構築・修復を含む)で探索する。
  USI::OptionsMap options;
  USI::init(options);
  ui::usi::InitializeMap(options);
  options["Threads"] = 1;
  options["USI_Hash"] = 16;
  auto parsed = ui::usi::ParseEngineOption(options);
  if (!parsed.has_value()) {
    return -1;
  }
  EngineOption option = *parsed;
  option.enable_root_retsq_line = root_retsq_line;
  option.enable_pv_redundant_interposition = redundant_interposition;
  KomoringHeights engine;
  engine.Init(option);
  ResultOutput output;
  std::atomic_bool stop{false};
  engine.NewSearch(pos, output, NodeCounters{&nodes}, stop);
  engine.Search(pos, 0);
  Search::Limits = saved;
  if (!output.state.has_value() || output.state->node_state != NodeState::kProven) {
    return -1;
  }
  return static_cast<int>(output.pv_size);
}

// probe の核によるメモ定義の最短手数。`memo_rule` が false なら、全ての合駒を数えた最短手数。
// 打ち切ったら -2、上限内に詰みがなければ -1。
int OraclePlies(const char* sfen, int max_cap, bool memo_rule = true) {
  Position pos;
  StateInfo state_info;
  pos.set(sfen, &state_info, Threads[0]);
  Node root{pos, pos.in_check() ? NodeType::kAndNode : NodeType::kOrNode};
  ExactSolver solver{2'000'000, 20'000};
  solver.AddBaseBloom(root.BoardKey());
  return solver.Shortest(root, max_cap, memo_rule);
}

// 証明できたメモ定義の最短手数。T(P) は根から horizon 手の地平まで探す。打ち切ったら -2、上限内に詰みがなければ -1、
// 上限内で値を証明できなければ -3。
int OracleProvenPlies(const char* sfen, int max_cap, int horizon) {
  const int saved = g_capture_mate_horizon;
  g_capture_mate_horizon = horizon;
  Position pos;
  StateInfo state_info;
  pos.set(sfen, &state_info, Threads[0]);
  Node root{pos, pos.in_check() ? NodeType::kAndNode : NodeType::kOrNode};
  ExactSolver solver{2'000'000, 20'000};
  solver.AddBaseBloom(root.BoardKey());
  const auto b = solver.ShortestProven(root, max_cap, true);
  g_capture_mate_horizon = saved;
  if (solver.Exhausted()) {
    return -2;
  }
  if (b.upper >= 0 && b.lower == b.upper) {
    return b.upper;
  }
  return b.upper < 0 && b.lower > max_cap ? -1 : -3;
}

// 道具の main と同じく、T(P) を根から max_cap 手の地平まで探す。
int OraclePliesWithCaptureMateHorizon(const char* sfen, int max_cap) {
  const int saved = g_capture_mate_horizon;
  g_capture_mate_horizon = max_cap;
  const int plies = OraclePlies(sfen, max_cap);
  g_capture_mate_horizon = saved;
  return plies;
}

}  // namespace

TEST(MateLengthOracle, KhMatchesExactMemoProbeOnShortProblems) {
  for (const auto& c : kCases) {
    SCOPED_TRACE(::testing::Message() << "short1000 #" << c.rank << " " << c.sfen);
    ASSERT_LE(c.plies, 9);
    EXPECT_EQ(OraclePlies(c.sfen, c.plies + 2), c.plies);
    EXPECT_EQ(KhPlies(c.sfen), c.plies);
  }
}

// メモ定義の手順を最後まで復元できる(打合の無効判定の深さが探索側とずれて defender move not found
// で止まっていた)。 short1000 #931 は 11 手で、根からの手順が手数と同じ長さになる。
TEST(MateLengthOracle, ReconstructedLineMatchesMemoPlies) {
  const char* sfen = "9/9/9/9/4+B4/5+R2+N/7+S1/5Rg2/7k1 b b3g3s3n4l18p 1";
  Position pos;
  StateInfo state_info;
  pos.set(sfen, &state_info, Threads[0]);
  Node root{pos, NodeType::kOrNode};
  ExactSolver solver{2'000'000, 20'000};
  solver.AddBaseBloom(root.BoardKey());
  const int plies = solver.Shortest(root, 13, true);
  ASSERT_EQ(plies, 11);
  std::string note;
  const auto line = ReconstructLine(root, plies, 2'000'000, 20'000, ~std::size_t{0}, note);
  EXPECT_EQ(note, "");
  EXPECT_EQ(static_cast<int>(line.size()), plies);
}

// R*3e は取った飛で詰みが縮むので、メモ定義では有効合で4手になる。返却則では、空中の合は取って駒を持ったまま
// max(M, A)=2 手以内に詰めば無駄合なので、1g1f からの2手である。
TEST(MateLengthOracle, AirDropShortenedByCapturedPieceIsFutile) {
  constexpr const char* kSfen = "9/9/9/5B3/R8/9/8k/6S2/7LP w r 1";
  EXPECT_EQ(OraclePlies(kSfen, 6), 4);
  EXPECT_EQ(KhPlies(kSfen), 2);
  EXPECT_EQ(KhPlies(kSfen, /*root_retsq_line=*/false), 2);
}

// `PvRedundantInterposition` が false なら、根の読みも、読みを切った構築も、全ての合駒を数えた最短手数を返す。
// 1 つ目は、構築の証明の修復が G*5b を無駄合として除いていた局面。2 つ目は、初手の後に無駄合だけが残る局面。
// 3 つ目は玉方の根である。
TEST(MateLengthOracle, PlainSettingCountsEveryDrop) {
  struct Case {
    const char* sfen;
    int reduced;
    int plain;
  };
  for (const Case& c : {
           Case{"7n1/7P1/5kl2/3+R4P/5+B3/5PpSr/4l2s1/9/9 b Lb4g2s3nl14p 1", 5, 7},
           Case{"9/9/9/9/4BB3/5+R3/8k/9/6S2 b r4g3s4n4l18p 5", 1, 5},
           Case{"9/9/9/5B3/R8/9/8k/6S2/7LP w r 1", 2, 4},
       }) {
    SCOPED_TRACE(c.sfen);
    EXPECT_EQ(OraclePlies(c.sfen, c.plain + 2, /*memo_rule=*/false), c.plain);
    for (const bool root_retsq_line : {true, false}) {
      SCOPED_TRACE(root_retsq_line);
      EXPECT_EQ(KhPlies(c.sfen, root_retsq_line, /*redundant_interposition=*/true), c.reduced);
      EXPECT_EQ(KhPlies(c.sfen, root_retsq_line, /*redundant_interposition=*/false), c.plain);
    }
  }
}

// S*2c 2e2c の後は T(P)=T(P返却)=6 で、S*2c はメモ定義では無効合かつ無駄合(L=6 <= M+2=6)である。最短の続きは
// 捕獲を含まず T(P) > L(d)-2 なので、T(P) を L(d)-2 手で打ち切ると S*2c を有効合と誤り6手になる。
// KH の返却則では、空中の合 S*2c を取って駒を持ったまま max(M, A)=4 手以内に詰まないので、S*2c を残して6手になる。
TEST(MateLengthOracle, InvalidDropWhoseCaptureIsNotOnShortestLine) {
  constexpr const char* kSfen = "7k1/9/9/6R2/5LRL1/9/9/9/9 w SSsb 1";
  EXPECT_EQ(OraclePlies(kSfen, 8), 6);
  EXPECT_EQ(OraclePliesWithCaptureMateHorizon(kSfen, 15), 4);
  EXPECT_EQ(KhPlies(kSfen, /*root_retsq_line=*/false), 6);
}

// B*1d 1i1d の後は T(P)=8、角を返すと T(P返却)=10 で、B*1d は有効合(L=10)である。
// 根の構築は B*1d を含む10手を作るが、FilterRootRedundantInterpositions は新しい session で打合を
// 分類し直し、メモ定義で有効合と確かめた結果を失って B*1d を無駄合として根から除き、8手になる。
TEST(MateLengthOracle, RootFilterKeepsMemoValidAdjacentDrop) {
  constexpr const char* kSfen = "9/5P1l1/5+R1Pk/9/9/5s1S1/9/9/8R w Sbp 1";
  EXPECT_EQ(OraclePlies(kSfen, 12), 10);
  EXPECT_EQ(KhPlies(kSfen, /*root_retsq_line=*/false), 10);
}

// short1000 #768(メモ定義7手、airsqv 9手)。KH は airsqv に従い、1e の有効合を同じ升の無効合の手数へそろえて
// 9手を返す。重いので slow_gtests.txt に置く。
// 地平が 9 手以下では、捕獲の詰みが地平の先にある合の判定が不明のまま残り、7手を証明できない。
TEST(MateLengthOracle, CaptureDependentDropsReturnToMemoPliesRank768) {
  constexpr const char* kSfen = "9/9/9/6+P1k/9/6R2/8B/9/8L b rb4g4s4n3l17p 1";
  EXPECT_EQ(OracleProvenPlies(kSfen, 9, 13), 7);
  EXPECT_EQ(KhPlies(kSfen), 9);
}

// 返却則(--rule retsq)。例1 の P*4e と例2 の B*1c は、取らない手で詰ますので返却局面が逃げる手より長くかかり、
// 残る。例4 の離れた G*3i は空中の合の規則で無駄合のまま。
TEST(MateLengthOracle, ReturnRuleExamples) {
  const Rule saved = g_rule;
  g_rule = Rule::kRetSq;
  EXPECT_EQ(SelfTest(), 0);
  EXPECT_EQ(OracleProvenPlies("9/9/9/4+R+s3/4+L4/4Bk3/9/9/4+B4 b r4g3s4n3l18p 1", 13, 13), 11);
  EXPECT_EQ(OracleProvenPlies("8+R/7sG/4+B4/8k/9/6R2/9/9/9 b b3g3s4n4l18p 1", 9, 9), 7);
  EXPECT_EQ(OracleProvenPlies("9/9/3B5/9/9/9/7G1/3R2+P2/8k b rb3g4s4n4l17p 1", 9, 9), 7);
  g_rule = saved;
}

// v6 unsound rank 4834。空中の合を取って B 手以内に詰めば L <= B + 2 なので、捕獲の問いの前に L == cap + 2
// を証明しない。
// 先に証明すると、合を取るたびに攻方の持駒が増えた局面で同じ証明が入れ子になり、11手を読み切るのに5,500万読みを超える。
TEST(MateLengthOracle, ReturnRuleAsksCaptureMateBeforeProvingAirDropLength) {
  const Rule saved = g_rule;
  g_rule = Rule::kRetSq;
  EXPECT_EQ(OracleProvenPlies("9/5G3/+R5Bgk/8g/8S/9/6N2/9/9 b rbg3s3n4l18p 1", 11, 13), 11);
  g_rule = saved;
}

}  // namespace komori::search
