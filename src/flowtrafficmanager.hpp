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

#ifndef _FLOWTRAFFICMANAGER_HPP_
#define _FLOWTRAFFICMANAGER_HPP_

#include <deque>
#include <map>
#include <vector>

#include "trafficmanager.hpp"
#include "turn_graph.hpp"

class PCINet;

// An externally driven TrafficManager. The caller owns the clock (Step) and
// injects explicit (src, dst, bytes) flows; synthetic injection is off.
// Each flow reports two events: the last byte left the source (send) and the
// last byte reached the destination (recv).
class FlowTrafficManager : public TrafficManager {

public:

  typedef unsigned long long FlowId;
  static const FlowId kInvalidFlow = ~0ull;

  // Fired after the cycle in which the event happened, never from inside
  // _Step(). time is in cycles.
  typedef void (*FlowCallback)(FlowId id, void * user, unsigned long long time,
                               void * ctx);

  FlowTrafficManager( const Configuration & config, const vector<Network *> & net );
  virtual ~FlowTrafficManager( );

  // Advances one cycle, then delivers the completions of that cycle.
  void Step( );

  // Jumps the clock forward. Only legal while IsIdle(): BookSim's pipelines
  // are keyed on absolute time.
  void AdvanceTo( unsigned long long t );

  // Queues a transfer; it is packetized on demand as the source's injection
  // queue drains. pcie_class: 0 = unset (takes pcie_default_class),
  // 1 = Posted, 2 = Non-Posted, 3 = Completion, 4 = Read transaction (dst
  // pulls the bytes from src with Non-Posted requests, src answers with
  // Completions).
  FlowId InjectFlow( int src, int dst, unsigned long long bytes, int cls,
                     int pcie_class, void * user );

  // True when nothing is queued or in flight and no credit is outstanding.
  bool IsIdle( ) const;

  unsigned long long FlowsOutstanding( ) const { return _flows_outstanding; }
  unsigned long long Now( ) const { return (unsigned long long)_time; }

  void SetOnSendComplete( FlowCallback cb, void * ctx ) {
    _on_send = cb; _on_send_ctx = ctx;
  }
  void SetOnRecvComplete( FlowCallback cb, void * ctx ) {
    _on_recv = cb; _on_recv_ctx = ctx;
  }

  // Per-flow CSV: the header now, then one row per flow as it completes.
  // Call before injecting flows. A completed flow's record is freed once its
  // row is written.
  void SetFlowCsv( ostream * os );

  // Multipath settings and, under loopfree, the admission statistics.
  void DumpMultipathStats( ostream & os ) const;

  // Per-TLP latency and switch-count statistics over every packet retired.
  void DumpPacketStats( ostream & os ) const;
  // Per-link load over the run: the busiest links on `os`, and one row per
  // link direction on `csv` when it is not NULL.
  void DumpLinkStats( ostream & os, ostream * csv ) const;
  // Cumulative flits carried by every link direction, in a fixed order.
  struct LinkCount {
    string kind;           // node_to_switch, switch_to_node, pcie, ntb
    int src;               // node id for node_to_switch, else router id
    int dst;               // node id for switch_to_node, else router id
    int cpf;               // cycles per flit
    unsigned long long flits;
  };
  void LinkCounts( vector<LinkCount> & out ) const;
  // The sum of LinkCounts' flits, without building the rows.
  unsigned long long TotalLinkFlits( ) const;

  // With pcie_credits = 1: are all header and data credits back at every
  // source and switch output? Meaningful once IsIdle().
  bool PcieCreditsIdle( ) const;
  bool PcieCreditsEnabled( ) const { return _pcie_credits; }

protected:

  // A read request that reached the source.
  struct ReadGrant {
    int                tag;
    int                key;             // route key
    unsigned long long bytes;
    unsigned long long ready;           // first cycle the source may start on it
  };

  struct FlowRecord {
    FlowId             id;
    int                src;
    int                dst;
    int                cls;
    int                pcie_class;   // 0..3; see InjectFlow
    unsigned long long bytes;
    void *             user;

    unsigned long long packets_total;
    unsigned long long packets_made;    // handed to _partial_packets so far
    unsigned long long packets_done;    // tail flit retired at the destination
    unsigned long long bytes_remaining; // still to be packetized
    unsigned long long flits_queued;    // made but not yet handed to the network

    unsigned long long t_inject;        // InjectFlow() was called
    unsigned long long t_sent;          // last flit left the source
    unsigned long long t_done;          // last tail flit retired
    unsigned long long hops_total;      // summed over packets, for the mean

    // Pinned multipath (routing_function = pinned).
    int                cur_path_key;    // key of the unit being packetized
    unsigned long long units_started;   // requests (or packets) begun so far
    unsigned long long paths_used;      // bitmask over path indices 0..63
    int                lf_unit;         // loop-free unit being generated, -1 if none
    long long          lf_wait_since;   // cycle admission was first refused, -1 if not waiting
    int                sched_key;       // the route key a selector fixed for this flow, -1 if none yet
    // multipath_adapt
    bool               adapt_pending;   // at a decision instant: no unit starts before _AdaptDecide ran
    bool               adapt_moved;     // moved at least once
    unsigned long long adapt_hold_until;

    // Read transaction: dst pulls. pcie_class is 3 (the data are Completions).
    bool               read;
    unsigned long long rd_unrequested;  // bytes no request was issued for yet
    unsigned long long rd_reqs_total;
    unsigned long long rd_reqs_issued;
    unsigned long long rd_reqs_done;    // requests whose last completion arrived
    long long          rd_req_unit;     // path-selection unit of the last request, -1 before the first
    int                rd_req_key;      // route key of that unit
    deque<ReadGrant>   rd_grants;       // requests that reached src and are not served yet, in arrival order
    unsigned long long rd_cur_left;     // bytes still to packetize for the request being served
    int                rd_cur_key;      // its route key
    int                rd_cur_tag;      // its tag, carried by its completions
  };

  // Never fires a user callback: it runs mid-cycle, and a callback that
  // called InjectFlow() would change _partial_packets while _Step() iterates it.
  virtual void _RetireFlit( Flit * f, int dest );

  // Trap: the convergence loop must never run.
  virtual bool _SingleSim( );

  // Synthetic injection is off.
  virtual int _IssuePacket( int source, int cl ) { return 0; }

private:

  void _ServiceFlowQueues( );
  void _ServiceSource( int n, int c );
  // Earliest refused-admission cycle among (n, c)'s pending flows, -1 if none.
  long long _OldestWait( int n, int c ) const;
  bool _UnitStartsHere( const FlowRecord * fr ) const;
  // false: loop-free admission refused every path; retry next cycle.
  bool _StartUnit( FlowRecord * fr );
  void _LfCheck( ) const;
  // `request`: a read request of fr instead of one of its data TLPs. It goes
  // from fr->dst to fr->src, backwards along route `req_key` of the flow,
  // and carries `req_tag`.
  void _GenerateFlowPacket( FlowRecord * fr, int size_flits, int payload,
                            bool request = false, int req_key = -1, int req_tag = -1 );
  void _PopShadowQueues( );
  void _DrainCompletions( );
  FlowRecord * _Lookup( FlowId id );

  // Checks, the first time a pcie_class (1..3) is injected, that its VC range
  // fits within num_vcs and that buffer_policy supports it. Aborts on failure.
  void _CheckPcieClassVcRange( int pcie_class );

  // Flows waiting to be packetized, per (source, class), in issue order.
  vector<vector<deque<FlowRecord *> > > _pending_flows;

  // source_interleave = tlp: a source takes one TLP from each pending flow in
  // turn, starting at _rr_next[n][c]. flow: only the front flow.
  bool _interleave_tlp;
  vector<vector<size_t> > _rr_next;

  // One entry per flit in _partial_packets[src][cl]: the flow it belongs to.
  // The size change over a step tells how many flits left the source.
  vector<vector<deque<FlowId> > > _shadow_queues;

  map<FlowId, FlowRecord *> _flows;
  ostream *                 _flow_csv;          // SetFlowCsv, NULL = none
  unsigned long long        _units_retired;     // units_started of completed flows
  void _WriteFlowCsvRow( ostream & os, const FlowRecord * fr ) const;

  vector<FlowId> _completed_this_cycle;

  FlowId             _next_flow_id;
  unsigned long long _flows_outstanding;

  // Kept as counters so that IsIdle() is O(1).
  unsigned long long _outstanding_flits;
  unsigned long long _queued_flits;

  // Packetization, in bytes.
  int _flit_bytes;
  int _mps;              // PCIe Max Payload Size
  int _tlp_overhead;     // header + sequence + LCRC + framing
  int _flits_per_packet; // derived: ceil((mps + overhead) / flit_bytes)

  // Packets kept queued per (src,cl). Bounds memory for large flows.
  int _max_queued_packets;

  // Read transactions (pcie_class 4). src may packetize only what dst has
  // asked for. dst issues header-only Non-Posted requests of up to _mrrs
  // bytes, one tag each. A request that reaches src joins rd_grants and is
  // served _completer_delay cycles later as Completions of up to _mps bytes,
  // which carry the tag. The tag is free again when the last one arrives.
  // Under pinned routing a request travels the flow's data route backwards.
  int _mrrs;                  // pcie_mrrs
  int _read_tags;             // pcie_read_tags, 0 = no limit
  int _read_pkts_per_req;     // completions of one full request
  int _req_flits;             // flits of one request TLP
  vector<deque<FlowRecord *> > _rd_pulling;       // [dst] flows with requests left to issue
  vector<size_t>               _rd_next;          // [dst] round-robin position
  struct ReadRequest {
    FlowId             flow;
    unsigned long long bytes;           // asked for
    unsigned long long pkts_left;       // completions still to arrive
    unsigned long long t_issue;
  };
  vector<map<int, ReadRequest> > _rd_open;        // [dst] open requests by tag
  vector<vector<int> >         _rd_free_tags;     // [dst] tags not in use (pcie_read_tags > 0)
  vector<int>                  _rd_tag_next;      // [dst] next tag to try (no limit)
  unsigned long long           _completer_delay;  // pcie_completer_delay_ns, in cycles
  vector<vector<int> >         _rd_req_queued;    // [dst][class] request flits in the injection queue
  bool _rd_seen, _np_stream_seen;                 // a read flow / a one-way NP flow was injected
  // PCIe types that carry flow data in this run (bit t = type t). These are
  // the credit pools multipath_adapt watches.
  unsigned _data_types;
  bool _whole_tlp;            // whole_tlp = 1: every link sends whole TLPs
  unsigned long long _rd_flows, _rd_requests, _rd_open_max, _rd_tag_waits;
  unsigned long long _rd_req_lat_sum, _rd_req_lat_max;   // request latency, creation to arrival
  unsigned long long _rd_rtt_sum, _rd_rtt_max;           // request issued to its last completion arrived
  void _ServiceReadRequests( int n );
  bool _ReadUnitStartsHere( const FlowRecord * fr ) const;
  // A read flow whose source has nothing it may packetize yet.
  bool _ReadWaits( const FlowRecord * fr ) const {
    return fr->read && fr->rd_cur_left == 0 &&
           (fr->rd_grants.empty() || fr->rd_grants.front().ready > (unsigned long long)_time);
  }
  // Marks a request's flits in _shadow_queues: they belong to no flow's
  // flits_queued.
  static const FlowId kRequestMark = 1ull << 63;

  // State of _CheckPcieClassVcRange.
  string _buffer_policy;
  bool   _pcie_class_checked[4];
  int    _dma_request_bytes;
  string _pools_vs_types;        // CheckPoolsMatchTypes for shared policies
  int    _pcie_default_class;    // class given to untagged flows, 0 = none
  bool   _pcie_credits;          // pcie_credits = 1: packets carry PCIe metadata
  int    _watch_dest_node;       // watch_dest_node: trace every TLP to this node (-1 none)
  int    _watch_src_node;        // watch_src_node: trace every TLP from this node (-1 none)

  // check_path_order: last packet id retired per (src, dst, path key).
  bool _check_path_order;
  map<pair<pair<int, int>, int>, long long> _last_pid_on_path;

  // Deadlock watchdog: consecutive cycles with flits outstanding and none
  // delivered.
  int  _deadlock_abort_cycles;   // 0 == disabled
  int  _stall_cycles;
  bool _retired_this_cycle;

  // Pinned multipath (routing_function = pinned): the source picks one of
  // PCINet's paths per unit (TLP, DMA request or flow).
  enum Granularity { kGranPacket, kGranRequest, kGranFlow };
  PCINet *    _pcinet;            // NULL unless topology = pcinet
  bool        _pinned;            // routing_function = pinned
  Granularity _granularity;
  int         _packets_per_request;
  enum Select { kSelRoundRobin, kSelHash, kSelWeighted, kSelPlanned, kSelLoadAware, kSelPlannedShortest, kSelDynamicPair, kSelDynamicThreshold, kSelFirst, kSelEcmp };
  int         _bg_from;           // multipath_background_from, -1 = off
  // Planned work per router-to-router channel: bytes x cycles per flit of the
  // flows routed over it (multipath_select = planned and planned_shortest).
  vector<unsigned long long> _planned_load;
  unsigned long long _planned_bytes;   // multipath_planned_bytes: 0 = real sizes
  unsigned long long _PlanBytes( const FlowRecord * fr ) const {
    return _planned_bytes ? _planned_bytes : fr->bytes;
  }
  int _PlannedPick( const FlowRecord * fr, int npaths ) const;

  // multipath_select = planned_shortest: one route per (source, destination)
  // pair, kept while the pair has a flow running. It is the shortest route
  // unless a link on it would carry more planned work than the sender's own
  // port. Planned work is reduced as packets are made, not when a flow ends.
  vector<unsigned long long> _planned_src_load;   // per source port
  vector<vector<int> >       _pair_route;    // key the pair is pinned to, -1 if none
  vector<vector<int> >       _pair_active;   // running (non-background) flows of the pair
  unsigned long long _ps_pairs_chosen, _ps_flows_reused, _ps_longer_route, _ps_all_bound;
  // Bitmask of the route keys each pair was ever pinned to (keys >= 63 share
  // the top bit).
  vector<vector<unsigned long long> > _pair_keys_used;
  void _MarkKeyUsed( int src, int dst, int key ) {
    _pair_keys_used[src][dst] |= 1ull << (key < 63 ? key : 63);
  }
  // Pairs that used any route, and pairs that used more than one.
  void _CountPairKeys( unsigned long long & used, unsigned long long & multi ) const;
  int _PlannedShortestPick( const FlowRecord * fr, int npaths, bool & all_bound ) const;
  bool _ps_min_bottleneck;        // planned_shortest_when_bound = min_bottleneck
  // planned_shortest_when_bound = batch_*: flows issued in the same cycle
  // are planned together in _PlanBatch.
  bool _ps_batch;
  bool _ps_batch_minmax;          // planned_shortest_when_bound = batch_minmax
  bool _ps_batch_combined;        // planned_shortest_when_bound = batch_combined
  bool _ps_batch_move_any;        // planned_shortest_batch_moves = any
  bool _ps_batch_spare_first;     // planned_shortest_batch_order = spare_first
  unsigned long long _ps_slack_bytes;   // planned_shortest_bound_slack_bytes
  // The sender-port threshold of a pair: its port's planned work plus the slack.
  unsigned long long _PsPort( int src ) const;
  vector<FlowRecord *> _ps_unplanned;
  unsigned long long _ps_batches, _ps_batch_pairs_max, _ps_batch_moves, _ps_guard_reverts;
  // Diagnostics of the first relief pass of every batch (all pairs on their shortest routes).
  unsigned long long _ps_d_links_used, _ps_d_links_bound, _ps_d_pairs_bound, _ps_d_alts, _ps_d_alts_blocked_bound, _ps_d_alts_blocked_fill;
  void _PlanBatch( );
  // planned_shortest_plan = balanced: every pair's route comes from one plan
  // of a balanced All-to-All among the planned nodes, made before the first
  // flow (_PlanBalanced) and kept for the whole run.
  bool _ps_balanced;
  int  _ps_balanced_nodes;        // planned_shortest_balanced_nodes
  bool _ps_balanced_ascending;    // planned_shortest_balanced_order = ascending
  vector<vector<int> > _balanced_route;   // key of the pair in the plan, -1 = not planned (route 0)
  unsigned long long _ps_bal_nodes, _ps_bal_pairs, _ps_bal_longer, _ps_bal_flows, _ps_bal_flows_longer, _ps_bal_flows_unplanned;
  void _PlanBalanced( );
  // multipath_select = dynamic_pair: flows issued in the same cycle choose in
  // issue order in _DynamicChoose, from live queue occupancy plus the choices
  // made earlier in the pass.
  vector<FlowRecord *> _dyn_unchosen;
  unsigned long long _dyn_pairs_chosen, _dyn_flows_reused, _dyn_longer_route, _dyn_passes, _dyn_pass_pairs_max;
  bool _dyn_bottleneck;           // dynamic_pair_cost = bottleneck
  // multipath_select = dynamic_threshold: a flow takes route 0 unless its
  // cost exceeds the threshold.
  unsigned long long _dyn_threshold;    // dynamic_threshold_ns, in cycles of drain time
  bool _dyn_thr_claimed;                // dynamic_threshold_count = queued_and_claimed
  unsigned long long _dyn_thr_flows, _dyn_thr_over, _dyn_thr_longer, _dyn_thr_passes, _dyn_thr_cost0_max;
  // multipath_select = first / ecmp, and multipath_adapt.
  unsigned long long _ecmp_flows, _ecmp_not_route0;
  bool _adapt, _adapt_chunk, _adapt_claim_port, _adapt_trace;
  unsigned long long _adapt_window, _adapt_ppc, _adapt_hold;
  double _adapt_hi, _adapt_lo;
  vector<Router *>      _ach_router;      // per router-to-router channel id
  vector<int>           _ach_port, _ach_cpf;
  vector<FlitChannel *> _ach_chan;
  vector<unsigned long long> _ach_blocked, _ach_flits_last;
  vector<double>        _ach_occ, _ach_claim_cur, _ach_claim_prev;
  unsigned long long    _adapt_win;       // index of the window being filled
  unsigned long long    _adapt_windows;   // complete windows so far
  vector<FlowRecord *>  _adapt_due;
  unsigned long long _adapt_decisions, _adapt_over, _adapt_moves, _adapt_no_candidate, _adapt_refused,
                     _adapt_held, _adapt_flows_moved, _adapt_to_route0, _adapt_blocked_samples;
  double _adapt_occ_max;
  void _AdaptSample( );
  void _AdaptDecide( );
  double _AdaptRouteOcc( const vector<int> & channels ) const;
  bool _DynSelect( ) const { return _select == kSelDynamicPair || _select == kSelDynamicThreshold; }
  void _DynamicChoose( );
  bool _IsBackground( const FlowRecord * fr ) const {
    return (_bg_from >= 0) && (fr->src >= _bg_from || fr->dst >= _bg_from);
  }
  void _PlanChannels( const FlowRecord * fr, unsigned long long bytes, bool add );
  Select      _select;            // multipath_select
  // [src node][dst node] round-robin counters.
  vector<vector<unsigned long long> > _next_path_key;
  // multipath_select = weighted: smooth weighted round robin state per
  // (src node, dst node).
  struct Swrr { vector<long long> w, cw; };   // weights, current weights
  map<pair<int, int>, Swrr> _swrr;
  vector<unsigned long long> _units_by_key;   // units started, by path key
  Swrr & _SwrrState( int src, int dst, int npaths );
  int  _WeightedPick( int src, int dst, int npaths );
  void _WeightedCommit( int src, int dst, int npaths, int key );

  // Loop-free path selection (pcinet_deadlock_avoidance = loopfree): a path is
  // admitted only if it keeps the in-flight turn graph acyclic. A unit's
  // pass-throughs are released once, when its last tail has retired.
  bool _loopfree;
  int  _lf_check_interval;          // debug full check every N cycles, 0 = off
  bool _lf_oldest_first;            // loopfree_retry_order = oldest_first
  LoopFreeUnits _lf;                // one turn graph per credit pool
  int _lf_pool_of_class[4];         // pcie_class -> pool
  unsigned long long _lf_admitted;      // units with at least one pass-through
  unsigned long long _lf_waited_units;
  unsigned long long _lf_wait_cycles;
  unsigned long long _lf_max_wait;
  unsigned long long _lf_alt_path;      // units that took a non-first-choice path

  // Per-TLP latency histograms. Network latency runs from the head's injection
  // to the tail's ejection, total latency from packet creation.
  map<long long, SimTime> _head_itime;                        // pid -> head injection cycle
  map<SimTime, unsigned long long> _tlp_lat_net;        // cycles -> packets
  map<SimTime, unsigned long long> _tlp_lat_total;
  unsigned long long _tlp_count;
  unsigned long long _tlp_switches;                 // sum of routers traversed

  FlowCallback _on_send;  void * _on_send_ctx;
  FlowCallback _on_recv;  void * _on_recv_ctx;
};

// Exact positive integer weights inversely proportional to cycles per flit
// (multipath_select = weighted). False if a cpf is not positive or the
// weights would exceed 2^40.
bool SwrrWeights( const vector<int> & cpf, vector<long long> & w );

#endif
