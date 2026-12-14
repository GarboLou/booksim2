// Copyright (c) 2026, Jiaqi Lou
// Tests multipath_select = first / ecmp with multipath_adapt (flow or chunk)
// on tests/topo/mesh2_x8: route key 0 is the NTB (one hop), key 1 the root
// ports and UPI (three hops).

#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

#include "test_route_util.hpp"

namespace {

Overrides Base(const char * select) {
  Overrides ov = Pinned(select);
  if(std::string(select) == "planned_shortest") {
    ov.push_back(std::make_pair("planned_shortest_when_bound", "batch_combined"));
    ov.push_back(std::make_pair("planned_shortest_batch_order", "spare_first"));
    ov.push_back(std::make_pair("planned_shortest_plan", "balanced"));
    ov.push_back(std::make_pair("planned_shortest_balanced_nodes", "8"));
  }
  return ov;
}

Overrides Adapt(const char * select, const char * unit, const char * window = "20000") {
  Overrides ov = Base(select);
  ov.push_back(std::make_pair("multipath_adapt", unit));
  ov.push_back(std::make_pair("adapt_window_ns", window));
  return ov;
}

std::vector<booksim::FlowDesc> Four(uint64_t bytes) {     // four senders into one NTB direction
  std::vector<booksim::FlowDesc> f;
  for(int s = 0; s < 4; ++s) f.push_back(Flow(s, s + 4, bytes));
  return f;
}

void CheckGuards() {
  Overrides minr;
  minr.push_back(std::make_pair("multipath_select", "first"));
  CHECK(!Starts(minr));                                        // needs pinned
  CHECK(Starts(Pinned("first")));
  CHECK(Starts(Pinned("ecmp")));
  CHECK(Starts(Adapt("first", "flow")));
  CHECK(Starts(Adapt("ecmp", "chunk")));
  CHECK(Starts(Adapt("planned_shortest", "chunk")));
  {
    // Flow granularity keeps the first route: chunk moves are refused, a decision at issue is not.
    Overrides gf = Adapt("first", "chunk");
    gf.push_back(std::make_pair("multipath_granularity", "flow"));
    CHECK(!Starts(gf));
    gf = Adapt("first", "flow");
    gf.push_back(std::make_pair("multipath_granularity", "flow"));
    CHECK(Starts(gf));
    gf = Adapt("first", "chunk");
    gf.push_back(std::make_pair("multipath_granularity", "packet"));
    CHECK(Starts(gf));
  }
  CHECK(!Starts(Adapt("round_robin", "chunk")));               // no base route per flow
  CHECK(!Starts(Adapt("dynamic_pair", "flow")));
  Overrides ps = Pinned("planned_shortest");                   // the size-aware planner is not a base
  ps.push_back(std::make_pair("multipath_adapt", "flow"));
  CHECK(!Starts(ps));
  CHECK(!Starts(Adapt("first", "period")));
  CHECK(!Starts(With(Adapt("first", "chunk"), "adapt_chunk_bytes", "5000")));     // not a multiple of a request
  CHECK(!Starts(With(Adapt("first", "chunk"), "adapt_window_ns", "0")));
  CHECK(!Starts(With(Adapt("first", "chunk"), "adapt_occ_low", "0.95")));        // above adapt_occ_high
  CHECK(!Starts(With(Adapt("first", "chunk"), "adapt_claim", "all")));
}

// first equals the single-route run; so does ecmp, which has one shortest route here.
void CheckBases() {
  Overrides minr;
  Result single = Run(minr, AllToAll(MIB / 8));
  Result first = Run(Pinned("first"), AllToAll(MIB / 8));
  Result ecmp = Run(Pinned("ecmp"), AllToAll(MIB / 8));
  CHECK(single.drained);
  CHECK(first.drained);
  CHECK(ecmp.drained);
  CHECK_EQ(first.time, single.time);
  CHECK_EQ(ecmp.time, single.time);
  CHECK_EQ(Units(first.mp, 1), 0);
  CHECK_EQ(Stat(ecmp.mp, "ecmp_flows"), 56);
  CHECK_EQ(Stat(ecmp.mp, "ecmp_not_route0"), 0);
}

// Flow mode into an idle fabric: no complete window yet, so no flow moves.
void CheckFlowModeIdleFabric() {
  Result base = Run(Pinned("first"), Four(MIB));
  Result ad = Run(Adapt("first", "flow"), Four(MIB));
  CHECK(base.drained);
  CHECK(ad.drained);
  CHECK_EQ(ad.time, base.time);
  CHECK_EQ(Stat(ad.mp, "adapt_decisions"), 4);
  CHECK_EQ(Stat(ad.mp, "adapt_moves"), 0);
  CHECK(Stat(ad.mp, "adapt_windows") > 0);
}

// Flow mode: a flow issued while four senders hold the NTB at its credit limit
// starts on the UPI route.
void CheckFlowModeMoves() {
  std::vector<booksim::FlowDesc> late(1, Flow(0, 5, MIB));
  Result ad = Run(Adapt("first", "flow"), Four(MIB), late, 100000);
  CHECK(ad.drained);
  CHECK_EQ(Stat(ad.mp, "adapt_decisions"), 5);
  CHECK_EQ(Stat(ad.mp, "adapt_over_high"), 1);
  CHECK_EQ(Stat(ad.mp, "adapt_moves"), 1);
  CHECK_EQ(Stat(ad.mp, "adapt_flows_moved"), 1);
  CHECK(Units(ad.mp, 1) > 0);
  std::cout << "largest link occupancy of a window: " << ad.mp.substr(ad.mp.find("adapt_occ_max"), 30).substr(0, ad.mp.substr(ad.mp.find("adapt_occ_max"), 30).find('\n')) << std::endl;
  Result no = Run(With(With(Adapt("first", "flow"), "adapt_occ_high", "1.0"), "adapt_occ_low", "0.0"), Four(MIB), late, 100000);
  CHECK(no.drained);
  std::cout << "thresholds 1.0 / 0.0: moves " << Stat(no.mp, "adapt_moves") << std::endl;
  // a window far longer than the run: no complete window, no move
  Result lw = Run(Adapt("first", "flow", "1000000000"), Four(MIB), late, 100000);
  CHECK(lw.drained);
  CHECK_EQ(Stat(lw.mp, "adapt_moves"), 0);
}

// Chunk mode: the four senders leave the full NTB at chunk boundaries and
// finish sooner than on the base route alone.
void CheckChunkMode() {
  Result base = Run(Pinned("first"), Four(4 * MIB));
  Result ad = Run(Adapt("first", "chunk"), Four(4 * MIB));
  CHECK(base.drained);
  CHECK(ad.drained);
  CHECK(Stat(ad.mp, "adapt_decisions") > 4);                  // chunk boundaries: 4 MiB / 256 KiB each
  CHECK(Stat(ad.mp, "adapt_moves") > 0);
  CHECK(Stat(ad.mp, "adapt_flows_moved") > 0);
  CHECK(Stat(ad.mp, "adapt_pairs_multi_route") > 0);
  CHECK(Units(ad.mp, 1) > 0);
  CHECK(ad.time < base.time);
  std::cout << "four senders over one NTB, 4 MiB each: base " << base.time << ", per chunk " << ad.time
            << " cycles; moves " << Stat(ad.mp, "adapt_moves") << ", back to route 0 " << Stat(ad.mp, "adapt_moves_to_route0")
            << ", held " << Stat(ad.mp, "adapt_held") << ", refused " << Stat(ad.mp, "adapt_refused")
            << ", no candidate " << Stat(ad.mp, "adapt_no_candidate") << std::endl;
  // adapt_claim = port: a mover claims a whole x8 port, so fewer movers fit.
  Result port = Run(With(Adapt("first", "chunk"), "adapt_claim", "port"), Four(4 * MIB));
  CHECK(port.drained);
  CHECK(Stat(port.mp, "adapt_moves") > 0);
  CHECK(Stat(port.mp, "adapt_moves") <= Stat(ad.mp, "adapt_moves"));
  std::cout << "the same with adapt_claim = port: " << port.time << " cycles; moves " << Stat(port.mp, "adapt_moves")
            << ", refused " << Stat(port.mp, "adapt_refused") << std::endl;
  Result small = Run(With(Adapt("first", "chunk"), "adapt_chunk_bytes", "65536"), Four(4 * MIB));
  CHECK(small.drained);
  CHECK(Stat(small.mp, "adapt_decisions") > Stat(ad.mp, "adapt_decisions"));
}

// With a hold longer than the run a flow moves at most once.
void CheckHold() {
  Result ad = Run(With(Adapt("first", "chunk"), "adapt_hold_windows", "1000000"), Four(4 * MIB));
  CHECK(ad.drained);
  CHECK_EQ(Stat(ad.mp, "adapt_moves"), Stat(ad.mp, "adapt_flows_moved"));
}

// All-to-All from every base drains; the static plan base without a move equals the static plan.
void CheckAllToAll() {
  Overrides minr;
  Result single = Run(minr, AllToAll(MIB));
  Result plan = Run(Base("planned_shortest"), AllToAll(MIB));
  Result pf = Run(Adapt("planned_shortest", "flow"), AllToAll(MIB));
  Result pc = Run(Adapt("planned_shortest", "chunk"), AllToAll(MIB));
  Result fc = Run(Adapt("first", "chunk"), AllToAll(MIB));
  Result ec = Run(Adapt("ecmp", "chunk"), AllToAll(MIB));
  CHECK(single.drained);
  CHECK(plan.drained);
  CHECK(pf.drained);
  CHECK(pc.drained);
  CHECK(fc.drained);
  CHECK(ec.drained);
  CHECK_EQ(pf.time, plan.time);                               // issued together at t = 0: no window, no move
  CHECK_EQ(Stat(pf.mp, "adapt_moves"), 0);
  CHECK(fc.time <= single.time);
  std::cout << "all-to-all 1 MiB: single route " << single.time << ", static plan " << plan.time
            << ", plan + chunk " << pc.time << " (moves " << Stat(pc.mp, "adapt_moves") << ")"
            << ", shortest + chunk " << fc.time << " (moves " << Stat(fc.mp, "adapt_moves") << ")"
            << ", ecmp + chunk " << ec.time << " (moves " << Stat(ec.mp, "adapt_moves") << ")" << std::endl;
}

}  // namespace

int main() {
  CheckGuards();
  CheckBases();
  CheckFlowModeIdleFabric();
  CheckFlowModeMoves();
  CheckChunkMode();
  CheckHold();
  CheckAllToAll();
  return TestSummary("test_adaptive");
}
