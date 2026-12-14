// Copyright (c) 2026, Jiaqi Lou
// Link rates follow ns_per_cycle: a link given as gen/width or bw_gbps needs
// flit_bytes / (bytes_per_ns * ns_per_cycle) cycles per flit, and an explicit
// cpf is in cycles already. A rate that a whole number of cycles per flit
// cannot give within 2% is refused.
#include <cstdio>
#include <cstdlib>
#include <sstream>
#include <string>
#include "test_util.hpp"
#include "pcinet.hpp"

namespace {

// Two switches and a root with links of every rate spelling.
std::string WriteTopology() {
  std::ostringstream f;
  f << "router 0 domain 0\n"
    << "router 1 node 0 port_type downstream lat 1 gen 4 width 8\n"     // 16 B/ns
    << "router 1 node 1 port_type downstream lat 1 gen 4 width 8\n"
    << "router 2 node 2 port_type downstream lat 1 gen 5 width 16\n"    // 64 B/ns
    << "router 2 node 3 port_type downstream lat 1 gen 5 width 16\n"
    << "router 0 router 1 port_type downstream link_type transparent lat 2 gen 4 width 16\n"   // 32 B/ns
    << "router 0 router 2 port_type downstream link_type transparent lat 2 bw_gbps 32\n"       // bw_gbps is GB/s: 32 B/ns
    << "router 1 router 2 port_type downstream link_type transparent lat 5 cpf 3\n"            // explicit cycles
    << "router 0 node 4 lat 1 gen 5 width 16\n";
  return WriteTempFile("test_pcinet_timebase", f.str());
}

PCINet * Build(BookSimConfig & config, const std::string & topo, const char * ns_per_cycle) {
  std::vector<std::pair<std::string, std::string> > ov;
  ov.push_back(std::make_pair("network_file", topo));
  ov.push_back(std::make_pair("ns_per_cycle", ns_per_cycle));
  LoadConfig(config, "runfiles/simai_dual_tree.cfg", ov);
  return BuildPcinet(config, false);
}

// True if the parser refuses a fabric whose switch-to-switch link is `rate`.
bool Refused(const char * rate, const char * ns_per_cycle) {
  std::ostringstream f;
  f << "router 0 domain 0\n"
    << "router 1 node 0 port_type downstream lat 1 gen 4 width 8\n"
    << "router 2 node 1 port_type downstream lat 1 gen 4 width 8\n"
    << "router 0 router 1 port_type downstream link_type transparent lat 2 gen 4 width 16\n"
    << "router 0 router 2 port_type downstream link_type transparent lat 2 " << rate << "\n";
  const std::string topo = WriteTempFile("test_pcinet_timebase_rate", f.str());
  ChildCapture child;
  if(!child.Start(true)) return false;
  if(child.InChild()) {
    BookSimConfig config;
    PCINet * net = Build(config, topo, ns_per_cycle);
    _exit(net ? 0 : 1);
  }
  const int status = child.Wait();
  remove(topo.c_str());
  return !(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

int Cpf(const PCINet * net, int a, int b) {
  const PCIeLinkInfo * li = net->RouterLink(a, b);
  CHECK(li != NULL);
  return li ? li->cycles_per_flit : -1;
}

}  // namespace

int main() {
  const std::string topo = WriteTopology();

  {  // 1 ns per cycle, 64 B flits
    BookSimConfig config;
    PCINet * net = Build(config, topo, "1.0");
    CHECK_EQ(Cpf(net, 0, 1), 2);   // Gen4 x16, 32 B/ns
    CHECK_EQ(Cpf(net, 0, 2), 2);   // 32 GB/s = 32 B/ns
    CHECK_EQ(Cpf(net, 1, 2), 3);   // explicit
    delete net;
  }
  {  // a third of a ns per cycle: three times the cycles per flit, explicit cpf unchanged
    BookSimConfig config;
    PCINet * net = Build(config, topo, "0.333333333");
    CHECK_EQ(Cpf(net, 0, 1), 6);
    CHECK_EQ(Cpf(net, 0, 2), 6);
    CHECK_EQ(Cpf(net, 1, 2), 3);
    delete net;
  }
  {  // half a ns per cycle
    BookSimConfig config;
    PCINet * net = Build(config, topo, "0.5");
    CHECK_EQ(Cpf(net, 0, 1), 4);
    CHECK_EQ(Cpf(net, 0, 2), 4);
    CHECK_EQ(Cpf(net, 1, 2), 3);
    delete net;
  }
  remove(topo.c_str());

  // Rates a whole number of cycles per flit cannot give are refused.
  {
    CHECK(Refused("bw_gbps 48", "1.0"));               // would run as 64 GB/s
    CHECK(Refused("bw_gbps 40", "1.0"));               // would run as 32
    CHECK(Refused("bw_gbps 100", "1.0"));              // would run as 64
    CHECK(Refused("gen 6 width 16", "1.0"));           // 121 GB/s would run as 64
    CHECK(Refused("gen 6 width 8", "1.0"));            // 60.5 GB/s: 5.8% off
    // Exact rates, and PCIe Gen3-5 at every width (1.6% under a power of two).
    CHECK(!Refused("bw_gbps 64", "1.0"));
    CHECK(!Refused("bw_gbps 32", "1.0"));
    CHECK(!Refused("bw_gbps 21.333", "1.0"));          // three cycles per flit
    const char * ok[] = { "gen 5 width 16", "gen 5 width 8", "gen 4 width 16", "gen 4 width 8",
                          "gen 4 width 4", "gen 3 width 16", "gen 3 width 8", "gen 3 width 4",
                          "gen 2 width 16", "gen 1 width 16", "gen 5 width 1" };
    for(size_t i = 0; i < sizeof(ok) / sizeof(ok[0]); ++i) {
      CHECK(!Refused(ok[i], "1.0"));
      CHECK(!Refused(ok[i], "0.333333"));
      CHECK(!Refused(ok[i], "0.5"));
    }
    // A finer cycle makes a rate representable; an explicit cpf is never checked.
    CHECK(!Refused("bw_gbps 48", "0.333333333"));      // four cycles per flit
    CHECK(!Refused("cpf 7", "1.0"));
  }
  return TestSummary("test_pcinet_timebase");
}
