// $Id$

/*
 Copyright (c) 2007-2015, Trustees of The Leland Stanford Junior University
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

/*booksim_config.cpp
 *
 *Contains all the configurable parameters in a network
 *
 */


#include "booksim.hpp"
#include "booksim_config.hpp"

BookSimConfig::BookSimConfig( )
{ 
  //========================================================
  // Network options
  //========================================================

  // Channel length listing file
  AddStrField( "channel_file", "" ) ;

  // Physical sub-networks
  _int_map["subnets"] = 1;

  //==== Topology options =======================
  AddStrField( "topology", "torus" );
  _int_map["k"] = 8; //network radix
  _int_map["n"] = 2; //network dimension
  _int_map["c"] = 1; //concentration
  AddStrField( "routing_function", "none" );

  //simulator tries to correclty adjust latency for node/router placement 
  _int_map["use_noc_latency"] = 1;


  //used for noc latency calcualtion for network with concentration
  _int_map["x"] = 8; //number of routers in X
  _int_map["y"] = 8; //number of routers in Y
  _int_map["xr"] = 1; //number of nodes per router in X only if c>1
  _int_map["yr"] = 1; //number of nodes per router in Y only if c>1


  _int_map["link_failures"] = 0; //legacy
  _int_map["fail_seed"]     = 0; //legacy
  AddStrField( "fail_seed", "" ); // workaround to allow special "time" value

  //==== Single-node options ===============================

  _int_map["in_ports"]  = 5;
  _int_map["out_ports"] = 5;

  //========================================================
  // Router options
  //========================================================

  //==== General options ===================================

  AddStrField( "router", "iq" ); 

  _int_map["output_delay"] = 0;
  _int_map["credit_delay"] = 0;
  _float_map["internal_speedup"] = 1.0;

  //with switch speedup flits requires otuput buffering
  //full output buffer will cancel switch allocation requests
  //default setting is unlimited
  _int_map["output_buffer_size"] = -1;

  // enable next-hop-output queueing
  _int_map["noq"] = 0;

  //==== Input-queued ======================================

  // Control of virtual channel speculation
  _int_map["speculative"] = 0 ;
  _int_map["spec_check_elig"] = 1 ;
  _int_map["spec_check_cred"] = 1 ;
  _int_map["spec_mask_by_reqs"] = 0 ;
  AddStrField("spec_sw_allocator", "prio");
  
  _int_map["num_vcs"]         = 16;  
  _int_map["vc_buf_size"]     = 8;  //per vc buffer size
  _int_map["buf_size"]        = -1; //shared buffer size
  AddStrField("buffer_policy", "private"); //buffer sharing policy

  // Unit system for topologies that give link bandwidth physically (PCINet).
  // One flit carries flit_bytes bytes and one cycle is ns_per_cycle ns.
  // Defaults make Gen5 x16 exactly 1 flit per cycle.
  _int_map["flit_bytes"] = 64;
  // PCIe Max Payload Size in bytes, and the per-TLP overhead in bytes (header,
  // sequence number, LCRC, framing). The overhead is charged as real flits.
  _int_map["pcie_mps"] = 256;
  _int_map["pcie_tlp_overhead_bytes"] = 24;
  // Read flows: bytes one Memory Read request asks for (PCIe
  // Max_Read_Request_Size). The source answers with Completion TLPs.
  _int_map["pcie_mrrs"] = 4096;
  // Read requests a requester keeps open at a time over all its flows (PCIe
  // tags). 0 = no limit.
  _int_map["pcie_read_tags"] = 32;
  // Time from a read request's arrival until the source can queue the first
  // completion, in ns. 0 = the next cycle. TODO calibrate.
  _int_map["pcie_completer_delay_ns"] = 0;
  // Depth of the per-source injection queue, in packets. A large flow is
  // packetized on demand.
  _int_map["max_queued_packets"] = 8;
  // Order in which a source sends its active flows' TLPs. tlp: one TLP from
  // each active flow in turn. flow: one flow at a time, in issue order.
  AddStrField("source_interleave", "tlp");
  // Length of one cycle in ns.
  _float_map["ns_per_cycle"] = 1.0;
  // Routing-deadlock avoidance for PCINet topologies with cycles. auto: split
  // the VCs into distance classes only when the channel dependency graph is
  // cyclic. vc_classes: always split. none: never.
  AddStrField("pcinet_deadlock_avoidance", "auto");
  // Flow mode aborts once no flit has been delivered for this many cycles
  // while flits are outstanding. 0 disables the check.
  _int_map["deadlock_abort_cycles"] = 1000000;
  // Sender-pinned multipath (routing_function = pinned): the source picks the
  // route and every TLP of a unit follows it. Maximum number of shortest
  // paths enumerated per router pair.
  _int_map["max_paths_per_pair"] = 64;
  // The unit that gets one path. request: a DMA request of dma_request_bytes.
  // flow: a whole flow. packet: a TLP (idealized, reorders posted writes).
  AddStrField("multipath_granularity", "request");
  // Size of one DMA request in bytes.
  _int_map["dma_request_bytes"] = 4096;
  // How a path is picked. All values need routing_function = pinned.
  //   round_robin: rotates per (source, destination).
  //   hash: from the flow id and unit index.
  //   weighted: weighted round robin, by each path's slowest link.
  //   planned: per flow, the path whose busiest link carries the least
  //     planned work of the running flows.
  //   load_aware: per unit, the path with the fewest flits queued downstream
  //     at that instant (an oracle).
  //   planned_shortest: one route per pair, kept while the pair has a flow
  //     running. The shortest route unless a link on it would carry more
  //     planned work than the sender's port (bound); then see
  //     planned_shortest_when_bound. Needs multipath_planned_bytes = 0.
  //   dynamic_pair: a pair's first flow picks the route with the least drain
  //     time of what is queued downstream (an oracle). Kept while the pair
  //     has a flow running.
  //   dynamic_threshold: per flow, route 0 unless its cost exceeds
  //     dynamic_threshold_ns, then the route with the least cost.
  //   first: every flow on route 0 (the shortest).
  //   ecmp: every flow hashed onto one of the routes as short as route 0.
  AddStrField("multipath_select", "round_robin");

  // multipath_select = planned only. 0: the planner weighs every flow by its
  // real size. > 0: the planner assumes every flow carries this many bytes.
  _int_map["multipath_planned_bytes"] = 0;
  // >= 0: flows with a source or destination node id at or above this are
  // background traffic. They take path 0 and the planner does not count them.
  _int_map["multipath_background_from"] = -1;

  // planned_shortest: what a pair does when its shortest route is bound.
  //   first_unbound: the shortest alternative with no bound link. If there
  //     is none, the pair stays on its shortest route.
  //   min_bottleneck: the route whose busiest link carries the least planned
  //     work once the pair is added, ties to the shorter route.
  //   batch_relieve: the flows issued in one cycle are planned together.
  //     A pair on a bound link moves only onto spare capacity. The plan is
  //     kept only if it lowers the busiest link.
  //   batch_minmax: as batch_relieve, but a pair on the busiest link may move
  //     if no link ends above the busiest link's load after the move.
  //   batch_combined: both tests, for every bound link in decreasing order
  //     of load.
  AddStrField("planned_shortest_when_bound", "first_unbound");
  // batch_combined only. once: a pair moves at most once, off its shortest
  // route. any: a pair may move again from any route.
  AddStrField("planned_shortest_batch_moves", "once");
  // batch_combined only. load_first: the move that relieves the most loaded
  // link goes first. spare_first: moves onto spare capacity go first.
  AddStrField("planned_shortest_batch_order", "load_first");
  // planned_shortest: a link counts as bound only when its planned work
  // exceeds the sender's port by more than this many bytes. 0 = any excess.
  _int_map["planned_shortest_bound_slack_bytes"] = 0;
  // planned_shortest with a batch rule: what the planner knows. actual: the
  // real size of every flow, batch by batch. balanced: routes are planned once
  // for a balanced All-to-All on an idle fabric and kept for the whole run.
  AddStrField("planned_shortest_plan", "actual");
  // planned_shortest_plan = balanced: the planned nodes are 0 .. this - 1,
  // less the inert and the background nodes. -1 = every node.
  _int_map["planned_shortest_balanced_nodes"] = -1;
  // planned_shortest_plan = balanced: the pair order of the balanced
  // All-to-All, which is the tie-break of the batch rule. shift: by shift
  // 1 .. n-1. ascending: by source, then destination.
  AddStrField("planned_shortest_balanced_order", "shift");

  // dynamic_pair and dynamic_threshold: the cost of a route. sum: the hops'
  // drain times added. bottleneck: the route's worst hop only.
  AddStrField("dynamic_pair_cost", "sum");
  // dynamic_threshold: the cost above which a flow leaves route 0, in ns of
  // drain time.
  _int_map["dynamic_threshold_ns"] = 0;
  // dynamic_threshold: what counts toward the cost. queued: what is queued
  // downstream of the hops. queued_and_claimed: also the flits of the flows
  // that chose a hop earlier in the same cycle.
  AddStrField("dynamic_threshold_count", "queued");

  // Route changes at run time from link occupancy. off: none. flow: a flow
  // decides once, when it is issued. chunk: also every adapt_chunk_bytes.
  // Needs multipath_select = planned_shortest (balanced plan), first or ecmp.
  AddStrField("multipath_adapt", "off");
  // Window over which link occupancy is measured, in ns. Occupancy is the
  // share of the window in which the link carried a flit or its receiver was
  // at its credit limit.
  _int_map["adapt_window_ns"] = 20000;
  // multipath_adapt = chunk: bytes between two decisions of a flow, a
  // multiple of dma_request_bytes.
  _int_map["adapt_chunk_bytes"] = 262144;
  // A flow moves only if its route's occupancy is >= adapt_occ_high and a
  // candidate's is <= adapt_occ_low.
  _float_map["adapt_occ_high"] = 0.9;
  _float_map["adapt_occ_low"] = 0.5;
  // Windows a flow stays on its route after it moved.
  _int_map["adapt_hold_windows"] = 2;
  // Rate a mover claims on its new route. share: the sender port's rate
  // divided by the flows the sender is running. port: the whole port rate.
  AddStrField("adapt_claim", "share");
  _int_map["adapt_trace"] = 0;       // 1: print every route change

  // >= 0 (needs routing_function = pinned and pcinet_route_filter =
  // cross_once): the pinned path set holds every simple route at most this
  // many hops longer than the shortest. -1: the shortest paths only.
  _int_map["pcinet_path_stretch"] = -1;
  // {n, ...}: nodes that exist in the topology but never send or receive. A
  // router whose only nodes are inert is not a path endpoint. Empty: none.
  AddStrField("pcinet_inert_nodes", "");
  // routing_function = pinned: which route of a pair is key 0. enumeration:
  // the first in enumeration order (fewest hops, then neighbor order).
  // min_route: the route routing_function = min takes for the pair.
  AddStrField("pcinet_pinned_first", "enumeration");
  // Paths of a pair in two different domains (sockets). shortest: the
  // shortest paths. per_bridge (needs routing_function = pinned): the
  // shortest route through each bridge between the domains, crossing once.
  AddStrField("pcinet_cross_domain_paths", "shortest");
  // Which of several equal-length next hops routing_function = min takes.
  // port: the lowest port. cross_first: cross to the destination's domain at
  // the earliest hop. cross_last: at the latest hop.
  AddStrField("pcinet_min_tiebreak", "port");
  // Restricts routes so they form no cyclic buffer dependency. Fabrics with
  // NTB loops then run deadlock-free without VC classes. Applies to
  // routing_function = min and to the pinned path set. none: off.
  //   updown: a route climbs toward the root router, then only descends.
  //   cross_once: a route climbs inside its socket's tree, may move sideways
  //     over same-socket NTBs, descends, crosses the socket boundary at most
  //     once and then only descends.
  AddStrField("pcinet_route_filter", "none");
  // updown: the root router.
  _int_map["pcinet_updown_root"] = 0;
  // {r0,r1,...}: the root router of each domain. Required with cross_once.
  AddStrField("pcinet_domain_roots", "");
  // pcinet_deadlock_avoidance = loopfree only: every this many cycles, check
  // that the turn graph is still acyclic (debug). 0 = off.
  _int_map["loopfree_check_interval"] = 0;
  // Order in which sources retry a refused admission each cycle. rotate:
  // every source in turn, the starting point rotating per cycle.
  // oldest_first: the units that waited longest retry first.
  AddStrField("loopfree_retry_order", "rotate");

  // PCIe VC0 switch model: Posted (P), Non-Posted (NP) and Completion (Cpl)
  // TLPs on one virtual channel, each type with its own queues and credits.
  // Transaction type of flows injected without one. none: any VC, no type.
  // P / NP / Cpl: a one-way stream of TLPs of that type. Read: a read
  // transaction (requests in NP, data in Cpl).
  AddStrField("pcie_default_class", "none");
  // NOQ: VCs reserved per egress of the next switch. 0 divides each type's
  // range evenly over the next switch's ports. 1 gives one internal queue
  // per (type, egress).
  _int_map["noq_vcs_per_output"] = 0;
  // Fixed delay added to every data channel into a switch, but not to its
  // credit channel. Cycles.
  _int_map["pcinet_switch_latency"] = 0;
  // Traversal delay of a root complex (the routers of pcinet_domain_roots),
  // in place of pcinet_switch_latency. -1: pcinet_switch_latency.
  _int_map["pcinet_root_latency"] = -1;
  // How routes are ranked. delay: a hop weighs its link's delay plus
  // pcinet_route_hop_cost. The other two replace the link's delay by a fixed
  // number per kind of link, so the ranking does not depend on the delays.
  //   ntb_first:  switch 2, NTB 21, inter-socket 30, root port 155
  //   root_first: switch 2, root port 2, NTB 20, inter-socket 30
  // Root port: a transparent link with one end at a root complex.
  // Inter-socket: between two root complexes. Switch: any other transparent link.
  AddStrField("pcinet_route_rank", "delay");
  // Weight of one router-to-router hop when routes are chosen, added to the
  // link latency. -1: pcinet_switch_latency. A large value makes routes
  // follow hop count.
  _int_map["pcinet_route_hop_cost"] = -1;
  // Whole-TLP admission against PCIe header and data credits, per link
  // direction and type (see pcie_credits.hpp). 0 = infinite for each value.
  // Data in bytes (multiple of 16). All TODO calibrate.
  _int_map["pcie_credits"]    = 0;
  _int_map["pcie_ph"]         = 0;
  _int_map["pcie_pd_bytes"]   = 0;
  _int_map["pcie_nph"]        = 0;
  _int_map["pcie_npd_bytes"]  = 0;
  _int_map["pcie_cplh"]       = 0;
  _int_map["pcie_cpld_bytes"] = 0;
  // Debug: abort if TLPs of one (source, destination, path) retire out of
  // order. Meaningful only with one VC per (type, egress) under NOQ.
  _int_map["check_path_order"] = 0;
  // 1: every link sends each TLP whole, as PCIe does. Cut-through when the
  // input link is at least as fast as the output, store-and-forward
  // otherwise. Needs pcie_credits = 1.
  _int_map["whole_tlp"] = 0;
  // Debug: abort if a link carries flits of two packets alternately.
  _int_map["check_whole_tlp"] = 0;

  _int_map["private_bufs"] = -1;
  _int_map["private_buf_size"] = 1;
  AddStrField("private_buf_size", "");
  _int_map["private_buf_start_vc"] = -1;
  AddStrField("private_buf_start_vc", "");
  _int_map["private_buf_end_vc"] = -1;
  AddStrField("private_buf_end_vc", "");

  _int_map["max_held_slots"] = -1;

  _int_map["feedback_aging_scale"] = 1;
  _int_map["feedback_offset"] = 0;

  _int_map["wait_for_tail_credit"] = 0; // reallocate a VC before a tail credit?
  _int_map["vc_busy_when_full"] = 0; // mark VCs as in use when they have no credit available
  _int_map["vc_prioritize_empty"] = 0; // prioritize empty VCs over non-empty ones in VC allocation
  _int_map["vc_priority_donation"] = 0; // allow high-priority flits to donate their priority to low-priority that they are queued up behind
  _int_map["vc_shuffle_requests"] = 0; // rearrange VC allocator requests to avoid unfairness

  _int_map["hold_switch_for_packet"] = 0; // hold a switch config for the entire packet

  _int_map["input_speedup"]     = 1;  // expansion of input ports into crossbar
  _int_map["output_speedup"]    = 1;  // expansion of output ports into crossbar

  _int_map["routing_delay"]    = 1;  
  _int_map["vc_alloc_delay"]   = 1;  
  _int_map["sw_alloc_delay"]   = 1;  
  _int_map["st_prepare_delay"] = 0;
  _int_map["st_final_delay"]   = 1;

  //==== Event-driven =====================================

  _int_map["vct"] = 0; 

  //==== Allocators ========================================

  AddStrField( "vc_allocator", "islip" ); 
  AddStrField( "sw_allocator", "islip" ); 
  
  AddStrField( "arb_type", "round_robin" );
  
  _int_map["alloc_iters"] = 1;
  
  //==== Traffic ========================================

  _int_map["classes"] = 1;

  AddStrField( "traffic", "uniform" );

  _int_map["class_priority"] = 0;
  AddStrField("class_priority", ""); // workaraound to allow for vector specification

  _int_map["perm_seed"] = 0; // seed value for random permuation trafficpattern generator
  AddStrField("perm_seed", ""); // workaround to allow special "time" value

  _float_map["injection_rate"]       = 0.1;
  AddStrField("injection_rate", ""); // workaraound to allow for vector specification
  
  _int_map["injection_rate_uses_flits"] = 0;

  // number of flits per packet
  _int_map["packet_size"] = 1;
  AddStrField("packet_size", ""); // workaraound to allow for vector specification

  // if multiple values are specified per class, set probabilities for each
  _int_map["packet_size_rate"] = 1;
  AddStrField("packet_size_rate", ""); // workaraound to allow for vector specification

  AddStrField( "injection_process", "bernoulli" );

  _float_map["burst_alpha"] = 0.5; // burst interval
  _float_map["burst_beta"]  = 0.5; // burst length
  _float_map["burst_r1"] = -1.0; // burst rate

  AddStrField( "priority", "none" );  // message priorities

  _int_map["batch_size"] = 1000;
  _int_map["batch_count"] = 1;
  _int_map["max_outstanding_requests"] = 0; // 0 = unlimited

  // Use read/write request reply scheme
  _int_map["use_read_write"] = 0;
  AddStrField("use_read_write", ""); // workaraound to allow for vector specification
  _float_map["write_fraction"] = 0.5;
  AddStrField("write_fraction", "");

  // Control assignment of packets to VCs
  _int_map["read_request_begin_vc"] = 0;
  _int_map["read_request_end_vc"] = 5;
  _int_map["write_request_begin_vc"] = 2;
  _int_map["write_request_end_vc"] = 7;
  _int_map["read_reply_begin_vc"] = 8;
  _int_map["read_reply_end_vc"] = 13;
  _int_map["write_reply_begin_vc"] = 10;
  _int_map["write_reply_end_vc"] = 15;

  // Control Injection of Packets into Replicated Networks
  _int_map["read_request_subnet"] = 0;
  _int_map["read_reply_subnet"] = 0;
  _int_map["write_request_subnet"] = 0;
  _int_map["write_reply_subnet"] = 0;

  // Set packet length in flits
  _int_map["read_request_size"]  = 1;
  AddStrField("read_request_size", ""); // workaraound to allow for vector specification
  _int_map["write_request_size"] = 1;
  AddStrField("write_request_size", ""); // workaraound to allow for vector specification
  _int_map["read_reply_size"]    = 1;
  AddStrField("read_reply_size", ""); // workaraound to allow for vector specification
  _int_map["write_reply_size"]   = 1;
  AddStrField("write_reply_size", ""); // workaraound to allow for vector specification

  //==== Simulation parameters ==========================

  // types:
  //   latency    - average + latency distribution for a particular injection rate
  //   throughput - sustained throughput for a particular injection rate

  AddStrField( "sim_type", "latency" );

  _int_map["warmup_periods"] = 3; // number of samples periods to "warm-up" the simulation

  _int_map["sample_period"] = 1000; // how long between measurements
  _int_map["max_samples"]   = 10;   // maximum number of sample periods in a simulation

  // whether or not to measure statistics for a given traffic class
  _int_map["measure_stats"] = 1;
  AddStrField("measure_stats", ""); // workaround to allow for vector specification
  //whether to enable per pair statistics, caution N^2 memory usage
  _int_map["pair_stats"] = 0;

  // if avg. latency exceeds the threshold, assume unstable
  _float_map["latency_thres"] = 500.0;
  AddStrField("latency_thres", ""); // workaround to allow for vector specification

   // consider warmed up once relative change in latency / throughput between successive iterations is smaller than this
  _float_map["warmup_thres"] = 0.05;
  AddStrField("warmup_thres", ""); // workaround to allow for vector specification
  _float_map["acc_warmup_thres"] = 0.05;
  AddStrField("acc_warmup_thres", ""); // workaround to allow for vector specification

  // consider converged once relative change in latency / throughput between successive iterations is smaller than this
  _float_map["stopping_thres"] = 0.05;
  AddStrField("stopping_thres", ""); // workaround to allow for vector specification
  _float_map["acc_stopping_thres"] = 0.05;
  AddStrField("acc_stopping_thres", ""); // workaround to allow for vector specification

  _int_map["sim_count"]     = 1;   // number of simulations to perform


  _int_map["include_queuing"] =1; // non-zero includes source queuing latency

  //  _int_map["reorder"]         = 0;  // know what you're doing

  //_int_map["flit_timing"]     = 0;  // know what you're doing
  //_int_map["split_packets"]   = 0;  // know what you're doing

  _int_map["seed"]            = 0; //random seed for simulation, e.g. traffic 
  AddStrField("seed", ""); // workaround to allow special "time" value

  _int_map["print_activity"] = 0;

  _int_map["print_csv_results"] = 0;

  _int_map["deadlock_warn_timeout"] = 256;

  _int_map["viewer_trace"] = 0;

  AddStrField("watch_file", "");
  
  AddStrField("watch_flits", "");
  AddStrField("watch_packets", "");
  AddStrField("watch_transactions", "");
  // Watch every flit of every packet whose destination is this node (-1 =
  // none). Needs watch_out.
  _int_map["watch_dest_node"] = -1;
  // Likewise every packet injected by this node (-1 = none).
  _int_map["watch_src_node"] = -1;

  AddStrField("watch_out", "");

  AddStrField("stats_out", "");

#ifdef TRACK_FLOWS
  AddStrField("injected_flits_out", "");
  AddStrField("received_flits_out", "");
  AddStrField("stored_flits_out", "");
  AddStrField("sent_flits_out", "");
  AddStrField("outstanding_credits_out", "");
  AddStrField("ejected_flits_out", "");
  AddStrField("active_packets_out", "");
#endif

#ifdef TRACK_CREDITS
  AddStrField("used_credits_out", "");
  AddStrField("free_credits_out", "");
  AddStrField("max_credits_out", "");
#endif

  // batch only -- packet sequence numbers
  AddStrField("sent_packets_out", "");
  
  //==================Power model params=====================
  _int_map["sim_power"] = 0;
  AddStrField("power_output_file","pwr_tmp");
  AddStrField("tech_file", "");
  _int_map["channel_width"] = 128;
  _int_map["channel_sweep"] = 0;

  //==================Network file===========================
  AddStrField("network_file","");
}



PowerConfig::PowerConfig( )
{ 

  _int_map["H_INVD2"] = 0;
  _int_map["W_INVD2"] = 0;
  _int_map["H_DFQD1"] = 0;
  _int_map["W_DFQD1"] = 0;
  _int_map["H_ND2D1"] = 0;
  _int_map["W_ND2D1"] = 0;
  _int_map["H_SRAM"] = 0;
  _int_map["W_SRAM"] = 0;
  _float_map["Vdd"] = 0;
  _float_map["R"] = 0;
  _float_map["IoffSRAM"] = 0;
  _float_map["IoffP"] = 0;
  _float_map["IoffN"] = 0;
  _float_map["Cg_pwr"] = 0;
  _float_map["Cd_pwr"] = 0;
  _float_map["Cgdl"] = 0;
  _float_map["Cg"] = 0;
  _float_map["Cd"] = 0;
  _float_map["LAMBDA"] = 0;
  _float_map["MetalPitch"] = 0;
  _float_map["Rw"] = 0;
  _float_map["Cw_gnd"] = 0;
  _float_map["Cw_cpl"] = 0;
  _float_map["wire_length"] = 0;

}
