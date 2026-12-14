// $Id$

/*
 Copyright (c) 2026, Jiaqi Lou
 All rights reserved. Distributed under the same BSD license as BookSim; see
 LICENSE.md.
*/

// Which node pairs can put traffic on a given router-to-router link?
//
// Builds the network of a configuration as a run would and walks every
// installed path of every node pair. Prints, per direction of the link, how
// many node pairs have a path over it and how many of their paths use it.
// With no --link, the link between the two routers of pcinet_domain_roots
// (the inter-socket link) is taken.
//
//   pcinet_path_links <config> [--link A B] [key=value ...]

#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include "pcinet_build.hpp"

int main(int argc, char ** argv)
{
  if(argc < 2) {
    std::cerr << "usage: pcinet_path_links <config> [--link A B] [key=value ...]" << std::endl;
    return 2;
  }
  QuietCout::ReportOnExit();
  BookSimConfig config;
  config.ParseFile(argv[1]);
  int la = -1, lb = -1;
  for(int i = 2; i < argc; ++i) {
    if(std::strcmp(argv[i], "--link") == 0 && i + 2 < argc) {
      la = std::atoi(argv[i + 1]);
      lb = std::atoi(argv[i + 2]);
      i += 2;
    } else {
      config.ParseString(argv[i]);
    }
  }
  if(la < 0) {
    std::vector<int> roots = config.GetIntArray("pcinet_domain_roots");
    if(roots.size() == 2) {
      la = roots[0];
      lb = roots[1];
    }
  }
  if(la < 0) {
    std::cerr << "no link given and pcinet_domain_roots does not name two routers" << std::endl;
    return 2;
  }

  PCINet * net = BuildPcinet(config, true);
  if(!net) {
    std::cerr << "topology is not pcinet" << std::endl;
    return 1;
  }

  const int nodes = net->NumNodes();
  long pairs_ab = 0, pairs_ba = 0, paths_ab = 0, paths_ba = 0, paths_total = 0, pairs_total = 0;
  for(int s = 0; s < nodes; ++s) {
    for(int t = 0; t < nodes; ++t) {
      if(s == t) continue;
      ++pairs_total;
      bool any_ab = false, any_ba = false;
      const int k = net->NumPaths(s, t);
      for(int p = 0; p < k; ++p) {
        const PCIePath & path = net->GetPath(s, t, p);
        ++paths_total;
        for(size_t h = 0; h + 1 < path.routers.size(); ++h) {
          if(path.routers[h] == la && path.routers[h + 1] == lb) { ++paths_ab; any_ab = true; break; }
          if(path.routers[h] == lb && path.routers[h + 1] == la) { ++paths_ba; any_ba = true; break; }
        }
      }
      if(any_ab) ++pairs_ab;
      if(any_ba) ++pairs_ba;
    }
  }
  std::cout << argv[1] << std::endl
            << "  link router " << la << " -> " << lb << ": " << pairs_ab << " of " << pairs_total
            << " node pairs have a path over it (" << paths_ab << " paths)" << std::endl
            << "  link router " << lb << " -> " << la << ": " << pairs_ba << " of " << pairs_total
            << " node pairs have a path over it (" << paths_ba << " paths)" << std::endl
            << "  " << paths_total << " installed paths in all; "
            << (paths_ab + paths_ba == 0 ? "the link is on no path" : "the link is on some paths") << std::endl;
  delete net;
  return 0;
}
