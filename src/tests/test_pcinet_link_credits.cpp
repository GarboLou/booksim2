// Per-link PCIe credits in the pcinet topology file: the attributes ph,
// pd_bytes, ... on a router-to-router link give that link's receivers their
// own pools; every other port keeps the configuration's.

#include <cstdio>
#include <cstdlib>
#include <sstream>
#include <sys/wait.h>
#include <unistd.h>

#include "test_util.hpp"
#include "pcinet.hpp"
#include "pcie_credits.hpp"
#include "routers/router.hpp"

namespace {

// Writes a dual tree to a temporary file, with `extra` appended to the
// root-to-root link and `node_extra` to the placeholder node's link.
std::string WriteTopology(const std::string & extra, const std::string & node_extra = "") {
  std::ostringstream f;
  f << "router 0 domain 0\nrouter 1 domain 1\n";
  for(int n = 0; n < 4; ++n) f << "router 2 domain 0 node " << n << " port_type downstream domain 0 lat 1\n";
  for(int n = 4; n < 8; ++n) f << "router 3 domain 1 node " << n << " port_type downstream domain 1 lat 1\n";
  f << "router 0 router 2 port_type downstream link_type transparent lat 2\n"
    << "router 1 router 3 port_type downstream link_type transparent lat 2\n"
    << "router 0 router 1 port_type downstream link_type transparent lat 2" << extra << "\n"
    << "router 0 node 8 lat 1 gen 5 width 16" << node_extra << "\n";
  return WriteTempFile("test_pcinet_link_credits", f.str());
}

// Builds the network with VC0 credits on top of the dual-tree runfile.
PCINet * Build(BookSimConfig & config, const std::string & topo, bool quiet = true) {
  std::vector<std::pair<std::string, std::string> > ov;
  ov.push_back(std::make_pair("network_file", topo));
  ov.push_back(std::make_pair("speculative", "1"));
  ov.push_back(std::make_pair("noq", "1"));
  ov.push_back(std::make_pair("noq_vcs_per_output", "1"));
  ov.push_back(std::make_pair("num_vcs", "18"));
  ov.push_back(std::make_pair("write_request_begin_vc", "0"));
  ov.push_back(std::make_pair("write_request_end_vc", "5"));
  ov.push_back(std::make_pair("read_request_begin_vc", "6"));
  ov.push_back(std::make_pair("read_request_end_vc", "11"));
  ov.push_back(std::make_pair("read_reply_begin_vc", "12"));
  ov.push_back(std::make_pair("read_reply_end_vc", "17"));
  ov.push_back(std::make_pair("pcie_default_class", "P"));
  ov.push_back(std::make_pair("buffer_policy", "shared"));
  ov.push_back(std::make_pair("pcie_credits", "1"));
  ov.push_back(std::make_pair("pcie_ph", "32"));
  ov.push_back(std::make_pair("pcie_pd_bytes", "8192"));
  ov.push_back(std::make_pair("pcie_nph", "32"));
  ov.push_back(std::make_pair("pcie_npd_bytes", "1024"));
  ov.push_back(std::make_pair("pcie_cplh", "0"));
  ov.push_back(std::make_pair("pcie_cpld_bytes", "0"));
  ov.push_back(std::make_pair("whole_tlp", "1"));
  LoadConfig(config, "runfiles/simai_dual_tree.cfg", ov);
  return BuildPcinet(config, true, quiet);        // the error test reads the message
}

// Posted (VC 0) and Non-Posted (VC 6) pool limits of every router output, in
// router and port order.
std::vector<int> PostedLimits(PCINet * net) {
  std::vector<int> out;
  const std::vector<Router *> & routers = net->GetRouters();
  for(size_t r = 0; r < routers.size(); ++r) {
    std::vector<int> m = routers[r]->MaxCredits();
    const int vcs = 18;
    for(size_t o = 0; o * vcs < m.size(); ++o) {
      out.push_back(m[o * vcs]);          // VC 0: posted
      out.push_back(m[o * vcs + 6]);      // VC 6: non-posted
    }
  }
  return out;
}

void WithoutAttribute() {
  std::cout << "-- no attribute: the configuration's pools everywhere" << std::endl;
  BookSimConfig config;
  std::string topo = WriteTopology("");
  PCINet * net = Build(config, topo);
  CHECK(net != NULL);
  if(!net) return;
  const int posted = PcieStorageFlits(32, 512, 256, 24, 64);
  const int nonposted = PcieStorageFlits(32, 64, 256, 24, 64);
  std::vector<int> lim = PostedLimits(net);
  CHECK(!lim.empty());
  for(size_t i = 0; i < lim.size(); i += 2) {
    CHECK_EQ(lim[i], posted);
    CHECK_EQ(lim[i + 1], nonposted);
  }
  const PCIeLinkInfo * li = net->RouterLink(0, 1);
  CHECK(li != NULL);
  if(li) CHECK(!li->credits.Any());
  delete net;
  unlink(topo.c_str());
}

void WithAttribute() {
  std::cout << "-- ph 64 pd_bytes 16384 on the root-to-root link" << std::endl;
  BookSimConfig config;
  std::string topo = WriteTopology(" ph 64 pd_bytes 16384");
  PCINet * net = Build(config, topo);
  CHECK(net != NULL);
  if(!net) return;
  const int posted = PcieStorageFlits(32, 512, 256, 24, 64);
  const int bigger = PcieStorageFlits(64, 1024, 256, 24, 64);
  const int nonposted = PcieStorageFlits(32, 64, 256, 24, 64);
  CHECK(bigger > posted);

  // Both directions of the link carry the attribute ...
  const PCIeLinkInfo * fwd = net->RouterLink(0, 1);
  const PCIeLinkInfo * rev = net->RouterLink(1, 0);
  CHECK(fwd != NULL && rev != NULL);
  if(!fwd || !rev) return;
  CHECK_EQ(fwd->credits.hdr[PCIE_P], 64);
  CHECK_EQ(fwd->credits.data_bytes[PCIE_P], 16384);
  CHECK_EQ(fwd->credits.hdr[PCIE_NP], -1);
  CHECK_EQ(rev->credits.hdr[PCIE_P], 64);
  // ... and no other link does.
  CHECK(!net->RouterLink(0, 2)->credits.Any());
  CHECK(!net->RouterLink(2, 0)->credits.Any());

  // Only the posted pool of those two output ports is larger.
  const std::vector<Router *> & routers = net->GetRouters();
  for(size_t r = 0; r < routers.size(); ++r) {
    std::vector<int> m = routers[r]->MaxCredits();
    const int outputs = m.size() / 18;
    for(int o = 0; o < outputs; ++o) {
      bool is_link = (r == 0 && o == fwd->port) || (r == 1 && o == rev->port);
      CHECK_EQ(m[o * 18], is_link ? bigger : posted);
      CHECK_EQ(m[o * 18 + 6], nonposted);
    }
  }
  delete net;
  unlink(topo.c_str());
}

// The attribute on a node link is a parse error: the override does not reach
// the traffic manager on the node side.
void NodeLinkRejected() {
  std::cout << "-- attribute on a node link is rejected" << std::endl;
  const std::string topo = WriteTopology("", " pd_bytes 16384");
  ChildCapture child;
  if(!child.Start(true)) { CHECK(false); return; }
  if(child.InChild()) {
    BookSimConfig config;
    Build(config, topo, false);
    _exit(0);
  }
  int status = child.Wait();
  CHECK(WIFEXITED(status) && WEXITSTATUS(status) != 0);
  if(child.out.find("only supported on router-to-router links") == std::string::npos) {
    std::cout << "  unexpected output: " << child.out;
    CHECK(false);
  }
  unlink(topo.c_str());
}

} // namespace

int main() {
  WithoutAttribute();
  WithAttribute();
  NodeLinkRejected();
  return TestSummary("test_pcinet_link_credits");
}
