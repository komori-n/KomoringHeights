// 製品の返却則の探索器(深さ優先の ExactSolver と RetSqDfpn)、probe(exact_memo_probe --rule retsq)、参照実装
// (exact_memo_reference)を、同じ局面と cap で突き合わせる(make test-slow)。probe と参照実装の binary は Makefile が
// build し、環境変数で渡す。
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <future>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "product_solver_query.hpp"

namespace komori::search {
namespace {

constexpr int kMaxRemaining = 7;
constexpr int kBatch = 8;
// yaml の局面は数百問あり、製品の solver は 1 process で直列に解くので、問いを分けて process 単位で並列に流す。
constexpr int kYamlShards = 8;
constexpr int kYamlShardBatch = 4;  // shard どうしが同時に動くので、外部 process の並列数は小さくする

struct Case {
  std::string name;
  std::string sfen;
  std::string moves;
  int remaining;
};

std::vector<std::string> Split(const std::string& s) {
  std::istringstream iss{s};
  std::vector<std::string> out;
  for (std::string t; iss >> t;) {
    out.push_back(t);
  }
  return out;
}

std::string Join(const std::vector<std::string>& v, std::size_t n) {
  std::string out;
  for (std::size_t i = 0; i < n; ++i) {
    out += (i ? " " : "") + v[i];
  }
  return out;
}

std::string Trim(std::string s) {
  const auto b = s.find_first_not_of(" \t");
  s = b == std::string::npos ? "" : s.substr(b);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\r')) {
    s.pop_back();
  }
  return s;
}

// 手順の各局面(残り remaining 手)を、残りが kMaxRemaining 手以下のものだけ足す。
void AddLine(std::vector<Case>& out,
             const std::string& name,
             const std::string& sfen,
             const std::vector<std::string>& line,
             int total) {
  for (std::size_t k = 0; k < line.size() + 1; ++k) {
    const int rem = total - static_cast<int>(k);
    if (rem >= 1 && rem <= kMaxRemaining) {
      out.push_back({name + "@" + std::to_string(k), sfen, Join(line, k), rem});
    }
  }
}

// 返却則の解説の例(`sfen <sfen> moves <手...>` の 1 行)。解説の sfen ブロックと同じで、変えたら script の test
// が知らせる。
// clang-format off
constexpr const char* kDocExamples[] = {
    "sfen 7l1/7l1/7n1/6R1k/7Pp/nn5p1/ssg5N/bss6/rbg6 w 2GP2l14p 1 moves L*2d 3d2d 1d1c L*1d",
    "sfen 7nl/9/5+P1n1/6R1k/7Pp/5RPL1/nns2L1p1/sss6/bb7 w L4g13p 1 moves G*2d 3d2d 1d1c L*1d 1c2b G*3b",
    "sfen 7nl/9/5+P1n1/6R1k/7Pp/5RPL1/nns2L1p1/sss6/bb7 w L4g13p 1 moves 1d1c L*1d 1c2b 4c3b",
    "sfen 9/7gl/7n1/6R1k/7Pp/7p1/nn1g4N/ssss5/rbbg5 w G3l15p 1 moves L*2d 3d2d 1d1c G*1d",
    "sfen 9/7gl/7n1/6R1k/7Pp/7p1/nn1g4N/ssss5/rbbg5 w G3l15p 1 moves 1d1c G*1d",
    "sfen 7nl/9/5+P1n1/6R1k/7Pp/5RPp1/gn1g1L2N/bsss5/gbsg5 w Ll13p 1 moves L*2d 3d2d 1d1c L*1d 1c2b 4c3b 2b3b 4f4b+",
    "sfen 7k1/9/9/6R2/5LRL1/9/9/9/9 w SSsb 1 moves 2a1b 3d3b+ 1b1a 2e2a+",
    "sfen +R7+P/9/5B2k/9/5+R3/9/9/9/9 b b4g4s4n4l17p 1 moves 1a1b 1c1b 9a2a 1b1c 4e1e G*1d 2a2d 1c1b 1e1d",
    "sfen 9/9/9/9/9/3B5/3R+R2+L1/9/8k b b4g4s4n3l18p 1 moves 6f5e P*2h 5e2h 1i1h P*1i 1h2i 5g5i 2i3h 5i3i",
    "sfen 9/4+R4/8R/9/7k1/9/7B1/8+B/9 b 4g4s4n4l18p 1 moves 1c2c+ G*2d 2g3f 2e1e 5b5e 2d3e 5e3e 1e1f 1h2g",
    "sfen 9/9/9/4+R+s3/4+L4/4Bk3/9/9/4+B4 b r4g3s4n3l18p 1 moves 5d4d P*4e S*4g 4f5g 4g5h 5g6f 5h6g 6f5g 5i5h 5g4f 5h4g",
    "sfen 8+R/7sG/4+B4/8k/9/6R2/9/9/9 b b3g3s4n4l18p 1 moves 1b2b B*1c S*1e 1d1e 1a1c 1e2e 5c2f",
    "sfen 9/9/9/9/9/6S2/2R+BR4/6k2/9 b b4g3s4n4l18p 1 moves 3f2g 3h2i 7g7i 2i2h 7i7h G*5h 7h5h 2h1i 5h1h 1i2i 2g3h 2i1h G*2i",
    "sfen 9/9/3B5/9/9/9/7G1/3R2+P2/8k b rb3g4s4n4l17p 1 moves 6h6i S*2i 6i2i 1i2i 2g2h 2i1i 6c1h+",
    "sfen 9/9/9/9/7+N1/9/1R3g1k1/5B3/7+L1 b rb3g4s3n3l18p 1 moves 2e2f 2g1g 8g4g R*3g G*1f",
    "sfen 9/9/1+R7/2sk5/1P7/4G4/9/2G6/1N7 b SPr2b2g2s3n4l16p 1 moves S*5e 6d7e 5f6f 7e8f 7h7g 8f9e 8c8d 9e9f 8d9c P*9d P*9g 9f8e 6f7f 8e9e 7f8f",
    "sfen 9/9/9/9/1+B+R1+B4/9/5g1+P1/5kg+N1/5g3 b rg4s3n4l17p 1 moves 2h3h 4h3h 7e7h P*6h 5e2h 3h4h 7h6h 4g5h 6h5h",
};
// clang-format on

std::vector<Case> DocCases() {
  std::vector<Case> out;
  int index = 0;
  for (const std::string line : kDocExamples) {
    const auto at = line.find(" moves ");
    const std::string sfen = line.substr(5, at == std::string::npos ? std::string::npos : at - 5);
    const auto moves = at == std::string::npos ? std::vector<std::string>{} : Split(line.substr(at + 7));
    AddLine(out, "doc" + std::to_string(index++), sfen, moves, static_cast<int>(moves.size()));
  }
  return out;
}

// 回帰 yaml の局面。根と、pv_prefix が手数 mate_len の手順の途中のときはその局面。
std::vector<Case> YamlCases(const std::string& path) {
  std::ifstream in{path};
  std::vector<Case> out;
  std::string name;
  std::string sfen;
  std::string prefix;
  int mate_len = 0;
  const auto flush = [&] {
    if (sfen.empty()) {
      return;
    }
    for (const int cap : {3, 5}) {
      out.push_back({name, sfen, "", cap});
    }
    if (mate_len > 0 && !prefix.empty()) {
      AddLine(out, name, sfen, Split(prefix), mate_len);
    }
    sfen.clear();
    prefix.clear();
    mate_len = 0;
  };
  for (std::string raw; std::getline(in, raw);) {
    const std::string line = Trim(raw);
    const auto value = [&](const std::string& key) { return Trim(line.substr(key.size())); };
    if (line.rfind("- name:", 0) == 0) {
      flush();
      name = value("- name:");
    } else if (line.rfind("sfen:", 0) == 0) {
      sfen = value("sfen:");
    } else if (line.rfind("mate_len:", 0) == 0) {
      mate_len = std::atoi(value("mate_len:").c_str());
    } else if (line.rfind("pv_prefix:", 0) == 0) {
      prefix = value("pv_prefix:");
    }
  }
  flush();
  return out;
}

std::string Quote(const std::string& s) {
  std::string out = "'";
  for (const char c : s) {
    out += c == '\'' ? std::string{"'\\''"} : std::string{c};
  }
  return out + "'";
}

std::string RunCommand(const std::string& cmd) {
  std::string out;
  // 不正な局面で abort する実装があるので、シェルの診断も捨てる。
  if (FILE* p = popen(("( " + cmd + " ) 2>/dev/null").c_str(), "r")) {
    std::array<char, 512> buf{};
    while (fgets(buf.data(), buf.size(), p) != nullptr) {
      out += buf.data();
    }
    pclose(p);
  }
  return out;
}

std::string VerdictOf(const std::string& json) {
  const std::string key = "\"verdict\":\"";
  const auto at = json.rfind(key);
  if (at == std::string::npos) {
    return "error";
  }
  const auto from = at + key.size();
  return json.substr(from, json.find('"', from) - from);
}

bool Decided(const std::string& v) {
  return v == "yes" || v == "no";
}

struct Answers {
  std::string probe;
  std::string reference;
  std::string product;
  std::string unpruned;
  std::string dfpn;
};

class SolverCrossCheckTest : public ::testing::Test {
 protected:
  static void SetUpTestSuite() {
    const char* probe = std::getenv("KH_EXACT_MEMO_PROBE");
    const char* reference = std::getenv("KH_EXACT_MEMO_REFERENCE");
    if (probe != nullptr && reference != nullptr) {
      probe_ = probe;
      reference_ = reference;
    }
  }

  static std::string AskProbe(const Case& c, int cap) {
    return VerdictOf(RunCommand("timeout 60 " + Quote(probe_) + " --rule retsq --mode within --sfen " + Quote(c.sfen) +
                                " --moves " + Quote(c.moves) + " --cap " + std::to_string(cap) + " --max-cap " +
                                std::to_string(cap + 6) + " --budget 4000000000 --timeout-ms 20000"));
  }

  static std::string AskReference(const Case& c, int cap) {
    return VerdictOf(RunCommand("timeout 60 " + Quote(reference_) + " --rule retsq --sfen " + Quote(c.sfen) +
                                " --moves " + Quote(c.moves) + " --cap " + std::to_string(cap) + " --horizon " +
                                std::to_string(cap + 6) + " --node-limit 300000"));
  }

  // 問い (case, cap) ごとの答えを集め、決まった答えどうしの食い違いを数える。
  static void CrossCheck(const std::vector<Case>& cases, int shard = 0, int shards = 1, std::size_t batch = kBatch) {
    std::vector<std::pair<const Case*, int>> queries;
    for (const auto& c : cases) {
      for (const int cap : {c.remaining, c.remaining - 2}) {
        if (cap >= 1) {
          queries.emplace_back(&c, cap);
        }
      }
    }
    std::size_t kept = 0;
    for (std::size_t i = shard; i < queries.size(); i += shards) {
      queries[kept++] = queries[i];
    }
    queries.resize(kept);
    std::vector<Answers> answers(queries.size());
    for (std::size_t b = 0; b < queries.size(); b += batch) {
      std::vector<std::future<void>> jobs;
      for (std::size_t i = b; i < std::min(queries.size(), b + batch); ++i) {
        jobs.push_back(std::async(std::launch::async, [&, i] {
          answers[i].probe = AskProbe(*queries[i].first, queries[i].second);
          answers[i].reference = AskReference(*queries[i].first, queries[i].second);
        }));
      }
      for (auto& j : jobs) {
        j.get();
      }
    }
    using memo_exact::DfpnVerdict;
    using memo_exact::ProductVerdict;
    constexpr auto kLimit = std::chrono::milliseconds{20000};
    std::map<std::string, int> compared;
    int mismatches = 0;
    for (std::size_t i = 0; i < queries.size(); ++i) {
      const auto& [c, cap] = queries[i];
      auto& a = answers[i];
      a.product = ProductVerdict(c->sfen, c->moves, cap, true, 4000000000ULL, kLimit);
      a.unpruned = ProductVerdict(c->sfen, c->moves, cap, false, 4000000000ULL, kLimit);
      a.dfpn = DfpnVerdict(c->sfen, c->moves, cap, 4000000000ULL, kLimit);
      const std::vector<std::pair<std::string, std::string>> all = {{"product", a.product},
                                                                    {"unpruned", a.unpruned},
                                                                    {"probe", a.probe},
                                                                    {"reference", a.reference},
                                                                    {"dfpn", a.dfpn}};
      for (std::size_t x = 0; x < all.size(); ++x) {
        for (std::size_t y = x + 1; y < all.size(); ++y) {
          if (Decided(all[x].second) && Decided(all[y].second)) {
            ++compared[all[x].first + "-" + all[y].first];
            if (all[x].second != all[y].second) {
              ++mismatches;
              ADD_FAILURE() << all[x].first << "=" << all[x].second << " " << all[y].first << "=" << all[y].second
                            << "\nsfen " << c->sfen << (c->moves.empty() ? "" : " moves " + c->moves) << "\ncap=" << cap
                            << " case=" << c->name;
            }
          }
        }
      }
    }
    for (const auto& [pair, n] : compared) {
      std::printf("[cross-check] %s compared=%d\n", pair.c_str(), n);
    }
    std::printf("[cross-check] queries=%zu mismatches=%d\n", queries.size(), mismatches);
    // 参照実装は総当たりなので、手数の長い問いは読み切れない。probe との比較が大半を占めなければ何も確かめていない。
    EXPECT_GT(compared["product-reference"], 0);
    EXPECT_GT(compared["product-probe"], static_cast<int>(queries.size()) / 2);
    EXPECT_GT(compared["reference-dfpn"], 0);
    EXPECT_GT(compared["probe-dfpn"], static_cast<int>(queries.size()) / 2);
  }

  static inline std::string probe_;
  static inline std::string reference_;
};

TEST_F(SolverCrossCheckTest, InterpositionDocExamplesAgree) {
  if (probe_.empty()) {
    GTEST_SKIP() << "KH_EXACT_MEMO_PROBE と KH_EXACT_MEMO_REFERENCE を設定する(make test-slow が設定する)";
  }
  const auto cases = DocCases();
  ASSERT_FALSE(cases.empty());
  CrossCheck(cases);
}

class SolverCrossCheckShardTest : public SolverCrossCheckTest, public ::testing::WithParamInterface<int> {};

TEST_P(SolverCrossCheckShardTest, PvRegressionYamlPositionsAgree) {
  if (probe_.empty()) {
    GTEST_SKIP() << "KH_EXACT_MEMO_PROBE と KH_EXACT_MEMO_REFERENCE を設定する(make test-slow が設定する)";
  }
  std::vector<Case> cases;
  for (const char* path :
       {"tests/integration/pv_budget_regressions.yaml", "tests/integration/pv_display_rule.yaml",
        "tests/integration/pv_single_thread_regressions.yaml", "tests/integration/pv_single_thread_heavy.yaml"}) {
    const auto part = YamlCases(path);
    ASSERT_FALSE(part.empty()) << path;
    cases.insert(cases.end(), part.begin(), part.end());
  }
  CrossCheck(cases, GetParam(), kYamlShards, kYamlShardBatch);
}

INSTANTIATE_TEST_SUITE_P(Shards, SolverCrossCheckShardTest, ::testing::Range(0, kYamlShards));

}  // namespace
}  // namespace komori::search
