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

#ifndef _GLOBALS_HPP_
#define _GLOBALS_HPP_
#include <string>
#include <vector>
#include <iostream>

/*all declared in main.cpp*/

// Simulation time in cycles. 64-bit: an int wraps after 2^31 cycles (2.1 s at
// 1 ns per cycle). Every stored time is a SimTime.
typedef long long SimTime;
SimTime GetSimTime();

// Converts a duration in ns to cycles of ns_per_cycle ns, rounded to the
// nearest cycle. Every option and trace field given in ns uses this rule.
inline unsigned long long NsToCycles(double ns, double ns_per_cycle) {
  return (unsigned long long)(ns / ns_per_cycle + 0.5);
}

// Flit and request priority. Age priority is "max - timestamp", so it has to
// be as wide as the clock.
typedef long long Priority;

class Stats;
Stats * GetStats(const std::string & name);

extern bool gPrintActivity;

extern int gK;
extern int gN;
extern int gC;

extern int gNodes;

extern bool gTrace;

extern std::ostream * gWatchOut;

#endif
