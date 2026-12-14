// Copyright (c) 2026, Jiaqi Lou
// Tests multipath_select = dynamic_threshold: a flow takes route 0 unless its
// cost exceeds dynamic_threshold_ns, then the candidate with the least cost.
// Runs on tests/topo/mesh2_x8 (route key 0 is the NTB, one hop; key 1 the root
// ports and UPI, three hops).

#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

#include "test_route_util.hpp"

namespace {

Overrides Thr(const char * count, const char * ns, const char * cost = "sum") {
  Overrides ov = Pinned("dynamic_threshold");
  ov.push_back(std::make_pair("dynamic_threshold_count", count));
  ov.push_back(std::make_pair("dynamic_threshold_ns", ns));
  ov.push_back(std::make_pair("dynamic_pair_cost", cost));
  return ov;
}

void CheckGuards() {
  Overrides minr;
  minr.push_back(std::make_pair("multipath_select", "dynamic_threshold"));
  CHECK(!Starts(minr));                                   // needs pinned
  CHECK(Starts(Pinned("dynamic_threshold")));             // defaults: threshold 0, queued
  CHECK(Starts(Thr("queued_and_claimed", "1280")));
  CHECK(!Starts(Thr("claimed", "0")));
  CHECK(!Starts(Thr("queued", "-1")));
  CHECK(!Starts(Thr("queued", "0", "mean")));
}

// queued: flows issued together into an empty fabric see nothing queued, so
// every one takes route 0 at any threshold.
void CheckQueuedEmptyFabricIsShortestOnly() {
  Overrides minr;
  Result single = Run(minr, AllToAll(MIB / 8));
  Result q0 = Run(Thr("queued", "0"), AllToAll(MIB / 8));
  Result q1 = Run(Thr("queued", "1280"), AllToAll(MIB / 8));
  CHECK(single.drained);
  CHECK(q0.drained);
  CHECK(q1.drained);
  CHECK_EQ(q0.time, single.time);
  CHECK_EQ(q1.time, single.time);
  CHECK_EQ(Stat(q0.mp, "dyn_thr_flows"), 56);
  CHECK_EQ(Stat(q0.mp, "dyn_thr_over"), 0);
  CHECK_EQ(Stat(q0.mp, "dyn_thr_longer"), 0);
  CHECK_EQ(Stat(q0.mp, "dyn_thr_passes"), 1);
  CHECK_EQ(Units(q0.mp, 1), 0);
}

// queued_and_claimed: the second of two pairs over one NTB direction leaves
// when the first one's claim exceeds the threshold. One flow's drain time is
// 81920 (1 MiB on x8: 4096 TLPs x 5 flits x 4 cycles).
void CheckClaimedThreshold() {
  std::vector<booksim::FlowDesc> f;
  f.push_back(Flow(0, 4, MIB));
  f.push_back(Flow(1, 5, MIB));
  Result c0 = Run(Thr("queued_and_claimed", "0"), f);
  CHECK(c0.drained);
  CHECK_EQ(Stat(c0.mp, "dyn_thr_flows"), 2);
  CHECK_EQ(Stat(c0.mp, "dyn_thr_over"), 1);
  CHECK_EQ(Stat(c0.mp, "dyn_thr_longer"), 1);
  CHECK_EQ(Stat(c0.mp, "dyn_thr_cost0_max"), 81920);
  Result hi = Run(Thr("queued_and_claimed", "81920"), f);
  CHECK(hi.drained);
  CHECK_EQ(Stat(hi.mp, "dyn_thr_over"), 0);
  CHECK_EQ(Stat(hi.mp, "dyn_thr_longer"), 0);
  Result lo = Run(Thr("queued_and_claimed", "81919"), f);
  CHECK(lo.drained);
  CHECK_EQ(Stat(lo.mp, "dyn_thr_over"), 1);
  CHECK_EQ(Stat(lo.mp, "dyn_thr_longer"), 1);
  // queued with the same flows: nothing is queued yet, both stay.
  Result q = Run(Thr("queued", "0"), f);
  CHECK(q.drained);
  CHECK_EQ(Stat(q.mp, "dyn_thr_longer"), 0);
}

// Above the threshold the least cost wins, route 0 included: the third of three
// pairs sees 81920 on the NTB and more on the three-hop route, so it stays.
void CheckLeastCostIncludesRouteZero() {
  std::vector<booksim::FlowDesc> f;
  f.push_back(Flow(0, 4, MIB));
  f.push_back(Flow(1, 5, MIB));
  f.push_back(Flow(2, 6, MIB));
  Result c = Run(Thr("queued_and_claimed", "0"), f);
  CHECK(c.drained);
  CHECK_EQ(Stat(c.mp, "dyn_thr_over"), 2);
  CHECK_EQ(Stat(c.mp, "dyn_thr_longer"), 1);
}

// The choice is per flow: two flows of one pair in the same cycle may take
// different routes (dynamic_pair keeps both on one).
void CheckPerFlow() {
  std::vector<booksim::FlowDesc> f;
  f.push_back(Flow(0, 4, MIB));
  f.push_back(Flow(0, 4, MIB));
  Result c = Run(Thr("queued_and_claimed", "0"), f);
  CHECK(c.drained);
  CHECK_EQ(Stat(c.mp, "dyn_thr_flows"), 2);
  CHECK_EQ(Stat(c.mp, "dyn_thr_longer"), 1);
  CHECK_EQ(Stat(c.mp, "dyn_pairs_used"), 1);
  CHECK_EQ(Stat(c.mp, "dyn_pairs_multi_route"), 1);
  CHECK(Units(c.mp, 0) > 0);
  CHECK(Units(c.mp, 1) > 0);
  Result dp = Run(Pinned("dynamic_pair"), f);
  CHECK(dp.drained);
  CHECK_EQ(Stat(dp.mp, "dyn_pairs_multi_route"), 0);
}

// queued: a flow issued 2000 cycles after four senders filled one NTB direction
// leaves the NTB at threshold 0 and stays at a threshold above any queue (1 s).
void CheckLiveQueue() {
  std::vector<booksim::FlowDesc> four;
  four.push_back(Flow(0, 4, MIB));
  four.push_back(Flow(1, 5, MIB));
  four.push_back(Flow(2, 6, MIB));
  four.push_back(Flow(3, 7, MIB));
  std::vector<booksim::FlowDesc> late(1, Flow(0, 5, MIB));
  Result q = Run(Thr("queued", "0"), four, late, 2000);
  CHECK(q.drained);
  CHECK_EQ(Stat(q.mp, "dyn_thr_flows"), 5);
  CHECK_EQ(Stat(q.mp, "dyn_thr_passes"), 2);
  CHECK(Stat(q.mp, "dyn_thr_cost0_max") > 0);
  CHECK_EQ(Stat(q.mp, "dyn_thr_over"), 1);
  CHECK_EQ(Stat(q.mp, "dyn_thr_longer"), 1);
  std::cout << "queue seen on the NTB route by the late flow: " << Stat(q.mp, "dyn_thr_cost0_max") << " cycles" << std::endl;
  Result hi = Run(Thr("queued", "1000000000"), four, late, 2000);
  CHECK(hi.drained);
  CHECK_EQ(Stat(hi.mp, "dyn_thr_over"), 0);
  CHECK_EQ(Stat(hi.mp, "dyn_thr_longer"), 0);
}

// All-to-All with claims: beats the single route at a threshold of one flow and
// equals it at a threshold above everything claimed.
void CheckAllToAll() {
  Overrides minr;
  Result single = Run(minr, AllToAll(MIB / 8));
  Result dp = Run(Pinned("dynamic_pair"), AllToAll(MIB / 8));
  Result c0 = Run(Thr("queued_and_claimed", "0"), AllToAll(MIB / 8));
  Result c1 = Run(Thr("queued_and_claimed", "10240"), AllToAll(MIB / 8));     // one flow: 512 TLPs x 20 cycles
  Result cb = Run(Thr("queued_and_claimed", "10240", "bottleneck"), AllToAll(MIB / 8));
  Result big = Run(Thr("queued_and_claimed", "1000000000"), AllToAll(MIB / 8));
  CHECK(single.drained);
  CHECK(c0.drained);
  CHECK(c1.drained);
  CHECK(cb.drained);
  CHECK(big.drained);
  CHECK_EQ(Stat(c1.mp, "dyn_thr_flows"), 56);
  CHECK(Stat(c1.mp, "dyn_thr_longer") > 0);
  CHECK(Stat(c1.mp, "dyn_thr_longer") <= Stat(c0.mp, "dyn_thr_longer"));
  CHECK(c1.time < single.time);
  CHECK_EQ(big.time, single.time);
  CHECK_EQ(Stat(big.mp, "dyn_thr_longer"), 0);
  std::cout << "all-to-all: single route " << single.time << ", dynamic_pair " << dp.time
            << ", threshold 0 " << c0.time << " (" << Stat(c0.mp, "dyn_thr_longer") << " of 56 off route 0)"
            << ", threshold one flow " << c1.time << " (" << Stat(c1.mp, "dyn_thr_longer") << ")"
            << ", one flow with bottleneck cost " << cb.time << " (" << Stat(cb.mp, "dyn_thr_longer") << ")" << std::endl;
}

}  // namespace

int main() {
  CheckGuards();
  CheckQueuedEmptyFabricIsShortestOnly();
  CheckClaimedThreshold();
  CheckLeastCostIncludesRouteZero();
  CheckPerFlow();
  CheckLiveQueue();
  CheckAllToAll();
  return TestSummary("test_dynamic_threshold");
}
