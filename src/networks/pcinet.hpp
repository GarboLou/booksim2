// $Id$

/*
 Copyright (c) 2007-2015, Trustees of The Leland Stanford Junior University
 Copyright (c) 2026, Jiaqi Lou
 All rights reserved.

 Redistribution and use in source and binary forms, with or without
 modification, are permitted provided that the following conditions are met:

 Redistributions of source code must retain the above copyright notice, this 
 list of conditions and the following disclaimer.
 Redistributions in binary form must reproduce the above copyright notice, this
 list of conditions and the following disclaimer in the documentation and/or
 other materials provided with the distribution.

 THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
 ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
 WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE 
 DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE LIABLE FOR
 ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
 (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
 LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON
 ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
 SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
*/

#ifndef _PCINET_HPP_
#define _PCINET_HPP_

#include "network.hpp"
#include "routefunc.hpp"
#include "turn_graph.hpp"
#include <cassert>
#include <string>
#include <map>
#include <set>
#include <vector>

#include "pcie_credits.hpp"
#include <list>

enum PCIePortType {
  PORT_UPSTREAM = 0,
  PORT_DOWNSTREAM,
  PORT_NTB,
  PORT_GENERIC
};

enum PCIeLinkType {
  LINK_TRANSPARENT = 0,
  LINK_NON_TRANSPARENT
};

struct PCIeLinkInfo {
  int port;
  int latency;
  // Link bandwidth as cycles occupied per flit. 1 is the reference full-rate
  // link, 2 is half that rate, and so on.
  int cycles_per_flit;
  PCIePortType port_type;
  PCIeLinkType link_type;
  // Credits of this link direction that differ from the configuration's
  // pools (router-to-router links only). Default: the configuration's pools.
  PcieLinkCredits credits;
  // Route weight of this hop on top of latency + route_hop_cost: the root
  // complex's traversal delay less a switch's, on a link into a root complex
  // (pcinet_root_latency); 0 otherwise.
  int hop_extra;
  // pcinet_route_rank other than delay: this hop's fixed weight by kind of
  // link, used in place of its latency when routes are ranked. -1: latency.
  int route_weight;
  PCIeLinkInfo() : port(-1), latency(1), cycles_per_flit(1),
                   port_type(PORT_GENERIC), link_type(LINK_TRANSPARENT), hop_extra(0), route_weight(-1) {}
  PCIeLinkInfo(int p, int l, int cpf, PCIePortType pt, PCIeLinkType lt)
    : port(p), latency(l), cycles_per_flit(cpf), port_type(pt), link_type(lt), hop_extra(0), route_weight(-1) {}
};

// One end-to-end path between two routers. A sender pins a packet to one of
// these (Flit::path_key) and every switch on it forwards accordingly.
struct PCIePath {
  vector<int> routers;  // routers[0] is the source router, back() the destination
  vector<int> ports;    // ports[i]: output port at routers[i] toward routers[i+1]
  // Pass-throughs (turns): (in channel, out channel) at every intermediate
  // router, as router-to-router channel ids (PCINet::ChannelId). These are
  // exactly the channel dependency graph edges this path can create.
  vector<pair<int, int> > turns;
  // Slowest router-to-router link on the path, in cycles per flit (1 if the
  // path has no such link). multipath_select = weighted uses 1 / this.
  int bottleneck_cpf;
  // Is this a shortest path between its end routers? pcinet_path_stretch and
  // pcinet_cross_domain_paths = per_bridge produce paths that are not.
  bool minimal;
  // Router-to-router channel ids along the path, and each one's cycles per
  // flit (planned work and drain cost are counted per channel).
  vector<int> channels;
  vector<int> channel_cpf;
  PCIePath() : bottleneck_cpf(1), minimal(true) {}
};

class PCINet : public Network {

  string file_name;
  // Bytes carried by one BookSim flit (config "flit_bytes").
  int flit_bytes;
  // Nanoseconds per simulation cycle (config "ns_per_cycle").
  double ns_per_cycle;
  // association between nodes and routers
  map<int, int> node_list;
  // domain mapping
  map<int, int> node_domain;
  map<int, int> router_domain;
  
  // [0: node links, 1: router links][src router][dest router or node] = PCIeLinkInfo
  vector<map<int, map<int, PCIeLinkInfo> > > router_list;
  
  // stores multipath routing information: [router][dest_node] = vector of candidate output ports
  vector<map<int, vector<int> > > routing_table;

  // [src router][dst router] shortest-path latency, INT_MAX if unreachable.
  vector<vector<int> > router_dist;
  // [src router][dst router] the most router-to-router hops any shortest path
  // takes, -1 if unreachable. Strictly decreases along every path a routing
  // function can pick, which is what makes it a deadlock-free VC class.
  vector<vector<int> > hops_left;
  // [router][output port] -> router that port leads to, -1 for a node port.
  vector<vector<int> > port_next_router;
  // [node] -> router it is attached to.
  vector<int> node_router;
  // Distance classes the VC space is split into. 1 == no split.
  int vc_classes;
  // pcinet_deadlock_avoidance = loopfree: the flow traffic manager keeps the
  // in-flight pass-throughs acyclic instead of splitting VCs.
  bool loopfree;

  // [router][output port] -> dense id of that router-to-router channel, -1
  // for a node port. Ids run 0..num_router_channels-1.
  vector<vector<int> > port_channel;
  int num_router_channels;
  // [node] -> output port that ejects to it at its router.
  vector<int> node_port;
  // GetReversePath: the reversed paths of a router pair, built on first use.
  // Keyed by (requester's router, completer's router).
  mutable map<pair<int, int>, vector<PCIePath> > reverse_paths;
  // [src router][dst router] -> every shortest path, in deterministic
  // neighbor order, capped at max_paths_per_pair.
  vector<vector<vector<PCIePath> > > paths;
  int max_paths_per_pair;
  // pcinet_cross_domain_paths = per_bridge: a pair in different domains
  // (sockets) gets the shortest route through each bridge between them,
  // crossing once; a pair in one domain gets its shortest routes inside it.
  bool per_bridge_paths;
  // pcinet_min_tiebreak = cross_first: among equal-length next hops toward a
  // node in another domain, those already in the destination's domain come
  // first, so min crosses sockets at the earliest hop.
  bool cross_first;
  // pcinet_min_tiebreak = cross_last: next hops in this router's own domain
  // first, so routes cross sockets as late as the shortest path allows.
  bool cross_last;
  // pcinet_route_filter = updown: routes climb toward the root router
  // (pcinet_updown_root) and then only descend (up*/down*). Such routes form
  // no cyclic buffer dependency on any switch graph.
  bool updown;
  int updown_root;
  vector<int> updown_level;         // [router] hop count from the root
  // pcinet_route_filter = cross_once: every route climbs inside its own
  // socket's tree, may then move sideways over same-socket NTBs with router
  // ids running one way, descends inside its socket, crosses the socket
  // boundary at most once and then only descends (U* L* D* X? D*). Each class
  // of hop is acyclic on its own, so the routes are deadlock-free.
  bool cross_once;
  vector<int> domain_root;          // [domain] root complex router
  vector<int> tree_level;           // [router] hops below its socket's root over transparent links
  // Added to every router-to-router link's latency when routes are weighed,
  // so a route costs its link latencies plus one switch traversal per hop
  // (pcinet_switch_latency), the same delay the channels carry.
  int route_hop_cost;
  int hopCost(const PCIeLinkInfo & li) const { return (li.route_weight >= 0 ? li.route_weight : li.latency) + route_hop_cost + li.hop_extra; }
  bool nonminimal_paths;            // some enumerated path is not shortest
  bool table_nonminimal;            // a route filter put a next hop that is not on a shortest route in the table
  vector<int> router_dom;           // [router] -> domain
  vector<vector<int> > intra_dist;  // [s][t] latency inside dom(s), INT_MAX if none
  const LoopFreeUnits * lf_verify;

  void _ComputeSize( const Configuration &config );
  void _BuildNet( const Configuration &config );
  void readFile();
  void buildRoutingTable(const Configuration &config);
  void computeDistances();
  void route(int r_start);
  void computeUpDownLevels();
  bool upHop(int r, int n) const;
  bool pathIsUpDown(const vector<int> & routers) const;
  void applyUpDownToTable();
  // What a route filter did to the routing table (see promoteChoices).
  struct FilterCounts {
    int changed, longer, unreachable;
    FilterCounts() : changed(0), longer(0), unreachable(0) {}
  };
  void promoteChoices(int dest, int t, const vector<int> & choice, FilterCounts & n);
  void reportFilter(const char * name, const FilterCounts & n) const;
  void computeTreeLevels(const Configuration &config);
  int hopClass(int r, int n) const;
  bool pathIsCrossOnce(const vector<int> & routers) const;
  void applyCrossOnceToTable();
  void enumeratePaths();
  void enumerateFrom(int r, int t, PCIePath & cur, vector<PCIePath> & out,
                     bool & truncated, const vector<vector<int> > & dist,
                     int domain) const;
  void computeIntraDomainDistances();
  void enumerateCrossDomain(int s, int t, vector<PCIePath> & out, bool & truncated) const;
  void finishPath(int s, int t, PCIePath & p) const;
  // pcinet_path_stretch >= 0: every simple cross_once route within the stretch.
  int path_stretch;
  // pcinet_inert_nodes: nodes that never send or receive. hasEndpoint(r):
  // router r has at least one node that is not inert.
  set<int> inert_nodes;
public:
  bool IsInertNode(int node) const { return inert_nodes.count(node) > 0; }
private:
  bool hasEndpoint(int r) const;
  // pcinet_pinned_first = min_route: key 0 of a pair is the route min takes.
  bool pinned_first_min;
  void minRouteFirst(int s, int t);
  void enumerateCrossOnceAll(int s, int t, vector<PCIePath> & out, bool & truncated) const;
  bool crossOnceDfs(int t, int hops, PCIePath & cur, vector<bool> & seen,
                    vector<PCIePath> & out, bool & truncated) const;
  void setupDeadlockAvoidance( const Configuration &config );

public:
  PCINet( const Configuration &config, const string & name );
  ~PCINet();

  // VC class for a packet to dest_node leaving router r through out_port, or
  // -1 when the hop needs none (no split configured, or the port ejects).
  int VcClass( int r, int out_port, int dest_node ) const {
    if(vc_classes <= 1) return -1;
    int next = port_next_router[r][out_port];
    if(next < 0) return -1;
    return hops_left[next][node_router[dest_node]];
  }
  int NumVcClasses( ) const { return vc_classes; }
  bool LoopFree( ) const { return loopfree; }

  // Topology queries for pinned multipath (routes chosen by the source).
  int NodeRouter( int node ) const { return node_router[node]; }
  int NodePort( int node ) const { return node_port[node]; }
  // Router the given output port leads to, -1 for a node port.
  int NextRouter( int r, int port ) const { return port_next_router[r][port]; }
  int RouterDistance( int s, int t ) const { return router_dist[s][t]; }
  int RouterDomain( int r ) const { return router_dom[r]; }
  bool PerBridgePaths( ) const { return per_bridge_paths; }
  int NumRouters( ) const { return _size; }
  int NumRouterChannels( ) const { return num_router_channels; }
  // The link from router r toward router `other`, or NULL if none is declared
  // in that direction (router links are stored once, on the router whose line
  // declared them, so callers check both orders).
  const PCIeLinkInfo * RouterLink( int r, int other ) const {
    map<int, map<int, PCIeLinkInfo> >::const_iterator i = router_list[1].find(r);
    if(i == router_list[1].end()) return NULL;
    map<int, PCIeLinkInfo>::const_iterator j = i->second.find(other);
    return j == i->second.end() ? NULL : &j->second;
  }
  int ChannelId( int r, int port ) const { return port_channel[r][port]; }
  int ChannelRouters( ) const { return (int)port_channel.size(); }
  int ChannelPorts( int r ) const { return (int)port_channel[r].size(); }
  // Is any router-to-router link an NTB? Without one the fabric is a PCIe
  // tree (or one switch) and every pair has a single route.
  bool HasNtbLink( ) const {
    for(map<int, map<int, PCIeLinkInfo> >::const_iterator i = router_list[1].begin();
        i != router_list[1].end(); ++i) {
      for(map<int, PCIeLinkInfo>::const_iterator j = i->second.begin(); j != i->second.end(); ++j) {
        if(j->second.link_type == LINK_NON_TRANSPARENT) return true;
      }
    }
    return false;
  }
  // Cycles per flit of the node's own link (its GPU port); 1 if unknown.
  // multipath_select = planned_shortest measures a route's links against it.
  int NodeLinkCpf( int node ) const {
    map<int, map<int, PCIeLinkInfo> >::const_iterator i = router_list[0].find(node_router[node]);
    if(i == router_list[0].end()) return 1;
    map<int, PCIeLinkInfo>::const_iterator j = i->second.find(node);
    return j == i->second.end() ? 1 : j->second.cycles_per_flit;
  }
  int NumPaths( int src_node, int dst_node ) const {
    return (int)paths[node_router[src_node]][node_router[dst_node]].size();
  }
  // The path a packet with this key takes: key modulo the path count.
  const PCIePath & GetPath( int src_node, int dst_node, int key ) const;
  // The route of a read request from src_node (the requester) to dst_node
  // (the completer): GetPath(dst_node, src_node, key) walked backwards, so a
  // completion uses the same links as its request, in the opposite direction.
  const PCIePath & GetReversePath( int src_node, int dst_node, int key ) const;
  // Output port at router r for a head flit pinned with f->path_key.
  int PinnedOutputPort( int r, const Flit * f ) const;
  // Flits queued downstream of every router-to-router hop of the path, summed
  // (multipath_select = load_aware).
  int PathOccupancy( int src_node, int dst_node, int key ) const;
  // multipath_select = dynamic_pair and dynamic_threshold: cycles to drain the
  // path, (queued + pending) x cycles per flit summed over its router-to-router
  // hops (the worst hop with `bottleneck`). `pending` holds, per router
  // channel, the flits assigned to it earlier in this cycle.
  unsigned long long PathDrainCost( int src_node, int dst_node, int key,
                                    const vector<unsigned long long> & pending, bool bottleneck = false ) const;

  // Debug (loopfree_check_interval > 0): every pass-through a pinned packet
  // makes must belong to a live, registered loop-free unit.
  void SetLoopFreeVerifier( const LoopFreeUnits * lf ) { lf_verify = lf; }

  // Does this routing function's channel dependency graph have a cycle?
  bool dependencyGraphIsCyclic( const string & routing ) const;

  int GetN( ) const { return -1; }
  int GetK( ) const { return -1; }

  static void RegisterRoutingFunctions();
  double Capacity( ) const { return -1; }
  void InsertRandomFaults( const Configuration &config ) {}
};

void min_pcinet( const Router *r, const Flit *f, int in_channel, 
                 OutputSet *outputs, bool inject );

void ecmp_pcinet( const Router *r, const Flit *f, int in_channel, 
                  OutputSet *outputs, bool inject );

void adaptive_pcinet( const Router *r, const Flit *f, int in_channel, 
                      OutputSet *outputs, bool inject );

void pinned_pcinet( const Router *r, const Flit *f, int in_channel,
                    OutputSet *outputs, bool inject );

#endif
