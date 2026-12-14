// Copyright (c) 2026, Jiaqi Lou
// pcinet_paths -- print the pinned path set of a PCINet config and check that
// every cross-socket endpoint pair has a route over the inter-socket (UPI)
// link among its candidates.
//
//   pcinet_paths <config> [--nodes N] [--dump] [key=value ...]     (from the booksim2 root)
//
// --nodes N limits the check to endpoints 0..N-1. --dump prints every path as
// "src_router dst_router key: r0 r1 ...". A route uses UPI when one of its
// hops joins two routers of different domains over a transparent link (an NTB
// is nontransparent). Exit code 1 if a cross-socket pair has no such route.

#include <cstdlib>
#include <iostream>
#include <set>
#include <string>
#include <vector>

#include "pcinet_build.hpp"

int main(int argc, char ** argv) {
  std::string cfg;
  int nodes = -1;
  bool dump = false;
  std::vector<std::string> ov;
  for(int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if(a == "--nodes" && i + 1 < argc) nodes = atoi(argv[++i]);
    else if(a == "--dump") dump = true;
    else if(cfg.empty()) cfg = a;
    else if(a.find('=') != std::string::npos) ov.push_back(a);
    else { std::cerr << "unexpected argument " << a << std::endl; return 2; }
  }
  if(cfg.empty()) {
    std::cerr << "usage: pcinet_paths <config> [--nodes N] [--dump] [key=value ...]" << std::endl;
    return 2;
  }
  QuietCout::ReportOnExit();
  BookSimConfig config;
  config.ParseFile(cfg);
  for(size_t i = 0; i < ov.size(); ++i) config.ParseString(ov[i]);
  // Built as a run builds it, credit derivation included.
  std::string text;                               // the constructor prints the whole topology
  PCINet * net = BuildPcinet(config, true, true, &text);
  {
    size_t p = 0;
    while((p = text.find("PCINet: ", p)) != std::string::npos) {   // keep the summary lines
      size_t e = text.find('\n', p);
      const std::string line = text.substr(p, e - p);
      if(line.find("enumerated") != std::string::npos || line.find("WARNING") != std::string::npos ||
         line.find("dependency graph") != std::string::npos) {
        std::cout << line << std::endl;
      }
      p = e;
    }
  }
  if(!net) { std::cerr << "not a pcinet topology" << std::endl; return 2; }
  if(nodes < 0 || nodes > net->NumNodes()) nodes = net->NumNodes();

  if(dump) {
    std::set<std::pair<int, int> > seen;
    for(int s = 0; s < net->NumNodes(); ++s) {
      for(int d = 0; d < net->NumNodes(); ++d) {
        const std::pair<int, int> rp(net->NodeRouter(s), net->NodeRouter(d));
        if(rp.first == rp.second || !seen.insert(rp).second) continue;
        for(int k = 0; k < net->NumPaths(s, d); ++k) {
          const PCIePath & p = net->GetPath(s, d, k);
          std::cout << rp.first << " " << rp.second << " " << k << ":";
          for(size_t i = 0; i < p.routers.size(); ++i) std::cout << " " << p.routers[i];
          std::cout << std::endl;
        }
      }
    }
  }

  long cross = 0, with_upi = 0, same = 0, missing = 0;
  int min_paths = -1, max_paths = 0, first_s = -1, first_d = -1;
  for(int s = 0; s < nodes; ++s) {
    for(int d = 0; d < nodes; ++d) {
      if(s == d) continue;
      const int rs = net->NodeRouter(s), rd = net->NodeRouter(d);
      if(net->RouterDomain(rs) == net->RouterDomain(rd)) { ++same; continue; }
      ++cross;
      const int np = net->NumPaths(s, d);
      if(min_paths < 0 || np < min_paths) min_paths = np;
      if(np > max_paths) max_paths = np;
      bool upi = false;
      for(int k = 0; k < np && !upi; ++k) {
        const PCIePath & p = net->GetPath(s, d, k);
        for(size_t i = 0; i + 1 < p.routers.size(); ++i) {
          const int a = p.routers[i], b = p.routers[i + 1];
          if(net->RouterDomain(a) == net->RouterDomain(b)) continue;
          const PCIeLinkInfo * li = net->RouterLink(a, b);
          if(li == NULL) li = net->RouterLink(b, a);
          if(li != NULL && li->link_type == LINK_TRANSPARENT) { upi = true; break; }
        }
      }
      if(upi) ++with_upi;
      else if(missing++ == 0) { first_s = s; first_d = d; }
    }
  }
  std::cout << "upi_check nodes " << nodes << " cross_socket_pairs " << cross << " with_upi_route "
            << with_upi << " same_socket_pairs " << same << " paths_per_cross_pair "
            << (min_paths < 0 ? 0 : min_paths) << ".." << max_paths;
  if(missing > 0) std::cout << " FIRST_MISSING " << first_s << "->" << first_d;
  std::cout << (missing == 0 ? " OK" : " FAILED") << std::endl;
  delete net;
  return missing == 0 ? 0 : 1;
}
