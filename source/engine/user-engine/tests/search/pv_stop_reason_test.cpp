#include <gtest/gtest.h>

#include "komori/search/pv/budget/stop_reason.hpp"

using komori::search::PvStopReason;
using komori::search::PvStopReasons;

TEST(PvStopReasonsTest, SetsAndClearsEachReasonIndependently) {
  PvStopReasons stops;
  EXPECT_TRUE(stops.Empty());
  stops.Set(PvStopReason::kResolveMateCalls);
  stops.Set(PvStopReason::kStateSetBytes);
  EXPECT_TRUE(stops.Has(PvStopReason::kResolveMateCalls));
  EXPECT_FALSE(stops.Has(PvStopReason::kTtWitnessReads));
  EXPECT_TRUE(stops.Has(PvStopReason::kStateSetBytes));
  EXPECT_TRUE(stops.HasAny(PvStopReason::kTtWitnessReads, PvStopReason::kResolveMateCalls));
  EXPECT_FALSE(stops.HasAny(PvStopReason::kTtWitnessReads, PvStopReason::kShorten));

  stops.Set(PvStopReason::kResolveMateCalls, false);
  EXPECT_FALSE(stops.Has(PvStopReason::kResolveMateCalls));
  EXPECT_TRUE(stops.Has(PvStopReason::kStateSetBytes));
  stops.Set(PvStopReason::kStateSetBytes, false);
  EXPECT_TRUE(stops.Empty());
}
