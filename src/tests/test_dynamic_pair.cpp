// Copyright (c) 2026, Jiaqi Lou
// Tests multipath_select = dynamic_pair: the first flow of a pair picks the
// route with the least drain time when it is issued, and the pair keeps it
// while any of its flows runs. Runs on tests/topo/mesh2_x8 (route key 0 is the
// NTB, one hop; key 1 the root ports and UPI, three hops).

#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

#include "test_route_util.hpp"

namespace {

// Needs routing_function = pinned.
void CheckGuards() {
  Overrides minr;
  minr.push_back(std::make_pair("multipath_select", "dynamic_pair"));
  CHECK(!Starts(minr));
  CHECK(Starts(Pinned("dynamic_pair")));
  Overrides bad = Pinned("dynamic_pair");
  bad.push_back(std::make_pair("dynamic_pair_cost", "mean"));
  CHECK(!Starts(bad));
}

// Empty fabric, one flow per NTB direction: every route costs 0 and the tie goes to route 0.
void CheckEmptyFabricTakesShortest() {
  Overrides minr;
  Result single = Run(minr, RingStep(MIB));
  Result dy = Run(Pinned("dynamic_pair"), RingStep(MIB));
  CHECK(single.drained);
  CHECK(dy.drained);
  CHECK_EQ(dy.time, single.time);
  CHECK_EQ(Units(dy.mp, 1), 0);
  CHECK_EQ(Stat(dy.mp, "dyn_longer_route"), 0);
  CHECK_EQ(Stat(dy.mp, "dyn_pairs_chosen"), 8);
  CHECK_EQ(Stat(dy.mp, "dyn_passes"), 1);
  CHECK_EQ(Stat(dy.mp, "dyn_pass_pairs_max"), 8);
  CHECK_EQ(Stat(dy.mp, "dyn_pairs_active"), 0);
}

// Two pairs over one NTB direction: issued together, the second sees the first
// one's pending flits and takes UPI; issued one after the other, both take the NTB.
void CheckSameCycleCountsEarlierChoices() {
  std::vector<booksim::FlowDesc> f;
  f.push_back(Flow(0, 4, MIB));
  f.push_back(Flow(1, 5, MIB));
  Result dy = Run(Pinned("dynamic_pair"), f);
  CHECK(dy.drained);
  CHECK_EQ(Stat(dy.mp, "dyn_pairs_chosen"), 2);
  CHECK_EQ(Stat(dy.mp, "dyn_longer_route"), 1);
  CHECK(Units(dy.mp, 0) > 0);
  CHECK(Units(dy.mp, 1) > 0);
  std::vector<booksim::FlowDesc> a(1, Flow(0, 4, MIB)), b(1, Flow(1, 5, MIB));
  Result seq = Run(Pinned("dynamic_pair"), a, b, 400000);
  CHECK(seq.drained);
  CHECK_EQ(Stat(seq.mp, "dyn_longer_route"), 0);
  CHECK_EQ(Stat(seq.mp, "dyn_passes"), 2);
}

// A pair issued 2000 cycles into a running transfer (1 MiB over x8 takes about
// 82 000 cycles) chooses by queue occupancy alone.
void CheckLiveOccupancy() {
  std::vector<booksim::FlowDesc> a(1, Flow(0, 4, MIB)), b(1, Flow(1, 5, MIB));
  Result one = Run(Pinned("dynamic_pair"), a, b, 2000);
  CHECK(one.drained);
  std::cout << "second pair behind one running sender: longer routes " << Stat(one.mp, "dyn_longer_route") << std::endl;
  Overrides lp = Pinned("planned_shortest");       // fill the NTB with four senders on their shortest route
  (void)lp;
  std::vector<booksim::FlowDesc> four;
  four.push_back(Flow(0, 4, MIB));
  four.push_back(Flow(1, 5, MIB));
  four.push_back(Flow(2, 6, MIB));
  four.push_back(Flow(3, 7, MIB));
  // The four spread in their own cycle; the pair issued later meets whatever is queued.
  std::vector<booksim::FlowDesc> late(1, Flow(0, 5, MIB));
  Result dy = Run(Pinned("dynamic_pair"), four, late, 2000);
  CHECK(dy.drained);
  CHECK_EQ(Stat(dy.mp, "dyn_pairs_chosen"), 5);
  CHECK_EQ(Stat(dy.mp, "dyn_passes"), 2);
  CHECK_EQ(Stat(dy.mp, "dyn_pairs_active"), 0);
  std::cout << "four pairs at once then one: longer routes " << Stat(dy.mp, "dyn_longer_route") << std::endl;
}

// One route per pair while its flows run; a new choice afterwards.
void CheckPairKeepsRoute() {
  std::vector<booksim::FlowDesc> f = RingStep(MIB);
  f.push_back(Flow(3, 4, MIB));                      // second flow of a pair in the same cycle
  Result dy = Run(Pinned("dynamic_pair"), f);
  CHECK(dy.drained);
  CHECK_EQ(Stat(dy.mp, "dyn_pairs_chosen"), 8);
  CHECK_EQ(Stat(dy.mp, "dyn_flows_reused"), 1);
  CHECK_EQ(Stat(dy.mp, "dyn_pairs_multi_route"), 0);
  std::vector<booksim::FlowDesc> later(1, Flow(3, 4, MIB));
  Result dy2 = Run(Pinned("dynamic_pair"), RingStep(MIB), later, 2000);   // while the first one runs
  CHECK(dy2.drained);
  CHECK_EQ(Stat(dy2.mp, "dyn_flows_reused"), 1);
  CHECK_EQ(Stat(dy2.mp, "dyn_pairs_multi_route"), 0);
  Result dy3 = Run(Pinned("dynamic_pair"), RingStep(MIB), later, 200000); // after it is done
  CHECK(dy3.drained);
  CHECK_EQ(Stat(dy3.mp, "dyn_pairs_chosen"), 9);
  CHECK_EQ(Stat(dy3.mp, "dyn_flows_reused"), 0);
}

// All-to-All: one decision per pair, some pairs leave the NTB, and it beats the single route.
void CheckAllToAll() {
  Overrides minr;
  Result single = Run(minr, AllToAll(MIB / 8));
  Result dy = Run(Pinned("dynamic_pair"), AllToAll(MIB / 8));
  Overrides liana = Pinned("planned_shortest");
  liana.push_back(std::make_pair("planned_shortest_when_bound", "batch_combined"));
  liana.push_back(std::make_pair("planned_shortest_batch_order", "spare_first"));
  Result ps = Run(liana, AllToAll(MIB / 8));
  CHECK(single.drained);
  CHECK(dy.drained);
  CHECK(ps.drained);
  CHECK_EQ(Stat(dy.mp, "dyn_pairs_chosen"), 56);
  CHECK_EQ(Stat(dy.mp, "dyn_pairs_used"), 56);
  CHECK_EQ(Stat(dy.mp, "dyn_pairs_multi_route"), 0);
  CHECK_EQ(Stat(dy.mp, "dyn_pairs_active"), 0);
  CHECK(Stat(dy.mp, "dyn_longer_route") > 0);
  CHECK(dy.time < single.time);
  // The bottleneck cost does not charge the UPI route for its three hops, so more pairs leave the NTB.
  Overrides bn = Pinned("dynamic_pair");
  bn.push_back(std::make_pair("dynamic_pair_cost", "bottleneck"));
  Result db = Run(bn, AllToAll(MIB / 8));
  CHECK(db.drained);
  CHECK_EQ(Stat(db.mp, "dyn_pairs_chosen"), 56);
  CHECK_EQ(Stat(db.mp, "dyn_pairs_active"), 0);
  CHECK(Stat(db.mp, "dyn_longer_route") > Stat(dy.mp, "dyn_longer_route"));
  CHECK(db.time < single.time);
  std::cout << "all-to-all, bottleneck cost: " << db.time << " cycles, off the shortest route "
            << Stat(db.mp, "dyn_longer_route") << " of 56" << std::endl;
  std::cout << "all-to-all: single route " << single.time << ", static (batch_combined) " << ps.time
            << ", dynamic_pair " << dy.time << " cycles; dynamic pairs off the shortest route "
            << Stat(dy.mp, "dyn_longer_route") << " of 56" << std::endl;
}

}  // namespace

int main() {
  CheckGuards();
  CheckEmptyFabricTakesShortest();
  CheckSameCycleCountsEarlierChoices();
  CheckLiveOccupancy();
  CheckPairKeepsRoute();
  CheckAllToAll();
  return TestSummary("test_dynamic_pair");
}
