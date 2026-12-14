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

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <limits>
#include <sstream>

#include "flowtrafficmanager.hpp"
#include "buffer_state.hpp"
#include "credit.hpp"
#include "flitchannel.hpp"
#include "globals.hpp"
#include "packet_reply_info.hpp"
#include "pcie_credits.hpp"
#include "pcinet.hpp"
#include "random_utils.hpp"
#include "routefunc.hpp"  // gNumVCs, g{Read,Write}Req{Begin,End}VC, gReadReplyBeginVC/EndVC

namespace {

// Stateless 64-bit mixer (splitmix64 finalizer), for multipath_select = hash.
unsigned long long Mix64( unsigned long long x )
{
  x += 0x9e3779b97f4a7c15ull;
  x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
  x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
  return x ^ (x >> 31);
}

} // namespace

FlowTrafficManager::FlowTrafficManager( const Configuration & config,
                                        const vector<Network *> & net )
  : TrafficManager( config, net ),
    _next_flow_id(0), _flows_outstanding(0),
    _outstanding_flits(0), _queued_flits(0),
    _on_send(NULL), _on_send_ctx(NULL),
    _on_recv(NULL), _on_recv_ctx(NULL)
{
  _flit_bytes   = config.GetInt("flit_bytes");
  _mps          = config.GetInt("pcie_mps");
  _tlp_overhead = config.GetInt("pcie_tlp_overhead_bytes");
  _max_queued_packets = config.GetInt("max_queued_packets");

  if(_flit_bytes <= 0) Error("flit_bytes must be positive");
  if(_mps <= 0)        Error("pcie_mps must be positive");
  if(_tlp_overhead < 0) Error("pcie_tlp_overhead_bytes must be non-negative");
  if(_max_queued_packets <= 0) Error("max_queued_packets must be positive");

  _deadlock_abort_cycles = config.GetInt("deadlock_abort_cycles");
  if(_deadlock_abort_cycles < 0) Error("deadlock_abort_cycles must be non-negative");
  _stall_cycles = 0;
  _retired_this_cycle = false;

  // The per-type VC ranges are checked at first use (_CheckPcieClassVcRange),
  // not here: BookSim's default ranges assume num_vcs = 16 and would reject
  // configs that never use a PCIe class.
  _buffer_policy = config.GetStr("buffer_policy");
  for(int i = 0; i < 4; ++i) _pcie_class_checked[i] = false;
  if(_buffer_policy == "shared" || _buffer_policy == "limited") {
    _pools_vs_types = CheckPoolsMatchTypes(config);
  }

  const string def = config.GetStr("pcie_default_class");
  if(def == "none") {
    _pcie_default_class = 0;
  } else if(def == "P") {
    _pcie_default_class = 1;
  } else if(def == "NP") {
    _pcie_default_class = 2;
  } else if(def == "Cpl") {
    _pcie_default_class = 3;
  } else if(def == "Read") {
    _pcie_default_class = 4;
  } else {
    Error("pcie_default_class must be none, P, NP, Cpl or Read (got " + def + ")");
  }
  _mrrs      = config.GetInt("pcie_mrrs");
  _read_tags = config.GetInt("pcie_read_tags");
  if(_mrrs <= 0) Error("pcie_mrrs must be positive");
  if(_read_tags < 0) Error("pcie_read_tags must be non-negative");
  _read_pkts_per_req = (_mrrs + _mps - 1) / _mps;
  _req_flits = max(1, (_tlp_overhead + _flit_bytes - 1) / _flit_bytes);
  _rd_pulling.resize(_nodes);
  _rd_next.assign(_nodes, 0);
  _rd_open.resize(_nodes);
  _rd_free_tags.resize(_nodes);
  for(int n = 0; n < _nodes; ++n) {
    for(int t = _read_tags - 1; t >= 0; --t) _rd_free_tags[n].push_back(t);   // tag 0 goes out first
  }
  _rd_tag_next.assign(_nodes, 0);
  const int cdelay = config.GetInt("pcie_completer_delay_ns");
  if(cdelay < 0) Error("pcie_completer_delay_ns must be non-negative");
  _completer_delay = NsToCycles((double)cdelay, config.GetFloat("ns_per_cycle"));
  _rd_req_queued.assign(_nodes, vector<int>(_classes, 0));
  _rd_seen = _np_stream_seen = false;
  _data_types = 1u << PCIE_P;
  _rd_flows = _rd_requests = _rd_open_max = _rd_tag_waits = 0;
  _rd_req_lat_sum = _rd_req_lat_max = 0;
  _rd_rtt_sum = _rd_rtt_max = 0;
  _pcie_credits = ReadPcieCreditLimits(config).enabled;
  _watch_dest_node = config.GetInt("watch_dest_node");
  _watch_src_node  = config.GetInt("watch_src_node");
  _check_path_order = (config.GetInt("check_path_order") > 0);

  // The per-TLP overhead is charged as real flits, so small transfers cost
  // more per byte than large ones.
  _flits_per_packet = (_mps + _tlp_overhead + _flit_bytes - 1) / _flit_bytes;

  // Sender-pinned multipath (routing_function = pinned). The options are
  // validated even when unused.
  _pcinet = dynamic_cast<PCINet *>(_net[0]);
  _pinned = (config.GetStr("routing_function") == "pinned");
  if(_pinned && !_pcinet) {
    Error("routing_function = pinned needs topology = pcinet");
  }
  const string gran = config.GetStr("multipath_granularity");
  if(gran == "packet") {
    _granularity = kGranPacket;
  } else if(gran == "request") {
    _granularity = kGranRequest;
  } else if(gran == "flow") {
    _granularity = kGranFlow;
  } else {
    Error("multipath_granularity must be request, flow or packet (got " + gran + ")");
  }
  const int dma_request_bytes = config.GetInt("dma_request_bytes");
  if(dma_request_bytes <= 0 || dma_request_bytes % _mps != 0) {
    ostringstream err;
    err << "dma_request_bytes (" << dma_request_bytes << ") must be a positive "
        << "multiple of pcie_mps (" << _mps << ")";
    Error(err.str());
  }
  _packets_per_request = dma_request_bytes / _mps;
  _dma_request_bytes = dma_request_bytes;
  const string sel = config.GetStr("multipath_select");
  if(sel == "round_robin") {
    _select = kSelRoundRobin;
  } else if(sel == "hash") {
    _select = kSelHash;
  } else if(sel == "weighted") {
    _select = kSelWeighted;
  } else if(sel == "planned") {
    _select = kSelPlanned;
  } else if(sel == "load_aware") {
    _select = kSelLoadAware;
  } else if(sel == "planned_shortest") {
    _select = kSelPlannedShortest;
  } else if(sel == "dynamic_pair") {
    _select = kSelDynamicPair;
  } else if(sel == "dynamic_threshold") {
    _select = kSelDynamicThreshold;
  } else if(sel == "first") {
    _select = kSelFirst;
  } else if(sel == "ecmp") {
    _select = kSelEcmp;
  } else {
    Error("multipath_select must be round_robin, hash, weighted, planned, planned_shortest, dynamic_pair, dynamic_threshold, first, ecmp or load_aware (got " + sel + ")");
  }
  _bg_from = config.GetInt("multipath_background_from");
  if(_pcinet != NULL) _planned_load.assign(_pcinet->NumRouterChannels(), 0);
  _planned_bytes = (unsigned long long)max(0, config.GetInt("multipath_planned_bytes"));
  if(_select == kSelPlannedShortest && _planned_bytes > 0) {
    Error("multipath_select = planned_shortest counts the bytes still to be sent of every flow; "
          "multipath_planned_bytes must stay 0");
  }
  _planned_src_load.assign(_nodes, 0);
  _pair_route.assign(_nodes, vector<int>(_nodes, -1));
  _pair_active.assign(_nodes, vector<int>(_nodes, 0));
  _ps_pairs_chosen = _ps_flows_reused = _ps_longer_route = _ps_all_bound = 0;
  _pair_keys_used.assign(_nodes, vector<unsigned long long>(_nodes, 0));
  const string when_bound = config.GetStr("planned_shortest_when_bound");
  if(when_bound != "first_unbound" && when_bound != "min_bottleneck" && when_bound != "batch_relieve" &&
     when_bound != "batch_minmax" && when_bound != "batch_combined") {
    Error("planned_shortest_when_bound must be first_unbound, min_bottleneck, batch_relieve, batch_minmax "
          "or batch_combined (got " + when_bound + ")");
  }
  _ps_batch_minmax = (when_bound == "batch_minmax");
  _ps_batch_combined = (when_bound == "batch_combined");
  const string batch_moves = config.GetStr("planned_shortest_batch_moves");
  if(batch_moves != "once" && batch_moves != "any") {
    Error("planned_shortest_batch_moves must be once or any (got " + batch_moves + ")");
  }
  _ps_batch_move_any = (batch_moves == "any");
  const string batch_order = config.GetStr("planned_shortest_batch_order");
  if(batch_order != "load_first" && batch_order != "spare_first") {
    Error("planned_shortest_batch_order must be load_first or spare_first (got " + batch_order + ")");
  }
  _ps_batch_spare_first = (batch_order == "spare_first");
  if(_ps_batch_move_any && !_ps_batch_combined) {
    Error("planned_shortest_batch_moves = any needs planned_shortest_when_bound = batch_combined");
  }
  if(config.GetInt("planned_shortest_bound_slack_bytes") < 0) Error("planned_shortest_bound_slack_bytes must be non-negative");
  _ps_slack_bytes = (unsigned long long)config.GetInt("planned_shortest_bound_slack_bytes");
  _ps_min_bottleneck = (when_bound == "min_bottleneck");
  _ps_batch = (when_bound == "batch_relieve" || _ps_batch_minmax || _ps_batch_combined) && (_select == kSelPlannedShortest);
  _ps_batches = _ps_batch_pairs_max = _ps_batch_moves = _ps_guard_reverts = 0;
  _ps_d_links_used = _ps_d_links_bound = _ps_d_pairs_bound = _ps_d_alts = _ps_d_alts_blocked_bound = _ps_d_alts_blocked_fill = 0;
  if(_select == kSelPlannedShortest) {
    // The rule needs a sender-chosen route and a path set that holds the
    // longer routes. The default set holds shortest routes only.
    if(!_pinned) {
      Error("multipath_select = planned_shortest needs routing_function = pinned (got "
            + config.GetStr("routing_function") + ")");
    }
    const bool stretched = config.GetInt("pcinet_path_stretch") >= 0 &&
                           config.GetStr("pcinet_route_filter") == "cross_once";
    const bool per_bridge = config.GetStr("pcinet_cross_domain_paths") == "per_bridge";
    // A fabric without NTB links has one route per pair, so any set will do.
    if(!stretched && !per_bridge && _pcinet->HasNtbLink()) {
      Error("multipath_select = planned_shortest needs a path set with the longer routes on a "
            "fabric with NTB links: pcinet_route_filter = cross_once with pcinet_path_stretch >= 0 "
            "(or pcinet_cross_domain_paths = per_bridge); the default set holds shortest routes only");
    }
  }
  const string ps_plan = config.GetStr("planned_shortest_plan");
  if(ps_plan != "actual" && ps_plan != "balanced") Error("planned_shortest_plan must be actual or balanced (got " + ps_plan + ")");
  _ps_balanced = (ps_plan == "balanced");
  _ps_balanced_nodes = config.GetInt("planned_shortest_balanced_nodes");
  const string ps_bal_order = config.GetStr("planned_shortest_balanced_order");
  if(ps_bal_order != "shift" && ps_bal_order != "ascending") Error("planned_shortest_balanced_order must be shift or ascending (got " + ps_bal_order + ")");
  _ps_balanced_ascending = (ps_bal_order == "ascending");
  _ps_bal_nodes = _ps_bal_pairs = _ps_bal_longer = _ps_bal_flows = _ps_bal_flows_longer = _ps_bal_flows_unplanned = 0;
  if(_ps_balanced) {
    if(_select != kSelPlannedShortest || !_ps_batch) {
      Error("planned_shortest_plan = balanced needs multipath_select = planned_shortest with a batch rule "
            "(planned_shortest_when_bound = batch_relieve, batch_minmax or batch_combined)");
    }
    if(_ps_balanced_nodes == 0 || _ps_balanced_nodes < -1 || _ps_balanced_nodes > _nodes) {
      Error("planned_shortest_balanced_nodes must be -1 (every node) or between 1 and the number of nodes");
    }
    cout << "multipath: planned_shortest_plan=balanced planned_shortest_balanced_nodes=" << _ps_balanced_nodes
         << " planned_shortest_balanced_order=" << ps_bal_order << endl;
  }
  _dyn_pairs_chosen = _dyn_flows_reused = _dyn_longer_route = _dyn_passes = _dyn_pass_pairs_max = 0;
  const string dyn_cost = config.GetStr("dynamic_pair_cost");
  if(dyn_cost != "sum" && dyn_cost != "bottleneck") Error("dynamic_pair_cost must be sum or bottleneck (got " + dyn_cost + ")");
  _dyn_bottleneck = (dyn_cost == "bottleneck");
  if(_select == kSelDynamicPair && !_pinned) {
    Error("multipath_select = dynamic_pair needs routing_function = pinned (got "
          + config.GetStr("routing_function") + ")");
  }
  _dyn_thr_flows = _dyn_thr_over = _dyn_thr_longer = _dyn_thr_passes = _dyn_thr_cost0_max = 0;
  _ecmp_flows = _ecmp_not_route0 = 0;
  if((_select == kSelFirst || _select == kSelEcmp) && !_pinned) {
    Error("multipath_select = first / ecmp needs routing_function = pinned (got " + config.GetStr("routing_function") + ")");
  }
  _adapt = _adapt_chunk = _adapt_claim_port = false;
  _adapt_trace = (config.GetInt("adapt_trace") > 0);
  _adapt_window = _adapt_ppc = _adapt_hold = 0;
  _adapt_hi = _adapt_lo = 0.0;
  _adapt_win = _adapt_windows = 0;
  _adapt_decisions = _adapt_over = _adapt_moves = _adapt_no_candidate = _adapt_refused = 0;
  _adapt_held = _adapt_flows_moved = _adapt_to_route0 = _adapt_blocked_samples = 0;
  _adapt_occ_max = 0.0;
  const string adapt = config.GetStr("multipath_adapt");
  if(adapt != "off" && adapt != "flow" && adapt != "chunk") Error("multipath_adapt must be off, flow or chunk (got " + adapt + ")");
  if(adapt != "off") {
    const bool base_ok = _pinned && _pcinet != NULL &&
      (_select == kSelFirst || _select == kSelEcmp || (_select == kSelPlannedShortest && _ps_balanced));
    if(!base_ok) {
      Error("multipath_adapt needs routing_function = pinned and multipath_select = first, ecmp, or "
            "planned_shortest with planned_shortest_plan = balanced");
    }
    _adapt = true;
    _adapt_chunk = (adapt == "chunk");
    // A flow-granularity flow takes its route once, so a move at a chunk
    // boundary would never take effect.
    if(_adapt_chunk && _granularity == kGranFlow) {
      Error("multipath_adapt = chunk moves a flow at chunk boundaries and needs "
            "multipath_granularity = request or packet (got flow); use multipath_adapt = flow");
    }
    const int w = config.GetInt("adapt_window_ns");
    if(w <= 0) Error("adapt_window_ns must be positive");
    _adapt_window = NsToCycles((double)w, config.GetFloat("ns_per_cycle"));
    if(_adapt_window < 1) _adapt_window = 1;
    const int cb = config.GetInt("adapt_chunk_bytes");
    if(cb <= 0 || cb % dma_request_bytes != 0) Error("adapt_chunk_bytes must be a positive multiple of dma_request_bytes");
    _adapt_ppc = (unsigned long long)(cb / _mps);
    _adapt_hi = config.GetFloat("adapt_occ_high");
    _adapt_lo = config.GetFloat("adapt_occ_low");
    if(!(_adapt_lo >= 0.0 && _adapt_lo <= _adapt_hi && _adapt_hi <= 1.0)) Error("need 0 <= adapt_occ_low <= adapt_occ_high <= 1");
    const int hold = config.GetInt("adapt_hold_windows");
    if(hold < 0) Error("adapt_hold_windows must be non-negative");
    _adapt_hold = (unsigned long long)hold * _adapt_window;
    const string claim = config.GetStr("adapt_claim");
    if(claim != "share" && claim != "port") Error("adapt_claim must be share or port (got " + claim + ")");
    _adapt_claim_port = (claim == "port");
    const int nch = _pcinet->NumRouterChannels();
    _ach_router.assign(nch, (Router *)NULL);
    _ach_port.assign(nch, -1);
    _ach_cpf.assign(nch, 1);
    _ach_chan.assign(nch, (FlitChannel *)NULL);
    const vector<Router *> & routers = _net[0]->GetRouters();
    for(int r = 0; r < _pcinet->ChannelRouters() && r < (int)routers.size(); ++r) {
      for(int p = 0; p < _pcinet->ChannelPorts(r); ++p) {
        const int ch = _pcinet->ChannelId(r, p);
        if(ch < 0) continue;
        _ach_router[ch] = routers[r];
        _ach_port[ch] = p;
        _ach_chan[ch] = routers[r]->GetOutputChannel(p);
        _ach_cpf[ch] = _ach_chan[ch]->GetCyclesPerFlit();
      }
    }
    for(int ch = 0; ch < nch; ++ch) if(_ach_router[ch] == NULL) Error("multipath_adapt: router channel without a port");
    _ach_blocked.assign(nch, 0);
    _ach_flits_last.assign(nch, 0);
    _ach_occ.assign(nch, 0.0);
    _ach_claim_cur.assign(nch, 0.0);
    _ach_claim_prev.assign(nch, 0.0);
    cout << "multipath: multipath_adapt=" << adapt << " adapt_window_ns=" << w << " (" << _adapt_window << " cycles)"
         << " adapt_chunk_bytes=" << cb << " adapt_occ_high=" << _adapt_hi << " adapt_occ_low=" << _adapt_lo
         << " adapt_hold_windows=" << hold << " adapt_claim=" << claim << endl;
  }
  _dyn_threshold = 0;
  _dyn_thr_claimed = false;
  if(_select == kSelDynamicThreshold) {
    if(!_pinned) {
      Error("multipath_select = dynamic_threshold needs routing_function = pinned (got "
            + config.GetStr("routing_function") + ")");
    }
    const int thr = config.GetInt("dynamic_threshold_ns");
    if(thr < 0) Error("dynamic_threshold_ns must be non-negative");
    // The threshold is given in ns of drain time; costs are kept in cycles.
    _dyn_threshold = NsToCycles((double)thr, config.GetFloat("ns_per_cycle"));
    const string cnt = config.GetStr("dynamic_threshold_count");
    if(cnt != "queued" && cnt != "queued_and_claimed") {
      Error("dynamic_threshold_count must be queued or queued_and_claimed (got " + cnt + ")");
    }
    _dyn_thr_claimed = (cnt == "queued_and_claimed");
    cout << "multipath: dynamic_threshold_ns=" << thr << " (" << _dyn_threshold << " cycles)"
         << " dynamic_threshold_count=" << cnt << " dynamic_pair_cost=" << dyn_cost << endl;
  }
  _next_path_key.assign(_nodes, vector<unsigned long long>(_nodes, 0));

  _loopfree = (_pcinet != NULL) && _pcinet->LoopFree();
  _lf_check_interval = config.GetInt("loopfree_check_interval");
  if(_lf_check_interval < 0) Error("loopfree_check_interval must be non-negative");
  const string retry = config.GetStr("loopfree_retry_order");
  if(retry != "rotate" && retry != "oldest_first") {
    Error("loopfree_retry_order must be rotate or oldest_first (got " + retry + ")");
  }
  _lf_oldest_first = _loopfree && (retry == "oldest_first");
  if(_loopfree && _select == kSelDynamicPair) {
    Error("multipath_select = dynamic_pair keeps one route per pair and cannot be combined "
          "with pcinet_deadlock_avoidance = loopfree, whose admission may move a request to another path");
  }
  if(_loopfree && (_select == kSelFirst || _select == kSelEcmp || _adapt)) {
    Error("multipath_select = first / ecmp and multipath_adapt keep one route per flow or chunk and cannot be combined "
          "with pcinet_deadlock_avoidance = loopfree, whose admission may move a request to another path");
  }
  if(_loopfree && _select == kSelDynamicThreshold) {
    Error("multipath_select = dynamic_threshold keeps one route per flow and cannot be combined "
          "with pcinet_deadlock_avoidance = loopfree, whose admission may move a request to another path");
  }
  if(_loopfree && _select == kSelPlannedShortest) {
    Error("multipath_select = planned_shortest keeps one route per pair and cannot be combined "
          "with pcinet_deadlock_avoidance = loopfree, whose admission may move a request to "
          "another path; use a path set without cyclic dependencies "
          "(pcinet_route_filter = cross_once)");
  }
  // Untagged flows may use any VC, so a wait cycle could cross types: one
  // turn graph for everything unless every flow gets a type. Then P, NP and
  // Cpl get one graph each.
  const int lf_pools = (_pcie_default_class != 0) ? 3 : 1;
  _lf_pool_of_class[0] = 0;
  for(int c = 1; c < 4; ++c) _lf_pool_of_class[c] = (lf_pools == 3) ? c - 1 : 0;
  if(_loopfree) {
    _lf = LoopFreeUnits(lf_pools, _pcinet->NumRouterChannels());
    if(_lf_check_interval > 0) _pcinet->SetLoopFreeVerifier(&_lf);
  }
  _lf_admitted = _lf_waited_units = _lf_wait_cycles = _lf_max_wait = 0;
  _lf_alt_path = 0;
  _tlp_count = 0;
  _tlp_switches = 0;
  _flow_csv = NULL;
  _units_retired = 0;

  cout << "multipath: routing_function=" << config.GetStr("routing_function")
       << " multipath_granularity=" << gran
       << " dma_request_bytes=" << dma_request_bytes
       << " multipath_select=" << sel
       << " pcinet_deadlock_avoidance=" << config.GetStr("pcinet_deadlock_avoidance")
       << " planned_shortest_when_bound=" << when_bound
       << " pcinet_pinned_first=" << config.GetStr("pcinet_pinned_first")
       << " dynamic_pair_cost=" << dyn_cost
       << endl;

  const string order = config.GetStr("source_interleave");
  if(order != "tlp" && order != "flow") {
    Error("source_interleave must be tlp or flow (got " + order + ")");
  }
  _interleave_tlp = (order == "tlp");
  const bool whole_tlp = (config.GetInt("whole_tlp") > 0);
  _whole_tlp = whole_tlp;
  FlitChannel::SetCheckWholePackets(config.GetInt("check_whole_tlp") > 0);
  cout << "source: source_interleave=" << order << " whole_tlp="
       << (whole_tlp ? 1 : 0)
       << (whole_tlp ? " (every link sends whole TLPs)"
                     : " (switches may split TLPs on a link)") << endl;

  _pending_flows.resize(_nodes);
  _shadow_queues.resize(_nodes);
  _rr_next.assign(_nodes, vector<size_t>(_classes, 0));
  for(int n = 0; n < _nodes; ++n) {
    _pending_flows[n].resize(_classes);
    _shadow_queues[n].resize(_classes);
  }

  // Run() is never called, so set the state it would: statistics are live
  // from cycle 0 and no synthetic traffic is generated.
  _empty_network = true;
  _sim_state = running;
  _ClearStats();
}

FlowTrafficManager::~FlowTrafficManager( )
{
  for(map<FlowId, FlowRecord *>::iterator i = _flows.begin(); i != _flows.end(); ++i) {
    delete i->second;
  }
  FlitChannel::SetCheckWholePackets(false);
}

bool FlowTrafficManager::_SingleSim( )
{
  Error("FlowTrafficManager is externally driven; Run()/_SingleSim() must not be called. "
        "Use Step() instead.");
  return false;
}

FlowTrafficManager::FlowRecord * FlowTrafficManager::_Lookup( FlowId id )
{
  map<FlowId, FlowRecord *>::iterator i = _flows.find(id);
  return (i == _flows.end()) ? NULL : i->second;
}

FlowTrafficManager::FlowId
FlowTrafficManager::InjectFlow( int src, int dst, unsigned long long bytes,
                                int cls, int pcie_class, void * user )
{
  if(src < 0 || src >= _nodes) Error("InjectFlow: source out of range");
  if(dst < 0 || dst >= _nodes) Error("InjectFlow: destination out of range");
  if(cls < 0 || cls >= _classes) Error("InjectFlow: class out of range");
  if(pcie_class < 0 || pcie_class > 4) Error("InjectFlow: pcie_class out of range");
  if(bytes == 0) Error("InjectFlow: zero-byte flow");
  if(_pcinet && (_pcinet->IsInertNode(src) || _pcinet->IsInertNode(dst))) {
    // An inert node is left out of path enumeration and the dependency check.
    Error("InjectFlow: source or destination is an inert node (pcinet_inert_nodes)");
  }
  if(pcie_class == 0) pcie_class = _pcie_default_class;
  const bool read = (pcie_class == 4);
  if(read) {
    // The requests are Non-Posted, the data Completions.
    if(_loopfree) {
      Error("read flows are not supported with pcinet_deadlock_avoidance = loopfree: "
            "a request's reverse route is not registered for admission");
    }
    if(_pinned && _pcinet->NumVcClasses() > 1) {
      Error("read flows with routing_function = pinned need a fabric without VC classes: "
            "a request's reverse route does not follow the hop order the classes rely on");
    }
    if(_np_stream_seen && _pinned) {
      Error("read flows and one-way Non-Posted flows cannot share a pinned fabric: requests "
            "travel routes backwards, and both directions in one credit pool can deadlock");
    }
    if(_req_flits > 1 && _whole_tlp) {
      Error("read flows with whole_tlp = 1 need a request that fits one flit (flit_bytes >= "
            "pcie_tlp_overhead_bytes): only a one-flit request may leave a switch input that is "
            "passing a data TLP, and a longer one can wait there without bound");
    }
    if(!_rd_seen) {
      cout << "read flows: pcie_mrrs=" << _mrrs << " pcie_read_tags=" << _read_tags
           << " pcie_completer_delay=" << _completer_delay << " cycles"
           << " (" << _read_pkts_per_req << " completions per full request, request = "
           << _req_flits << " flit" << (_req_flits > 1 ? "s" : "") << ")" << endl;
    }
    _rd_seen = true;
    _CheckPcieClassVcRange(2);
    pcie_class = 3;
  } else if(pcie_class == 2) {
    if(_rd_seen && _pinned) {
      Error("read flows and one-way Non-Posted flows cannot share a pinned fabric: requests "
            "travel routes backwards, and both directions in one credit pool can deadlock");
    }
    _np_stream_seen = true;
  }
  if(pcie_class == 0 && _pcie_credits) {
    Error("pcie_credits = 1 needs every flow to have a PCIe type: set "
          "pcie_default_class or tag the flow");
  }
  if(pcie_class != 0) {
    _CheckPcieClassVcRange(pcie_class);
    _data_types |= 1u << (pcie_class - 1);   // class 1, 2, 3 = type P, NP, Cpl
  }
  if(_pinned && _pcinet->NumPaths(src, dst) == 0) {
    ostringstream err;
    err << "InjectFlow: no path from node " << src << " to node " << dst
        << (_pcinet->PerBridgePaths()
            ? " (no route under pcinet_cross_domain_paths = per_bridge, or "
              "disconnected topology)"
            : " (disconnected topology)");
    Error(err.str());
  }

  FlowRecord * fr = new FlowRecord;
  fr->id         = _next_flow_id++;
  fr->src        = src;
  fr->dst        = dst;
  fr->cls        = cls;
  fr->pcie_class = pcie_class;
  fr->bytes      = bytes;
  fr->user       = user;

  // Payload per packet is MPS; the last packet carries the remainder.
  unsigned long long payload = (unsigned long long)_mps;
  fr->packets_total   = (bytes + payload - 1) / payload;
  fr->read            = read;
  fr->rd_unrequested  = read ? bytes : 0;
  fr->rd_reqs_total   = 0;
  fr->rd_reqs_issued  = 0;
  fr->rd_reqs_done    = 0;
  fr->rd_req_unit     = -1;
  fr->rd_req_key      = -1;
  fr->rd_cur_left     = 0;
  fr->rd_cur_key      = -1;
  fr->rd_cur_tag      = -1;
  if(read) {
    // Completions never span two requests, so each request is cut at MPS on
    // its own: every full request makes _read_pkts_per_req packets.
    const unsigned long long mrrs = (unsigned long long)_mrrs;
    const unsigned long long rest = bytes % mrrs;
    fr->rd_reqs_total = bytes / mrrs + (rest ? 1 : 0);
    fr->packets_total = (bytes / mrrs) * (unsigned long long)_read_pkts_per_req
                        + (rest + payload - 1) / payload;
    _rd_pulling[dst].push_back(fr);
    ++_rd_flows;
  }
  fr->packets_made    = 0;
  fr->packets_done    = 0;
  fr->bytes_remaining = bytes;
  fr->flits_queued    = 0;

  fr->t_inject   = (unsigned long long)_time;
  fr->t_sent     = 0;
  fr->t_done     = 0;
  fr->hops_total = 0;

  fr->cur_path_key  = -1;
  fr->units_started = 0;
  fr->paths_used    = 0;
  fr->lf_unit       = -1;
  fr->lf_wait_since = -1;
  fr->sched_key     = -1;
  fr->adapt_pending = false;
  fr->adapt_moved   = false;
  fr->adapt_hold_until = 0;

  _flows[fr->id] = fr;
  _pending_flows[src][cls].push_back(fr);
  ++_flows_outstanding;

  if(_ps_balanced) {
    // The route comes from the one plan made before the first flow.
    if(!_IsBackground(fr)) {
      if(_balanced_route.empty()) _PlanBalanced();
      int key = _balanced_route[src][dst];
      if(key < 0) { key = 0; ++_ps_bal_flows_unplanned; }   // pair outside the plan: the shortest route
      fr->sched_key = key;
      ++_ps_bal_flows;
      if(key != 0) ++_ps_bal_flows_longer;
      _MarkKeyUsed(src, dst, key);
    }
  } else if(_select == kSelPlannedShortest && !_IsBackground(fr)) {
    // The flow's bytes count on its sender's port from now on.
    _planned_src_load[src] += bytes * (unsigned long long)_pcinet->NodeLinkCpf(src);
    ++_pair_active[src][dst];
    if(_ps_batch) _ps_unplanned.push_back(fr);     // planned with the flows of this cycle, before any is packetized
  }
  // dynamic_pair: the route is chosen in this cycle's _DynamicChoose, before
  // any flow is packetized.
  if(_select == kSelDynamicPair && !_IsBackground(fr)) {
    ++_pair_active[src][dst];
    _dyn_unchosen.push_back(fr);
  }
  // first / ecmp: one route for the whole flow, unless multipath_adapt moves it.
  if((_select == kSelFirst || _select == kSelEcmp) && !_IsBackground(fr)) {
    int key = 0;
    if(_select == kSelEcmp) {
      const int npaths = _pcinet->NumPaths(src, dst);
      if(npaths > 0) {
        const size_t hops0 = _pcinet->GetPath(src, dst, 0).channels.size();
        vector<int> eq;
        for(int k = 0; k < npaths; ++k) {
          if(_pcinet->GetPath(src, dst, k).channels.size() == hops0) eq.push_back(k);
        }
        key = eq[(size_t)(Mix64((unsigned long long)fr->id) % (unsigned long long)eq.size())];
      }
      ++_ecmp_flows;
      if(key != 0) ++_ecmp_not_route0;
    }
    fr->sched_key = key;
    _MarkKeyUsed(src, dst, key);
  }
  // multipath_adapt: the flow's first decision is in the next _AdaptDecide,
  // before any of its units starts.
  if(_adapt && !_IsBackground(fr)) {
    fr->adapt_pending = true;
    _adapt_due.push_back(fr);
  }
  // dynamic_threshold: the flow chooses in this cycle's _DynamicChoose.
  if(_select == kSelDynamicThreshold && !_IsBackground(fr)) {
    _dyn_unchosen.push_back(fr);
  }

  return fr->id;
}

void FlowTrafficManager::_CheckPcieClassVcRange( int pcie_class )
{
  if(_pcie_class_checked[pcie_class]) return;
  _pcie_class_checked[pcie_class] = true;

  // Each type's VCs must have storage of their own, as in PCIe. private gives
  // that; shared and limited do when every private pool is exactly one type's
  // VC range and the common pool is 0.
  const bool shared_ok = (_buffer_policy == "shared" || _buffer_policy == "limited") &&
                         _pools_vs_types.empty();
  if(_buffer_policy != "private" && !shared_ok) {
    ostringstream err;
    err << "FlowTrafficManager: pcie_class=" << pcie_class << " needs each "
        << "type's VC range to have storage of its own: buffer_policy = "
        << "private, or shared/limited with one private pool per type range "
        << "and no common pool (got " << _buffer_policy;
    if(!_pools_vs_types.empty()) err << ": " << _pools_vs_types;
    err << ").";
    Error(err.str());
  }

  const char * name = NULL;
  int begin = -1, end = -1;
  switch(pcie_class) {
  case 1: name = "Posted (write_request)";    begin = gWriteReqBeginVC;  end = gWriteReqEndVC;  break;
  case 2: name = "Non-Posted (read_request)"; begin = gReadReqBeginVC;   end = gReadReqEndVC;   break;
  case 3: name = "Completion (read_reply)";   begin = gReadReplyBeginVC; end = gReadReplyEndVC; break;
  default: return; // unreachable
  }
  if(begin < 0 || end < 0 || begin > end || end >= gNumVCs) {
    ostringstream err;
    err << "FlowTrafficManager: " << name << " VC range [" << begin << ","
        << end << "] is invalid for num_vcs=" << gNumVCs << ". Set "
        << "read_request_begin_vc/_end_vc, write_request_begin_vc/_end_vc, "
        << "and read_reply_begin_vc/_end_vc to disjoint ranges within "
        << "[0, num_vcs-1] to use pcie_class tagging (see "
        << "runfiles/pcie_pnpcpl_example.cfg).";
    Error(err.str());
  }
  // Overlapping ranges would share VCs, and with them credit pools.
  for(int other = 1; other <= 3; ++other) {
    if(other == pcie_class || !_pcie_class_checked[other]) continue;
    int ob = -1, oe = -1;
    switch(other) {
    case 1: ob = gWriteReqBeginVC;  oe = gWriteReqEndVC;  break;
    case 2: ob = gReadReqBeginVC;   oe = gReadReqEndVC;   break;
    case 3: ob = gReadReplyBeginVC; oe = gReadReplyEndVC; break;
    }
    if(begin <= oe && ob <= end) {
      ostringstream err;
      err << "FlowTrafficManager: " << name << " VC range [" << begin << ","
          << end << "] overlaps the range of pcie_class=" << other << " ["
          << ob << "," << oe << "]; types must not share VCs.";
      Error(err.str());
    }
  }
}

unsigned long long FlowTrafficManager::_PsPort( int src ) const
{
  return _planned_src_load[src] + _ps_slack_bytes * (unsigned long long)_pcinet->NodeLinkCpf(src);
}

// The batch rules (planned_shortest_when_bound = batch_*): the pairs whose
// flows were issued in this cycle are planned together. See booksim_config.cpp.
// A link is bound for a pair when it carries more planned work (bytes still
// to be sent x cycles per flit) than the pair's sender port. A move onto a
// link must not make it bound for any batch pair on it.
void FlowTrafficManager::_PlanBatch( )
{
  if(_ps_unplanned.empty()) return;
  struct BPair { int src, dst, key; unsigned long long bytes; vector<FlowRecord *> flows; };
  vector<BPair> bp;
  map<pair<int, int>, size_t> index;
  for(size_t i = 0; i < _ps_unplanned.size(); ++i) {
    FlowRecord * fr = _ps_unplanned[i];
    const int pinned = _pair_route[fr->src][fr->dst];
    if(pinned >= 0) {                             // the pair has a route: follow it
      fr->sched_key = pinned;
      ++_ps_flows_reused;
      _PlanChannels(fr, fr->bytes_remaining, true);
      continue;
    }
    const pair<int, int> k(fr->src, fr->dst);
    map<pair<int, int>, size_t>::iterator it = index.find(k);
    if(it == index.end()) {
      it = index.insert(make_pair(k, bp.size())).first;
      BPair b; b.src = fr->src; b.dst = fr->dst; b.key = 0; b.bytes = 0;
      bp.push_back(b);
    }
    bp[it->second].bytes += fr->bytes_remaining;
    bp[it->second].flows.push_back(fr);
  }
  _ps_unplanned.clear();
  if(bp.empty()) return;
  ++_ps_batches;
  _ps_batch_pairs_max = max(_ps_batch_pairs_max, (unsigned long long)bp.size());

  // Start with every pair on its shortest route, on top of the running flows.
  vector<unsigned long long> load(_planned_load);
  for(size_t i = 0; i < bp.size(); ++i) {
    const PCIePath & p = _pcinet->GetPath(bp[i].src, bp[i].dst, 0);
    for(size_t c = 0; c < p.channels.size(); ++c) load[p.channels[c]] += bp[i].bytes * (unsigned long long)p.channel_cpf[c];
  }
  unsigned long long start_max = 0;
  for(size_t l = 0; l < load.size(); ++l) start_max = max(start_max, load[l]);

  // Relieve bound links with moves onto spare capacity.
  const unsigned long long kNone = ~0ull;
  unsigned long long moves = 0;
  for(;;) {
    vector<unsigned long long> min_port(load.size(), kNone);
    int busiest = -1;                             // the most loaded link that is bound for a pair on it
    for(size_t i = 0; i < bp.size(); ++i) {
      const PCIePath & p = _pcinet->GetPath(bp[i].src, bp[i].dst, bp[i].key);
      const unsigned long long port = _PsPort(bp[i].src);
      for(size_t c = 0; c < p.channels.size(); ++c) {
        const int l = p.channels[c];
        min_port[l] = min(min_port[l], port);
        if(load[l] > port && (busiest < 0 || load[l] > load[busiest])) busiest = l;
      }
    }
    const bool first_pass = (moves == 0);
    if(first_pass) {
      for(size_t l = 0; l < load.size(); ++l) {
        if(min_port[l] == kNone) continue;
        ++_ps_d_links_used;
        if(load[l] > min_port[l]) ++_ps_d_links_bound;
      }
    }
    if(busiest < 0) break;                        // no link is bound
    int best_i = -1, best_k = -1, best_extra = 0;
    unsigned long long best_relief = 0;
    bool best_spare = false;
    if(_ps_batch_combined) {
      // One test for every bound link. best_relief holds the load of the
      // link the best move relieves (the most loaded goes first).
      for(size_t i = 0; i < bp.size(); ++i) {
        if(bp[i].key != 0 && !_ps_batch_move_any) continue;
        const int np = _pcinet->NumPaths(bp[i].src, bp[i].dst);
        if(np < 2) continue;
        const PCIePath & pc = _pcinet->GetPath(bp[i].src, bp[i].dst, bp[i].key);
        const unsigned long long port = _PsPort(bp[i].src);
        bool bound = false;
        for(size_t c = 0; c < pc.channels.size(); ++c) if(load[pc.channels[c]] > port) bound = true;
        if(!bound) continue;
        if(first_pass) ++_ps_d_pairs_bound;
        for(int k = 0; k < np; ++k) {
          if(k == bp[i].key) continue;
          const PCIePath & pk = _pcinet->GetPath(bp[i].src, bp[i].dst, k);
          // The most loaded bound link of the current route that the alternative avoids.
          int relieved = -1;
          unsigned long long share = 0;
          for(size_t c = 0; c < pc.channels.size(); ++c) {
            const int l = pc.channels[c];
            if(load[l] <= port) continue;
            if(find(pk.channels.begin(), pk.channels.end(), l) != pk.channels.end()) continue;
            if(relieved < 0 || load[l] > load[relieved]) { relieved = l; share = bp[i].bytes * (unsigned long long)pc.channel_cpf[c]; }
          }
          if(first_pass) ++_ps_d_alts;
          // An alternative that avoids no bound link has no link to be
          // measured against; it can still pass the spare-capacity test.
          const unsigned long long target = relieved < 0 ? 0 : load[relieved] - share;   // the relieved link after the move
          bool ok = true, spare = true;             // spare: every grown link stays within the port threshold
          for(size_t c = 0; c < pk.channels.size() && ok; ++c) {
            const int l = pk.channels[c];
            if(find(pc.channels.begin(), pc.channels.end(), l) != pc.channels.end()) continue;   // load unchanged
            const unsigned long long after = load[l] + bp[i].bytes * (unsigned long long)pk.channel_cpf[c];
            const unsigned long long thr = min(port, min_port[l]);
            if(after > thr) spare = false;
            if(after > max(target, thr)) ok = false;
          }
          if(!ok) { if(first_pass) ++_ps_d_alts_blocked_bound; continue; }
          const int extra = (int)pk.channels.size() - (int)pc.channels.size();
          const unsigned long long relieved_load = relieved < 0 ? 0 : load[relieved];
          bool better;
          if(best_i < 0) {
            better = true;
          } else if(_ps_batch_spare_first && spare != best_spare) {
            better = spare;
          } else if(_ps_batch_spare_first && spare) {         // among spare-capacity moves: fewest extra hops first
            better = extra < best_extra || (extra == best_extra && relieved_load > best_relief);
          } else {
            better = relieved_load > best_relief || (relieved_load == best_relief && extra < best_extra);
          }
          if(better) {
            best_i = (int)i; best_k = k; best_extra = extra; best_relief = relieved_load; best_spare = spare;
          }
        }
      }
    } else
    for(size_t i = 0; i < bp.size(); ++i) {
      if(bp[i].key != 0) continue;                // a pair moves at most once
      const int np = _pcinet->NumPaths(bp[i].src, bp[i].dst);
      if(np < 2) continue;
      const PCIePath & p0 = _pcinet->GetPath(bp[i].src, bp[i].dst, 0);
      const unsigned long long port = _PsPort(bp[i].src);
      bool bound = false, on_busiest = false;
      unsigned long long busiest_share = 0;
      for(size_t c = 0; c < p0.channels.size(); ++c) {
        if(load[p0.channels[c]] > port) bound = true;
        if(p0.channels[c] == busiest) { on_busiest = true; busiest_share = bp[i].bytes * (unsigned long long)p0.channel_cpf[c]; }
      }
      if(!bound) continue;
      if(first_pass) ++_ps_d_pairs_bound;
      if(_ps_batch_minmax && !on_busiest) continue;   // only the busiest link is relieved
      for(int k = 1; k < np; ++k) {
        const PCIePath & pk = _pcinet->GetPath(bp[i].src, bp[i].dst, k);
        bool ok = true, leaves_busiest = on_busiest, on_bound = false;
        for(size_t c = 0; c < pk.channels.size(); ++c) {
          const int l = pk.channels[c];
          if(l == busiest) leaves_busiest = false;
          if(find(p0.channels.begin(), p0.channels.end(), l) != p0.channels.end()) continue;   // load unchanged
          const unsigned long long thr = _ps_batch_minmax ? load[busiest] - busiest_share : min(port, min_port[l]);
          const unsigned long long after = load[l] + bp[i].bytes * (unsigned long long)pk.channel_cpf[c];
          if(after > thr) ok = false;
          if(load[l] > thr) on_bound = true;      // already bound before the move
        }
        if(first_pass) {
          ++_ps_d_alts;
          if(!ok) ++(on_bound ? _ps_d_alts_blocked_bound : _ps_d_alts_blocked_fill);
        }
        if(!ok) continue;
        if(_ps_batch_minmax && !leaves_busiest) continue;   // the alternative must avoid the busiest link
        const int extra = (int)pk.channels.size() - (int)p0.channels.size();
        const unsigned long long relief = leaves_busiest ? busiest_share : 0;
        if(best_i < 0 || extra < best_extra || (extra == best_extra && relief > best_relief)) {
          best_i = (int)i; best_k = k; best_extra = extra; best_relief = relief;
        }
      }
    }
    if(best_i < 0) break;                         // no allowed move left
    const PCIePath & p0 = _pcinet->GetPath(bp[best_i].src, bp[best_i].dst, bp[best_i].key);   // the route it leaves
    const PCIePath & pk = _pcinet->GetPath(bp[best_i].src, bp[best_i].dst, best_k);
    for(size_t c = 0; c < p0.channels.size(); ++c) load[p0.channels[c]] -= bp[best_i].bytes * (unsigned long long)p0.channel_cpf[c];
    for(size_t c = 0; c < pk.channels.size(); ++c) load[pk.channels[c]] += bp[best_i].bytes * (unsigned long long)pk.channel_cpf[c];
    bp[best_i].key = best_k;
    ++moves;
    if(moves > 64ull * bp.size() + 1024) Error("planned_shortest batch planning does not terminate");
  }

  // Keep the plan only if its busiest link is less loaded.
  unsigned long long end_max = 0;
  for(size_t l = 0; l < load.size(); ++l) end_max = max(end_max, load[l]);
  if(moves > 0 && end_max >= start_max) {
    ++_ps_guard_reverts;
    for(size_t i = 0; i < bp.size(); ++i) bp[i].key = 0;
    moves = 0;
  }
  if(_ps_batch_move_any) {                        // report pairs off their shortest route, not move steps
    moves = 0;
    for(size_t i = 0; i < bp.size(); ++i) if(bp[i].key != 0) ++moves;
  }
  _ps_batch_moves += moves;

  for(size_t i = 0; i < bp.size(); ++i) {
    _pair_route[bp[i].src][bp[i].dst] = bp[i].key;
    _MarkKeyUsed(bp[i].src, bp[i].dst, bp[i].key);
    ++_ps_pairs_chosen;
    if(bp[i].key != 0) ++_ps_longer_route;
    for(size_t f = 0; f < bp[i].flows.size(); ++f) {
      bp[i].flows[f]->sched_key = bp[i].key;
      if(f > 0) ++_ps_flows_reused;
      _PlanChannels(bp[i].flows[f], bp[i].flows[f]->bytes_remaining, true);
    }
  }
  for(size_t i = 0; i < bp.size(); ++i) {         // pairs left on a bound link (reported as ps_all_bound)
    const PCIePath & p = _pcinet->GetPath(bp[i].src, bp[i].dst, bp[i].key);
    for(size_t c = 0; c < p.channels.size(); ++c) {
      if(_planned_load[p.channels[c]] > _PsPort(bp[i].src)) { ++_ps_all_bound; break; }
    }
  }
}

// planned_shortest_plan = balanced: the one plan of the run. A balanced
// All-to-All among the planned nodes is given to _PlanBatch on the idle
// fabric. The routes are kept in _balanced_route and the planner's state is
// cleared again. The bytes per pair only set the scale; they must exceed
// planned_shortest_bound_slack_bytes.
void FlowTrafficManager::_PlanBalanced( )
{
  _balanced_route.assign(_nodes, vector<int>(_nodes, -1));
  assert(_ps_unplanned.empty());
  for(size_t l = 0; l < _planned_load.size(); ++l) assert(_planned_load[l] == 0);
  const unsigned long long kBytes = 1ull << 20;
  if(_ps_slack_bytes >= kBytes) Error("planned_shortest_plan = balanced: planned_shortest_bound_slack_bytes must be below 1 MiB");
  const int limit = (_ps_balanced_nodes < 0) ? _nodes : _ps_balanced_nodes;
  vector<int> planned;
  for(int n = 0; n < limit; ++n) {
    if(_pcinet->IsInertNode(n)) continue;
    if(_bg_from >= 0 && n >= _bg_from) continue;
    planned.push_back(n);
  }
  _ps_bal_nodes = planned.size();
  vector<FlowRecord *> tmp;
  // Pair order is the tie-break of the batch rule (planned_shortest_balanced_order).
  vector<pair<int, int> > order;
  const size_t n = planned.size();
  if(_ps_balanced_ascending) {
    for(size_t a = 0; a < n; ++a) for(size_t b = 0; b < n; ++b) if(a != b) order.push_back(make_pair(planned[a], planned[b]));
  } else {
    for(size_t shift = 1; shift < n; ++shift) for(size_t a = 0; a < n; ++a) order.push_back(make_pair(planned[a], planned[(a + shift) % n]));
  }
  for(size_t i = 0; i < order.size(); ++i) {
    const int s = order[i].first, t = order[i].second;
    if(_pcinet->NumPaths(s, t) <= 0) continue;
    FlowRecord * fr = new FlowRecord();
    fr->src = s; fr->dst = t; fr->bytes = kBytes; fr->bytes_remaining = kBytes; fr->sched_key = -1;
    _planned_src_load[s] += kBytes * (unsigned long long)_pcinet->NodeLinkCpf(s);
    tmp.push_back(fr);
    _ps_unplanned.push_back(fr);
  }
  _PlanBatch();
  for(size_t i = 0; i < tmp.size(); ++i) {
    const int s = tmp[i]->src, t = tmp[i]->dst;
    assert(_pair_route[s][t] >= 0 && _pair_route[s][t] == tmp[i]->sched_key);
    _balanced_route[s][t] = _pair_route[s][t];
    ++_ps_bal_pairs;
    if(_balanced_route[s][t] != 0) ++_ps_bal_longer;
    _pair_route[s][t] = -1;
    _pair_keys_used[s][t] = 0;                    // only real flows count as use
    delete tmp[i];
  }
  _planned_load.assign(_planned_load.size(), 0);
  _planned_src_load.assign(_planned_src_load.size(), 0);
}

// multipath_select = dynamic_pair / dynamic_threshold: routes for the flows
// issued in this cycle, in issue order. dynamic_pair: a pair without a route
// takes the one with the least drain cost (PCINet::PathDrainCost) of what is
// queued on its hops plus the flits assigned earlier in this pass. Ties go to
// the lower index.
void FlowTrafficManager::_DynamicChoose( )
{
  if(_dyn_unchosen.empty()) return;
  vector<unsigned long long> pending(_pcinet->NumRouterChannels(), 0);
  if(_select == kSelDynamicThreshold) {
    // Route 0 unless its cost exceeds the threshold; then the route with the
    // least cost, route 0 included. With dynamic_threshold_count = queued,
    // pending stays zero.
    for(size_t i = 0; i < _dyn_unchosen.size(); ++i) {
      FlowRecord * fr = _dyn_unchosen[i];
      const int npaths = _pcinet->NumPaths(fr->src, fr->dst);
      const unsigned long long cost0 = _pcinet->PathDrainCost(fr->src, fr->dst, 0, pending, _dyn_bottleneck);
      _dyn_thr_cost0_max = max(_dyn_thr_cost0_max, cost0);
      int key = 0;
      if(cost0 > _dyn_threshold) {
        ++_dyn_thr_over;
        unsigned long long best = cost0;
        for(int k = 1; k < npaths; ++k) {
          const unsigned long long cost = _pcinet->PathDrainCost(fr->src, fr->dst, k, pending, _dyn_bottleneck);
          if(cost < best) { best = cost; key = k; }
        }
      }
      ++_dyn_thr_flows;
      if(key != 0) ++_dyn_thr_longer;
      fr->sched_key = key;
      _MarkKeyUsed(fr->src, fr->dst, key);
      if(_dyn_thr_claimed) {
        const PCIePath & p = _pcinet->GetPath(fr->src, fr->dst, key);
        const unsigned long long flits = fr->packets_total * (unsigned long long)_flits_per_packet;
        for(size_t c = 0; c < p.channels.size(); ++c) pending[p.channels[c]] += flits;
      }
    }
    ++_dyn_thr_passes;
    _dyn_unchosen.clear();
    return;
  }
  unsigned long long new_pairs = 0;
  for(size_t i = 0; i < _dyn_unchosen.size(); ++i) {
    FlowRecord * fr = _dyn_unchosen[i];
    int key = _pair_route[fr->src][fr->dst];
    if(key >= 0) {
      ++_dyn_flows_reused;
    } else {
      const int npaths = _pcinet->NumPaths(fr->src, fr->dst);
      unsigned long long best = 0;
      for(int k = 0; k < npaths; ++k) {
        const unsigned long long cost = _pcinet->PathDrainCost(fr->src, fr->dst, k, pending, _dyn_bottleneck);
        if(k == 0 || cost < best) { best = cost; key = k; }
      }
      _pair_route[fr->src][fr->dst] = key;
      ++_dyn_pairs_chosen;
      ++new_pairs;
      if(key != 0) ++_dyn_longer_route;
    }
    fr->sched_key = key;
    _MarkKeyUsed(fr->src, fr->dst, key);
    const PCIePath & p = _pcinet->GetPath(fr->src, fr->dst, key);
    const unsigned long long flits = fr->packets_total * (unsigned long long)_flits_per_packet;
    for(size_t c = 0; c < p.channels.size(); ++c) pending[p.channels[c]] += flits;
  }
  if(new_pairs > 0) ++_dyn_passes;
  _dyn_pass_pairs_max = max(_dyn_pass_pairs_max, new_pairs);
  _dyn_unchosen.clear();
}

namespace {
// Flits a channel has carried so far, over all classes.
unsigned long long FlitsCarried( const FlitChannel * c )
{
  unsigned long long flits = 0;
  const vector<long long> & a = c->GetActivity();
  for(size_t i = 0; i < a.size(); ++i) flits += (unsigned long long)a[i];
  return flits;
}
}

double FlowTrafficManager::_AdaptRouteOcc( const vector<int> & channels ) const
{
  double occ = 0.0;
  for(size_t i = 0; i < channels.size(); ++i) occ = max(occ, _ach_occ[channels[i]]);
  return occ;
}

// multipath_adapt: once per cycle, before the flow queues are served. Closes
// the window when the clock has left it, then samples this cycle. Occupancy
// is the share of the window's cycles in which the link carried a flit or its
// receiver was at its credit limit.
void FlowTrafficManager::_AdaptSample( )
{
  const unsigned long long w = (unsigned long long)_time / _adapt_window;
  const size_t nch = _ach_router.size();
  if(w != _adapt_win) {
    const bool gap = (w > _adapt_win + 1);       // at least one whole window with nothing in flight
    for(size_t ch = 0; ch < nch; ++ch) {
      const unsigned long long flits = FlitsCarried(_ach_chan[ch]);
      if(gap) {
        _ach_occ[ch] = 0.0;
        _ach_claim_prev[ch] = 0.0;
      } else {
        const double blocked = (double)_ach_blocked[ch] / (double)_adapt_window;
        const double busy = (double)(flits - _ach_flits_last[ch]) * (double)_ach_cpf[ch] / (double)_adapt_window;
        const double occ = blocked + busy;
        _ach_occ[ch] = occ >= 1.0 ? 1.0 : occ;
        _ach_claim_prev[ch] = _ach_claim_cur[ch];
        _adapt_occ_max = max(_adapt_occ_max, _ach_occ[ch]);
      }
      _ach_claim_cur[ch] = 0.0;
      _ach_flits_last[ch] = flits;
      _ach_blocked[ch] = 0;
    }
    _adapt_win = w;
    ++_adapt_windows;
  }
  for(size_t ch = 0; ch < nch; ++ch) {
    if(_ach_router[ch]->OutputAtCreditLimit(_ach_port[ch], _data_types)) { ++_ach_blocked[ch]; ++_adapt_blocked_samples; }
  }
}

namespace {
struct AdaptCand { double occ; size_t hops; int key; };
bool AdaptCandLess( const AdaptCand & a, const AdaptCand & b ) {
  if(a.occ != b.occ) return a.occ < b.occ;
  if(a.hops != b.hops) return a.hops < b.hops;
  return a.key < b.key;
}
}

// Decides for the flows at a decision instant in this cycle (issued, or at a
// chunk boundary), most bytes left first. See multipath_adapt in booksim_config.cpp.
void FlowTrafficManager::_AdaptDecide( )
{
  if(_adapt_due.empty()) return;
  vector<pair<pair<unsigned long long, long long>, FlowRecord *> > order;
  for(size_t i = 0; i < _adapt_due.size(); ++i) {
    FlowRecord * fr = _adapt_due[i];
    order.push_back(make_pair(make_pair(~fr->bytes_remaining, (long long)fr->id), fr));   // most bytes left first, then the lower id
  }
  _adapt_due.clear();
  sort(order.begin(), order.end());
  for(size_t i = 0; i < order.size(); ++i) {
    FlowRecord * fr = order[i].second;
    fr->adapt_pending = false;
    ++_adapt_decisions;
    if(fr->sched_key < 0) Error("multipath_adapt: flow without a base route");
    if(_adapt_windows == 0) continue;                      // no complete window yet
    const int cur = fr->sched_key;
    const double occ_cur = _AdaptRouteOcc(_pcinet->GetPath(fr->src, fr->dst, cur).channels);
    if(occ_cur < _adapt_hi) continue;
    ++_adapt_over;
    if((unsigned long long)_time < fr->adapt_hold_until) { ++_adapt_held; continue; }
    const int npaths = _pcinet->NumPaths(fr->src, fr->dst);
    vector<AdaptCand> cand;
    for(int k = 0; k < npaths; ++k) {
      if(k == cur) continue;
      const PCIePath & p = _pcinet->GetPath(fr->src, fr->dst, k);
      AdaptCand c; c.occ = _AdaptRouteOcc(p.channels); c.hops = p.channels.size(); c.key = k;
      if(c.occ <= _adapt_lo) cand.push_back(c);
    }
    if(cand.empty()) { ++_adapt_no_candidate; continue; }
    sort(cand.begin(), cand.end(), AdaptCandLess);
    // The mover's rate in flits per cycle: its sender port's, or its share of it.
    double rate = 1.0 / (double)_pcinet->NodeLinkCpf(fr->src);
    if(!_adapt_claim_port) {
      const size_t running = _pending_flows[fr->src][fr->cls].size();
      if(running > 1) rate /= (double)running;
    }
    int to = -1;
    for(size_t c = 0; c < cand.size() && to < 0; ++c) {
      const PCIePath & p = _pcinet->GetPath(fr->src, fr->dst, cand[c].key);
      bool room = true;
      for(size_t h = 0; h < p.channels.size() && room; ++h) {
        const int ch = p.channels[h];
        const double claim = rate * (double)_ach_cpf[ch];
        if(_ach_claim_cur[ch] + _ach_claim_prev[ch] + claim > (1.0 - _ach_occ[ch]) + 1e-9) room = false;   // more than the idle share
      }
      if(room) to = cand[c].key;
    }
    if(to < 0) { ++_adapt_refused; continue; }
    const PCIePath & p = _pcinet->GetPath(fr->src, fr->dst, to);
    for(size_t h = 0; h < p.channels.size(); ++h) {
      _ach_claim_cur[p.channels[h]] += rate * (double)_ach_cpf[p.channels[h]];
    }
    if(_adapt_trace) {
      cout << "adapt_move t=" << _time << " flow=" << fr->id << " " << fr->src << "->" << fr->dst << " route " << cur << "->" << to
           << " occ " << setprecision(3) << occ_cur << "->" << _AdaptRouteOcc(p.channels) << " rate " << rate
           << " left " << fr->bytes_remaining << endl;
    }
    fr->sched_key = to;
    fr->adapt_hold_until = (unsigned long long)_time + _adapt_hold;
    _MarkKeyUsed(fr->src, fr->dst, to);
    ++_adapt_moves;
    if(to == 0) ++_adapt_to_route0;
    if(!fr->adapt_moved) { fr->adapt_moved = true; ++_adapt_flows_moved; }
  }
}

// Tops up each source's injection queue. Packets are made on demand to bound memory.
void FlowTrafficManager::_ServiceFlowQueues( )
{
  if(_adapt) { _AdaptSample(); _AdaptDecide(); }
  if(_ps_batch) _PlanBatch();
  if(_DynSelect()) _DynamicChoose();
  // Requests before data: a new request goes ahead of the data TLPs queued below.
  if(_rd_seen) {
    for(int n = 0; n < _nodes; ++n) _ServiceReadRequests(n);
  }
  // Under loopfree, sources compete for admission in this loop's order, so
  // rotate where it starts each cycle; otherwise keep the fixed order.
  const int first = _loopfree ? (int)(_time % _nodes) : 0;

  // loopfree_retry_order = oldest_first: units already waiting for admission
  // retry before anyone else may start a new unit, longest-waiting first.
  vector<char> done;
  if(_lf_oldest_first) {
    vector<pair<long long, int> > waiting;   // (waiting since, rotated slot)
    for(int i = 0; i < _nodes; ++i) {
      const int n = (first + i) % _nodes;
      for(int c = 0; c < _classes; ++c) {
        const long long since = _OldestWait(n, c);
        if(since >= 0) waiting.push_back(make_pair(since, i * _classes + c));
      }
    }
    sort(waiting.begin(), waiting.end());
    done.assign(_nodes * _classes, 0);
    for(size_t w = 0; w < waiting.size(); ++w) {
      const int slot = waiting[w].second;
      _ServiceSource((first + slot / _classes) % _nodes, slot % _classes);
      done[slot] = 1;
    }
  }

  for(int i = 0; i < _nodes; ++i) {
    const int n = (first + i) % _nodes;
    for(int c = 0; c < _classes; ++c) {
      if(done.empty() || !done[i * _classes + c]) _ServiceSource(n, c);
    }
  }
}

long long FlowTrafficManager::_OldestWait( int n, int c ) const
{
  const deque<FlowRecord *> & pending = _pending_flows[n][c];
  if(pending.empty()) return -1;
  // One flow at a time: only the front flow ever asks for admission.
  if(!_interleave_tlp) return pending.front()->lf_wait_since;
  long long oldest = -1;
  for(size_t i = 0; i < pending.size(); ++i) {
    const long long w = pending[i]->lf_wait_since;
    if(w >= 0 && (oldest < 0 || w < oldest)) oldest = w;
  }
  return oldest;
}

void FlowTrafficManager::_ServiceSource( int n, int c )
{
  deque<FlowRecord *> & pending = _pending_flows[n][c];
  size_t & next = _rr_next[n][c];
  size_t refused = 0;   // flows in a row whose next unit was refused
  while(!pending.empty() &&
        (int)_partial_packets[n][c].size() < _max_queued_packets * _flits_per_packet) {
    // source_interleave = flow takes the front flow, or the first one that
    // does not wait for a read request.
    if(!_interleave_tlp) {
      next = 0;
      while(next < pending.size() && _ReadWaits(pending[next])) ++next;
      if(next == pending.size()) break;
    } else if(next >= pending.size()) {
      next = 0;
    }
    FlowRecord * fr = pending[next];

    if(_ReadWaits(fr)) {
      // Nothing of this flow was asked for yet. Its other flows go on.
      if(++refused >= pending.size()) break;
      ++next;
      continue;
    }
    if(fr->read && fr->rd_cur_left == 0) {
      // Start on the next request that arrived: its bytes, on its route.
      const ReadGrant g = fr->rd_grants.front();
      fr->rd_grants.pop_front();
      assert(g.bytes > 0 && g.bytes <= fr->bytes_remaining);
      fr->rd_cur_key  = g.key;
      fr->rd_cur_tag  = g.tag;
      fr->rd_cur_left = g.bytes;
    }

    if(fr->adapt_pending && !fr->read) {
      // The next unit waits for the next cycle's _AdaptDecide. Other flows
      // of the source go on.
      if(!_interleave_tlp || ++refused >= pending.size()) break;
      ++next;
      continue;
    }
    if(fr->read) {
      fr->cur_path_key = fr->rd_cur_key;   // the unit began with the request
    } else if(_pinned && _UnitStartsHere(fr) && !_StartUnit(fr)) {
      // No admissible path yet. One flow at a time: this source waits.
      // Interleaved: its other flows go on; stop once every one is refused.
      if(!_interleave_tlp || ++refused >= pending.size()) break;
      ++next;
      continue;
    }
    refused = 0;

    // The last packet of a flow carries whatever is left.
    unsigned long long payload = (unsigned long long)_mps;
    if(fr->bytes_remaining < payload) payload = fr->bytes_remaining;
    if(fr->read) {
      if(fr->rd_cur_left < payload) payload = fr->rd_cur_left;   // a completion ends with its request
      fr->rd_cur_left -= payload;
    }

    int size_flits = (int)((payload + (unsigned long long)_tlp_overhead
                            + (unsigned long long)_flit_bytes - 1)
                           / (unsigned long long)_flit_bytes);
    if(size_flits < 1) size_flits = 1;

    _GenerateFlowPacket(fr, size_flits, (int)payload);

    fr->bytes_remaining -= payload;
    ++fr->packets_made;
    if(_adapt_chunk && !fr->read && fr->bytes_remaining > 0 && !_IsBackground(fr) && (fr->packets_made % _adapt_ppc) == 0) {
      fr->adapt_pending = true;                 // chunk boundary: decide before the next unit starts
      _adapt_due.push_back(fr);
    }
    if(_select == kSelPlannedShortest && fr->sched_key >= 0 && !_ps_balanced) {
      // These bytes are on their way: they no longer count as planned work.
      _PlanChannels(fr, payload, false);
      _planned_src_load[fr->src] -= payload * (unsigned long long)_pcinet->NodeLinkCpf(fr->src);
    }

    // The unit's last packet is queued. Its turns stay registered until
    // that packet's tail retires, however long it waits in the queue.
    if(fr->lf_unit >= 0 &&
       (fr->packets_made == fr->packets_total || _UnitStartsHere(fr))) {
      _lf.UnitGenerated(fr->lf_unit);
      fr->lf_unit = -1;
    }

    if(fr->packets_made == fr->packets_total) {
      assert(fr->bytes_remaining == 0);
      pending.erase(pending.begin() + next);   // next now names the flow after it
    } else if(_interleave_tlp) {
      ++next;
    }
  }
}

// Does the next request of a read flow begin a new path-selection unit? A unit
// is one request, dma_request_bytes, or the whole flow.
bool FlowTrafficManager::_ReadUnitStartsHere( const FlowRecord * fr ) const
{
  switch(_granularity) {
  case kGranPacket:  return true;
  case kGranRequest:
    return (long long)((fr->bytes - fr->rd_unrequested) / (unsigned long long)_dma_request_bytes)
           != fr->rd_req_unit;
  case kGranFlow:    return fr->rd_reqs_issued == 0;
  }
  return true;
}

// Node n issues read requests for the flows it pulls: one per flow in turn
// (source_interleave = tlp) or the first flow's first (flow), while it has a
// free tag. A request is queued ahead of n's data TLPs that have not started.
void FlowTrafficManager::_ServiceReadRequests( int n )
{
  deque<FlowRecord *> & pull = _rd_pulling[n];
  if(pull.empty()) return;
  map<int, ReadRequest> & open = _rd_open[n];
  if(_read_tags > 0 && _rd_free_tags[n].empty()) {
    ++_rd_tag_waits;
    return;
  }
  size_t & next = _rd_next[n];
  size_t refused = 0;
  while(!pull.empty() &&
        (_read_tags == 0 || !_rd_free_tags[n].empty())) {
    if(!_interleave_tlp || next >= pull.size()) next = 0;
    FlowRecord * fr = pull[next];

    // A route decision is due in the next cycle (multipath_adapt), or the
    // injection queue holds its share of requests already.
    if(fr->adapt_pending || _rd_req_queued[n][fr->cls] >= _max_queued_packets * _req_flits) {
      if(!_interleave_tlp || ++refused >= pull.size()) break;
      ++next;
      continue;
    }
    refused = 0;

    if(_pinned && _ReadUnitStartsHere(fr)) {
      // The route of the unit's data; the request takes it backwards.
      if(!_StartUnit(fr)) Error("read flow: route refused");   // only loopfree refuses, and InjectFlow rejects it
      fr->rd_req_key = fr->cur_path_key;
    }
    const unsigned long long asked = fr->bytes - fr->rd_unrequested;
    fr->rd_req_unit = (long long)(asked / (unsigned long long)_dma_request_bytes);
    const unsigned long long size = min((unsigned long long)_mrrs, fr->rd_unrequested);

    // The tag: a free one of the pool, or with no limit the next number that
    // no open request uses.
    int tag;
    if(_read_tags > 0) {
      tag = _rd_free_tags[n].back();
      _rd_free_tags[n].pop_back();
    } else {
      do {
        tag = _rd_tag_next[n];
        _rd_tag_next[n] = (tag + 1) & 0x7fffffff;
      } while(open.count(tag));
    }
    ReadRequest & rq = open[tag];
    rq.flow      = fr->id;
    rq.bytes     = size;
    rq.pkts_left = (size + (unsigned long long)_mps - 1) / (unsigned long long)_mps;
    rq.t_issue   = (unsigned long long)_time;

    _GenerateFlowPacket(fr, _req_flits, 0, true, fr->rd_req_key, tag);

    fr->rd_unrequested -= size;
    ++fr->rd_reqs_issued;
    ++_rd_requests;
    if(open.size() > _rd_open_max) _rd_open_max = open.size();
    if(_adapt_chunk && fr->rd_unrequested > 0 && !_IsBackground(fr)) {
      // Chunk boundary, counted in bytes asked for: decide before the next request.
      const unsigned long long chunk = _adapt_ppc * (unsigned long long)_mps;
      if(asked / chunk != (asked + size) / chunk) {
        fr->adapt_pending = true;
        _adapt_due.push_back(fr);
      }
    }

    if(fr->rd_unrequested == 0) {
      pull.erase(pull.begin() + next);   // next now names the flow after it
    } else if(_interleave_tlp) {
      ++next;
    }
  }
}

// Does the next packet of fr begin a new path-selection unit?
bool FlowTrafficManager::_UnitStartsHere( const FlowRecord * fr ) const
{
  switch(_granularity) {
  case kGranPacket:  return true;
  case kGranRequest: return (fr->packets_made % _packets_per_request) == 0;
  case kGranFlow:    return fr->packets_made == 0;
  }
  return true;
}

// Picks the path for the unit that starts with fr's next packet. Returns
// false when loop-free admission refuses every path.
bool FlowTrafficManager::_StartUnit( FlowRecord * fr )
{
  const int npaths = _pcinet->NumPaths(fr->src, fr->dst);
  if(npaths <= 0) Error("pinned flow without a path");   // InjectFlow checks this
  int preferred;
  const bool bg = _IsBackground(fr);
  if(bg) {
    preferred = 0;
  } else if(_select == kSelPlanned) {
    if(fr->sched_key < 0) {
      fr->sched_key = _PlannedPick(fr, npaths);
      _PlanChannels(fr, _PlanBytes(fr), true);
    }
    preferred = fr->sched_key;
  } else if(_select == kSelPlannedShortest) {
    if(fr->sched_key < 0) {
      int key = _pair_route[fr->src][fr->dst];
      if(key >= 0) {
        ++_ps_flows_reused;                       // the pair is pinned already
      } else {
        bool all_bound = false;
        key = _PlannedShortestPick(fr, npaths, all_bound);
        _pair_route[fr->src][fr->dst] = key;
        ++_ps_pairs_chosen;
        if(key != 0) ++_ps_longer_route;
        if(all_bound) ++_ps_all_bound;
      }
      fr->sched_key = key;
      _MarkKeyUsed(fr->src, fr->dst, key);
      _PlanChannels(fr, fr->bytes_remaining, true);
    }
    preferred = fr->sched_key;
  } else if(_select == kSelFirst || _select == kSelEcmp) {
    if(fr->sched_key < 0) Error("first / ecmp: flow without a route");
    preferred = fr->sched_key;
  } else if(_DynSelect()) {
    if(fr->sched_key < 0) Error("dynamic_pair / dynamic_threshold: flow without a chosen route");   // _DynamicChoose runs before any packet is made
    preferred = fr->sched_key;
  } else if(_select == kSelLoadAware) {
    const int start = (int)(_next_path_key[fr->src][fr->dst] % (unsigned long long)npaths);
    int best_used = 0;
    preferred = start;
    for(int i = 0; i < npaths; ++i) {
      const int k = (start + i) % npaths;
      const int used = _pcinet->PathOccupancy(fr->src, fr->dst, k);
      if(i == 0 || used < best_used) { best_used = used; preferred = k; }
    }
  } else if(_select == kSelWeighted) {
    preferred = _WeightedPick(fr->src, fr->dst, npaths);
  } else {
    const unsigned long long pick = (_select == kSelHash)
      ? Mix64(Mix64(fr->id) ^ fr->units_started)
      : _next_path_key[fr->src][fr->dst];
    preferred = (int)(pick % (unsigned long long)npaths);
  }
  int key = preferred;

  if(_loopfree) {
    // Candidates in the selector's order; take the first whose pass-throughs
    // keep the in-flight graph acyclic (a cycle could deadlock).
    const int pool = _lf_pool_of_class[fr->pcie_class];
    key = -1;
    for(int i = 0; i < npaths; ++i) {
      int k = (preferred + i) % npaths;
      if(_lf.CanAdmit(pool, _pcinet->GetPath(fr->src, fr->dst, k).turns)) {
        key = k;
        break;
      }
    }
    if(key < 0) {
      if(fr->lf_wait_since < 0) fr->lf_wait_since = _time;
      return false;
    }
    if(fr->lf_wait_since >= 0) {
      unsigned long long waited = (unsigned long long)(_time - fr->lf_wait_since);
      ++_lf_waited_units;
      _lf_wait_cycles += waited;
      _lf_max_wait = max(_lf_max_wait, waited);
      fr->lf_wait_since = -1;
    }
    if(key != preferred) ++_lf_alt_path;

    assert(fr->lf_unit < 0);
    fr->lf_unit = _lf.Admit(pool, &_pcinet->GetPath(fr->src, fr->dst, key).turns);
    if(fr->lf_unit >= 0) ++_lf_admitted;
  }

  if(!bg && (_select == kSelRoundRobin || _select == kSelLoadAware)) ++_next_path_key[fr->src][fr->dst];
  if(!bg && _select == kSelWeighted) _WeightedCommit(fr->src, fr->dst, npaths, key);
  if((size_t)key >= _units_by_key.size()) _units_by_key.resize(key + 1, 0);
  ++_units_by_key[key];
  fr->cur_path_key = key;
  ++fr->units_started;
  if(key < 64) fr->paths_used |= 1ull << key;
  return true;
}

// multipath_select = planned: the path whose busiest channel would carry the
// least planned work (bytes x cycles per flit of the flows still running)
// once this flow is added; ties go to the smaller total, then the lower key.
int FlowTrafficManager::_PlannedPick( const FlowRecord * fr, int npaths ) const
{
  int best = 0;
  unsigned long long best_max = 0, best_sum = 0;
  for(int k = 0; k < npaths; ++k) {
    const PCIePath & p = _pcinet->GetPath(fr->src, fr->dst, k);
    unsigned long long mx = 0, sum = 0;
    for(size_t i = 0; i < p.channels.size(); ++i) {
      const unsigned long long v = _planned_load[p.channels[i]]
        + _PlanBytes(fr) * (unsigned long long)p.channel_cpf[i];
      mx = max(mx, v);
      sum += v;
    }
    if(k == 0 || mx < best_max || (mx == best_max && sum < best_sum)) {
      best = k; best_max = mx; best_sum = sum;
    }
  }
  return best;
}

// Add or remove `bytes` of planned work (times each link's cycles per flit)
// on every router-to-router channel of the flow's pinned route.
void FlowTrafficManager::_PlanChannels( const FlowRecord * fr, unsigned long long bytes, bool add )
{
  const PCIePath & p = _pcinet->GetPath(fr->src, fr->dst, fr->sched_key);
  for(size_t i = 0; i < p.channels.size(); ++i) {
    const unsigned long long v = bytes * (unsigned long long)p.channel_cpf[i];
    if(add) _planned_load[p.channels[i]] += v;
    else {
      assert(_planned_load[p.channels[i]] >= v);
      _planned_load[p.channels[i]] -= v;
    }
  }
}

// multipath_select = planned_shortest: routes in key order (shortest first).
// Takes the first whose links, with this flow added, all carry no more
// planned work than the flow's sender port. If every route is bound, the pair
// stays on its shortest route. Planned work is bytes still to be sent times
// cycles per flit.
int FlowTrafficManager::_PlannedShortestPick( const FlowRecord * fr, int npaths, bool & all_bound ) const
{
  const unsigned long long bytes = fr->bytes_remaining;
  const unsigned long long port = _PsPort(fr->src);   // includes this flow since InjectFlow
  // planned_shortest_when_bound = min_bottleneck: once the shortest route is
  // bound, the route with the least loaded busiest link wins (ties to the
  // lower key). The winner may itself be bound.
  int first_unbound = -1, least = 0;
  unsigned long long least_mx = 0;
  for(int k = 0; k < npaths; ++k) {
    const PCIePath & p = _pcinet->GetPath(fr->src, fr->dst, k);
    unsigned long long mx = 0;
    for(size_t i = 0; i < p.channels.size(); ++i) {
      mx = max(mx, _planned_load[p.channels[i]] + bytes * (unsigned long long)p.channel_cpf[i]);
    }
    if(mx <= port && first_unbound < 0) {
      first_unbound = k;
      if(k == 0 || !_ps_min_bottleneck) break;      // the shortest route is free, or first fit
    }
    if(k == 0 || mx < least_mx) { least = k; least_mx = mx; }
  }
  all_bound = (first_unbound < 0);
  if(first_unbound == 0) return 0;
  if(_ps_min_bottleneck) return least;
  return all_bound ? 0 : first_unbound;
}

// Smooth weighted round robin: each path's weight is inversely proportional
// to its slowest router-to-router link. _WeightedPick takes the path whose
// current weight plus its weight is largest (lowest key on ties) without
// changing state. _WeightedCommit updates the state once a unit is admitted.
bool SwrrWeights( const vector<int> & cpf, vector<long long> & w )
{
  // Weight k = L / cpf[k] with L the least common multiple of all cpf, so
  // the ratios are exact. Bounded so the selector's sums cannot overflow.
  const long long kMax = 1LL << 40;
  long long l = 1;
  for(size_t k = 0; k < cpf.size(); ++k) {
    if(cpf[k] < 1) return false;
    long long a = l, b = cpf[k];
    while(b != 0) { long long r = a % b; a = b; b = r; }      // gcd(l, cpf[k])
    // Check the bound before multiplying: the product could overflow.
    const long long factor = l / a;
    if(factor > kMax / cpf[k]) return false;
    l = factor * cpf[k];
  }
  w.resize(cpf.size());
  for(size_t k = 0; k < cpf.size(); ++k) w[k] = l / cpf[k];
  return true;
}

FlowTrafficManager::Swrr & FlowTrafficManager::_SwrrState( int src, int dst, int npaths )
{
  Swrr & st = _swrr[make_pair(src, dst)];
  if((int)st.w.size() != npaths) {
    vector<int> cpf(npaths);
    for(int k = 0; k < npaths; ++k) cpf[k] = _pcinet->GetPath(src, dst, k).bottleneck_cpf;
    if(!SwrrWeights(cpf, st.w)) {
      ostringstream err;
      err << "multipath_select = weighted: the paths from node " << src << " to node "
          << dst << " differ too much in speed for exact integer weights";
      Error(err.str());
    }
    st.cw.assign(npaths, 0);
  }
  return st;
}

int FlowTrafficManager::_WeightedPick( int src, int dst, int npaths )
{
  const Swrr & st = _SwrrState(src, dst, npaths);
  int best = 0;
  long long best_val = 0;
  for(int k = 0; k < npaths; ++k) {
    long long v = st.cw[k] + st.w[k];
    if(k == 0 || v > best_val) { best = k; best_val = v; }
  }
  return best;
}

void FlowTrafficManager::_WeightedCommit( int src, int dst, int npaths, int key )
{
  Swrr & st = _SwrrState(src, dst, npaths);
  long long total = 0;
  for(int k = 0; k < npaths; ++k) {
    st.cw[k] += st.w[k];
    total += st.w[k];
  }
  st.cw[key] -= total;
}

// Debug: the registered graph is acyclic, and every reference belongs to a
// live unit.
void FlowTrafficManager::_LfCheck( ) const
{
  string err = _lf.Check();
  if(!err.empty()) {
    ostringstream os;
    os << "loopfree consistency check failed at cycle " << _time << ": " << err;
    Error(os.str());
  }
}

// Adapted from TrafficManager::_GeneratePacket, with the destination given
// explicitly. f->type comes from fr->pcie_class and selects the VC range and
// credit pool. The subnetwork is always that of Flit::ANY_TYPE (subnets = 1).
void FlowTrafficManager::_GenerateFlowPacket( FlowRecord * fr, int size_flits,
                                              int payload, bool request, int req_key,
                                              int req_tag )
{
  // pcie_credits: each flit's share of the data credits it returns on
  // leaving an input queue. The head reserves them all, plus one header.
  vector<int> data_ret;
  if(_pcie_credits) {
    data_ret = PcieDataReturns(payload, _tlp_overhead, _flit_bytes, size_flits);
  }

  static const Flit::FlitType kPcieClassToFlitType[4] = {
    Flit::ANY_TYPE,       // 0: unset, full VC pool
    Flit::WRITE_REQUEST,  // 1: Posted
    Flit::READ_REQUEST,   // 2: Non-Posted
    Flit::READ_REPLY,     // 3: Completion
  };

  const int source = request ? fr->dst : fr->src;
  const int dest   = request ? fr->src : fr->dst;
  int cl     = fr->cls;
  SimTime time = _time;

  // A request goes ahead of the data TLPs that have not started: behind the
  // TLP the link has begun (a head that holds a VC counts as begun) and
  // behind the requests queued before it.
  list<Flit *> & queue = _partial_packets[source][cl];
  deque<FlowId> & shadow = _shadow_queues[source][cl];
  list<Flit *>::iterator at = queue.end();
  size_t at_index = shadow.size();
  if(request) {
    at = queue.begin();
    at_index = 0;
    if(at != queue.end() && (!(*at)->head || (*at)->vc != -1)) {
      bool tail = false;
      while(!tail && at != queue.end()) { tail = (*at)->tail; ++at; ++at_index; }
    }
    while(at != queue.end() && (shadow[at_index] & kRequestMark)) { ++at; ++at_index; }
  }

  long long pid = _cur_pid++;
  assert(_cur_pid);

  bool record = _measure_stats[cl];
  bool watch  = gWatchOut && ((_packets_to_watch.count(pid) > 0) ||
                              (_watch_dest_node >= 0 && dest == _watch_dest_node) ||
                              (_watch_src_node >= 0 && source == _watch_src_node));

  int subnetwork = _subnet[Flit::ANY_TYPE];

  for(int i = 0; i < size_flits; ++i) {
    Flit * f = Flit::New();
    f->id    = _cur_id++;
    assert(_cur_id);
    f->pid   = pid;
    f->watch = watch | (gWatchOut && (_flits_to_watch.count(f->id) > 0));
    f->subnetwork = subnetwork;
    f->src   = source;
    f->ctime = time;
    f->record = record;
    f->cl    = cl;
    f->type  = request ? Flit::READ_REQUEST : kPcieClassToFlitType[fr->pcie_class];
    f->path_key = request ? req_key : fr->cur_path_key;
    f->path_reverse = request && _pinned;
    f->pcie_tag = request ? req_tag : (fr->read ? fr->rd_cur_tag : -1);
    f->lf_unit  = fr->lf_unit;
    if(_pcie_credits) {
      f->pcie_payload  = payload;
      f->pcie_data_ret = data_ret[i];
    }

    // Flit::data carries the flow id for _RetireFlit. It is an integer, not a
    // FlowRecord*, so a stale flit cannot reach a freed flow.
    f->data = (void *)(uintptr_t)fr->id;

    _total_in_flight_flits[f->cl].insert(make_pair(f->id, f));
    if(record) {
      _measured_in_flight_flits[f->cl].insert(make_pair(f->id, f));
    }

    if(gTrace) {
      cout << "New Flit " << f->src << endl;
    }

    if(i == 0) {
      f->head = true;
      f->dest = dest;
    } else {
      f->head = false;
      f->dest = -1;
    }

    switch(_pri_type) {
    case class_based:
      f->pri = _class_priority[cl];
      break;
    case age_based:
      f->pri = numeric_limits<Priority>::max() - time;
      break;
    case sequence_based:
      f->pri = numeric_limits<Priority>::max() - _packet_seq_no[source];
      break;
    default:
      f->pri = 0;
    }
    assert(f->pri >= 0);

    f->tail = (i == size_flits - 1);
    f->vc   = -1;

    if(f->watch) {
      *gWatchOut << GetSimTime() << " | node" << source << " | Enqueuing flit "
                 << f->id << " (packet " << f->pid << ", flow " << fr->id
                 << (request ? ", read request" : "") << ") at time " << time << "." << endl;
    }

    if(request) {
      queue.insert(at, f);
      shadow.insert(shadow.begin() + at_index + i, fr->id | kRequestMark);
      ++_rd_req_queued[source][cl];
    } else {
      queue.push_back(f);
      shadow.push_back(fr->id);
      ++fr->flits_queued;
    }
    ++_queued_flits;
    ++_outstanding_flits;
  }

  ++_packet_seq_no[source];
  if(fr->lf_unit >= 0) _lf.PacketGenerated(fr->lf_unit);
}

// _Step() drains _partial_packets[n][c] from the front. The shadow queue's
// extra entries are the flits injected in this cycle.
void FlowTrafficManager::_PopShadowQueues( )
{
  for(int n = 0; n < _nodes; ++n) {
    for(int c = 0; c < _classes; ++c) {
      deque<FlowId> & shadow = _shadow_queues[n][c];
      size_t real = _partial_packets[n][c].size();
      while(shadow.size() > real) {
        FlowId id = shadow.front();
        shadow.pop_front();
        assert(_queued_flits > 0);
        --_queued_flits;
        if(id & kRequestMark) {       // a read request's flit: not one of the flow's data flits
          --_rd_req_queued[n][c];
          continue;
        }

        FlowRecord * fr = _Lookup(id);
        if(!fr) continue;

        assert(fr->flits_queued > 0);
        --fr->flits_queued;

        // Send complete: every flit of the flow has entered the network.
        if((fr->packets_made == fr->packets_total) && (fr->flits_queued == 0)) {
          fr->t_sent = (unsigned long long)_time;
          if(_on_send) {
            _on_send(fr->id, fr->user, (unsigned long long)_time, _on_send_ctx);
          }
        }
      }
    }
  }
}

void FlowTrafficManager::_RetireFlit( Flit * f, int dest )
{
  // Read the flow id before chaining: the base implementation frees f.
  const FlowId flow_id = (FlowId)(uintptr_t)f->data;
  FlowRecord * const flow = f->tail ? _Lookup(flow_id) : NULL;
  // A read request arriving at the node that holds the data. Requests jump
  // the queue at their sender, so the per-path order check skips them.
  const bool request = flow && flow->read && f->type == Flit::READ_REQUEST;

  if(f->tail && f->lf_unit >= 0) {
    _lf.PacketRetired(f->lf_unit);
  }
  if(f->tail && _check_path_order && !request) {
    // pids grow in generation order, so packets of one (source,
    // destination, path) must retire with growing pids.
    long long & last = _last_pid_on_path[make_pair(make_pair(f->src, dest), f->path_key)];
    if(f->pid < last) {
      ostringstream err;
      err << "check_path_order: packet " << f->pid << " (" << f->src << "->" << dest
          << ", path key " << f->path_key << ") retired after packet " << last;
      Error(err.str());
    }
    last = f->pid;
  }
  if(f->head) _head_itime[f->pid] = f->itime;
  if(f->tail) {
    map<long long, SimTime>::iterator h = _head_itime.find(f->pid);
    if(h == _head_itime.end()) Error("_RetireFlit: tail without a retired head");
    ++_tlp_lat_net[f->atime - h->second];
    ++_tlp_lat_total[f->atime - f->ctime];
    ++_tlp_count;
    _tlp_switches += f->hops;
    _head_itime.erase(h);
  }
  if(request) {
    // The source may packetize this request's bytes after the completer
    // delay. The size is kept in the requester's table.
    map<int, ReadRequest>::const_iterator rq = _rd_open[flow->dst].find(f->pcie_tag);
    if(rq == _rd_open[flow->dst].end() || rq->second.flow != flow_id) {
      Error("read request with a tag its requester does not have open");
    }
    ReadGrant g;
    g.tag   = f->pcie_tag;
    g.key   = f->path_key;
    g.bytes = rq->second.bytes;
    g.ready = (unsigned long long)_time + 1 + _completer_delay;
    flow->rd_grants.push_back(g);
    const unsigned long long lat = (unsigned long long)(f->atime - f->ctime);
    _rd_req_lat_sum += lat;
    if(lat > _rd_req_lat_max) _rd_req_lat_max = lat;
  } else if(flow) {
    FlowRecord * fr = flow;
    fr->hops_total += f->hops;
    ++fr->packets_done;
    if(fr->read) {
      // Match the completion to its request by tag. The request's last
      // completion closes it and gives the tag back.
      map<int, ReadRequest> & open = _rd_open[fr->dst];
      map<int, ReadRequest>::iterator rq = open.find(f->pcie_tag);
      if(rq == open.end() || rq->second.flow != flow_id) {
        ostringstream err;
        err << "unexpected completion: node " << fr->dst << " has no open request with tag "
            << f->pcie_tag << " for flow " << flow_id;
        Error(err.str());
      }
      assert(rq->second.pkts_left > 0);
      if(--rq->second.pkts_left == 0) {
        const unsigned long long rtt = (unsigned long long)_time - rq->second.t_issue;
        _rd_rtt_sum += rtt;
        if(rtt > _rd_rtt_max) _rd_rtt_max = rtt;
        if(_read_tags > 0) _rd_free_tags[fr->dst].push_back(rq->first);
        open.erase(rq);
        ++fr->rd_reqs_done;
      }
    }
    if(fr->packets_done == fr->packets_total) {
      fr->t_done = (unsigned long long)_time;
      _completed_this_cycle.push_back(flow_id);
    }
  }
  assert(_outstanding_flits > 0);
  --_outstanding_flits;
  _retired_this_cycle = true;

  TrafficManager::_RetireFlit(f, dest);

  // The base class queues a reply record for every retired request packet.
  // Flow mode never issues those replies, so free them here.
  list<PacketReplyInfo *> & pending = _repliesPending[dest];
  while(!pending.empty()) {
    pending.front()->Free();
    pending.pop_front();
  }
}

// Callbacks run here, after the cycle is complete, never from _RetireFlit.
// A callback may call InjectFlow(); the new flow is served on the next cycle.
void FlowTrafficManager::_DrainCompletions( )
{
  if(_completed_this_cycle.empty()) return;

  vector<FlowId> done;
  done.swap(_completed_this_cycle);

  for(size_t i = 0; i < done.size(); ++i) {
    FlowRecord * fr = _Lookup(done[i]);
    if(!fr) continue;

    assert(_flows_outstanding > 0);
    --_flows_outstanding;

    if(_on_recv) {
      _on_recv(fr->id, fr->user, (unsigned long long)_time, _on_recv_ctx);
    }

    // A read flow ends with every request answered and every tag back.
    assert(!fr->read || (fr->rd_reqs_done == fr->rd_reqs_total && fr->rd_grants.empty() &&
                         fr->rd_cur_left == 0 && fr->rd_unrequested == 0));

    if(fr->sched_key >= 0 && _select == kSelPlanned) _PlanChannels(fr, _PlanBytes(fr), false);
    if(_select == kSelPlannedShortest && !_IsBackground(fr) && !_ps_balanced) {
      // The pair releases its route once none of its flows is running.
      assert(fr->bytes_remaining == 0);
      assert(_pair_active[fr->src][fr->dst] > 0);
      if(--_pair_active[fr->src][fr->dst] == 0) _pair_route[fr->src][fr->dst] = -1;
    }
    if(_select == kSelDynamicPair && !_IsBackground(fr)) {
      assert(_pair_active[fr->src][fr->dst] > 0);
      if(--_pair_active[fr->src][fr->dst] == 0) _pair_route[fr->src][fr->dst] = -1;
    }
    _flows.erase(fr->id);
    _units_retired += fr->units_started;
    if(_flow_csv) _WriteFlowCsvRow(*_flow_csv, fr);
    delete fr;
  }
}

void FlowTrafficManager::Step( )
{
  _ServiceFlowQueues();
  TrafficManager::_Step();
  _PopShadowQueues();
  _DrainCompletions();
  if(_loopfree && _lf_check_interval > 0 && (_time % _lf_check_interval) == 0) {
    _LfCheck();
  }

  // Deadlock watchdog. Any delivery resets the count, so a congested network
  // does not trip it.
  if(_outstanding_flits == 0 || _retired_this_cycle) {
    _stall_cycles = 0;
  } else {
    ++_stall_cycles;
  }
  _retired_this_cycle = false;
  if(_deadlock_abort_cycles > 0 && _stall_cycles >= _deadlock_abort_cycles) {
    ostringstream err;
    err << "routing deadlock: no flit delivered in " << _stall_cycles
        << " cycles with " << _outstanding_flits << " flits of "
        << _flows_outstanding << " flows outstanding (cycle " << _time
        << "). On a topology with cycles use pcinet_deadlock_avoidance = "
        << "auto, or loopfree with routing_function = pinned (required for "
        << "pcinet_cross_domain_paths = per_bridge); raise deadlock_abort_cycles "
        << "only if links are slow enough that one packet legitimately takes "
        << "that long.";
    Error(err.str());
  }
}

bool FlowTrafficManager::IsIdle( ) const
{
  // _flows_outstanding is needed: a flow just injected has no flits until the
  // next Step() packetizes it, so the other counters are still zero.
  return (_flows_outstanding == 0) &&
         (_outstanding_flits == 0) &&
         (_queued_flits == 0) &&
         (Credit::OutStanding() == 0);
}

void FlowTrafficManager::AdvanceTo( unsigned long long t )
{
  // Channel and router pipelines are keyed on absolute time, so the clock
  // may jump only when they are all empty.
  assert(IsIdle());
  assert(t >= (unsigned long long)_time);
  _time = (SimTime)t;
}

void FlowTrafficManager::SetFlowCsv( ostream * os )
{
  _flow_csv = os;
  if(_flow_csv) {
    *_flow_csv << "flow,src,dst,bytes,packets,t_inject,t_sent,t_done,mean_hops,trace_id"
               << (_pinned ? ",paths_used" : "") << "\n";
  }
}

void FlowTrafficManager::_WriteFlowCsvRow( ostream & os, const FlowRecord * fr ) const
{
  double mean_hops = fr->packets_total
    ? (double)fr->hops_total / (double)fr->packets_total : 0.0;
  // trace_id is the caller's `user` tag.
  os << fr->id << "," << fr->src << "," << fr->dst << "," << fr->bytes << ","
     << fr->packets_total << "," << fr->t_inject << "," << fr->t_sent << ","
     << fr->t_done << "," << mean_hops << ","
     << reinterpret_cast<intptr_t>(fr->user);
  if(_pinned) {
    os << "," << __builtin_popcountll(fr->paths_used);
  }
  os << "\n";
}

bool FlowTrafficManager::PcieCreditsIdle( ) const
{
  for(int s = 0; s < _subnets; ++s) {
    for(int n = 0; n < _nodes; ++n) {
      if(!_buf_states[n][s]->PcieCreditsIdle()) return false;
    }
    const vector<Router *> & routers = _net[s]->GetRouters();
    for(size_t r = 0; r < routers.size(); ++r) {
      if(!routers[r]->PcieCreditsIdle()) return false;
    }
  }
  return true;
}

namespace {

// Mean, nearest-rank 50th and 99th percentiles, and maximum of a histogram.
void PrintHistogram( ostream & os, const string & name,
                     const map<SimTime, unsigned long long> & h, unsigned long long n )
{
  double sum = 0.0;
  for(map<SimTime, unsigned long long>::const_iterator i = h.begin(); i != h.end(); ++i) {
    sum += (double)i->first * (double)i->second;
  }
  const double ps[2] = { 0.50, 0.99 };
  SimTime pv[2] = { 0, 0 };
  for(int k = 0; k < 2; ++k) {
    unsigned long long rank = (unsigned long long)ceil(ps[k] * (double)n);
    if(rank == 0) rank = 1;
    unsigned long long seen = 0;
    for(map<SimTime, unsigned long long>::const_iterator i = h.begin(); i != h.end(); ++i) {
      seen += i->second;
      if(seen >= rank) { pv[k] = i->first; break; }
    }
  }
  os << left << setw(21) << (name + "_mean") << sum / (double)n << endl;
  os << left << setw(21) << (name + "_p50") << pv[0] << endl;
  os << left << setw(21) << (name + "_p99") << pv[1] << endl;
  os << left << setw(21) << (name + "_max") << h.rbegin()->first << endl;
}

} // namespace

void FlowTrafficManager::DumpPacketStats( ostream & os ) const
{
  os << "tlp_count            " << _tlp_count << endl;
  if(_rd_flows > 0) {
    os << "read_flows           " << _rd_flows << endl;
    os << "read_requests        " << _rd_requests << endl;
    os << "read_open_max        " << _rd_open_max << endl;
    os << "read_tag_wait_cycles " << _rd_tag_waits << endl;
    // From a request's creation at the requester to its arrival at the source.
    os << "read_req_lat_mean    " << (_rd_requests ? (double)_rd_req_lat_sum / (double)_rd_requests : 0.0) << endl;
    os << "read_req_lat_max     " << _rd_req_lat_max << endl;
    // From a request's issue to the arrival of its last completion, matched by tag.
    os << "read_rtt_mean        " << (_rd_requests ? (double)_rd_rtt_sum / (double)_rd_requests : 0.0) << endl;
    os << "read_rtt_max         " << _rd_rtt_max << endl;
  }
  if(_tlp_count == 0) return;
  os << "tlp_switches_mean    " << (double)_tlp_switches / (double)_tlp_count << endl;
  PrintHistogram(os, "tlp_lat_net", _tlp_lat_net, _tlp_count);
  PrintHistogram(os, "tlp_lat_total", _tlp_lat_total, _tlp_count);
}

namespace {

struct LinkRow {
  FlowTrafficManager::LinkCount c;
  double util;
};

bool ByUtilDesc( const LinkRow & a, const LinkRow & b ) { return a.util > b.util; }

} // namespace

void FlowTrafficManager::LinkCounts( vector<LinkCount> & out ) const
{
  out.clear();
  Network * net = _net[0];
  LinkCount lc;
  const vector<FlitChannel *> & inj = net->GetInject();
  for(size_t n = 0; n < inj.size(); ++n) {
    if(inj[n]->GetSink() == NULL) continue;
    lc.kind = "node_to_switch"; lc.src = (int)n; lc.dst = inj[n]->GetSink()->GetID();
    lc.cpf = inj[n]->GetCyclesPerFlit(); lc.flits = FlitsCarried(inj[n]);
    out.push_back(lc);
  }
  const vector<FlitChannel *> & ej = net->GetEject();
  for(size_t n = 0; n < ej.size(); ++n) {
    if(ej[n]->GetSource() == NULL) continue;
    lc.kind = "switch_to_node"; lc.src = ej[n]->GetSource()->GetID(); lc.dst = (int)n;
    lc.cpf = ej[n]->GetCyclesPerFlit(); lc.flits = FlitsCarried(ej[n]);
    out.push_back(lc);
  }
  const vector<FlitChannel *> & ch = net->GetChannels();
  for(size_t i = 0; i < ch.size(); ++i) {
    if(ch[i]->GetSource() == NULL || ch[i]->GetSink() == NULL) continue;
    const int s = ch[i]->GetSource()->GetID();
    const int d = ch[i]->GetSink()->GetID();
    lc.kind = "pcie";
    if(_pcinet) {
      const PCIeLinkInfo * li = _pcinet->RouterLink(s, d);
      if(li == NULL) li = _pcinet->RouterLink(d, s);
      if(li && li->link_type == LINK_NON_TRANSPARENT) lc.kind = "ntb";
    }
    lc.src = s; lc.dst = d; lc.cpf = ch[i]->GetCyclesPerFlit(); lc.flits = FlitsCarried(ch[i]);
    out.push_back(lc);
  }
}

unsigned long long FlowTrafficManager::TotalLinkFlits( ) const
{
  Network * net = _net[0];
  unsigned long long sum = 0;
  const vector<FlitChannel *> & inj = net->GetInject();
  for(size_t n = 0; n < inj.size(); ++n) if(inj[n]->GetSink() != NULL) sum += FlitsCarried(inj[n]);
  const vector<FlitChannel *> & ej = net->GetEject();
  for(size_t n = 0; n < ej.size(); ++n) if(ej[n]->GetSource() != NULL) sum += FlitsCarried(ej[n]);
  const vector<FlitChannel *> & ch = net->GetChannels();
  for(size_t i = 0; i < ch.size(); ++i) {
    if(ch[i]->GetSource() != NULL && ch[i]->GetSink() != NULL) sum += FlitsCarried(ch[i]);
  }
  return sum;
}

void FlowTrafficManager::DumpLinkStats( ostream & os, ostream * csv ) const
{
  const double elapsed = (double)GetSimTime();
  vector<LinkCount> counts;
  LinkCounts(counts);
  vector<LinkRow> rows(counts.size());
  for(size_t i = 0; i < counts.size(); ++i) {
    rows[i].c = counts[i];
    // A flit holds the link for cpf cycles, so flits x cpf is its busy cycles.
    rows[i].util = elapsed > 0.0 ? (double)counts[i].flits * (double)counts[i].cpf / elapsed : 0.0;
  }
  if(csv) {
    *csv << "kind,src,dst,cpf,flits,util" << endl;
    for(size_t i = 0; i < rows.size(); ++i) {
      *csv << rows[i].c.kind << "," << rows[i].c.src << "," << rows[i].c.dst << ","
           << rows[i].c.cpf << "," << rows[i].c.flits << ","
           << setprecision(6) << rows[i].util << endl;
    }
  }
  if(rows.empty()) return;
  stable_sort(rows.begin(), rows.end(), ByUtilDesc);
  os << "link_count           " << rows.size() << endl;
  os << "link_elapsed         " << (unsigned long long)elapsed << endl;
  os << "link_util_max        " << setprecision(4) << rows[0].util << endl;
  os << "link_busiest         " << rows[0].c.kind << " " << rows[0].c.src << " -> "
     << rows[0].c.dst << endl;
  for(size_t i = 0; i < rows.size() && i < 5; ++i) {
    os << "link_top             " << setprecision(4) << rows[i].util << " "
       << rows[i].c.kind << " " << rows[i].c.src << " -> " << rows[i].c.dst << endl;
  }
}

void FlowTrafficManager::_CountPairKeys( unsigned long long & used, unsigned long long & multi ) const
{
  for(size_t a = 0; a < _pair_keys_used.size(); ++a) {
    for(size_t b = 0; b < _pair_keys_used[a].size(); ++b) {
      const int n = __builtin_popcountll(_pair_keys_used[a][b]);
      if(n > 0) ++used;
      if(n > 1) ++multi;
    }
  }
}

void FlowTrafficManager::DumpMultipathStats( ostream & os ) const
{
  if(!_pinned) return;
  os << "mp_units             " << _units_retired << endl;
  os << "mp_units_by_key     ";
  for(size_t k = 0; k < _units_by_key.size(); ++k) os << " " << _units_by_key[k];
  os << endl;
  if(_select == kSelEcmp) {
    os << "ecmp_flows           " << _ecmp_flows << endl;
    os << "ecmp_not_route0      " << _ecmp_not_route0 << endl;
  }
  if(_adapt) {
    unsigned long long used = 0, multi = 0;
    _CountPairKeys(used, multi);
    os << "adapt_windows        " << _adapt_windows << endl;         // complete windows
    os << "adapt_decisions      " << _adapt_decisions << endl;       // decision instants (flow issued or chunk boundary)
    os << "adapt_over_high      " << _adapt_over << endl;            // ... with the current route at or above adapt_occ_high
    os << "adapt_held           " << _adapt_held << endl;            // ... but the flow had moved less than the hold time ago
    os << "adapt_no_candidate   " << _adapt_no_candidate << endl;    // ... but no candidate at or below adapt_occ_low
    os << "adapt_refused        " << _adapt_refused << endl;         // ... but no such candidate had spare capacity left
    os << "adapt_moves          " << _adapt_moves << endl;           // route changes
    os << "adapt_moves_to_route0 " << _adapt_to_route0 << endl;
    os << "adapt_flows_moved    " << _adapt_flows_moved << endl;     // flows that changed route at least once
    os << "adapt_pairs_used     " << used << endl;
    os << "adapt_pairs_multi_route " << multi << endl;
    os << "adapt_occ_max        " << setprecision(4) << _adapt_occ_max << endl;   // largest link occupancy of any window
    os << "adapt_blocked_samples " << _adapt_blocked_samples << endl; // link-cycles at the credit limit
  }
  if(_select == kSelDynamicThreshold) {
    unsigned long long used = 0, multi = 0;
    _CountPairKeys(used, multi);
    os << "dyn_thr_flows        " << _dyn_thr_flows << endl;        // route decisions (one per flow)
    os << "dyn_thr_over         " << _dyn_thr_over << endl;         // decisions with route 0 above the threshold
    os << "dyn_thr_longer       " << _dyn_thr_longer << endl;       // decisions that did not take route 0
    os << "dyn_thr_passes       " << _dyn_thr_passes << endl;       // cycles in which at least one flow chose
    os << "dyn_thr_cost0_max    " << _dyn_thr_cost0_max << endl;    // largest cost seen on a route 0, cycles
    os << "dyn_pairs_used       " << used << endl;
    os << "dyn_pairs_multi_route " << multi << endl;                // pairs that used more than one route over the run
  }
  if(_select == kSelDynamicPair) {
    unsigned long long used = 0, multi = 0, active = 0;
    _CountPairKeys(used, multi);
    for(size_t a = 0; a < _pair_active.size(); ++a) {
      for(size_t b = 0; b < _pair_active[a].size(); ++b) active += (unsigned long long)_pair_active[a][b];
    }
    os << "dyn_pairs_chosen     " << _dyn_pairs_chosen << endl;     // route decisions (one per pair per activity period)
    os << "dyn_flows_reused     " << _dyn_flows_reused << endl;     // later flows that took their pair's route
    os << "dyn_longer_route     " << _dyn_longer_route << endl;     // decisions that did not take route 0 (the shortest)
    os << "dyn_passes           " << _dyn_passes << endl;           // cycles in which at least one pair chose
    os << "dyn_pass_pairs_max   " << _dyn_pass_pairs_max << endl;   // pairs choosing in the busiest cycle
    os << "dyn_pairs_used       " << used << endl;
    os << "dyn_pairs_multi_route " << multi << endl;                // pairs that used more than one route over the run
    os << "dyn_pairs_active     " << active << endl;                // running flows left when idle (must be 0)
  }
  if(_select == kSelPlannedShortest) {
    unsigned long long residual = 0;
    for(size_t i = 0; i < _planned_load.size(); ++i) residual += _planned_load[i];
    for(size_t i = 0; i < _planned_src_load.size(); ++i) residual += _planned_src_load[i];
    os << "ps_pairs_chosen      " << _ps_pairs_chosen << endl;    // route decisions (one per pair per activity period)
    os << "ps_flows_reused      " << _ps_flows_reused << endl;    // later flows that took their pair's route
    os << "ps_longer_route      " << _ps_longer_route << endl;    // decisions that left the shortest route
    os << "ps_all_bound         " << _ps_all_bound << endl;       // decisions with every route bound
    unsigned long long used = 0, multi = 0;
    _CountPairKeys(used, multi);
    if(_ps_batch) {
      os << "ps_batches           " << _ps_batches << endl;           // planning passes with at least one new pair
      os << "ps_batch_pairs_max   " << _ps_batch_pairs_max << endl;   // pairs in the largest batch
      os << "ps_batch_moves       " << _ps_batch_moves << endl;       // pairs moved off their shortest route and kept
      os << "ps_guard_reverts     " << _ps_guard_reverts << endl;     // batches whose moves were dropped by the guard
      // First relief pass of each batch, everyone on the shortest route:
      os << "ps_d_links_used      " << _ps_d_links_used << endl;      // fabric link directions carrying batch pairs
      os << "ps_d_links_bound     " << _ps_d_links_bound << endl;     // of them bound
      os << "ps_d_pairs_bound     " << _ps_d_pairs_bound << endl;     // pairs crossing a bound link
      os << "ps_d_alts            " << _ps_d_alts << endl;            // their alternative routes
      os << "ps_d_alts_on_bound   " << _ps_d_alts_blocked_bound << endl;  // refused: a new link is bound already
      os << "ps_d_alts_would_fill " << _ps_d_alts_blocked_fill << endl;   // refused: a new link has spare capacity, but less than the pair needs
    }
    if(_ps_balanced) {
      // The ps_ counters above describe the one balanced plan, not the traffic.
      os << "ps_bal_nodes         " << _ps_bal_nodes << endl;            // nodes in the balanced plan
      os << "ps_bal_pairs         " << _ps_bal_pairs << endl;            // ordered pairs planned
      os << "ps_bal_longer_route  " << _ps_bal_longer << endl;           // of them off their shortest route
      os << "ps_bal_flows         " << _ps_bal_flows << endl;            // flows routed by the plan
      os << "ps_bal_flows_longer  " << _ps_bal_flows_longer << endl;     // of them on a longer route
      os << "ps_bal_flows_unplanned " << _ps_bal_flows_unplanned << endl;  // of them on a pair outside the plan (route 0)
    }
    os << "ps_pairs_used        " << used << endl;                // pairs that sent anything
    os << "ps_pairs_multi_route " << multi << endl;               // pairs that used more than one route during the run
    os << "ps_residual_load     " << residual << endl;            // planned work left when idle: must be 0
  }
  if(!_loopfree) return;
  _LfCheck();
  os << "lf_units             " << _lf_admitted << endl;
  os << "lf_waited_units      " << _lf_waited_units << endl;
  os << "lf_wait_cycles       " << _lf_wait_cycles << endl;
  os << "lf_max_wait          " << _lf_max_wait << endl;
  os << "lf_alt_path          " << _lf_alt_path << endl;
  os << "lf_live_units        " << _lf.LiveUnits() << endl;
  os << "lf_live_turn_refs    " << _lf.LiveRefs() << endl;
}
