// $Id$

/*
 Copyright (c) 2026, Jiaqi Lou
 All rights reserved. Distributed under the same BSD license as BookSim; see
 LICENSE.md.
*/

// PCIe VC0 credit model. Each link direction has separate Posted, Non-Posted
// and Completion pools of header credits (one per TLP) and data credits
// (16 B each). Each type owns a contiguous BookSim VC range. With
// pcie_credits = 1, whole TLPs are admitted against these credits, which are
// kept apart from the flit-slot accounting.

#ifndef _PCIE_CREDITS_HPP_
#define _PCIE_CREDITS_HPP_

#include <string>
#include <vector>

#include "config_utils.hpp"

using namespace std;

enum { PCIE_P = 0, PCIE_NP = 1, PCIE_CPL = 2, PCIE_NUM_TYPES = 3 };

const char * PcieTypeName( int type );

// Flit::FlitType -> PCIe type: WRITE_REQUEST is Posted, READ_REQUEST
// Non-Posted, READ_REPLY Completion; -1 for anything else.
int PcieTypeOfFlit( int flit_type );

// The [begin, end] VC range configured for a type (write_request_begin_vc ...).
void PcieTypeVcRange( const Configuration & config, int type, int & begin, int & end );

// The private pools buffer_policy = shared (or limited) builds, computed the
// same way BufferState::SharedBufferPolicy does.
struct SharedPoolLayout {
  int buf_size;
  vector<int> size;
  vector<int> start_vc;
  vector<int> end_vc;
  int shared;      // common pool: buf_size minus every private pool
};
SharedPoolLayout ReadSharedPoolLayout( const Configuration & config );

// Empty if every private pool covers exactly one type's VC range and the
// common pool is 0, so storage never spans types; otherwise the reason.
string CheckPoolsMatchTypes( const Configuration & config );

// Protocol credits per type; -1 == infinite.
struct PcieCreditLimits {
  bool enabled;                   // pcie_credits = 1
  int  hdr[PCIE_NUM_TYPES];       // header credits (TLPs)
  int  data[PCIE_NUM_TYPES];      // data credits (16 B units)
};
PcieCreditLimits ReadPcieCreditLimits( const Configuration & config );

// One data credit covers this many payload bytes.
const int kPcieDataCreditBytes = 16;

// Data credits a payload consumes: one per started 16 B.
inline int PcieDataUnits( int payload_bytes ) {
  return (payload_bytes + kPcieDataCreditBytes - 1) / kPcieDataCreditBytes;
}

// Data credits each flit of a TLP returns when it leaves an input queue. The
// overhead sits at the front of the first flit; flit i returns the 16 B units
// its bytes complete and the tail returns the rest. Sums to PcieDataUnits.
vector<int> PcieDataReturns( int payload_bytes, int overhead_bytes, int flit_bytes,
                             int flits );

// pcie_credits = 1: validates the configuration, then derives the storage
// keys so each type's flit storage never binds before its credits. Exits with
// a message on an invalid configuration. Does nothing when pcie_credits = 0.
void ApplyPcieCreditConfig( Configuration & config );

// Flit storage that can never bind before the protocol credits do.
// header_only: the pool also holds TLPs without payload (read requests),
// which take no data credit.
int PcieStorageFlits( int hdr, int data_units, int mps, int overhead_bytes, int flit_bytes,
                      bool header_only = false );

// Credits of one link direction, from the pcinet link attributes ph,
// pd_bytes, nph, npd_bytes, cplh, cpld_bytes. Units as the pcie_* keys,
// 0 = infinite, -1 = not given (keep the configuration's value).
struct PcieLinkCredits {
  int hdr[PCIE_NUM_TYPES];
  int data_bytes[PCIE_NUM_TYPES];
  PcieLinkCredits();
  bool Any() const;
};

// True when attr is one of the six per-link credit attributes. Sets its type
// and whether it is the data pool (else the header pool).
bool PcieCreditAttribute( const string & attr, int & type, bool & is_data );

// Writes one link direction's credits into port_config (a copy of the
// configuration ApplyPcieCreditConfig was run on) and re-derives the storage
// keys. `where` names the link in messages. Exits when pcie_credits = 0.
void ApplyPcieLinkCredits( Configuration & port_config, const PcieLinkCredits & credits,
                           const string & where );

#endif
