// Copyright (c) 2026, Jiaqi Lou
// Build the PCINet of a configuration without its topology dump on stdout.
// Header-only: shared by the tools/pcinet_* programs and the unit tests.

#ifndef _PCINET_BUILD_HPP_
#define _PCINET_BUILD_HPP_

#include <cstdlib>
#include <iostream>
#include <sstream>
#include <string>

#include "booksim.hpp"
#include "booksim_config.hpp"
#include "booksim_init.hpp"
#include "network.hpp"
#include "pcinet.hpp"
#include "pcie_credits.hpp"

// Silence the topology dump the network constructors print. _sink is declared
// first: members are built in declaration order, and _old's initializer uses
// _sink.
class QuietCout {
  std::ostringstream _sink;
  std::streambuf * _old;
  static QuietCout *& Active() { static QuietCout * a = NULL; return a; }
  static void Report() {
    QuietCout * q = Active();
    if(!q) return;
    const std::string t = q->_sink.str();
    const size_t e = t.find_last_not_of("\n");
    if(e == std::string::npos) return;
    const size_t b = t.rfind('\n', e);
    std::cerr << t.substr(b == std::string::npos ? 0 : b + 1, e - b) << std::endl;
  }
public:
  QuietCout() : _old(std::cout.rdbuf(_sink.rdbuf())) { Active() = this; }
  ~QuietCout() { std::cout.rdbuf(_old); if(Active() == this) Active() = NULL; }
  std::string Text() const { return _sink.str(); }
  // A configuration error ends the process inside the constructors, with its
  // message in the sink. After this call the last silenced line is printed on
  // stderr at exit.
  static void ReportOnExit() { std::atexit(&QuietCout::Report); }
};

// Global init and Network::New on a parsed configuration, after the credit
// derivation (ApplyPcieCreditConfig) if `apply_credits`. NULL if the topology
// is not a pcinet. With `quiet`, stdout is silenced while this runs and `log`,
// if given, receives what was printed.
static inline PCINet * BuildPcinet(Configuration & config, bool apply_credits,
                                   bool quiet = true, std::string * log = NULL) {
  QuietCout * q = quiet ? new QuietCout : NULL;
  if(apply_credits) ApplyPcieCreditConfig(config);
  BooksimGlobalInit(config);
  Network * n = Network::New(config, "network_0");
  if(q && log) *log = q->Text();
  delete q;
  return dynamic_cast<PCINet *>(n);
}

#endif
