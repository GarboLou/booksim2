// Copyright (c) 2026, Jiaqi Lou
// Tests multipath_select = planned_shortest: one route per pair, the shortest
// unless a link on it would carry more planned bytes than the sender's own
// port (the link is then "bound"). Runs on tests/topo/mesh2_x8: every
// cross-socket pair has route key 0 over the NTB (one hop) and key 1 over the
// root ports and UPI (three hops).

#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

#include "test_route_util.hpp"

namespace {

// One ring step: one flow per NTB direction, nothing is bound, and the run
// equals the single-route run.
void CheckRingStep() {
  Overrides minr;                                   // the config's own routing: min, cross_last, cross_once
  Result single = Run(minr, RingStep(MIB));
  Result ps = Run(Pinned("planned_shortest"), RingStep(MIB));
  CHECK(single.drained);
  CHECK(ps.drained);
  CHECK_EQ(ps.time, single.time);
  CHECK_EQ(Units(ps.mp, 1), 0);                     // nothing over UPI
  CHECK(Units(ps.mp, 0) > 0);
  CHECK_EQ(Stat(ps.mp, "ps_longer_route"), 0);
  CHECK_EQ(Stat(ps.mp, "ps_all_bound"), 0);
  CHECK_EQ(Stat(ps.mp, "ps_pairs_chosen"), 8);
  CHECK_EQ(Stat(ps.mp, "ps_residual_load"), 0);
}

// All-to-All: the NTB is bound, so some pairs move to the UPI route and the
// run beats the single route.
void CheckAllToAll() {
  Overrides minr;
  Result single = Run(minr, AllToAll(MIB / 8));
  Result ps = Run(Pinned("planned_shortest"), AllToAll(MIB / 8));
  Result pl = Run(Pinned("planned"), AllToAll(MIB / 8));
  CHECK(single.drained);
  CHECK(ps.drained);
  CHECK(pl.drained);
  CHECK(Units(ps.mp, 1) > 0);                       // the NTB is bound: some pairs take UPI
  CHECK(Stat(ps.mp, "ps_longer_route") > 0);
  CHECK_EQ(Stat(ps.mp, "ps_pairs_chosen"), 56);     // one decision per pair
  CHECK_EQ(Stat(ps.mp, "ps_flows_reused"), 0);
  CHECK(ps.time * 10 < single.time * 7);            // at least 30 % faster than one route
  // Within 20 % of the per-flow planner, not closer: all-bound pairs stay on the NTB.
  CHECK(ps.time * 10 <= pl.time * 12);
  CHECK_EQ(Stat(ps.mp, "ps_residual_load"), 0);
  std::cout << "all-to-all: single route " << single.time << ", planned " << pl.time
            << ", planned_shortest " << ps.time << " cycles; UPI units "
            << Units(pl.mp, 1) << " vs " << Units(ps.mp, 1) << std::endl;
}

// A second flow of a pair while its first one runs keeps the pair's route;
// the per-flow planner (multipath_select = planned) splits the pair.
void CheckPipelinedPair() {
  // A ring step plus a second flow of the cross-socket pair 3->4 at once.
  std::vector<booksim::FlowDesc> f = RingStep(MIB);
  f.push_back(Flow(3, 4, MIB));
  Result ps = Run(Pinned("planned_shortest"), f);
  Result pl = Run(Pinned("planned"), f);
  CHECK(ps.drained);
  CHECK(pl.drained);
  CHECK_EQ(Units(ps.mp, 1), 0);                     // the pair keeps the NTB
  CHECK_EQ(Stat(ps.mp, "ps_flows_reused"), 1);
  CHECK_EQ(Stat(ps.mp, "ps_pairs_chosen"), 8);
  CHECK(Units(pl.mp, 1) > 0);
  CHECK_EQ(Stat(ps.mp, "ps_residual_load"), 0);
  // The second flow arrives while the first still runs (1 MiB over an x8
  // port takes about 82 000 cycles): same route.
  std::vector<booksim::FlowDesc> later;
  later.push_back(Flow(3, 4, MIB));
  Result ps2 = Run(Pinned("planned_shortest"), RingStep(MIB), later, 2000);
  CHECK(ps2.drained);
  CHECK_EQ(Units(ps2.mp, 1), 0);
  CHECK_EQ(Stat(ps2.mp, "ps_flows_reused"), 1);
  CHECK_EQ(Stat(ps2.mp, "ps_residual_load"), 0);
  // Once the pair's flows are done, its next flow decides again.
  Result ps3 = Run(Pinned("planned_shortest"), RingStep(MIB), later, 200000);
  CHECK(ps3.drained);
  CHECK_EQ(Stat(ps3.mp, "ps_pairs_chosen"), 9);
  CHECK_EQ(Stat(ps3.mp, "ps_flows_reused"), 0);
  CHECK_EQ(Units(ps3.mp, 1), 0);
}

void CheckConfigGuard() {
  CHECK(Starts(Pinned("planned_shortest")));
  // planned_shortest counts remaining bytes, so a fixed planned size is refused.
  CHECK(!Starts(With(Pinned("planned_shortest"), "multipath_planned_bytes", "4096")));
  // Refused with a path set of shortest routes only, and with a routing
  // function under which the sender chooses no route.
  CHECK(!Starts(With(Pinned("planned_shortest"), "pcinet_path_stretch", "-1")));
  CHECK(!Starts(With(Pinned("planned_shortest"), "pcinet_route_filter", "none")));
  Overrides min_routing;
  min_routing.push_back(std::make_pair("multipath_select", "planned_shortest"));
  CHECK(!Starts(min_routing));
  CHECK(Starts(With(Pinned("planned_shortest"), "pcinet_path_stretch", "0")));
  // A fabric without NTB links has one route per pair and is accepted without a route filter.
  {
    Overrides tree = With(With(Pinned("planned_shortest"), "pcinet_route_filter", "none"),
                          "network_file", "tests/topo/tree2_x8.txt");
    CHECK(Starts(tree));
  }
  // Loop-free admission may move a request to another path, which would
  // split a pinned pair: refused. Other selectors run with it.
  CHECK(!Starts(With(Pinned("planned_shortest"), "pcinet_deadlock_avoidance", "loopfree")));
  CHECK(Starts(With(Pinned("planned"), "pcinet_deadlock_avoidance", "loopfree")));
}

// GPUs 0..3 each send one block to each of GPUs 4..7. The NTB takes the first
// sender's blocks and the UPI route the second's; the other two senders find
// both routes bound and stay on the shortest route.
void CheckAllBoundStaysShortest() {
  std::vector<booksim::FlowDesc> f;
  for(int s = 0; s < 4; ++s)
    for(int d = 4; d < 8; ++d) f.push_back(Flow(s, d, MIB / 4));
  Result ps = Run(Pinned("planned_shortest"), f);
  CHECK(ps.drained);
  CHECK_EQ(Stat(ps.mp, "ps_pairs_chosen"), 16);
  CHECK_EQ(Stat(ps.mp, "ps_longer_route"), 4);      // one sender's blocks over UPI
  CHECK_EQ(Stat(ps.mp, "ps_all_bound"), 8);         // two senders found every route bound
  const long long per_flow = (long long)(MIB / 4 / 4096);   // 4 KiB requests per block
  CHECK_EQ(Units(ps.mp, 1), 4 * per_flow);          // only the four moved pairs use UPI
  CHECK_EQ(Units(ps.mp, 0), 12 * per_flow);         // the eight all-bound pairs stayed on the NTB
  CHECK_EQ(Stat(ps.mp, "ps_pairs_multi_route"), 0);
  CHECK_EQ(Stat(ps.mp, "ps_residual_load"), 0);
}

// planned_shortest_when_bound = min_bottleneck on the same traffic: the two
// all-bound senders compare the busiest links, so their blocks alternate
// between the NTB and UPI. Eight pairs take UPI instead of four.
void CheckMinBottleneck() {
  std::vector<booksim::FlowDesc> f;
  for(int s = 0; s < 4; ++s)
    for(int d = 4; d < 8; ++d) f.push_back(Flow(s, d, MIB / 4));
  Result b = Run(With(Pinned("planned_shortest"), "planned_shortest_when_bound", "min_bottleneck"), f);
  CHECK(b.drained);
  CHECK_EQ(Stat(b.mp, "ps_pairs_chosen"), 16);
  CHECK_EQ(Stat(b.mp, "ps_all_bound"), 8);
  CHECK_EQ(Stat(b.mp, "ps_longer_route"), 8);
  const long long per_flow = (long long)(MIB / 4 / 4096);
  CHECK_EQ(Units(b.mp, 1), 8 * per_flow);
  CHECK_EQ(Units(b.mp, 0), 8 * per_flow);
  CHECK_EQ(Stat(b.mp, "ps_pairs_multi_route"), 0);
  CHECK_EQ(Stat(b.mp, "ps_residual_load"), 0);
  // With nothing bound both rules are the shortest route: one ring step.
  Result ring = Run(With(Pinned("planned_shortest"), "planned_shortest_when_bound", "min_bottleneck"), RingStep(MIB));
  Result single = Run(Overrides(), RingStep(MIB));
  CHECK_EQ(ring.time, single.time);
  CHECK_EQ(Stat(ring.mp, "ps_longer_route"), 0);
  CHECK(!Starts(With(Pinned("planned_shortest"), "planned_shortest_when_bound", "nonsense")));
}

// pcinet_pinned_first = min_route on tests/topo/torus4_x8, where some pairs
// have two routes of the same length: with every flow on key 0
// (multipath_background_from = 0) the pinned run equals the single-route run.
void CheckMinRouteFirst() {
  const char * torus = "tests/topo/torus4_x8.cfg";
  const std::vector<booksim::FlowDesc> none;
  Overrides key0;
  key0.push_back(std::make_pair("routing_function", "pinned"));
  key0.push_back(std::make_pair("pcinet_path_stretch", "8"));
  key0.push_back(std::make_pair("pcinet_pinned_first", "min_route"));
  key0.push_back(std::make_pair("multipath_select", "round_robin"));
  key0.push_back(std::make_pair("multipath_background_from", "0"));
  Result single = Run(Overrides(), AllToAll(MIB / 8), none, 0, torus);
  Result pinned = Run(key0, AllToAll(MIB / 8), none, 0, torus);
  CHECK(single.drained);
  CHECK(pinned.drained);
  CHECK_EQ(pinned.time, single.time);
  Overrides ps;
  ps.push_back(std::make_pair("routing_function", "pinned"));
  ps.push_back(std::make_pair("pcinet_path_stretch", "8"));
  ps.push_back(std::make_pair("pcinet_pinned_first", "min_route"));
  ps.push_back(std::make_pair("multipath_select", "planned_shortest"));
  Result ring_single = Run(Overrides(), RingStep(MIB), none, 0, torus);
  Result ring_ps = Run(ps, RingStep(MIB), none, 0, torus);
  CHECK_EQ(ring_ps.time, ring_single.time);
  CHECK_EQ(Stat(ring_ps.mp, "ps_longer_route"), 0);
  std::cout << "torus4_x8 all-to-all: single route " << single.time << ", pinned key 0 (min_route) "
            << pinned.time << " cycles" << std::endl;
}

Overrides Aligned(const char * when_bound) {
  Overrides ov;
  ov.push_back(std::make_pair("routing_function", "pinned"));
  ov.push_back(std::make_pair("pcinet_path_stretch", "8"));
  ov.push_back(std::make_pair("pcinet_pinned_first", "min_route"));
  ov.push_back(std::make_pair("multipath_select", "planned_shortest"));
  ov.push_back(std::make_pair("planned_shortest_when_bound", when_bound));
  return ov;
}

// planned_shortest_when_bound = batch_relieve: flows issued in one cycle are
// planned together; a pair leaves its shortest route only for an alternative
// with spare capacity, and the plan is kept only if the busiest link ends less loaded.
void CheckBatchRelieve() {
  const std::vector<booksim::FlowDesc> none;
  // Gain: on the two-switch mesh the NTB is bound and the UPI route idle, so pairs move.
  Result single = Run(Overrides(), AllToAll(MIB / 8));
  Result d = Run(Aligned("batch_relieve"), AllToAll(MIB / 8));
  CHECK(d.drained);
  CHECK_EQ(Stat(d.mp, "ps_batches"), 1);            // one issue wave, one plan
  CHECK_EQ(Stat(d.mp, "ps_batch_pairs_max"), 56);
  CHECK_EQ(Stat(d.mp, "ps_pairs_chosen"), 56);
  CHECK(Stat(d.mp, "ps_batch_moves") > 0);
  CHECK_EQ(Stat(d.mp, "ps_batch_moves"), Stat(d.mp, "ps_longer_route"));
  CHECK_EQ(Stat(d.mp, "ps_guard_reverts"), 0);
  CHECK(d.time * 10 < single.time * 7);             // at least 30 % faster than the single route
  CHECK_EQ(Stat(d.mp, "ps_pairs_multi_route"), 0);
  CHECK_EQ(Stat(d.mp, "ps_residual_load"), 0);

  // Nothing to gain: on the four-switch mesh every alternative crosses the
  // sender's root port, which its same-socket traffic already fills.
  // batch_relieve moves no pair; min_bottleneck does.
  const char * mesh4 = "tests/topo/mesh4_x8.cfg";
  std::vector<booksim::FlowDesc> a16;
  for(int a = 0; a < 16; ++a)
    for(int b = 0; b < 16; ++b)
      if(a != b) a16.push_back(Flow(a, b, MIB / 16));
  Result single4 = Run(Overrides(), a16, none, 0, mesh4);
  Result d4 = Run(Aligned("batch_relieve"), a16, none, 0, mesh4);
  Result b4 = Run(Aligned("min_bottleneck"), a16, none, 0, mesh4);
  CHECK(single4.drained && d4.drained && b4.drained);
  CHECK_EQ(Stat(d4.mp, "ps_batch_moves"), 0);
  CHECK_EQ(Stat(d4.mp, "ps_longer_route"), 0);
  CHECK_EQ(d4.time, single4.time);
  CHECK(Stat(b4.mp, "ps_longer_route") > 0);
  std::cout << "mesh4_x8 all-to-all: single route " << single4.time << ", rule B " << b4.time
            << ", rule D " << d4.time << " cycles" << std::endl;

  // Guard: 4 -> 0 (8 blocks) is the busiest link and not bound. The NTB is
  // bound for 1 -> 5, but moving it leaves the busiest link as loaded as
  // before, so the move is dropped.
  std::vector<booksim::FlowDesc> g;
  g.push_back(Flow(4, 0, 8 * MIB / 8));
  g.push_back(Flow(0, 4, 4 * MIB / 8));
  g.push_back(Flow(1, 5, MIB / 8));
  Result guard = Run(Aligned("batch_relieve"), g);
  CHECK(guard.drained);
  CHECK_EQ(Stat(guard.mp, "ps_guard_reverts"), 1);
  CHECK_EQ(Stat(guard.mp, "ps_batch_moves"), 0);
  CHECK_EQ(Stat(guard.mp, "ps_longer_route"), 0);
  CHECK_EQ(Units(guard.mp, 1), 0);
  // Without the big flow the same move lowers the busiest link and is kept.
  std::vector<booksim::FlowDesc> g2(g.begin() + 1, g.end());
  Result kept = Run(Aligned("batch_relieve"), g2);
  CHECK_EQ(Stat(kept.mp, "ps_guard_reverts"), 0);
  CHECK_EQ(Stat(kept.mp, "ps_batch_moves"), 1);

  // A later flow of a pair that still has a flow running follows the pair's route.
  std::vector<booksim::FlowDesc> later;
  later.push_back(Flow(3, 4, MIB));
  Result pin = Run(Aligned("batch_relieve"), RingStep(MIB), later, 2000);
  CHECK(pin.drained);
  CHECK_EQ(Stat(pin.mp, "ps_flows_reused"), 1);
  CHECK_EQ(Stat(pin.mp, "ps_pairs_chosen"), 8);
  CHECK_EQ(Stat(pin.mp, "ps_pairs_multi_route"), 0);
  CHECK_EQ(Stat(pin.mp, "ps_residual_load"), 0);
  Result ring_single = Run(Overrides(), RingStep(MIB));
  Result ring_d = Run(Aligned("batch_relieve"), RingStep(MIB));
  CHECK_EQ(ring_d.time, ring_single.time);          // nothing bound: the single route
}

// batch_minmax relieves only the busiest link, onto links that end no higher
// than it: it gains on the two-switch mesh and moves nothing on the four-switch one.
void CheckBatchMinmax() {
  const std::vector<booksim::FlowDesc> none;
  Result single = Run(Overrides(), AllToAll(MIB / 8));
  Result m = Run(Aligned("batch_minmax"), AllToAll(MIB / 8));
  CHECK(m.drained);
  CHECK(Stat(m.mp, "ps_batch_moves") > 0);
  CHECK(m.time * 10 < single.time * 7);
  CHECK_EQ(Stat(m.mp, "ps_residual_load"), 0);
  const char * mesh4 = "tests/topo/mesh4_x8.cfg";
  std::vector<booksim::FlowDesc> a16;
  for(int a = 0; a < 16; ++a)
    for(int b = 0; b < 16; ++b)
      if(a != b) a16.push_back(Flow(a, b, MIB / 16));
  Result single4 = Run(Overrides(), a16, none, 0, mesh4);
  Result m4 = Run(Aligned("batch_minmax"), a16, none, 0, mesh4);
  CHECK_EQ(Stat(m4.mp, "ps_batch_moves"), 0);
  CHECK_EQ(m4.time, single4.time);
}

// batch_combined gains where batch_relieve and batch_minmax gain and moves
// nothing on the four-switch mesh. With planned_shortest_bound_slack_bytes an
// excess of a few bytes is not an overload.
void CheckBatchCombined() {
  const std::vector<booksim::FlowDesc> none;
  Result single = Run(Overrides(), AllToAll(MIB / 8));
  Result d2 = Run(Aligned("batch_minmax"), AllToAll(MIB / 8));
  Result d3 = Run(Aligned("batch_combined"), AllToAll(MIB / 8));
  Result d3any = Run(With(Aligned("batch_combined"), "planned_shortest_batch_moves", "any"), AllToAll(MIB / 8));
  CHECK(d3.drained && d3any.drained);
  CHECK(Stat(d3.mp, "ps_batch_moves") > 0);
  CHECK(d3.time * 10 < single.time * 7);
  CHECK(d3.time <= d2.time + d2.time / 50);         // on this fabric the busiest link is the only bound one
  CHECK_EQ(Stat(d3.mp, "ps_guard_reverts"), 0);
  CHECK_EQ(Stat(d3.mp, "ps_residual_load"), 0);
  CHECK_EQ(Stat(d3any.mp, "ps_residual_load"), 0);
  CHECK_EQ(Stat(d3any.mp, "ps_pairs_multi_route"), 0);
  const char * mesh4 = "tests/topo/mesh4_x8.cfg";
  std::vector<booksim::FlowDesc> a16;
  for(int a = 0; a < 16; ++a)
    for(int b = 0; b < 16; ++b)
      if(a != b) a16.push_back(Flow(a, b, MIB / 16));
  Result single4 = Run(Overrides(), a16, none, 0, mesh4);
  Result d34 = Run(Aligned("batch_combined"), a16, none, 0, mesh4);
  CHECK_EQ(Stat(d34.mp, "ps_batch_moves"), 0);
  CHECK_EQ(d34.time, single4.time);
  CHECK(!Starts(With(Aligned("batch_relieve"), "planned_shortest_batch_moves", "any")));

  // Slack: the NTB carries 4 bytes more than the port of 1 -> 5. Without
  // slack it is bound for that pair; with one request of slack nothing moves.
  // The block 0 -> 2 keeps the NTB unbound for 0 -> 4.
  std::vector<booksim::FlowDesc> f;
  f.push_back(Flow(1, 5, MIB / 8));
  f.push_back(Flow(0, 4, 4));
  f.push_back(Flow(0, 2, MIB / 8));
  for(int m = 0; m < 3; ++m) {
    const char * mode = m == 0 ? "batch_relieve" : (m == 1 ? "batch_minmax" : "batch_combined");
    Result tight = Run(Aligned(mode), f);
    Result slack = Run(With(Aligned(mode), "planned_shortest_bound_slack_bytes", "4096"), f);
    CHECK(tight.drained && slack.drained);
    CHECK_EQ(Stat(slack.mp, "ps_batch_moves"), 0);
    CHECK_EQ(Stat(slack.mp, "ps_longer_route"), 0);
    if(m != 1) CHECK_EQ(Stat(tight.mp, "ps_batch_moves"), 1);   // the spare-capacity test moves the 4-byte "overload"
  }
}

// No pair is pinned to two routes while its flows overlap.
void CheckOneRoutePerPair() {
  Result a2a = Run(Pinned("planned_shortest"), AllToAll(MIB / 8));
  CHECK_EQ(Stat(a2a.mp, "ps_pairs_used"), 56);
  CHECK_EQ(Stat(a2a.mp, "ps_pairs_multi_route"), 0);
  std::vector<booksim::FlowDesc> f = RingStep(MIB);
  f.push_back(Flow(3, 4, MIB));
  Result pipe = Run(Pinned("planned_shortest"), f);
  CHECK_EQ(Stat(pipe.mp, "ps_pairs_used"), 8);
  CHECK_EQ(Stat(pipe.mp, "ps_pairs_multi_route"), 0);
}

}  // namespace

int main() {
  CheckRingStep();
  CheckAllToAll();
  CheckPipelinedPair();
  CheckConfigGuard();
  CheckOneRoutePerPair();
  CheckAllBoundStaysShortest();
  CheckMinBottleneck();
  CheckMinRouteFirst();
  CheckBatchRelieve();
  CheckBatchMinmax();
  CheckBatchCombined();
  return TestSummary("test_planned_shortest");
}
