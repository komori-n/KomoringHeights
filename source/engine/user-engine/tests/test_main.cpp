#include <gtest/gtest.h>
#include <misc.h>
#include <search.h>
#include <thread.h>
#include <tt.h>
#include <usi.h>

#include "komori/search/params/thread_initialization.hpp"
#include "komori/shogi/path_keys.hpp"

namespace {
class Environment : public ::testing::Environment {
 public:
  void SetUp() override {
    Options["Threads"] = 1;
    USI::init(Options);
    Bitboards::init();
    Position::init();
    Search::init();
    Threads.set(1);
    komori::PathKeyInit();
    komori::search::InitializeThread(0);
  }

  void TearDown() override { Threads.set(0); }
};

// 探索の時間制限は USI の go が reset する Time で測る。gtest は go を通らないため、
// reset しないと経過時間が時計の原点からの値になり、最初の時計確認(100 ms)で時間切れになる。
class TimeResetListener : public ::testing::EmptyTestEventListener {
 public:
  void OnTestStart(const ::testing::TestInfo&) override { Time.reset(); }
};
}  // namespace

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);

  ::testing::AddGlobalTestEnvironment(new Environment);
  ::testing::UnitTest::GetInstance()->listeners().Append(new TimeResetListener);
  return RUN_ALL_TESTS();
}
