// Copyright (c) 2026, Jiaqi Lou
// Read flows (pcie_class 4): the destination pulls the bytes with header-only
// Non-Posted requests and the source answers each with Completions.
// Runs on tests/topo/torus4_x8 (64 B flits, MPS 256: a full completion is
// 5 flits, a request 1).

#include <map>
#include <set>

#include "test_route_util.hpp"

namespace {

const char * TORUS = "tests/topo/torus4_x8.cfg";
const int kRead = 4;

booksim::FlowDesc Read(int src, int dst, uint64_t bytes) {
  booksim::FlowDesc f = Flow(src, dst, bytes);
  f.pcie_class = kRead;
  return f;
}

struct Done { std::vector<uint64_t> sent, recv; };

void OnSent(booksim::FlowId, void * user, uint64_t time, void * ctx) {
  static_cast<Done *>(ctx)->sent[(size_t)(uintptr_t)user] = time;
}
void OnRecv(booksim::FlowId, void * user, uint64_t time, void * ctx) {
  static_cast<Done *>(ctx)->recv[(size_t)(uintptr_t)user] = time;
}

struct Out {
  uint64_t time;
  bool drained, credits_idle;
  Done done;                                   // per flow, in the order given
  std::string stats, mp, csv;
  std::vector<booksim::Engine::LinkCount> links;
  Out() : time(0), drained(false), credits_idle(false) {}
  long long N(const char * key) const { return Stat(stats, key); }
  uint64_t Link(const char * kind, int src, int dst) const {
    for(size_t i = 0; i < links.size(); ++i) {
      if(links[i].kind == kind && links[i].src == src && links[i].dst == dst) return links[i].flits;
    }
    return 0;
  }
};

Out Go(const Overrides & ov, std::vector<booksim::FlowDesc> flows) {
  Out o;
  std::ostringstream stats, mp, csv;
  {
    QuietCout quiet;
    booksim::Engine * e = booksim::Engine::Create(TORUS, ov);
    if(!e) return o;
    o.done.sent.assign(flows.size(), 0);
    o.done.recv.assign(flows.size(), 0);
    e->SetOnSendComplete(OnSent, &o.done);
    e->SetOnRecvComplete(OnRecv, &o.done);
    e->SetFlowCsv(&csv);
    for(size_t i = 0; i < flows.size(); ++i) {
      flows[i].user = (void *)(uintptr_t)i;
      e->InjectFlow(flows[i]);
    }
    for(uint64_t i = 0; i < 50000000 && !e->IsIdle(); ++i) e->Step();
    o.time = e->Time();
    o.drained = e->IsIdle() && e->FlowsOutstanding() == 0;
    o.credits_idle = e->PcieCreditsIdle();
    e->DumpPacketStats(stats);
    e->DumpMultipathStats(mp);
    e->LinkCounts(o.links);
    e->SetFlowCsv(NULL);
    delete e;
  }
  o.stats = stats.str();
  o.mp = mp.str();
  o.csv = csv.str();
  return o;
}

Out Go(const Overrides & ov, const booksim::FlowDesc & f) {
  return Go(ov, std::vector<booksim::FlowDesc>(1, f));
}

// The `packets` column of the only row of a one-flow CSV.
long long CsvPackets(const std::string & csv) {
  size_t p = csv.find('\n');
  if(p == std::string::npos) return -1;
  std::istringstream row(csv.substr(p + 1));
  std::string cell;
  for(int i = 0; i < 5; ++i) if(!std::getline(row, cell, ',')) return -1;
  return atoll(cell.c_str());
}

Overrides Opt(const char * k1 = NULL, const char * v1 = NULL,
              const char * k2 = NULL, const char * v2 = NULL) {
  Overrides ov;
  if(k1) ov.push_back(std::make_pair(k1, v1));
  if(k2) ov.push_back(std::make_pair(k2, v2));
  return ov;
}

std::vector<booksim::FlowDesc> AllToAllOf(uint64_t bytes, int cls) {
  std::vector<booksim::FlowDesc> f = AllToAll(bytes);
  for(size_t i = 0; i < f.size(); ++i) f[i].pcie_class = cls;
  return f;
}

// A read carries the same data TLPs as the write, plus its requests, and
// starts one request trip later.
void CheckOneRead() {
  const Out w = Go(Opt(), Flow(0, 5, MIB));
  const Out r = Go(Opt(), Read(0, 5, MIB));
  CHECK(w.drained && r.drained);
  CHECK(r.credits_idle);
  CHECK_EQ(w.N("tlp_count"), 4096);
  CHECK_EQ(w.N("read_flows"), -1);                    // a run without reads prints no read lines
  CHECK_EQ(r.N("read_flows"), 1);
  CHECK_EQ(r.N("read_requests"), 256);                // 1 MiB / 4096
  CHECK_EQ(r.N("tlp_count"), 4096 + 256);
  CHECK_EQ(r.N("read_open_max"), 32);
  CHECK(r.time > w.time);
  CHECK(r.time < w.time + 1000);                      // the first request's trip, not more
  CHECK(r.done.sent[0] > 0 && r.done.sent[0] < r.done.recv[0]);
  // The requester's link carries the requests only, the source's link the completions only.
  CHECK_EQ(r.Link("node_to_switch", 5, 2), 256u);
  CHECK_EQ(r.Link("switch_to_node", 0, 0), 256u);
  CHECK_EQ(r.Link("node_to_switch", 0, 0), 4096u * 5u);
  CHECK_EQ(r.Link("switch_to_node", 2, 5), 4096u * 5u);
}

// A completion never spans two requests; the last request and the last
// completion carry the rest.
void CheckSizes() {
  const uint64_t bytes[] = { 1, 255, 256, 257, 4095, 4096, 4097, 10000, 65536 + 7 };
  const int mrrs[] = { 128, 512, 600, 4096 };
  for(size_t m = 0; m < sizeof(mrrs) / sizeof(mrrs[0]); ++m) {
    std::ostringstream v; v << mrrs[m];
    for(size_t b = 0; b < sizeof(bytes) / sizeof(bytes[0]); ++b) {
      const Out r = Go(Opt("pcie_mrrs", v.str().c_str()), Read(1, 6, bytes[b]));
      const uint64_t full = bytes[b] / mrrs[m], rest = bytes[b] % mrrs[m];
      const uint64_t reqs = full + (rest ? 1 : 0);
      const uint64_t pkts = full * ((mrrs[m] + 255) / 256) + (rest + 255) / 256;
      CHECK(r.drained && r.credits_idle);
      CHECK_EQ(r.N("read_requests"), (long long)reqs);
      CHECK_EQ(CsvPackets(r.csv), (long long)pkts);
      CHECK_EQ(r.N("tlp_count"), (long long)(reqs + pkts));
      CHECK_EQ(r.Link("node_to_switch", 6, 3), reqs);
    }
  }
}

// With one tag the requester waits for a request's last completion before it asks again.
void CheckTags() {
  const Out t1  = Go(Opt("pcie_read_tags", "1"), Read(0, 5, MIB));
  const Out t2  = Go(Opt("pcie_read_tags", "2"), Read(0, 5, MIB));
  const Out t32 = Go(Opt(), Read(0, 5, MIB));
  const Out t0  = Go(Opt("pcie_read_tags", "0"), Read(0, 5, MIB));
  CHECK(t1.drained && t2.drained && t32.drained && t0.drained);
  CHECK_EQ(t1.N("read_open_max"), 1);
  CHECK_EQ(t2.N("read_open_max"), 2);
  CHECK(t0.N("read_open_max") > 32);
  CHECK(t1.N("read_tag_wait_cycles") > 0);
  CHECK(t1.time > t32.time + 255 * 200);              // a request trip per request, at least
  CHECK(t2.time < t1.time);
  CHECK(t32.time <= t2.time);
  CHECK(t0.time <= t32.time);
  CHECK(t1.credits_idle && t0.credits_idle);
}

// A request's round trip is measured by its tag and includes pcie_completer_delay_ns.
void CheckTagsAndCompleterDelay() {
  // One tag, one 256 B completion per request: the run is one round trip after the other.
  Overrides one = Opt("pcie_read_tags", "1", "pcie_mrrs", "256");
  const Out a = Go(one, Read(0, 5, 65536));
  CHECK(a.drained && a.credits_idle);
  CHECK_EQ(a.N("read_requests"), 256);
  CHECK_EQ(a.N("read_rtt_max"), a.N("read_rtt_mean"));          // every round trip the same
  CHECK(a.N("read_rtt_mean") > 2 * a.N("read_req_lat_max") - 20);   // request out, data back
  CHECK(a.time >= 256 * (uint64_t)a.N("read_rtt_mean"));
  CHECK(a.time <= 256 * (uint64_t)(a.N("read_rtt_mean") + 2));
  // The completer delay adds to every round trip, cycle for cycle.
  const Out d = Go(With(one, "pcie_completer_delay_ns", "500"), Read(0, 5, 65536));
  CHECK(d.drained && d.credits_idle);
  CHECK_EQ(d.N("read_rtt_mean"), a.N("read_rtt_mean") + 500);
  CHECK_EQ(d.time, a.time + 256 * 500);
  CHECK_EQ(d.N("read_req_lat_max"), a.N("read_req_lat_max"));  // the request itself is no slower
  // With tags to spare the delays overlap: the flow only starts 500 cycles later.
  const Out p0 = Go(Opt(), Read(0, 5, MIB));
  const Out p5 = Go(Opt("pcie_completer_delay_ns", "500"), Read(0, 5, MIB));
  CHECK(p0.drained && p5.drained);
  CHECK_EQ(p5.time, p0.time + 500);
  // A window smaller than what the round trip holds caps the rate:
  // 32 tags x 256 B per (round trip + 3000 cycles).
  Overrides small = Opt("pcie_mrrs", "256", "pcie_completer_delay_ns", "3000");
  const Out c = Go(small, Read(0, 5, MIB));
  CHECK(c.drained && c.credits_idle);
  const double bound = (double)(MIB / (32 * 256)) * (double)(a.N("read_rtt_mean") + 3000);
  CHECK((double)c.time > 0.95 * bound);
  CHECK((double)c.time < 1.10 * bound);
  // Requests of one flow on different routes: completions arrive out of order
  // and each still closes its own request.
  Overrides rr = Pinned("round_robin");
  rr.push_back(std::make_pair("pcie_mrrs", "512"));
  const Out o = Go(rr, AllToAllOf(MIB / 8, kRead));
  CHECK(o.drained && o.credits_idle);
  CHECK_EQ(o.N("read_requests"), 56 * 256);
  CHECK(o.N("read_open_max") <= 32);
  // No tag limit: tags are numbered as needed.
  const Out u = Go(With(rr, "pcie_read_tags", "0"), AllToAllOf(MIB / 8, kRead));
  CHECK(u.drained && u.credits_idle);
  CHECK(u.N("read_open_max") > 32);
}

// Under routing_function = pinned a request travels its data's route backwards:
// a link direction carries 80 completion flits (16 TLPs of 5) per request flit
// the other way.
void CheckReverseRoute() {
  Overrides ov = Pinned("round_robin");               // a new route per 4096 B request
  const Out r = Go(ov, Read(0, 5, MIB));
  CHECK(r.drained && r.credits_idle);
  CHECK_EQ(r.N("read_requests"), 256);
  CHECK(Units(r.mp, 0) > 0 && Units(r.mp, 1) > 0);    // more than one route in use
  std::map<std::pair<int, int>, uint64_t> flits;
  for(size_t i = 0; i < r.links.size(); ++i) {
    if(r.links[i].kind == "pcie" || r.links[i].kind == "ntb") {
      flits[std::make_pair(r.links[i].src, r.links[i].dst)] = r.links[i].flits;
    }
  }
  int used = 0;
  for(std::map<std::pair<int, int>, uint64_t>::const_iterator i = flits.begin(); i != flits.end(); ++i) {
    const uint64_t back = flits[std::make_pair(i->first.second, i->first.first)];
    if(i->second == 0 && back == 0) continue;
    ++used;
    CHECK(i->second == 80 * back || back == 80 * i->second);
  }
  CHECK(used >= 6);                                   // two routes of at least two links, both directions
  // Route fixed per flow: route 0 only, and as many route-selection units as
  // the write of the same bytes (one per 4096 B).
  const Out f = Go(Pinned("first"), Read(0, 5, MIB));
  const Out w = Go(Pinned("first"), Flow(0, 5, MIB));
  CHECK(f.drained && w.drained);
  CHECK_EQ(Units(f.mp, 0), 256);
  CHECK_EQ(Units(f.mp, 0), Units(w.mp, 0));
  CHECK_EQ(Units(f.mp, 1), 0);
  // The write loads the forward directions exactly as the read does.
  for(size_t i = 0; i < w.links.size(); ++i) {
    if(w.links[i].flits > 0 && w.links[i].kind != "node_to_switch" && w.links[i].kind != "switch_to_node") {
      CHECK_EQ(f.Link(w.links[i].kind.c_str(), w.links[i].src, w.links[i].dst), w.links[i].flits);
    }
  }
}

// All-to-All reads on table routing, on planned routes, with one flow at a time
// per source, and mixed with writes: all drain and every credit comes back.
void CheckAllToAll() {
  const uint64_t n = 56;                              // 8 x 7 flows
  const Out w = Go(Opt(), AllToAllOf(MIB / 8, 0));
  const Out r = Go(Opt(), AllToAllOf(MIB / 8, kRead));
  CHECK(w.drained && r.drained && r.credits_idle);
  CHECK_EQ(r.N("read_requests"), (long long)(n * 32));
  CHECK_EQ(r.N("tlp_count"), w.N("tlp_count") + (long long)(n * 32));
  CHECK(r.time > w.time);                             // the requests share the links with the data
  CHECK(r.time < w.time + w.time / 4);
  CHECK(r.N("read_open_max") <= 32);

  Overrides liana = Pinned("planned_shortest");
  liana.push_back(std::make_pair("planned_shortest_when_bound", "batch_combined"));
  liana.push_back(std::make_pair("planned_shortest_batch_order", "spare_first"));
  liana.push_back(std::make_pair("planned_shortest_plan", "balanced"));
  liana.push_back(std::make_pair("planned_shortest_balanced_nodes", "8"));
  const Out lw = Go(liana, AllToAllOf(MIB / 8, 0));
  const Out lr = Go(liana, AllToAllOf(MIB / 8, kRead));
  CHECK(lw.drained && lr.drained && lr.credits_idle);
  CHECK_EQ(lr.N("read_requests"), (long long)(n * 32));
  CHECK_EQ(Stat(lr.mp, "mp_units_total"), Stat(lw.mp, "mp_units_total"));   // one route per flow, as for the writes
  CHECK(lr.time < lw.time + lw.time / 4);

  const Out fl = Go(With(Opt(), "source_interleave", "flow"), AllToAllOf(MIB / 8, kRead));
  CHECK(fl.drained && fl.credits_idle);
  const Out lfl = Go(With(liana, "source_interleave", "flow"), AllToAllOf(MIB / 8, kRead));
  CHECK(lfl.drained && lfl.credits_idle);

  std::vector<booksim::FlowDesc> mixed = AllToAll(MIB / 8);
  for(size_t i = 0; i < mixed.size(); i += 2) mixed[i].pcie_class = kRead;
  const Out mx = Go(liana, mixed);
  CHECK(mx.drained && mx.credits_idle);
  CHECK_EQ(mx.N("read_flows"), (long long)(n / 2));

  // Route changes during a flow (multipath_adapt = chunk) are decided per request.
  Overrides adapt = Pinned("first");
  adapt.push_back(std::make_pair("multipath_adapt", "chunk"));
  adapt.push_back(std::make_pair("adapt_window_ns", "2000"));
  adapt.push_back(std::make_pair("adapt_chunk_bytes", "16384"));
  const Out ad = Go(adapt, AllToAllOf(MIB / 8, kRead));
  const Out adw = Go(adapt, AllToAllOf(MIB / 8, 0));
  CHECK(ad.drained && ad.credits_idle);
  CHECK_EQ(Stat(ad.mp, "adapt_decisions"), (long long)(n * 8));   // at the start and at 7 chunk boundaries
  CHECK_EQ(Stat(ad.mp, "adapt_decisions"), Stat(adw.mp, "adapt_decisions"));
  // The credit-limit signal follows the pool the data is in: reads report
  // blocked links only with finite Completion credits.
  Overrides adapt_cpl = adapt;
  adapt_cpl.push_back(std::make_pair("pcie_cplh", "32"));
  adapt_cpl.push_back(std::make_pair("pcie_cpld_bytes", "8192"));
  const Out adc = Go(adapt_cpl, AllToAllOf(MIB / 8, kRead));
  CHECK(adc.drained && adc.credits_idle);
  CHECK(Stat(adw.mp, "adapt_blocked_samples") > 0);
  CHECK(Stat(adc.mp, "adapt_blocked_samples") > 0);
  CHECK_EQ(Stat(ad.mp, "adapt_blocked_samples"), 0);
}

// A ring: a request queued behind its node's data TLPs at a switch input still
// leaves as soon as its own output is free.
void CheckRequestsNotStarved() {
  std::vector<booksim::FlowDesc> wr, rd;
  for(int s = 0; s < 8; ++s) {
    wr.push_back(Flow(s, (s + 1) % 8, MIB));
    rd.push_back(Read(s, (s + 1) % 8, MIB));
  }
  const Out w = Go(Opt(), wr);
  const Out r = Go(Opt(), rd);
  CHECK(w.drained && r.drained && r.credits_idle);
  CHECK(r.N("read_req_lat_max") > 0);
  CHECK(r.N("read_req_lat_max") < 1500);              // a trip plus a few TLPs of waiting
  CHECK(r.time > w.time);
  CHECK(r.time < w.time + w.time / 40);               // the requests' share of the links, 1 flit in 81
  // The same on the planned routes of a pinned fabric.
  Overrides pin = Pinned("first");
  const Out pw = Go(pin, wr);
  const Out pr = Go(pin, rd);
  CHECK(pw.drained && pr.drained && pr.credits_idle);
  CHECK(pr.N("read_req_lat_max") < 1500);
  CHECK(pr.time < pw.time + pw.time / 40);
}

// pcie_default_class = Read turns every untagged flow into a read.
void CheckDefaultClass() {
  const Out tagged  = Go(Opt(), AllToAllOf(MIB / 16, kRead));
  const Out untagged = Go(Opt("pcie_default_class", "Read"), AllToAllOf(MIB / 16, 0));
  CHECK(tagged.drained && untagged.drained);
  CHECK_EQ(tagged.time, untagged.time);
  CHECK_EQ(tagged.N("read_requests"), untagged.N("read_requests"));
  CHECK(tagged.done.recv == untagged.done.recv);
}

// What InjectFlow refuses. The engine ends the process, so each runs in a child.
bool Refuses(const Overrides & ov, const std::vector<booksim::FlowDesc> & flows) {
  ChildCapture child;
  if(!child.Start(true)) return false;
  if(child.InChild()) {
    booksim::Engine * e = booksim::Engine::Create(TORUS, ov);
    if(!e) _exit(0);
    for(size_t i = 0; i < flows.size(); ++i) e->InjectFlow(flows[i]);
    _exit(0);
  }
  const int status = child.Wait();
  return !(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

void CheckGuards() {
  // A node may read from itself: request and data pass its switch only.
  const Out self = Go(Opt(), Read(3, 3, 65536));
  CHECK(self.drained && self.credits_idle);
  CHECK_EQ(self.N("read_requests"), 16);
  CHECK_EQ(self.Link("node_to_switch", 3, 1), 16u + 256u * 5u);
  // Pinned routes: read requests go backwards and a one-way Non-Posted stream
  // forwards in the same pool, so the mix is refused. Table routing takes it.
  booksim::FlowDesc np = Flow(1, 4, 4096);
  np.pcie_class = 2;
  std::vector<booksim::FlowDesc> a, b;
  a.push_back(Read(0, 5, 4096)); a.push_back(np);
  b.push_back(np); b.push_back(Read(0, 5, 4096));
  CHECK(Refuses(Pinned("first"), a));
  CHECK(Refuses(Pinned("first"), b));
  CHECK(!Refuses(Opt(), a));
  CHECK(!Refuses(Pinned("first"), std::vector<booksim::FlowDesc>(1, Read(0, 5, 4096))));
  CHECK(Refuses(Opt("pcie_mrrs", "0"), std::vector<booksim::FlowDesc>()));
  CHECK(Refuses(Opt("pcie_read_tags", "-1"), std::vector<booksim::FlowDesc>()));
  CHECK(Refuses(Opt("pcie_completer_delay_ns", "-1"), std::vector<booksim::FlowDesc>()));
  // With 16 B flits a request is more than one flit and cannot pass a busy
  // switch input, so reads are refused; a write still runs.
  Overrides small = Opt("flit_bytes", "16", "ns_per_cycle", "0.25");
  CHECK(Refuses(small, std::vector<booksim::FlowDesc>(1, Read(0, 5, 4096))));
  CHECK(!Refuses(small, std::vector<booksim::FlowDesc>(1, Flow(0, 5, 4096))));
  const Out mix = Go(Opt(), a);
  CHECK(mix.drained && mix.credits_idle);
}

}  // namespace

int main() {
  CheckOneRead();
  CheckSizes();
  CheckTags();
  CheckTagsAndCompleterDelay();
  CheckReverseRoute();
  CheckAllToAll();
  CheckRequestsNotStarved();
  CheckDefaultClass();
  CheckGuards();
  return TestSummary("test_pcie_read");
}
