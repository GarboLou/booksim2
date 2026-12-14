// Copyright (c) 2026, Jiaqi Lou
// Tests planned_shortest_plan = balanced: every pair's route is planned once
// on a balanced All-to-All among the planned nodes and kept for the run,
// whatever the flow sizes. Runs on tests/topo/mesh2_x8 (route key 0 is the NTB,
// key 1 the root ports and UPI).

#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

#include "test_route_util.hpp"

namespace {

Overrides Liana(bool balanced, const char * nodes = "8"   /* node 8 is the placeholder of the topology file */) {
  Overrides ov = Pinned("planned_shortest");
  ov.push_back(std::make_pair("planned_shortest_when_bound", "batch_combined"));
  if(balanced) {
    ov.push_back(std::make_pair("planned_shortest_plan", "balanced"));
    ov.push_back(std::make_pair("planned_shortest_balanced_order", "ascending"));
    ov.push_back(std::make_pair("planned_shortest_balanced_nodes", nodes));
  }
  return ov;
}

// Every pair once; receiver `hot` gets 8x the bytes of the others.
std::vector<booksim::FlowDesc> Skewed(uint64_t bytes, int hot) {
  std::vector<booksim::FlowDesc> f;
  for(int s = 0; s < 8; ++s)
    for(int d = 0; d < 8; ++d)
      if(s != d) f.push_back(Flow(s, d, d == hot ? 8 * bytes : bytes));
  return f;
}

// A balanced All-to-All gets the routes and the time of the actual-size planner.
void CheckBalancedEqualsActual() {
  Result act = Run(Liana(false), AllToAll(MIB / 8));
  Result bal = Run(Liana(true), AllToAll(MIB / 8));
  CHECK(act.drained);
  CHECK(bal.drained);
  CHECK_EQ(bal.time, act.time);
  CHECK(UnitsByKey(bal.mp) == UnitsByKey(act.mp));
  CHECK(Units(bal.mp, 1) > 0);
  CHECK_EQ(Stat(bal.mp, "ps_bal_nodes"), 8);
  CHECK_EQ(Stat(bal.mp, "ps_bal_pairs"), 56);
  CHECK_EQ(Stat(bal.mp, "ps_bal_longer_route"), Stat(act.mp, "ps_longer_route"));
  CHECK_EQ(Stat(bal.mp, "ps_bal_flows_unplanned"), 0);
  CHECK_EQ(Stat(bal.mp, "ps_residual_load"), 0);
}

// A skewed All-to-All issued twice: one planning pass, the balanced plan's moved
// pairs whatever the sizes, no pair on two routes.
void CheckSkewedKeepsThePlan() {
  Result uni = Run(Liana(true), AllToAll(MIB / 8));
  const long long moved = Stat(uni.mp, "ps_bal_longer_route");
  CHECK(moved > 0);
  for(int hot = 0; hot < 8; hot += 5) {             // hot receiver 0, then 5: the plan must not notice
    Result bal = Run(Liana(true), Skewed(MIB / 16, hot), Skewed(MIB / 16, 7 - hot), 20000);
    CHECK(bal.drained);
    CHECK_EQ(Stat(bal.mp, "ps_batches"), 1);        // the one plan
    CHECK_EQ(Stat(bal.mp, "ps_bal_longer_route"), moved);
    CHECK_EQ(Stat(bal.mp, "ps_bal_flows"), 112);
    CHECK_EQ(Stat(bal.mp, "ps_bal_flows_longer"), 2 * moved);   // both flows of every moved pair
    CHECK_EQ(Stat(bal.mp, "ps_pairs_used"), 56);
    CHECK_EQ(Stat(bal.mp, "ps_pairs_multi_route"), 0);
    CHECK_EQ(Stat(bal.mp, "ps_residual_load"), 0);
  }
  Result act = Run(Liana(false), Skewed(MIB / 16, 0), Skewed(MIB / 16, 7), 20000);
  CHECK(act.drained);
  std::cout << "skewed x2: balanced plan moves " << moved << " pairs; actual-size planner "
            << Stat(act.mp, "ps_longer_route") << " decisions off the shortest route in "
            << Stat(act.mp, "ps_batches") << " passes, " << Stat(act.mp, "ps_pairs_multi_route")
            << " pairs on two routes" << std::endl;
}

// A plan over one socket only: every cross-socket flow is unplanned and takes route 0.
void CheckOutsideThePlan() {
  Result bal = Run(Liana(true, "4"), AllToAll(MIB / 8));   // nodes 0..3 = socket 0
  CHECK(bal.drained);
  CHECK_EQ(Stat(bal.mp, "ps_bal_nodes"), 4);
  CHECK_EQ(Stat(bal.mp, "ps_bal_pairs"), 12);
  CHECK_EQ(Stat(bal.mp, "ps_bal_flows_unplanned"), 44);
  CHECK_EQ(Units(bal.mp, 1), 0);                    // every cross-socket flow on route 0
  Overrides minr;
  Result single = Run(minr, AllToAll(MIB / 8));
  CHECK_EQ(bal.time, single.time);
}

// True if the engine does not start with these overrides.
bool Refused(const Overrides & ov) {
  return !Starts(ov, true);
}

void CheckGuards() {
  Overrides ov = Pinned("planned_shortest");        // first_unbound: no batch rule
  ov.push_back(std::make_pair("planned_shortest_plan", "balanced"));
  CHECK(Refused(ov));
  Overrides dyn = Pinned("dynamic_pair");
  dyn.push_back(std::make_pair("planned_shortest_plan", "balanced"));
  CHECK(Refused(dyn));
  CHECK(!Refused(Liana(true)));
}

}  // namespace

int main() {
  CheckBalancedEqualsActual();
  CheckSkewedKeepsThePlan();
  CheckOutsideThePlan();
  CheckGuards();
  return TestSummary("test_balanced_plan");
}
