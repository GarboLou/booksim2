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

/* pcinet topology file format
 *
 * Node attachments:
 * router <r_id> node <n_id> [port_type <upstream|downstream|ntb>] [domain <d_id>] [lat <l>]
 *
 * Router-to-router links:
 * router <src_r> router <dst_r> [port_type <upstream|downstream|ntb>] [link_type <transparent|nontransparent>] [domain <d_id>] [lat <l>]
 *
 * port_type is a label only. Routing takes the bridge kind from link_type and
 * the tree direction from pcinet_domain_roots.
 *
 * The simple anynet format also works:
 * router 0 node 0 node 1 5
 * router 0 router 1 10 router 2
 */

#include "pcinet.hpp"
#include <fstream>
#include <sstream>
#include <limits>
#include <algorithm>
#include <queue>
#include <set>
#include <iostream>
#include <cctype>

// [router][dest node] -> candidate output ports, for the routing functions.
static vector<map<int, vector<int> > >* global_pcinet_routing_table = NULL;
// The network, for the VC distance classes. Assumes one network per process.
static const PCINet * global_pcinet = NULL;

PCINet::PCINet( const Configuration &config, const string & name )
  : Network( config, name ), vc_classes(1), loopfree(false),
    num_router_channels(0), max_paths_per_pair(0), per_bridge_paths(false),
    cross_first(false), cross_last(false), updown(false), updown_root(0), cross_once(false),
    route_hop_cost(0), nonminimal_paths(false), table_nonminimal(false), lf_verify(NULL),
    path_stretch(-1) {

  router_list.resize(2);
  _ComputeSize( config );
  _Alloc( );
  _BuildNet( config );
}

PCINet::~PCINet() {
  if(global_pcinet == this) {
    global_pcinet = NULL;
    global_pcinet_routing_table = NULL;
  }
  for(int i = 0; i < 2; ++i) {
    for(map<int, map<int, PCIeLinkInfo> >::iterator iter = router_list[i].begin();
        iter != router_list[i].end();
        ++iter) {
      iter->second.clear();
    }
  }
}

void PCINet::_ComputeSize( const Configuration &config ) {
  // One flit is flit_bytes bytes and one cycle is ns_per_cycle ns, so a link
  // at N bytes/ns costs flit_bytes / (N * ns_per_cycle) cycles per flit.
  flit_bytes = config.GetInt("flit_bytes");
  if(flit_bytes <= 0) {
    cout << "PCINet: flit_bytes must be positive" << endl;
    exit(-1);
  }
  ns_per_cycle = config.GetFloat("ns_per_cycle");
  if(!(ns_per_cycle > 0.0)) {
    cout << "PCINet: ns_per_cycle must be positive" << endl;
    exit(-1);
  }

  file_name = config.GetStr("network_file");
  if(file_name == "") {
    cout << "PCINet: No network file name provided" << endl;
    exit(-1);
  }
  
  readFile();

  _channels = 0;
  cout << "======================== PCINet File Parsed =================\n";
  cout << "****************** Node listing **********************\n";
  for(map<int, int>::iterator iter = node_list.begin(); iter != node_list.end(); iter++) {
    cout << "Node " << iter->first 
         << "\tRouter " << iter->second 
         << "\tDomain " << node_domain[iter->first] << endl;
  }

  cout << "\n**************** Router to Node listing *************\n";
  for(map<int, map<int, PCIeLinkInfo> >::iterator iter3 = router_list[0].begin(); iter3 != router_list[0].end(); iter3++) {
    cout << "Router " << iter3->first << " (Domain " << router_domain[iter3->first] << ")" << endl;
    for(map<int, PCIeLinkInfo>::iterator iter2 = iter3->second.begin(); iter2 != iter3->second.end(); iter2++) {
      cout << "\t Node " << iter2->first 
           << " lat " << iter2->second.latency 
           << " cpf " << iter2->second.cycles_per_flit
           << " port_type " << iter2->second.port_type << endl;
    }
  }

  cout << "\n***************** Router to Router listing ************\n";
  for(map<int, map<int, PCIeLinkInfo> >::iterator iter3 = router_list[1].begin(); iter3 != router_list[1].end(); iter3++) {
    cout << "Router " << iter3->first << endl;
    if(iter3->second.size() == 0) {
      cout << "Caution Router " << iter3->first << " is not connected to any other Router\n" << endl;
    }
    for(map<int, PCIeLinkInfo>::iterator iter2 = iter3->second.begin(); iter2 != iter3->second.end(); iter2++) {
      cout << "\t Router " << iter2->first 
           << " lat " << iter2->second.latency 
           << " port_type " << iter2->second.port_type 
           << " cpf " << iter2->second.cycles_per_flit
           << " link_type " << (iter2->second.link_type == LINK_TRANSPARENT ? "transparent" : "nontransparent") << endl;
      _channels++;
    }
  }

  _size = router_list[1].size();
  _nodes = node_list.size();
}

void PCINet::_BuildNet( const Configuration &config ) {
  // The switch delay goes on every data channel into a switch but not on its
  // credit channel, so it sits once in the upstream credit loop. Routes are
  // weighed by `lat` plus this delay per hop.
  const int switch_latency = config.GetInt("pcinet_switch_latency");
  route_hop_cost = switch_latency;
  if(config.GetInt("pcinet_route_hop_cost") >= 0) {
    route_hop_cost = config.GetInt("pcinet_route_hop_cost");
  }
  if(switch_latency < 0) {
    cout << "PCINet: pcinet_switch_latency must be non-negative" << endl;
    exit(-1);
  }

  // pcinet_root_latency: the delay of a data channel into a root complex.
  const int root_latency = config.GetInt("pcinet_root_latency");
  vector<int> into_latency(_size, switch_latency);   // [router] traversal delay on its input channels
  if(root_latency >= 0) {
    const vector<int> roots = config.GetIntArray("pcinet_domain_roots");
    if(roots.empty() || (roots.size() == 1 && roots[0] < 0)) {
      cout << "PCINet: pcinet_root_latency needs pcinet_domain_roots" << endl;
      exit(-1);
    }
    for(size_t i = 0; i < roots.size(); ++i) {
      if(roots[i] < 0 || roots[i] >= _size) {
        cout << "PCINet: pcinet_domain_roots names router " << roots[i]
             << ", which this topology does not have" << endl;
        exit(-1);
      }
      into_latency[roots[i]] = root_latency;
    }
    if(config.GetInt("pcinet_route_hop_cost") < 0) {   // routes are weighed by delay: count the root's
      for(map<int, map<int, PCIeLinkInfo> >::iterator ri = router_list[1].begin(); ri != router_list[1].end(); ++ri) {
        for(map<int, PCIeLinkInfo>::iterator li = ri->second.begin(); li != ri->second.end(); ++li) {
          li->second.hop_extra = into_latency[li->first] - switch_latency;
        }
      }
    }
    cout << "PCINet: pcinet_root_latency = " << root_latency << " on the channels into " << roots.size()
         << " root complex(es); other routers " << switch_latency << endl;
  }

  // pcinet_route_rank: fixed route weights per kind of link.
  const string route_rank = config.GetStr("pcinet_route_rank");
  if(route_rank != "delay" && route_rank != "ntb_first" && route_rank != "root_first") {
    cout << "PCINet: pcinet_route_rank must be delay, ntb_first or root_first (got " << route_rank << ")" << endl;
    exit(-1);
  }
  if(route_rank != "delay") {
    const bool ntb_first = (route_rank == "ntb_first");
    const int w_switch = 2, w_root = ntb_first ? 155 : 2, w_ntb = ntb_first ? 21 : 20, w_upi = 30;
    vector<char> is_root(_size, 0);
    const vector<int> roots = config.GetIntArray("pcinet_domain_roots");
    for(size_t i = 0; i < roots.size(); ++i) {
      if(roots[i] >= 0 && roots[i] < _size) is_root[roots[i]] = 1;
    }
    int n_kind[4] = {0, 0, 0, 0};
    for(map<int, map<int, PCIeLinkInfo> >::iterator ri = router_list[1].begin(); ri != router_list[1].end(); ++ri) {
      for(map<int, PCIeLinkInfo>::iterator li = ri->second.begin(); li != ri->second.end(); ++li) {
        const int ends = is_root[ri->first] + is_root[li->first];
        int kind;                                   // 0 switch, 1 NTB, 2 inter-socket, 3 root port
        if(li->second.link_type == LINK_NON_TRANSPARENT) kind = 1;
        else if(ends == 2) kind = 2;
        else if(ends == 1) kind = 3;
        else kind = 0;
        li->second.route_weight = (kind == 0) ? w_switch : (kind == 1) ? w_ntb : (kind == 2) ? w_upi : w_root;
        li->second.hop_extra = 0;                   // the root complex's delay is not part of the ranking
        ++n_kind[kind];
      }
    }
    cout << "PCINet: pcinet_route_rank = " << route_rank << ": route weights switch " << w_switch << ", NTB " << w_ntb
         << ", inter-socket " << w_upi << ", root port " << w_root << " (link directions: " << n_kind[0] << " switch, "
         << n_kind[1] << " NTB, " << n_kind[2] << " inter-socket, " << n_kind[3] << " root port)" << endl;
  }

  int * outport = (int*)malloc(sizeof(int)*_size);
  for(int i = 0; i < _size; i++) { outport[i] = 0; }

  cout << "========================== Node to Router =====================\n";
  for(map<int, map<int, PCIeLinkInfo> >::iterator niter = router_list[0].begin(); niter != router_list[0].end(); niter++) {
    map<int, map<int, PCIeLinkInfo> >::iterator riter = router_list[1].find(niter->first);
    int radix = niter->second.size() + riter->second.size();
    int node = niter->first;
    cout << "router " << node << " radix " << radix << endl;
    
    ostringstream router_name;
    router_name << "router_" << node;
    _routers[node] = Router::NewRouter( config, this, router_name.str( ), node, radix, radix );
    _timed_modules.push_back(_routers[node]);

    for(map<int, PCIeLinkInfo>::iterator nniter = niter->second.begin(); nniter != niter->second.end(); nniter++) {
      int link = nniter->first;
      (niter->second)[link].port = outport[node];
      outport[node]++;
      cout << "\t connected to node " << link << " at outport " << nniter->second.port
           << " lat " << nniter->second.latency << endl;
      
      _inject[link]->SetLatency(nniter->second.latency + into_latency[node]);
      _inject_cred[link]->SetLatency(nniter->second.latency);
      _eject[link]->SetLatency(nniter->second.latency);
      _eject_cred[link]->SetLatency(nniter->second.latency);
      // Rate-limit the endpoint links; credit channels stay at one per
      // cycle because a PCIe credit is a DLLP, not a data payload.
      _inject[link]->SetCyclesPerFlit(nniter->second.cycles_per_flit);
      _eject[link]->SetCyclesPerFlit(nniter->second.cycles_per_flit);

      _routers[node]->AddInputChannel( _inject[link], _inject_cred[link] );
      _routers[node]->AddOutputChannel( _eject[link], _eject_cred[link] );
    }
  }

  cout << "========================== Router to Router =====================\n";
  int channel_count = 0; 
  for(map<int, map<int, PCIeLinkInfo> >::iterator niter = router_list[0].begin(); niter != router_list[0].end(); niter++) {
    map<int, map<int, PCIeLinkInfo> >::iterator riter = router_list[1].find(niter->first);
    int node = niter->first;
    cout << "router " << node << endl;
    for(map<int, PCIeLinkInfo>::iterator rriter = riter->second.begin(); rriter != riter->second.end(); rriter++) {
      int other_node = rriter->first;
      int link = channel_count;
      (riter->second)[other_node].port = outport[node];
      outport[node]++;
      cout << "\t connected to router " << other_node << " using link " << link
           << " at outport " << rriter->second.port
           << " lat " << rriter->second.latency << endl;

      _chan[link]->SetLatency(rriter->second.latency + into_latency[other_node]);
      _chan_cred[link]->SetLatency(rriter->second.latency);
      _chan[link]->SetCyclesPerFlit(rriter->second.cycles_per_flit);

      _routers[node]->AddOutputChannel( _chan[link], _chan_cred[link] );
      _routers[other_node]->AddInputChannel( _chan[link], _chan_cred[link] );

      if(rriter->second.credits.Any()) {
        // This link direction has its own credit pools: rebuild the sender's
        // credit state and the receiver's input storage from a configuration
        // copy that carries them. Every other port keeps the global pools.
        ostringstream where;
        where << "link router " << node << " -> router " << other_node;
        Configuration port_config = config;
        ApplyPcieLinkCredits(port_config, rriter->second.credits, where.str());
        _routers[node]->SetOutputPcieCredits(rriter->second.port, port_config);
        _routers[other_node]->SetInputStorage(_routers[other_node]->NumInputChannels() - 1,
                                              port_config);
      }
      channel_count++;
    }
  }

  free(outport);

  // A rate-limited channel makes flits queue in IQRouter::_output_buffer. With
  // output_buffer_size == -1 that queue has no backpressure and latency is
  // silently wrong, so a derated link needs a finite buffer.
  bool derated = false;
  for(int lt = 0; lt < 2 && !derated; ++lt) {
    for(map<int, map<int, PCIeLinkInfo> >::iterator ri = router_list[lt].begin();
        ri != router_list[lt].end() && !derated; ++ri) {
      for(map<int, PCIeLinkInfo>::iterator li = ri->second.begin();
          li != ri->second.end(); ++li) {
        if(li->second.cycles_per_flit > 1) { derated = true; break; }
      }
    }
  }
  if(derated && config.GetInt("output_buffer_size") <= 0) {
    cout << "PCINet: this topology has links slower than 1 flit/cycle, which "
         << "requires a finite output_buffer_size (currently "
         << config.GetInt("output_buffer_size") << "). Set e.g. "
         << "output_buffer_size = 4; in the config." << endl;
    exit(-1);
  }

  path_stretch = config.GetInt("pcinet_path_stretch");
  {
    const vector<int> inert = config.GetIntArray("pcinet_inert_nodes");
    inert_nodes.insert(inert.begin(), inert.end());
    for(set<int>::const_iterator it = inert_nodes.begin(); it != inert_nodes.end(); ++it) {
      if(!node_list.count(*it)) {
        cout << "PCINet: pcinet_inert_nodes: node " << *it << " is not in the topology" << endl;
        exit(-1);
      }
    }
    if(!inert_nodes.empty()) {
      cout << "PCINet: " << inert_nodes.size() << " inert node(s) (pcinet_inert_nodes), first "
           << *inert_nodes.begin() << ": not path endpoints" << endl;
    }
  }
  max_paths_per_pair = config.GetInt("max_paths_per_pair");
  if(max_paths_per_pair < 1) {
    cout << "PCINet: max_paths_per_pair must be at least 1" << endl;
    exit(-1);
  }

  const string xdom = config.GetStr("pcinet_cross_domain_paths");
  if(xdom == "per_bridge") {
    per_bridge_paths = true;
    if(config.GetStr("routing_function") != "pinned") {
      cout << "PCINet: pcinet_cross_domain_paths = per_bridge needs routing_function "
           << "= pinned: only a sender-chosen path can take a route that is not "
           << "shortest (got " << config.GetStr("routing_function") << ")" << endl;
      exit(-1);
    }
  } else if(xdom != "shortest") {
    cout << "PCINet: pcinet_cross_domain_paths must be shortest or per_bridge (got "
         << xdom << ")" << endl;
    exit(-1);
  }

  const string tiebreak = config.GetStr("pcinet_min_tiebreak");
  if(tiebreak == "cross_first" || tiebreak == "cross_last") {
    cross_first = (tiebreak == "cross_first");
    cross_last = (tiebreak == "cross_last");
    if(config.GetStr("routing_function") != "min" &&
       !(config.GetStr("routing_function") == "pinned" && config.GetStr("pcinet_pinned_first") == "min_route")) {
      cout << "PCINet: pcinet_min_tiebreak = " << tiebreak << " orders the candidates "
           << "routing_function = min chooses from (got "
           << config.GetStr("routing_function") << ")" << endl;
      exit(-1);
    }
  } else if(tiebreak != "port") {
    cout << "PCINet: pcinet_min_tiebreak must be port, cross_first or cross_last (got "
         << tiebreak << ")" << endl;
    exit(-1);
  }

  const string first = config.GetStr("pcinet_pinned_first");
  if(first != "enumeration" && first != "min_route") {
    cout << "PCINet: pcinet_pinned_first must be enumeration or min_route (got " << first << ")" << endl;
    exit(-1);
  }
  pinned_first_min = (first == "min_route");

  const string filter = config.GetStr("pcinet_route_filter");
  if(filter == "updown") {
    updown = true;
    updown_root = config.GetInt("pcinet_updown_root");
    if(router_list[1].find(updown_root) == router_list[1].end()) {
      cout << "PCINet: pcinet_updown_root = " << updown_root
           << " is not a router of this topology" << endl;
      exit(-1);
    }
  } else if(filter == "cross_once") {
    cross_once = true;
  } else if(filter != "none") {
    cout << "PCINet: pcinet_route_filter must be none, updown or cross_once (got "
         << filter << ")" << endl;
    exit(-1);
  }

  buildRoutingTable(config);
  setupDeadlockAvoidance(config);
}

void PCINet::RegisterRoutingFunctions() {
  gRoutingFunctionMap["min_pcinet"] = &min_pcinet;
  gRoutingFunctionMap["ecmp_pcinet"] = &ecmp_pcinet;
  gRoutingFunctionMap["adaptive_pcinet"] = &adaptive_pcinet;
  gRoutingFunctionMap["pinned_pcinet"] = &pinned_pcinet;
}

// Narrow [vcBegin, vcEnd] to the slice owned by distance class cls of classes.
// Class 0 (the last router-to-router hop, which every multi-switch packet
// takes) gets any remainder VCs.
static void narrow_to_vc_class( int & vcBegin, int & vcEnd, int cls, int classes ) {
  int span = vcEnd - vcBegin + 1;
  if(span < classes) {
    cout << "PCINet: deadlock avoidance needs " << classes << " VCs per "
         << "traffic type, but VC range [" << vcBegin << "," << vcEnd
         << "] has only " << span << ". Raise num_vcs (and widen the "
         << "*_begin_vc/*_end_vc ranges if P/NP/Cpl classes are in use)." << endl;
    exit(-1);
  }
  int per = span / classes;
  int rem = span % classes;
  vcBegin += cls * per + min(cls, rem);
  vcEnd = vcBegin + per + (cls < rem ? 1 : 0) - 1;
}

static void apply_vc_range( const Router *r, const Flit *f, OutputSet *outputs,
                            int out_port ) {
  int vcBegin = 0, vcEnd = gNumVCs - 1;
  if ( f->type == Flit::READ_REQUEST ) {
    vcBegin = gReadReqBeginVC;
    vcEnd   = gReadReqEndVC;
  } else if ( f->type == Flit::WRITE_REQUEST ) {
    vcBegin = gWriteReqBeginVC;
    vcEnd   = gWriteReqEndVC;
  } else if ( f->type ==  Flit::READ_REPLY ) {
    vcBegin = gReadReplyBeginVC;
    vcEnd   = gReadReplyEndVC;
  } else if ( f->type ==  Flit::WRITE_REPLY ) {
    vcBegin = gWriteReplyBeginVC;
    vcEnd   = gWriteReplyEndVC;
  }

  // Injection (out_port == -1) and ejection hops keep the whole range: neither
  // can be part of a dependency cycle.
  if(out_port >= 0 && global_pcinet != NULL) {
    int cls = global_pcinet->VcClass(r->GetID(), out_port, f->dest);
    if(cls >= 0) {
      narrow_to_vc_class(vcBegin, vcEnd, cls, global_pcinet->NumVcClasses());
    }
  }

  outputs->Clear( );
  outputs->AddRange( out_port, vcBegin, vcEnd );
}

void min_pcinet( const Router *r, const Flit *f, int in_channel,
                 OutputSet *outputs, bool inject ) {
  int out_port = -1;
  if(!inject) {
    assert(global_pcinet_routing_table != NULL);
    assert((*global_pcinet_routing_table)[r->GetID()].count(f->dest) != 0);
    const vector<int> &cand = (*global_pcinet_routing_table)[r->GetID()][f->dest];
    assert(!cand.empty());
    out_port = cand[0]; // Primary / first shortest path
  }
  apply_vc_range(r, f, outputs, out_port);
}

void ecmp_pcinet( const Router *r, const Flit *f, int in_channel, 
                  OutputSet *outputs, bool inject ) {
  int out_port = -1;
  if(!inject) {
    assert(global_pcinet_routing_table != NULL);
    assert((*global_pcinet_routing_table)[r->GetID()].count(f->dest) != 0);
    const vector<int> &cand = (*global_pcinet_routing_table)[r->GetID()][f->dest];
    assert(!cand.empty());
    // Packet-consistent hashing across equal-cost candidate paths
    out_port = cand[f->pid % cand.size()];
  }
  apply_vc_range(r, f, outputs, out_port);
}

void adaptive_pcinet( const Router *r, const Flit *f, int in_channel, 
                      OutputSet *outputs, bool inject ) {
  int out_port = -1;
  if(!inject) {
    assert(global_pcinet_routing_table != NULL);
    assert((*global_pcinet_routing_table)[r->GetID()].count(f->dest) != 0);
    const vector<int> &cand = (*global_pcinet_routing_table)[r->GetID()][f->dest];
    assert(!cand.empty());
    if (cand.size() == 1) {
      out_port = cand[0];
    } else {
      // GetUsedCredit() is the downstream buffer's occupancy, so the least
      // congested candidate is the minimum.
      int min_used = numeric_limits<int>::max();
      int best_port = cand[0];
      for (size_t i = 0; i < cand.size(); ++i) {
        int p = cand[i];
        int used = r->GetUsedCredit(p);
        if (used < min_used) {
          min_used = used;
          best_port = p;
        }
      }
      out_port = best_port;
    }
  }
  apply_vc_range(r, f, outputs, out_port);
}

// The sender chose the path (Flit::path_key); every switch just follows it.
void pinned_pcinet( const Router *r, const Flit *f, int in_channel,
                    OutputSet *outputs, bool inject ) {
  int out_port = -1;
  if(!inject) {
    assert(global_pcinet != NULL);
    out_port = global_pcinet->PinnedOutputPort(r->GetID(), f);
  }
  apply_vc_range(r, f, outputs, out_port);
}

const PCIePath & PCINet::GetPath( int src_node, int dst_node, int key ) const {
  const vector<PCIePath> & P = paths[node_router[src_node]][node_router[dst_node]];
  if(P.empty() || key < 0) {
    cout << "PCINet: no path from node " << src_node << " to node " << dst_node
         << " (key " << key << ")" << endl;
    exit(-1);
  }
  return P[key % P.size()];
}

const PCIePath & PCINet::GetReversePath( int src_node, int dst_node, int key ) const {
  const int s = node_router[src_node], t = node_router[dst_node];
  const vector<PCIePath> & fwd = paths[t][s];
  if(fwd.empty() || key < 0) {
    cout << "PCINet: no path from node " << dst_node << " to node " << src_node
         << " to reverse (key " << key << ")" << endl;
    exit(-1);
  }
  vector<PCIePath> & rev = reverse_paths[make_pair(s, t)];
  if(rev.empty()) {
    rev.resize(fwd.size());
    for(size_t k = 0; k < fwd.size(); ++k) {
      PCIePath & p = rev[k];
      p.routers.assign(fwd[k].routers.rbegin(), fwd[k].routers.rend());
      for(size_t i = 0; i + 1 < p.routers.size(); ++i) {
        // One link per router pair, so the port back is the one that leads to
        // the previous router of the forward path.
        const map<int, PCIeLinkInfo> & links = router_list[1].find(p.routers[i])->second;
        p.ports.push_back(links.find(p.routers[i+1])->second.port);
      }
      finishPath(s, t, p);
    }
  }
  return rev[key % rev.size()];
}

int PCINet::PinnedOutputPort( int r, const Flit * f ) const {
  if(f->path_key < 0) {
    cout << "PCINet: routing_function = pinned needs every packet to carry a "
         << "path key, which only the flow traffic manager (sim_type = flow) "
         << "assigns; packet " << f->pid << " has none." << endl;
    exit(-1);
  }
  const PCIePath & p = f->path_reverse ? GetReversePath(f->src, f->dest, f->path_key)
                                       : GetPath(f->src, f->dest, f->path_key);
  for(size_t i = 0; i < p.routers.size(); ++i) {
    if(p.routers[i] == r) {
      // A pass-through: the packet reaches r from routers[i-1] and leaves
      // toward routers[i+1]. Under loopfree it must still be registered.
      if(lf_verify && i >= 1 && i < p.ports.size() &&
         !lf_verify->Holds(f->lf_unit, &p.turns)) {
        cout << "PCINet: loopfree violation: packet " << f->pid << " ("
             << f->src << "->" << f->dest << ") passes through router " << r
             << " without a registered unit (lf_unit " << f->lf_unit << ")" << endl;
        exit(-1);
      }
      return (i < p.ports.size()) ? p.ports[i] : node_port[f->dest];
    }
  }
  cout << "PCINet: path-consistency violation: packet " << f->pid << " ("
       << f->src << "->" << f->dest << ", key " << f->path_key
       << ") is at router " << r << ", which is not on its path [";
  for(size_t i = 0; i < p.routers.size(); ++i) {
    cout << (i ? " " : "") << p.routers[i];
  }
  cout << "]" << endl;
  exit(-1);
  return -1;
}

void PCINet::buildRoutingTable( const Configuration &config ) {
  cout << "========================== PCINet Routing Table Generation =====================\n";

  // Port maps for the routing functions. Ports were assigned in _BuildNet.
  node_router.assign(_nodes, -1);
  for(map<int, int>::iterator ni = node_list.begin(); ni != node_list.end(); ++ni) {
    node_router[ni->first] = ni->second;
  }
  port_next_router.assign(_size, vector<int>());
  port_channel.assign(_size, vector<int>());
  num_router_channels = 0;
  for(int r = 0; r < _size; ++r) {
    port_next_router[r].assign(router_list[0][r].size() + router_list[1][r].size(), -1);
    port_channel[r].assign(port_next_router[r].size(), -1);
    for(map<int, PCIeLinkInfo>::iterator li = router_list[1][r].begin();
        li != router_list[1][r].end(); ++li) {
      port_next_router[r][li->second.port] = li->first;
    }
    for(size_t p = 0; p < port_next_router[r].size(); ++p) {
      if(port_next_router[r][p] >= 0) port_channel[r][p] = num_router_channels++;
    }
  }
  node_port.assign(_nodes, -1);
  for(int r = 0; r < _size; ++r) {
    for(map<int, PCIeLinkInfo>::iterator li = router_list[0][r].begin();
        li != router_list[0][r].end(); ++li) {
      node_port[li->first] = li->second.port;
    }
  }

  computeDistances();
  router_dom.assign(_size, 0);
  for(int r = 0; r < _size; ++r) {
    map<int, int>::const_iterator di = router_domain.find(r);
    if(di != router_domain.end()) router_dom[r] = di->second;
  }
  if(updown) computeUpDownLevels();
  if(cross_once) computeTreeLevels(config);

  routing_table.resize(_size);
  for(int i = 0; i < _size; i++) {
    route(i);
  }
  if(updown) applyUpDownToTable();
  if(cross_once) applyCrossOnceToTable();
  enumeratePaths();
  global_pcinet_routing_table = &routing_table;
  global_pcinet = this;
}

// Hop count from the root over router-to-router links. An unreachable router
// keeps level -1 and every hop at it counts as down.
void PCINet::computeUpDownLevels() {
  updown_level.assign(_size, -1);
  updown_level[updown_root] = 0;
  list<int> frontier(1, updown_root);
  while(!frontier.empty()) {
    int r = frontier.front();
    frontier.pop_front();
    const map<int, PCIeLinkInfo> & nbrs = router_list[1].find(r)->second;
    for(map<int, PCIeLinkInfo>::const_iterator li = nbrs.begin(); li != nbrs.end(); ++li) {
      if(updown_level[li->first] < 0) {
        updown_level[li->first] = updown_level[r] + 1;
        frontier.push_back(li->first);
      }
    }
  }
  int deepest = 0;
  for(int r = 0; r < _size; ++r) deepest = max(deepest, updown_level[r]);
  cout << "PCINet: up*/down* routes rooted at router " << updown_root
       << " (" << deepest + 1 << " levels)" << endl;
}

// Up: toward the root, or to a lower router id on the same level.
bool PCINet::upHop( int r, int n ) const {
  if(updown_level[n] != updown_level[r]) return updown_level[n] < updown_level[r];
  return n < r;
}

// Valid when no up hop follows a down hop.
bool PCINet::pathIsUpDown( const vector<int> & routers ) const {
  bool descended = false;
  for(size_t i = 1; i < routers.size(); ++i) {
    if(upHop(routers[i-1], routers[i])) {
      if(descended) return false;
    } else {
      descended = true;
    }
  }
  return true;
}

// Shared tail of the route filters: at every router, the filter's chosen port
// toward `dest` (attached to router t) moves to the front of the candidate
// list; a router no valid route reaches keeps its list and is counted.
void PCINet::promoteChoices( int dest, int t, const vector<int> & choice, FilterCounts & n ) {
  const int inf = numeric_limits<int>::max();
  for(int r = 0; r < _size; ++r) {
    if(r == t || router_dist[r][t] == inf) continue;
    map<int, vector<int> >::iterator ci = routing_table[r].find(dest);
    if(ci == routing_table[r].end()) continue;
    vector<int> & cand = ci->second;
    if(choice[r] < 0) { ++n.unreachable; continue; }
    if(cand[0] == choice[r]) continue;
    ++n.changed;
    vector<int> ordered(1, choice[r]);
    bool was_candidate = false;
    for(size_t p = 0; p < cand.size(); ++p) {
      if(cand[p] == choice[r]) was_candidate = true;
      else ordered.push_back(cand[p]);
    }
    if(!was_candidate) ++n.longer;
    cand = ordered;
  }
}

void PCINet::reportFilter( const char * name, const FilterCounts & n ) const {
  cout << "PCINet: " << name << " filter on min: " << n.changed
       << " (router, destination) next hops changed, " << n.longer
       << " of them to a route longer than the shortest";
  if(n.unreachable > 0) {
    cout << "; " << n.unreachable << " have no " << name << " route and keep their first candidate";
  }
  cout << endl;
}

// Gives every router the cheapest valid memoryless route per destination
// (Dijkstra over all router-to-router links). A route is valid when its next
// hop is a down hop to a router whose route only descends, or an up hop to a
// router with a valid route. It may be longer than the shortest path.
void PCINet::applyUpDownToTable() {
  const int inf = numeric_limits<int>::max();
  FilterCounts counts;
  for(map<int, int>::const_iterator ni = node_list.begin(); ni != node_list.end(); ++ni) {
    const int dest = ni->first, t = ni->second;
    vector<int> cost(_size, inf), choice(_size, -1);
    vector<bool> down_only(_size, false), settled(_size, false);
    cost[t] = 0;
    down_only[t] = true;
    for(;;) {
      int r = -1;
      for(int i = 0; i < _size; ++i) {
        if(!settled[i] && cost[i] != inf && (r < 0 || cost[i] < cost[r])) r = i;
      }
      if(r < 0) break;
      settled[r] = true;
      // Relax every router q with a link into r.
      for(int q = 0; q < _size; ++q) {
        if(settled[q] || q == t) continue;
        map<int, PCIeLinkInfo>::const_iterator li = router_list[1].find(q)->second.find(r);
        if(li == router_list[1].find(q)->second.end()) continue;
        const bool up = upHop(q, r);
        if(!up && !down_only[r]) continue;   // a descent must stay a descent
        const int c = hopCost(li->second) + cost[r];
        if(c < cost[q]) {
          cost[q] = c;
          choice[q] = li->second.port;
          down_only[q] = !up;
        }
      }
    }
    promoteChoices(dest, t, choice, counts);
  }
  if(counts.longer > 0) table_nonminimal = true;
  reportFilter("up*/down*", counts);
}

// Hop classes for cross_once. Each socket's root complex roots a tree over
// the transparent links (pcinet_domain_roots, one router per domain, required).
enum CrossOnceHop { HOP_UP = 0, HOP_LATERAL, HOP_CROSS, HOP_DOWN };

void PCINet::computeTreeLevels( const Configuration &config ) {
  int domains = 0;
  for(int r = 0; r < _size; ++r) domains = max(domains, router_dom[r] + 1);
  domain_root.assign(domains, -1);
  const vector<int> roots = config.GetIntArray("pcinet_domain_roots");
  const bool roots_given = !(roots.empty() || (roots.size() == 1 && roots[0] < 0));
  if(!roots_given) {
    cout << "PCINet: pcinet_route_filter = cross_once needs pcinet_domain_roots = {r0,r1,...}, "
         << "the root complex router of each domain" << endl;
    exit(-1);
  }
  for(size_t i = 0; i < roots.size(); ++i) {
    const int r = roots[i];
    if(r < 0 || r >= _size) {
      cout << "PCINet: pcinet_domain_roots names router " << r
           << ", which this topology does not have" << endl;
      exit(-1);
    }
    if(domain_root[router_dom[r]] >= 0) {
      cout << "PCINet: pcinet_domain_roots names two routers in domain "
           << router_dom[r] << endl;
      exit(-1);
    }
    domain_root[router_dom[r]] = r;
  }
  for(int r = 0; r < _size; ++r) {
    if(domain_root[router_dom[r]] < 0) {
      cout << "PCINet: pcinet_domain_roots names no router of domain " << router_dom[r]
           << " (router " << r << " is in it); cross_once needs one root per domain" << endl;
      exit(-1);
    }
  }
  const int unset = numeric_limits<int>::min();
  tree_level.assign(_size, unset);
  for(int d = 0; d < domains; ++d) {
    if(domain_root[d] < 0) continue;
    tree_level[domain_root[d]] = 0;
    list<int> frontier(1, domain_root[d]);
    while(!frontier.empty()) {
      const int r = frontier.front();
      frontier.pop_front();
      const map<int, PCIeLinkInfo> & nbrs = router_list[1].find(r)->second;
      for(map<int, PCIeLinkInfo>::const_iterator li = nbrs.begin(); li != nbrs.end(); ++li) {
        const int n = li->first;
        if(router_dom[n] != d || li->second.link_type != LINK_TRANSPARENT || tree_level[n] != unset) continue;
        tree_level[n] = tree_level[r] + 1;
        frontier.push_back(n);
      }
    }
  }
  // A switch that only NTBs reach (an NTB spine over a socket's switches)
  // sits one level above the highest switch it joins, so hops to it climb
  // and hops from it descend. Repeat until every router has a level.
  for(bool progress = true; progress;) {
    progress = false;
    for(int r = 0; r < _size; ++r) {
      if(tree_level[r] != unset) continue;
      int above = numeric_limits<int>::max();
      const map<int, PCIeLinkInfo> & nbrs = router_list[1].find(r)->second;
      for(map<int, PCIeLinkInfo>::const_iterator li = nbrs.begin(); li != nbrs.end(); ++li) {
        if(router_dom[li->first] == router_dom[r] && tree_level[li->first] != unset) {
          above = min(above, tree_level[li->first]);
        }
      }
      if(above != numeric_limits<int>::max()) {
        tree_level[r] = above - 1;
        progress = true;
      }
    }
  }
  cout << "PCINet: cross_once routes; socket roots:";
  for(int d = 0; d < domains; ++d) cout << " domain " << d << " -> router " << domain_root[d];
  cout << endl;
  for(int r = 0; r < _size; ++r) {
    if(tree_level[r] == unset) {
      cout << "PCINet: cross_once: router " << r << " has no link into its domain's tree "
           << "(root router " << domain_root[router_dom[r]] << ")" << endl;
      exit(-1);
    }
  }
}

// Inside a socket a hop climbs or descends by tree level; a same-level NTB
// (a ring or mesh over one level of switches) is lateral. An NTB to a switch
// on another level, such as a spine, climbs or descends like a tree link.
int PCINet::hopClass( int r, int n ) const {
  if(router_dom[r] != router_dom[n]) return HOP_CROSS;
  if(tree_level[n] == tree_level[r]) return HOP_LATERAL;
  return tree_level[n] < tree_level[r] ? HOP_UP : HOP_DOWN;
}

// U* L* D* X? D*: climb, then sideways with the router ids running one way,
// then down inside the own socket, at most one crossing, then only down.
bool PCINet::pathIsCrossOnce( const vector<int> & routers ) const {
  int phase = 0;           // 0 climbing, 1 lateral, 2 descending before the crossing, 3 crossed
  int lateral_dir = 0;
  for(size_t i = 1; i < routers.size(); ++i) {
    const int r = routers[i-1], n = routers[i];
    switch(hopClass(r, n)) {
    case HOP_UP:
      if(phase > 0) return false;
      break;
    case HOP_LATERAL: {
      if(phase > 1) return false;
      const int dir = (n > r) ? 1 : -1;
      if(lateral_dir != 0 && dir != lateral_dir) return false;
      lateral_dir = dir;
      phase = 1;
      break;
    }
    case HOP_CROSS:
      if(phase > 2) return false;
      phase = 3;
      break;
    default:
      if(phase < 2) phase = 2;
    }
  }
  return true;
}

// Memoryless cross_once routes per destination, as applyUpDownToTable does
// for up*/down*. Each settled router carries the shape its route starts with,
// which decides the hops that may come before it (U* L* D* X? D*).
void PCINet::applyCrossOnceToTable() {
  enum Shape { SH_NONE = 0, SH_UP, SH_LAT_INC, SH_LAT_DEC, SH_PRE_DOWN, SH_DOWN, SH_CROSSED };
  const int inf = numeric_limits<int>::max();
  FilterCounts counts;
  for(map<int, int>::const_iterator ni = node_list.begin(); ni != node_list.end(); ++ni) {
    const int dest = ni->first, t = ni->second;
    vector<int> cost(_size, inf), choice(_size, -1), shape(_size, SH_NONE);
    vector<bool> settled(_size, false);
    cost[t] = 0;
    shape[t] = SH_DOWN;
    for(;;) {
      int r = -1;
      for(int i = 0; i < _size; ++i) {
        if(!settled[i] && cost[i] != inf && (r < 0 || cost[i] < cost[r])) r = i;
      }
      if(r < 0) break;
      settled[r] = true;
      for(int q = 0; q < _size; ++q) {
        if(settled[q] || q == t) continue;
        const map<int, PCIeLinkInfo> & nbrs = router_list[1].find(q)->second;
        map<int, PCIeLinkInfo>::const_iterator li = nbrs.find(r);
        if(li == nbrs.end()) continue;
        const int sr = shape[r];
        int next_shape;
        switch(hopClass(q, r)) {
        case HOP_UP:
          next_shape = SH_UP;
          break;
        case HOP_LATERAL: {
          const int want = (r > q) ? SH_LAT_INC : SH_LAT_DEC;
          if(sr != want && sr != SH_PRE_DOWN && sr != SH_DOWN && sr != SH_CROSSED) continue;
          next_shape = want;
          break;
        }
        case HOP_CROSS:
          if(sr != SH_DOWN) continue;
          next_shape = SH_CROSSED;
          break;
        default:
          if(sr != SH_PRE_DOWN && sr != SH_DOWN && sr != SH_CROSSED) continue;
          next_shape = (sr == SH_DOWN) ? SH_DOWN : SH_PRE_DOWN;
        }
        const int c = hopCost(li->second) + cost[r];
        if(c < cost[q]) {
          cost[q] = c;
          choice[q] = li->second.port;
          shape[q] = next_shape;
        }
      }
    }
    promoteChoices(dest, t, choice, counts);
  }
  if(counts.longer > 0) table_nonminimal = true;
  reportFilter("cross_once", counts);
}

// Depth-first over next hops that stay on a shortest path to t, in
// neighbor-map order, so the path order (and hence what a path key selects)
// is deterministic.
void PCINet::enumerateFrom( int r, int t, PCIePath & cur, vector<PCIePath> & out,
                            bool & truncated, const vector<vector<int> > & dist,
                            int domain ) const {
  if(r == t) {
    if((int)out.size() >= max_paths_per_pair) {
      truncated = true;
      return;
    }
    out.push_back(cur);
    return;
  }
  const map<int, PCIeLinkInfo> & nbrs = router_list[1].find(r)->second;
  for(map<int, PCIeLinkInfo>::const_iterator li = nbrs.begin(); li != nbrs.end(); ++li) {
    int n = li->first;
    if(domain >= 0 && router_dom[n] != domain) continue;
    if(dist[n][t] == numeric_limits<int>::max() ||
       hopCost(li->second) + dist[n][t] != dist[r][t]) {
      continue;
    }
    cur.ports.push_back(li->second.port);
    cur.routers.push_back(n);
    enumerateFrom(n, t, cur, out, truncated, dist, domain);
    cur.routers.pop_back();
    cur.ports.pop_back();
    if(truncated) return;
  }
}

bool PCINet::hasEndpoint( int r ) const {
  map<int, map<int, PCIeLinkInfo> >::const_iterator nl = router_list[0].find(r);
  if(nl == router_list[0].end()) return false;
  for(map<int, PCIeLinkInfo>::const_iterator it = nl->second.begin(); it != nl->second.end(); ++it) {
    if(!inert_nodes.count(it->first)) return true;
  }
  return false;
}

// Only between routers that have nodes attached: paths between other routers
// would add pass-throughs no packet makes and can make an acyclic fabric look
// cyclic.
void PCINet::enumeratePaths() {
  const int inf = numeric_limits<int>::max();
  if(per_bridge_paths) computeIntraDomainDistances();

  paths.assign(_size, vector<vector<PCIePath> >(_size));
  size_t pairs = 0, total = 0, most = 0, unsupported = 0;
  size_t updown_dropped = 0, updown_unfiltered = 0;
  pair<int, int> first_unsupported(-1, -1);
  for(int s = 0; s < _size; ++s) {
    for(int t = 0; t < _size; ++t) {
      if(router_dist[s][t] == inf) continue;
      if(!hasEndpoint(s) || !hasEndpoint(t)) continue;
      bool truncated = false;
      if(per_bridge_paths) {
        // The policy holds per pair, with no fallback: a pair that no single
        // bridge connects, or a same-domain pair with no route inside its
        // domain, gets no path, and InjectFlow rejects pinned flows for it.
        if(router_dom[s] != router_dom[t]) {
          enumerateCrossDomain(s, t, paths[s][t], truncated);
        } else if(intra_dist[s][t] != inf) {
          PCIePath cur;
          cur.routers.push_back(s);
          enumerateFrom(s, t, cur, paths[s][t], truncated, intra_dist, router_dom[s]);
        }
        if(paths[s][t].empty()) {
          if(unsupported == 0) {
            first_unsupported = make_pair(s, t);
          }
          ++unsupported;
          continue;
        }
      } else if(path_stretch >= 0 && cross_once) {
        enumerateCrossOnceAll(s, t, paths[s][t], truncated);
      } else {
        PCIePath cur;
        cur.routers.push_back(s);
        enumerateFrom(s, t, cur, paths[s][t], truncated, router_dist, -1);
      }
      if(truncated) {
        cout << "PCINet: WARNING: router " << s << " -> " << t << " has more than "
             << max_paths_per_pair << " paths; keeping the first "
             << max_paths_per_pair << " (max_paths_per_pair)" << endl;
      }
      if((updown || cross_once) && !(path_stretch >= 0 && cross_once)) {
        // Keep the paths the filter allows; a pair with none keeps all of its
        // paths and is counted, so the sender can still reach it.
        vector<PCIePath> kept;
        for(size_t k = 0; k < paths[s][t].size(); ++k) {
          const vector<int> & rs = paths[s][t][k].routers;
          if(updown ? pathIsUpDown(rs) : pathIsCrossOnce(rs)) kept.push_back(paths[s][t][k]);
        }
        if(kept.empty()) {
          ++updown_unfiltered;
        } else {
          updown_dropped += paths[s][t].size() - kept.size();
          paths[s][t] = kept;
        }
      }
      for(size_t k = 0; k < paths[s][t].size(); ++k) {
        finishPath(s, t, paths[s][t][k]);
        if(!paths[s][t][k].minimal) nonminimal_paths = true;
      }
      if(pinned_first_min) minRouteFirst(s, t);
      ++pairs;
      total += paths[s][t].size();
      most = max(most, paths[s][t].size());
    }
  }
  if(unsupported > 0) {
    cout << "PCINet: per_bridge: " << unsupported << " router pair(s) have no "
         << "route under the policy (one bridge crossing between domains, none "
         << "inside one), e.g. router " << first_unsupported.first << " -> "
         << first_unsupported.second << "; pinned flows between their nodes "
         << "are rejected" << endl;
  }
  if(path_stretch >= 0 && cross_once && !per_bridge_paths) {
    cout << "PCINet: pcinet_path_stretch = " << path_stretch
         << ": every cross_once route within that many hops of the shortest one" << endl;
  }
  cout << "PCINet: enumerated " << total << (per_bridge_paths ? " per-bridge" : " shortest")
       << " paths over " << pairs
       << " router pairs (max " << most << ", mean "
       << (pairs ? (double)total / (double)pairs : 0.0) << " per pair)" << endl;
  if(updown || cross_once) {
    cout << "PCINet: " << (updown ? "up*/down*" : "cross_once") << " filter on paths: "
         << updown_dropped << " dropped";
    if(updown_unfiltered > 0) {
      cout << "; " << updown_unfiltered << " router pair(s) have no such "
           << "shortest path and keep all of theirs";
    }
    cout << endl;
  }
}

// pcinet_pinned_first = min_route: move the route that routing_function = min
// takes from s to t to the front of the pair's path set, so key 0 selects it.
// The set must contain it.
void PCINet::minRouteFirst( int s, int t ) {
  vector<PCIePath> & P = paths[s][t];
  if(s == t || P.size() < 2) return;
  const int dest = router_list[0][t].begin()->first;      // any node on t: the table is the same for all of them
  vector<int> routers(1, s);
  for(int r = s; r != t; ) {
    map<int, vector<int> >::const_iterator ci = routing_table[r].find(dest);
    if(ci == routing_table[r].end() || ci->second.empty() || (int)routers.size() > _size) {
      cout << "PCINet: pcinet_pinned_first = min_route: no min route from router " << s << " to " << t << endl;
      exit(-1);
    }
    r = port_next_router[r][ci->second[0]];
    routers.push_back(r);
  }
  for(size_t k = 0; k < P.size(); ++k) {
    if(P[k].routers == routers) {
      rotate(P.begin(), P.begin() + k, P.begin() + k + 1);
      return;
    }
  }
  cout << "PCINet: pcinet_pinned_first = min_route: the min route from router " << s << " to " << t
       << " is not in the pair's path set (raise pcinet_path_stretch or max_paths_per_pair)" << endl;
  exit(-1);
}

// pcinet_path_stretch: depth-first over simple routes that obey cross_once,
// neighbors in map order, keeping the routes of exactly `hops` hops. Returns
// false (truncated) as soon as max_paths_per_pair is exceeded.
bool PCINet::crossOnceDfs( int t, int hops, PCIePath & cur, vector<bool> & seen,
                           vector<PCIePath> & out, bool & truncated ) const {
  const int r = cur.routers.back();
  if(r == t) {
    if((int)cur.ports.size() != hops) return true;
    if((int)out.size() >= max_paths_per_pair) { truncated = true; return false; }
    out.push_back(cur);
    return true;
  }
  if((int)cur.ports.size() >= hops) return true;
  const map<int, PCIeLinkInfo> & nbrs = router_list[1].find(r)->second;
  bool go_on = true;
  for(map<int, PCIeLinkInfo>::const_iterator li = nbrs.begin(); go_on && li != nbrs.end(); ++li) {
    const int n = li->first;
    if(seen[n]) continue;
    cur.routers.push_back(n);
    if(pathIsCrossOnce(cur.routers)) {
      cur.ports.push_back(li->second.port);
      seen[n] = true;
      go_on = crossOnceDfs(t, hops, cur, seen, out, truncated);
      seen[n] = false;
      cur.ports.pop_back();
    }
    cur.routers.pop_back();
  }
  return go_on;
}

// Shortest first (hops), within one length in depth-first order: one search
// per length, from the shortest length that has a route up to path_stretch
// hops more, appended in that order until max_paths_per_pair is reached.
void PCINet::enumerateCrossOnceAll( int s, int t, vector<PCIePath> & out,
                                    bool & truncated ) const {
  out.clear();
  vector<bool> seen(_size, false);
  seen[s] = true;
  PCIePath cur;
  cur.routers.push_back(s);
  int best = -1;
  for(int h = 0; h < _size; ++h) {
    if(!crossOnceDfs(t, h, cur, seen, out, truncated)) return;
    if(!out.empty()) { best = h; break; }
  }
  if(best < 0) return;     // no cross_once route: InjectFlow rejects the pair
  for(int h = best + 1; h <= best + path_stretch && h < _size; ++h) {
    if(!crossOnceDfs(t, h, cur, seen, out, truncated)) return;
  }
}

int PCINet::PathOccupancy( int src_node, int dst_node, int key ) const {
  const PCIePath & p = GetPath(src_node, dst_node, key);
  int used = 0;
  for(size_t i = 0; i < p.ports.size(); ++i) {
    used += _routers[p.routers[i]]->GetUsedCredit(p.ports[i]);
  }
  return used;
}

unsigned long long PCINet::PathDrainCost( int src_node, int dst_node, int key,
                                          const vector<unsigned long long> & pending, bool bottleneck ) const {
  const PCIePath & p = GetPath(src_node, dst_node, key);
  unsigned long long cost = 0;
  for(size_t i = 0; i < p.ports.size(); ++i) {
    const unsigned long long queued = (unsigned long long)_routers[p.routers[i]]->GetUsedCredit(p.ports[i]);
    const unsigned long long hop = (queued + pending[p.channels[i]]) * (unsigned long long)p.channel_cpf[i];
    if(bottleneck) cost = max(cost, hop); else cost += hop;     // the route's worst hop, or all hops added
  }
  return cost;
}

// Turns (pass-throughs), the slowest router-to-router link, and whether the
// path is a shortest one.
void PCINet::finishPath( int s, int t, PCIePath & p ) const {
  assert(p.ports.size() + 1 == p.routers.size());
  assert(p.routers.front() == s && p.routers.back() == t);
  p.turns.clear();
  for(size_t i = 1; i < p.ports.size(); ++i) {
    int in_ch  = port_channel[p.routers[i-1]][p.ports[i-1]];
    int out_ch = port_channel[p.routers[i]][p.ports[i]];
    assert(in_ch >= 0 && out_ch >= 0);
    p.turns.push_back(make_pair(in_ch, out_ch));
  }
  int lat = 0;
  p.bottleneck_cpf = 1;
  p.channels.clear();
  p.channel_cpf.clear();
  for(size_t i = 0; i < p.ports.size(); ++i) {
    const PCIeLinkInfo & li = router_list[1].find(p.routers[i])->second.find(p.routers[i+1])->second;
    p.channels.push_back(port_channel[p.routers[i]][p.ports[i]]);
    p.channel_cpf.push_back(li.cycles_per_flit);
    lat += hopCost(li);
    p.bottleneck_cpf = max(p.bottleneck_cpf, li.cycles_per_flit);
  }
  p.minimal = (lat == router_dist[s][t]);
}

// Shortest latency between routers of one domain using only links inside it.
void PCINet::computeIntraDomainDistances() {
  const int inf = numeric_limits<int>::max();
  intra_dist.assign(_size, vector<int>(_size, inf));
  for(int src = 0; src < _size; ++src) {
    vector<int> & dist = intra_dist[src];
    const int dom = router_dom[src];
    dist[src] = 0;
    priority_queue<pair<int, int>, vector<pair<int, int> >, greater<pair<int, int> > > pq;
    pq.push(make_pair(0, src));
    while(!pq.empty()) {
      int d = pq.top().first;
      int u = pq.top().second;
      pq.pop();
      if(d > dist[u]) continue;
      for(map<int, PCIeLinkInfo>::const_iterator li = router_list[1][u].begin();
          li != router_list[1][u].end(); ++li) {
        int v = li->first;
        if(router_dom[v] != dom) continue;
        int nd = d + hopCost(li->second);
        if(nd < dist[v]) {
          dist[v] = nd;
          pq.push(make_pair(nd, v));
        }
      }
    }
  }
}

// s and t in different domains: for each bridge (a -> b), every shortest route
// s -> a inside s's domain, the bridge, then every shortest route b -> t inside
// t's domain. Bridges in order of total latency, so key 0 is the shortest.
void PCINet::enumerateCrossDomain( int s, int t, vector<PCIePath> & out,
                                   bool & truncated ) const {
  const int inf = numeric_limits<int>::max();
  vector<pair<int, pair<int, int> > > bridges;   // (latency, (a, b))
  for(int a = 0; a < _size; ++a) {
    if(router_dom[a] != router_dom[s] || intra_dist[s][a] == inf) continue;
    const map<int, PCIeLinkInfo> & nbrs = router_list[1].find(a)->second;
    for(map<int, PCIeLinkInfo>::const_iterator li = nbrs.begin(); li != nbrs.end(); ++li) {
      int b = li->first;
      if(router_dom[b] != router_dom[t] || intra_dist[b][t] == inf) continue;
      bridges.push_back(make_pair(intra_dist[s][a] + hopCost(li->second) + intra_dist[b][t],
                                  make_pair(a, b)));
    }
  }
  sort(bridges.begin(), bridges.end());
  for(size_t bi = 0; bi < bridges.size() && !truncated; ++bi) {
    int a = bridges[bi].second.first, b = bridges[bi].second.second;
    vector<PCIePath> pre, suf;
    bool tp = false, ts = false;
    PCIePath cur;
    cur.routers.push_back(s);
    enumerateFrom(s, a, cur, pre, tp, intra_dist, router_dom[s]);
    cur = PCIePath();
    cur.routers.push_back(b);
    enumerateFrom(b, t, cur, suf, ts, intra_dist, router_dom[t]);
    const int bridge_port = router_list[1].find(a)->second.find(b)->second.port;
    for(size_t i = 0; i < pre.size() && !truncated; ++i) {
      for(size_t j = 0; j < suf.size(); ++j) {
        if((int)out.size() >= max_paths_per_pair) { truncated = true; break; }
        PCIePath p = pre[i];
        p.ports.push_back(bridge_port);
        p.routers.insert(p.routers.end(), suf[j].routers.begin(), suf[j].routers.end());
        p.ports.insert(p.ports.end(), suf[j].ports.begin(), suf[j].ports.end());
        out.push_back(p);
      }
    }
    if(tp || ts) truncated = true;
  }
}

// All-pairs shortest-path latency (one Dijkstra per router), then, per
// destination, the longest hop count among the shortest paths to it.
void PCINet::computeDistances() {
  const int inf = numeric_limits<int>::max();
  router_dist.assign(_size, vector<int>(_size, inf));

  for(int src = 0; src < _size; ++src) {
    vector<int> & dist = router_dist[src];
    dist[src] = 0;

    // Min-heap for Dijkstra: pair<distance, router_id>
    priority_queue<pair<int, int>, vector<pair<int, int> >, greater<pair<int, int> > > pq;
    pq.push(make_pair(0, src));

    while(!pq.empty()) {
      int d = pq.top().first;
      int u = pq.top().second;
      pq.pop();

      if(d > dist[u]) continue;

      for(map<int, PCIeLinkInfo>::iterator iter = router_list[1][u].begin();
          iter != router_list[1][u].end();
          iter++) {
        int v = iter->first;
        int new_dist = dist[u] + hopCost(iter->second);
        if(new_dist < dist[v]) {
          dist[v] = new_dist;
          pq.push(make_pair(new_dist, v));
        }
      }
    }
  }

  // Channel latencies are positive (Channel::SetLatency enforces it), so every
  // next hop on a shortest path is strictly closer to the target: visiting
  // routers in increasing distance computes each neighbor's value first.
  hops_left.assign(_size, vector<int>(_size, -1));
  for(int t = 0; t < _size; ++t) {
    vector<pair<int, int> > order;
    for(int r = 0; r < _size; ++r) {
      if(router_dist[r][t] != inf) order.push_back(make_pair(router_dist[r][t], r));
    }
    sort(order.begin(), order.end());
    for(size_t i = 0; i < order.size(); ++i) {
      int r = order[i].second;
      if(r == t) { hops_left[r][t] = 0; continue; }
      for(map<int, PCIeLinkInfo>::iterator li = router_list[1][r].begin();
          li != router_list[1][r].end(); ++li) {
        int n = li->first;
        if(router_dist[n][t] != inf &&
           hopCost(li->second) + router_dist[n][t] == router_dist[r][t]) {
          hops_left[r][t] = max(hops_left[r][t], 1 + hops_left[n][t]);
        }
      }
    }
  }
}

// Extract all equal-cost candidate next-hops from the all-pairs distances
void PCINet::route(int r_start) {
  for(map<int, PCIeLinkInfo>::iterator iter = router_list[0][r_start].begin();
      iter != router_list[0][r_start].end();
      iter++) {
    routing_table[r_start][iter->first].push_back(iter->second.port);
  }

  const vector<int> & dist = router_dist[r_start];

  for(int target_router = 0; target_router < _size; target_router++) {
    if(target_router == r_start || dist[target_router] == numeric_limits<int>::max()) {
      continue;
    }

    // A neighbor 'nbr' of r_start is an equal-cost first hop toward target_router if:
    // dist(r_start, nbr) + dist(nbr, target_router) == dist(r_start, target_router)
    for(map<int, PCIeLinkInfo>::iterator nbr_iter = router_list[1][r_start].begin();
        nbr_iter != router_list[1][r_start].end();
        nbr_iter++) {
      int nbr = nbr_iter->first;
      int edge_lat = hopCost(nbr_iter->second);
      int port = nbr_iter->second.port;
      int nbr_to_target = router_dist[nbr][target_router];

      if(nbr_to_target != numeric_limits<int>::max() &&
         edge_lat + nbr_to_target == dist[target_router]) {
        // The port is a candidate for every node attached to target_router.
        for(map<int, PCIeLinkInfo>::iterator node_iter = router_list[0][target_router].begin();
            node_iter != router_list[0][target_router].end();
            node_iter++) {
          int dest_node = node_iter->first;
          vector<int> &cand = routing_table[r_start][dest_node];
          if(find(cand.begin(), cand.end(), port) == cand.end()) {
            cand.push_back(port);
          }
        }
      }
    }
  }

  // min takes the first candidate, by default the lowest port. cross_first
  // moves next hops already in the destination's domain to the front;
  // cross_last moves next hops in this router's own domain to the front.
  // Port order is kept within each group.
  if(cross_first || cross_last) {
    const int here = router_dom[r_start];
    for(map<int, vector<int> >::iterator it = routing_table[r_start].begin();
        it != routing_table[r_start].end(); ++it) {
      const int dest_dom = router_dom[node_list[it->first]];
      if(dest_dom == here) continue;
      vector<int> first, rest;
      for(size_t p = 0; p < it->second.size(); ++p) {
        int nbr = port_next_router[r_start][it->second[p]];
        const int nbr_dom = (nbr >= 0) ? router_dom[nbr] : -1;
        const bool preferred = cross_first ? (nbr_dom == dest_dom) : (nbr_dom == here);
        (preferred ? first : rest).push_back(it->second[p]);
      }
      first.insert(first.end(), rest.begin(), rest.end());
      it->second = first;
    }
  }

  for(map<int, vector<int> >::iterator it = routing_table[r_start].begin(); it != routing_table[r_start].end(); it++) {
    cout << "Router " << r_start << " -> Dest Node " << it->first << " candidate ports: [";
    for(size_t p = 0; p < it->second.size(); p++) {
      cout << (p > 0 ? ", " : "") << it->second[p];
    }
    cout << "]\n";
  }
}

// Vertices are router-to-router channels; an edge a->b means a packet may hold
// a buffer behind channel a while waiting for one behind channel b. Injection
// and ejection channels cannot close a cycle and are left out.
bool PCINet::dependencyGraphIsCyclic( const string & routing ) const {
  // min only ever takes the first candidate; ecmp and adaptive may take any.
  const bool first_only = (routing == "min");

  // channel (r -> n) is vertex r * _size + n
  map<int, set<int> > edges;
  if(routing == "pinned") {
    // Exactly the pass-throughs of the enumerated paths: a pinned packet can
    // make no other.
    for(int s = 0; s < _size; ++s) {
      for(int t = 0; t < _size; ++t) {
        const vector<PCIePath> & P = paths[s][t];
        for(size_t k = 0; k < P.size(); ++k) {
          for(size_t i = 0; i < P[k].turns.size(); ++i) {
            edges[P[k].turns[i].first].insert(P[k].turns[i].second);
          }
        }
      }
    }
  }
  // Table-driven routing: walk the candidates from every router with nodes
  // attached, per destination. A table entry at a router no such packet enters
  // would add a dependency that no traffic can create.
  if(routing != "pinned") {
    for(map<int, int>::const_iterator ni = node_list.begin(); ni != node_list.end(); ++ni) {
      const int dest = ni->first, t = ni->second;
      if(inert_nodes.count(dest)) continue;       // no packet is ever sent to it
      vector<bool> seen(_size, false);
      vector<int> todo;
      for(int r = 0; r < _size; ++r) {
        const bool has_nodes = hasEndpoint(r);
        if(r != t && has_nodes && routing_table[r].count(dest)) {
          seen[r] = true;
          todo.push_back(r);
        }
      }
      while(!todo.empty()) {
        const int r = todo.back();
        todo.pop_back();
        const vector<int> & cand = routing_table[r].find(dest)->second;
        const size_t nc = first_only ? 1 : cand.size();
        for(size_t i = 0; i < nc; ++i) {
          const int n = port_next_router[r][cand[i]];
          if(n < 0 || n == t) continue;   // ejects here, or ejects at the next router
          map<int, vector<int> >::const_iterator nx = routing_table[n].find(dest);
          if(nx == routing_table[n].end()) continue;
          const size_t nnc = first_only ? 1 : nx->second.size();
          for(size_t j = 0; j < nnc; ++j) {
            const int m = port_next_router[n][nx->second[j]];
            if(m >= 0) edges[r * _size + n].insert(n * _size + m);
          }
          if(!seen[n]) {
            seen[n] = true;
            todo.push_back(n);
          }
        }
      }
    }
  }

  // Kahn's algorithm: whatever cannot be peeled off lies on a cycle.
  map<int, int> indeg;
  for(map<int, set<int> >::iterator ei = edges.begin(); ei != edges.end(); ++ei) {
    indeg[ei->first] += 0;
    for(set<int>::iterator si = ei->second.begin(); si != ei->second.end(); ++si) {
      ++indeg[*si];
    }
  }
  vector<int> ready;
  for(map<int, int>::iterator ii = indeg.begin(); ii != indeg.end(); ++ii) {
    if(ii->second == 0) ready.push_back(ii->first);
  }
  size_t peeled = 0;
  while(!ready.empty()) {
    int v = ready.back();
    ready.pop_back();
    ++peeled;
    map<int, set<int> >::iterator ei = edges.find(v);
    if(ei == edges.end()) continue;
    for(set<int>::iterator si = ei->second.begin(); si != ei->second.end(); ++si) {
      if(--indeg[*si] == 0) ready.push_back(*si);
    }
  }
  return peeled < indeg.size();
}

// On shortest paths hops_left strictly decreases hop by hop, so a VC slice per
// router-to-router hop, indexed by hops_left at the next router, orders the
// buffers and makes the dependency graph acyclic on any topology.
void PCINet::setupDeadlockAvoidance( const Configuration &config ) {
  const string mode    = config.GetStr("pcinet_deadlock_avoidance");
  const string routing = config.GetStr("routing_function");

  int max_hops = 0;
  for(int r = 0; r < _size; ++r) {
    for(int t = 0; t < _size; ++t) {
      max_hops = max(max_hops, hops_left[r][t]);
    }
  }
  bool cyclic = dependencyGraphIsCyclic(routing);

  if(mode == "none") {
    vc_classes = 1;
  } else if(mode == "loopfree") {
    // No VC split: the flow traffic manager admits a path only if the
    // pass-throughs of everything in flight stay acyclic (see turn_graph.hpp).
    if(routing != "pinned") {
      cout << "PCINet: pcinet_deadlock_avoidance = loopfree needs "
           << "routing_function = pinned (got " << routing << "): only a "
           << "sender-chosen path can be checked before it is used" << endl;
      exit(-1);
    }
    vc_classes = 1;
    loopfree = true;
  } else if(mode == "auto") {
    vc_classes = cyclic ? max_hops : 1;
  } else if(mode == "vc_classes") {
    vc_classes = max(1, max_hops);
  } else {
    cout << "PCINet: unknown pcinet_deadlock_avoidance '" << mode
         << "' (expected auto, vc_classes, loopfree or none)" << endl;
    exit(-1);
  }

  // Distance classes order only shortest routes, so refuse them once a route
  // filter has put a longer route's next hop in the table. Decide on the mode
  // and on cyclicity, not on the class count: a full mesh has one class
  // although its routes that are not shortest can close a cycle.
  if(routing != "pinned" && table_nonminimal &&
     (mode == "vc_classes" || (mode == "auto" && cyclic))) {
    cout << "PCINet: pcinet_route_filter = " << config.GetStr("pcinet_route_filter")
         << " gives routes that are not shortest, and distance classes only order "
         << "shortest routes; the " << routing << " graph here is "
         << (cyclic ? "CYCLIC" : "acyclic") << ". Use pcinet_deadlock_avoidance = auto "
         << "where the filter leaves no cycle, routing_function = pinned with loopfree, "
         << "or none to accept the deadlock risk" << endl;
    exit(-1);
  }
  // The same for enumerated paths that are not shortest. Only pinned routing
  // sends traffic along the path set.
  if(routing == "pinned" && nonminimal_paths &&
     (mode == "vc_classes" || (mode == "auto" && cyclic))) {
    ostringstream why;
    if(config.GetStr("pcinet_cross_domain_paths") == "per_bridge") {
      why << "pcinet_cross_domain_paths = per_bridge";
    } else {
      why << "pcinet_path_stretch = " << config.GetInt("pcinet_path_stretch");
    }
    cout << "PCINet: " << why.str() << " gives routes that are "
         << "not shortest, and distance classes only order shortest routes; the "
         << "pinned graph here is " << (cyclic ? "CYCLIC" : "acyclic") << ". Use "
         << "pcinet_deadlock_avoidance = loopfree (or none to accept the "
         << "deadlock risk)" << endl;
    exit(-1);
  }

  cout << "PCINet: routing '" << routing << "' channel dependency graph is "
       << (cyclic ? "CYCLIC" : "acyclic") << "; ";
  if(vc_classes > 1) {
    int vcs = config.GetInt("num_vcs");
    if(vcs < vc_classes) {
      cout << endl << "PCINet: deadlock avoidance needs num_vcs >= "
           << vc_classes << " (the longest shortest path is " << max_hops
           << " router-to-router hops), got " << vcs << endl;
      exit(-1);
    }
    // Shared buffer policies let one class's flits take another class's
    // space, which reintroduces exactly the cyclic wait the classes remove.
    if(config.GetStr("buffer_policy") != "private") {
      cout << endl << "PCINet: deadlock avoidance requires buffer_policy = "
           << "private; (got " << config.GetStr("buffer_policy") << ")" << endl;
      exit(-1);
    }
    cout << "deadlock avoidance ON: " << vc_classes
         << " distance classes over " << vcs << " VCs" << endl;
  } else if(loopfree) {
    cout << "loop-free path selection ON (no VC partitioning)" << endl;
  } else if(cyclic) {
    cout << "deadlock avoidance OFF (pcinet_deadlock_avoidance = " << mode
         << "): this run CAN deadlock" << endl;
  } else {
    cout << "no VC partitioning needed" << endl;
  }
}

// Topology file parsing

// Tokenize a line into whitespace-separated fields, dropping any '#' comment.
static void pcinet_tokenize(const string & line, vector<string> & tok) {
  string::size_type hash = line.find('#');
  string body = (hash == string::npos) ? line : line.substr(0, hash);
  stringstream ss(body);
  string t;
  tok.clear();
  while(ss >> t) tok.push_back(t);
}

static void pcinet_parse_error(int line_no, const string & msg) {
  cout << "PCINet: parse error on line " << line_no << ": " << msg << endl;
  exit(-1);
}

// Per-lane effective throughput in GB/s (== bytes per ns), after line coding.
// Gen1/2 are 8b/10b; Gen3-5 are 128b/130b; Gen6 is PAM4 in FLIT mode, where the
// encoding overhead is replaced by FEC and CRC.
static double pcinet_gen_bytes_per_ns_per_lane(int gen, int line_no) {
  switch(gen) {
  case 1: return 0.250;
  case 2: return 0.500;
  case 3: return 0.985;
  case 4: return 1.969;
  case 5: return 3.938;
  case 6: return 7.563;
  default: break;
  }
  ostringstream os;
  os << "unsupported PCIe generation " << gen << " (expected 1-6)";
  pcinet_parse_error(line_no, os.str());
  return 0.0;
}

// Attributes accumulated across one node or router clause.
struct PCIeAttrs {
  PCIePortType ptype;
  PCIeLinkType ltype;
  int    lat;
  int    domain_id;
  int    gen;             // -1 == unset
  int    width;           // -1 == unset (lane count)
  double bw_bytes_per_ns; // -1 == unset
  int    cpf;             // -1 == unset (explicit override)
  PcieLinkCredits credits; // ph, pd_bytes, ...: -1 == unset (config pools)
  PCIeAttrs(PCIePortType pt, PCIeLinkType lt, int l, int d)
    : ptype(pt), ltype(lt), lat(l), domain_id(d),
      gen(-1), width(-1), bw_bytes_per_ns(-1.0), cpf(-1) {}
};

// A link sends one flit every whole number of cycles, so only rates of
// flit_bytes / (n * ns_per_cycle) bytes per ns are exact. PCIe Gen3-5 rates
// are 1.6% under such a value (128b/130b coding) and round to it. A rate
// further from its rounded value than this fraction is refused.
static const double kPcinetRateTolerance = 0.02;

// Collapse whatever bandwidth spec was given into cycles-per-flit.
// Precedence: explicit cpf > bw_gbps > gen/width > default (full rate).
static int pcinet_resolve_cpf(const PCIeAttrs & a, int flit_bytes, double ns_per_cycle, int line_no) {
  if(a.cpf > 0) return a.cpf;

  double bytes_per_ns = -1.0;
  if(a.bw_bytes_per_ns > 0.0) {
    bytes_per_ns = a.bw_bytes_per_ns;
  } else if(a.gen > 0 || a.width > 0) {
    if(a.gen <= 0) pcinet_parse_error(line_no, "width given without gen");
    if(a.width <= 0) pcinet_parse_error(line_no, "gen given without width");
    bytes_per_ns = pcinet_gen_bytes_per_ns_per_lane(a.gen, line_no) * (double)a.width;
  } else {
    return 1;  // unspecified links run at the reference full rate
  }

  double exact = (double)flit_bytes / (bytes_per_ns * ns_per_cycle);
  int cpf = (int)(exact + 0.5);
  if(cpf < 1) {
    ostringstream os;
    os << "link needs " << exact << " cycles/flit, which rounds below 1 at "
       << "flit_bytes=" << flit_bytes << "; lower flit_bytes (e.g. 32) to model "
       << "links this fast";
    pcinet_parse_error(line_no, os.str());
  }
  const double modelled = (double)flit_bytes / ((double)cpf * ns_per_cycle);   // bytes per ns
  if(modelled > bytes_per_ns * (1.0 + kPcinetRateTolerance) ||
     modelled < bytes_per_ns * (1.0 - kPcinetRateTolerance)) {
    ostringstream os;
    os.precision(4);
    os << "link rate " << bytes_per_ns << " GB/s needs " << exact << " cycles/flit; rounded to "
       << cpf << " it would run at " << modelled << " GB/s ("
       << (modelled > bytes_per_ns ? "+" : "") << 100.0 * (modelled / bytes_per_ns - 1.0)
       << "%). Use a rate of flit_bytes / (n * ns_per_cycle), change flit_bytes or "
       << "ns_per_cycle (" << flit_bytes << " B, " << ns_per_cycle << " ns), or give cpf";
    pcinet_parse_error(line_no, os.str());
  }
  return cpf;
}

// Parse the attributes that may follow a node or router clause. An
// unrecognized token starts the next clause and is left for the caller.
static void pcinet_parse_attrs(const vector<string> & tok, size_t & i, int line_no,
                               PCIeAttrs & a, bool allow_domain) {
  while(i < tok.size()) {
    const string & k = tok[i];
    int credit_type = -1;
    bool credit_is_data = false;
    const bool is_credit = PcieCreditAttribute(k, credit_type, credit_is_data);
    bool needs_value = (k == "port_type" || k == "link_type" || k == "lat" ||
                        k == "gen" || k == "width" || k == "bw_gbps" ||
                        k == "cpf" || is_credit || (k == "domain" && allow_domain));
    if(needs_value && i + 1 >= tok.size()) {
      pcinet_parse_error(line_no, k + " needs a value");
    }

    if(k == "port_type") {
      const string & v = tok[i+1];
      if(v == "upstream")        a.ptype = PORT_UPSTREAM;
      else if(v == "downstream") a.ptype = PORT_DOWNSTREAM;
      else if(v == "ntb")        a.ptype = PORT_NTB;
      else if(v == "generic")    a.ptype = PORT_GENERIC;
      else pcinet_parse_error(line_no, "unknown port_type " + v);
      i += 2;
    } else if(k == "link_type") {
      const string & v = tok[i+1];
      if(v == "nontransparent" || v == "ntb") a.ltype = LINK_NON_TRANSPARENT;
      else if(v == "transparent")             a.ltype = LINK_TRANSPARENT;
      else pcinet_parse_error(line_no, "unknown link_type " + v);
      i += 2;
    } else if(k == "domain" && allow_domain) {
      a.domain_id = atoi(tok[i+1].c_str());
      i += 2;
    } else if(k == "lat") {
      a.lat = atoi(tok[i+1].c_str());
      i += 2;
    } else if(k == "gen") {
      a.gen = atoi(tok[i+1].c_str());
      i += 2;
    } else if(k == "width") {
      const string & v = tok[i+1];       // accepts "16" or "x16"
      const char * digits = v.c_str();
      if(v.size() > 1 && (v[0] == 'x' || v[0] == 'X')) digits = v.c_str() + 1;
      a.width = atoi(digits);
      if(a.width <= 0) pcinet_parse_error(line_no, "width must be positive");
      i += 2;
    } else if(k == "bw_gbps") {
      a.bw_bytes_per_ns = atof(tok[i+1].c_str());
      if(a.bw_bytes_per_ns <= 0.0) pcinet_parse_error(line_no, "bw_gbps must be positive");
      i += 2;
    } else if(k == "cpf") {
      a.cpf = atoi(tok[i+1].c_str());
      if(a.cpf < 1) pcinet_parse_error(line_no, "cpf must be >= 1");
      i += 2;
    } else if(is_credit) {
      // Credits of the receiver on this link direction, replacing the
      // configuration's pcie_<attr> for this link only (0 = infinite, data in
      // bytes). Both directions of a router link get them.
      const int v = atoi(tok[i+1].c_str());
      if(v < 0) pcinet_parse_error(line_no, k + " must be non-negative (0 = infinite)");
      if(credit_is_data) a.credits.data_bytes[credit_type] = v;
      else               a.credits.hdr[credit_type] = v;
      i += 2;
    } else if(isdigit((unsigned char)k[0])) {
      a.lat = atoi(k.c_str());   // bare integer == latency (anynet compat)
      i += 1;
    } else {
      break;                     // start of the next clause; leave it unconsumed
    }
  }
}

void PCINet::readFile() {
  ifstream network_list(file_name.c_str());
  if(!network_list.is_open()) {
    cout << "PCINet: Can't open network file " << file_name << endl;
    exit(-1);
  }

  string line;
  int line_no = 0;
  vector<string> tok;

  while(getline(network_list, line)) {
    ++line_no;
    pcinet_tokenize(line, tok);
    if(tok.empty()) continue;

    size_t i = 0;
    if(tok[i] != "router") {
      pcinet_parse_error(line_no, "line must begin with router, got " + tok[i]);
    }
    ++i;
    if(i >= tok.size()) pcinet_parse_error(line_no, "router needs an id");
    int head_id = atoi(tok[i].c_str());
    ++i;

    if(router_list[0].count(head_id) == 0) router_list[0][head_id] = map<int, PCIeLinkInfo>();
    if(router_list[1].count(head_id) == 0) router_list[1][head_id] = map<int, PCIeLinkInfo>();
    if(router_domain.count(head_id) == 0) router_domain[head_id] = 0;

    while(i < tok.size()) {
      const string kw = tok[i];

      if(kw == "node") {
        ++i;
        if(i >= tok.size()) pcinet_parse_error(line_no, "node needs an id");
        int node_id = atoi(tok[i].c_str());
        ++i;

        PCIeAttrs a(PORT_DOWNSTREAM, LINK_TRANSPARENT, 1, router_domain[head_id]);
        pcinet_parse_attrs(tok, i, line_no, a, true);
        int cpf = pcinet_resolve_cpf(a, flit_bytes, ns_per_cycle, line_no);
        if(a.credits.Any()) {
          // The node side of a node link is the traffic manager's injection
          // state, which is not built here; only router links take them.
          pcinet_parse_error(line_no, "per-link credits (ph, pd_bytes, ...) are "
                             "only supported on router-to-router links");
        }

        if(node_list.count(node_id) != 0 && node_list[node_id] != head_id) {
          cout << "PCINet: Node " << node_id << " connected to multiple routers ("
               << node_list[node_id] << " and " << head_id << ")" << endl;
          exit(-1);
        }
        node_list[node_id] = head_id;
        node_domain[node_id] = a.domain_id;
        router_list[0][head_id][node_id] = PCIeLinkInfo(-1, a.lat, cpf, a.ptype, a.ltype);

      } else if(kw == "router") {
        ++i;
        if(i >= tok.size()) pcinet_parse_error(line_no, "router link needs an id");
        int other_router_id = atoi(tok[i].c_str());
        ++i;

        if(router_list[0].count(other_router_id) == 0) router_list[0][other_router_id] = map<int, PCIeLinkInfo>();
        if(router_list[1].count(other_router_id) == 0) router_list[1][other_router_id] = map<int, PCIeLinkInfo>();
        if(router_domain.count(other_router_id) == 0) router_domain[other_router_id] = 0;

        PCIeAttrs a(PORT_GENERIC, LINK_TRANSPARENT, 1, 0);
        pcinet_parse_attrs(tok, i, line_no, a, false);
        int cpf = pcinet_resolve_cpf(a, flit_bytes, ns_per_cycle, line_no);

        PCIeLinkInfo li(-1, a.lat, cpf, a.ptype, a.ltype);
        li.credits = a.credits;
        router_list[1][head_id][other_router_id] = li;
        if(router_list[1][other_router_id].count(head_id) == 0) {
          router_list[1][other_router_id][head_id] = li;
        }

      } else if(kw == "domain") {
        ++i;
        if(i >= tok.size()) pcinet_parse_error(line_no, "domain needs a value");
        router_domain[head_id] = atoi(tok[i].c_str());
        ++i;

      } else {
        pcinet_parse_error(line_no, "unknown keyword " + kw);
      }
    }
  }

  // Both adjacency maps must hold the same routers.
  if(router_list[0].size() != router_list[1].size()) {
    cout << "PCINet: internal error, node/router adjacency maps desynchronized ("
         << router_list[0].size() << " vs " << router_list[1].size() << ")" << endl;
    exit(-1);
  }

  // _routers[] and outport[] in _BuildNet are indexed by router id, so ids
  // must be dense and zero-based.
  int max_router = -1;
  for(map<int, map<int, PCIeLinkInfo> >::iterator ri = router_list[1].begin();
      ri != router_list[1].end(); ++ri) {
    if(ri->first < 0) {
      cout << "PCINet: negative router id " << ri->first << endl;
      exit(-1);
    }
    if(ri->first > max_router) max_router = ri->first;
  }
  if(max_router + 1 != (int)router_list[1].size()) {
    cout << "PCINet: router ids must be contiguous starting at 0 (max id "
         << max_router << " but " << router_list[1].size() << " routers)" << endl;
    exit(-1);
  }

  vector<int> node_check;
  for(map<int, int>::iterator ni = node_list.begin(); ni != node_list.end(); ++ni) {
    node_check.push_back(ni->first);
  }
  sort(node_check.begin(), node_check.end());
  for(size_t j = 0; j < node_check.size(); ++j) {
    if((size_t)node_check[j] != j) {
      cout << "PCINet: BookSim requires sequential node numbering starting at 0\n";
      exit(-1);
    }
  }
}
