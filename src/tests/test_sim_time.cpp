// Copyright (c) 2026, Jiaqi Lou
// The simulation clock is 64-bit: past 2^31 cycles (2.1 s at 1 ns per cycle)
// the clock, a flow's completion time and its CSV row all stay correct.
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>
#include "test_route_util.hpp"   // Overrides, Flow

namespace {

int g_received = 0;
void OnRecv(booksim::FlowId, void *, uint64_t, void *) { ++g_received; }

// Steps the engine until it is idle; false if it does not drain within the bound.
bool Drain(booksim::Engine * e) {
  for(uint64_t i = 0; i < 5000000 && !e->IsIdle(); ++i) e->Step();
  return e->IsIdle();
}

// The last t_done column of a flow CSV.
long long LastDone(const std::string & csv) {
  // header: flow,src,dst,bytes,packets,t_inject,t_sent,t_done,...
  size_t nl = csv.rfind('\n', csv.size() - 2);
  std::string row = csv.substr(nl == std::string::npos ? 0 : nl + 1);
  std::vector<std::string> cols;
  std::string cur;
  for(size_t i = 0; i < row.size(); ++i) {
    if(row[i] == ',') { cols.push_back(cur); cur.clear(); }
    else if(row[i] != '\n') cur += row[i];
  }
  cols.push_back(cur);
  return cols.size() > 7 ? atoll(cols[7].c_str()) : -1;
}

}  // namespace

int main() {
  const char * cfg = "tests/topo/dual2C_ntb.cfg";
  const long long two31 = 2147483648LL;

  // Reference run from time 0.
  long long ref_done = -1;
  {
    QuietCout quiet;
    booksim::Engine * e = booksim::Engine::Create(cfg, Overrides());
    CHECK(e != NULL);
    if(!e) return TestSummary("test_sim_time");
    std::ostringstream csv;
    e->SetFlowCsv(&csv);
    e->SetOnRecvComplete(&OnRecv, NULL);
    booksim::FlowDesc d = Flow(0, 5, 65536);
    e->InjectFlow(d);
    CHECK(Drain(e));
    ref_done = LastDone(csv.str());
    CHECK(ref_done > 0);
    delete e;
  }

  {
    QuietCout quiet;
    booksim::Engine * e = booksim::Engine::Create(cfg, Overrides());
    CHECK(e != NULL);
    if(!e) return TestSummary("test_sim_time");
    std::ostringstream csv;
    e->SetFlowCsv(&csv);
    e->SetOnRecvComplete(&OnRecv, NULL);
    g_received = 0;

    // Jump past 2^31 while idle.
    e->AdvanceTo((uint64_t)two31 + 12345);
    CHECK_EQ((long long)e->Time(), two31 + 12345);

    uint64_t before = e->Time();
    e->Step();
    CHECK_EQ((long long)e->Time(), (long long)before + 1);

    // A flow there has the same latency as from time 0.
    booksim::FlowDesc d = Flow(0, 5, 65536);
    uint64_t t0 = e->Time();
    e->InjectFlow(d);
    CHECK(Drain(e));
    CHECK_EQ(g_received, 1);
    CHECK(e->FlowsOutstanding() == 0);
    long long done = LastDone(csv.str());
    CHECK(done > two31);
    CHECK_EQ(done - (long long)t0, ref_done);

    // Far beyond 2^32 as well.
    e->AdvanceTo(10000000000ULL);
    CHECK_EQ((long long)e->Time(), 10000000000LL);
    e->InjectFlow(d);
    CHECK(Drain(e));
    CHECK_EQ(g_received, 2);
    CHECK(LastDone(csv.str()) > 10000000000LL);
    delete e;
  }
  // Age priorities ("age", "local_age") are 64-bit like the clock: a flow has
  // the same latency past 2^31 and at 10^10 as from cycle 0.
  const char * modes[2] = { "age", "local_age" };
  for(int m = 0; m < 2; ++m) {
    Overrides ov;
    ov.push_back(std::make_pair("priority", modes[m]));
    long long ref = -1;
    for(int pass = 0; pass < 3; ++pass) {
      QuietCout quiet;
      booksim::Engine * e = booksim::Engine::Create(cfg, ov);
      CHECK(e != NULL);
      if(!e) break;
      std::ostringstream csv;
      e->SetFlowCsv(&csv);
      e->SetOnRecvComplete(&OnRecv, NULL);
      const uint64_t start = pass == 0 ? 0 : (pass == 1 ? (uint64_t)two31 + 777 : 10000000000ULL);
      if(start) e->AdvanceTo(start);
      // two flows into one destination so that arbitration compares ages
      booksim::FlowDesc d = Flow(0, 5, 65536);
      booksim::FlowDesc d2 = d; d2.src = 1;
      e->InjectFlow(d);
      e->InjectFlow(d2);
      CHECK(Drain(e));
      long long done = LastDone(csv.str()) - (long long)start;
      if(pass == 0) ref = done; else CHECK_EQ(done, ref);
      CHECK(done > 0);
      delete e;
    }
  }
  return TestSummary("test_sim_time");
}
