// $Id$

/*
 Copyright (c) 2026, Jiaqi Lou
 All rights reserved. Distributed under the same BSD license as BookSim; see
 LICENSE.md.
*/

// Every installed path of every node pair, one line each:
//   <src node> <dst node> <key> : <router> <router> ...
// Builds the network of a configuration as a run would. The key order is the
// candidate order; key 0 is the route the single-route policy takes.
//
//   pcinet_dump_paths <config> [--nodes N] [key=value ...]
//
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include "pcinet_build.hpp"

int main(int argc, char ** argv)
{
  if(argc < 2) {
    std::cerr << "usage: pcinet_dump_paths <config> [--nodes N] [key=value ...]" << std::endl;
    return 2;
  }
  QuietCout::ReportOnExit();
  BookSimConfig config;
  config.ParseFile(argv[1]);
  int limit = -1;
  for(int i = 2; i < argc; ++i) {
    if(std::strcmp(argv[i], "--nodes") == 0 && i + 1 < argc) { limit = std::atoi(argv[++i]); }
    else config.ParseString(argv[i]);
  }
  PCINet * net = BuildPcinet(config, true);
  if(!net) { std::cerr << "topology is not pcinet" << std::endl; return 1; }
  const int nodes = (limit > 0 && limit < net->NumNodes()) ? limit : net->NumNodes();
  for(int s = 0; s < nodes; ++s) {
    for(int t = 0; t < nodes; ++t) {
      if(s == t) continue;
      const int k = net->NumPaths(s, t);
      for(int p = 0; p < k; ++p) {
        const PCIePath & path = net->GetPath(s, t, p);
        std::cout << s << " " << t << " " << p << " :";
        for(size_t h = 0; h < path.routers.size(); ++h) std::cout << " " << path.routers[h];
        std::cout << std::endl;
      }
    }
  }
  delete net;
  return 0;
}
