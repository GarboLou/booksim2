// $Id$

/*
 Copyright (c) 2026, Jiaqi Lou
 All rights reserved. Distributed under the same BSD license as BookSim; see
 LICENSE.md.
*/

#ifndef _BOOKSIM_ENGINE_HPP_
#define _BOOKSIM_ENGINE_HPP_

#include <cstdint>
#include <iosfwd>
#include <string>
#include <utility>
#include <vector>

// Embeddable front door to BookSim. Exposes no BookSim types, so BookSim's
// global-scope names do not leak into the host program.
// One Engine per process at a time: BookSim keeps its state in globals.
namespace booksim {

typedef uint64_t FlowId;
extern const FlowId kInvalidFlow;

struct FlowDesc {
  int      src;    // BookSim node id
  int      dst;
  uint64_t bytes;
  int      cls;    // traffic class; 0 unless the config defines more
  // PCIe class. It selects the VC range and credit pool; ordering rules are
  // not enforced.
  //   0 = unset (takes the configuration's pcie_default_class)
  //   1 = Posted, 2 = Non-Posted, 3 = Completion
  //   4 = Read transaction: dst pulls the bytes from src with Non-Posted
  //       requests and src answers with Completions.
  int      pcie_class;
  void *   user;   // opaque, echoed back to the callbacks
  FlowDesc() : src(-1), dst(-1), bytes(0), cls(0), pcie_class(0), user(0) {}
};

// time is the engine clock in cycles. ctx is the pointer given at registration.
typedef void (*FlowCb)(FlowId id, void * user, uint64_t time, void * ctx);

class Engine {
public:
  // Builds the network and traffic manager from a BookSim config file, then
  // applies the (key, value) overrides. Returns NULL on failure, but BookSim
  // exits the process on most configuration errors.
  static Engine * Create(const std::string & config_file,
                         const std::vector<std::pair<std::string, std::string> > & overrides);
  ~Engine();

  int      NumNodes() const;
  uint64_t Time() const;    // cycles; one cycle is ns_per_cycle nanoseconds
  double   NsPerCycle() const;             // the configuration's ns_per_cycle
  uint64_t NsToCycles(uint64_t ns) const;  // rounded to the nearest cycle
  bool     IsIdle() const;  // nothing queued, in flight, or awaiting credit

  void     Step();                  // advance exactly one cycle
  void     AdvanceTo(uint64_t t);   // clock jump; requires IsIdle()

  FlowId   InjectFlow(const FlowDesc & d);

  // Fired after the cycle in which the event occurs, never from inside a
  // cycle. A callback may call InjectFlow(); the flow starts the next cycle.
  void     SetOnSendComplete(FlowCb cb, void * ctx);  // last byte left the source
  void     SetOnRecvComplete(FlowCb cb, void * ctx);  // last byte reached the sink

  uint64_t FlowsOutstanding() const;

  void     DumpStats(std::ostream & os) const;
  // Per-flow CSV: header now, one row per flow as it completes. Call before
  // injecting flows; os must outlive the Engine or a later SetFlowCsv(NULL).
  void     SetFlowCsv(std::ostream * os);
  // Pinned-multipath unit counts and loop-free admission statistics.
  void     DumpMultipathStats(std::ostream & os) const;
  // Per-TLP latency (network and total) and switches-traversed statistics.
  void     DumpPacketStats(std::ostream & os) const;
  // Per-link utilization over the run: busiest links on os, every link
  // direction as CSV rows on csv when it is not NULL.
  void     DumpLinkStats(std::ostream & os, std::ostream * csv) const;
  // Cumulative flits per link direction. kind is node_to_switch,
  // switch_to_node, pcie or ntb; cpf is cycles per flit. Fixed order across calls.
  struct LinkCount { std::string kind; int src; int dst; int cpf; uint64_t flits; };
  void     LinkCounts(std::vector<LinkCount> & out) const;
  // Sum of LinkCounts' flits: a progress measure when no flow completes.
  uint64_t TotalLinkFlits() const;

  // With pcie_credits = 1, an idle engine must have every credit back.
  bool     PcieCreditsEnabled() const;
  bool     PcieCreditsIdle() const;

private:
  struct Impl;
  Impl * p_;
  Engine();
  Engine(const Engine &);
  Engine & operator=(const Engine &);
};

} // namespace booksim

#endif
