// Copyright (c) 2026, Jiaqi Lou
// Helpers of the route-policy tests, which drive a booksim::Engine on
// tests/topo/mesh2_x8 (two sockets, one x8 switch each, four x8 GPUs per switch).

#ifndef _TEST_ROUTE_UTIL_HPP_
#define _TEST_ROUTE_UTIL_HPP_

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

#include "test_util.hpp"
#include "booksim_engine.hpp"

namespace {

typedef std::vector<std::pair<std::string, std::string> > Overrides;

const char * CFG = "tests/topo/mesh2_x8.cfg";
const uint64_t MIB = 1024 * 1024;

struct Result {
  uint64_t time;
  bool drained;
  std::string mp;
  Result() : time(0), drained(false) {}
};

inline booksim::FlowDesc Flow(int src, int dst, uint64_t bytes) {
  booksim::FlowDesc f;
  f.src = src;
  f.dst = dst;
  f.bytes = bytes;
  f.cls = 0;
  f.pcie_class = 0;
  f.user = NULL;
  return f;
}

inline Overrides Pinned(const char * select) {
  Overrides ov;
  ov.push_back(std::make_pair("routing_function", "pinned"));
  ov.push_back(std::make_pair("pcinet_min_tiebreak", "port"));
  ov.push_back(std::make_pair("pcinet_path_stretch", "2"));
  ov.push_back(std::make_pair("multipath_select", select));
  return ov;
}

// Inject `first` at cycle 0 and `later` after `delay` cycles, run to idle.
inline Result Run(const Overrides & ov, const std::vector<booksim::FlowDesc> & first,
                  const std::vector<booksim::FlowDesc> & later = std::vector<booksim::FlowDesc>(),
                  uint64_t delay = 0, const char * cfg = CFG) {
  Result r;
  std::ostringstream mp;
  {
    QuietCout quiet;
    booksim::Engine * e = booksim::Engine::Create(cfg, ov);
    if(!e) return r;
    for(size_t i = 0; i < first.size(); ++i) e->InjectFlow(first[i]);
    for(uint64_t i = 0; i < delay; ++i) e->Step();
    for(size_t i = 0; i < later.size(); ++i) e->InjectFlow(later[i]);
    for(uint64_t i = 0; i < 50000000 && !e->IsIdle(); ++i) e->Step();
    r.time = e->Time();
    r.drained = e->IsIdle() && e->FlowsOutstanding() == 0;
    e->DumpMultipathStats(mp);
    delete e;
  }
  r.mp = mp.str();
  return r;
}

// The number after `key` in the multipath dump, -1 if the key is absent.
inline long long Stat(const std::string & mp, const char * key) {
  size_t p = mp.find(key);
  if(p == std::string::npos) return -1;
  p += strlen(key);
  return strtoll(mp.c_str() + p, NULL, 10);
}

// Units started per path key (mp_units_by_key), as a vector; missing keys read 0.
inline std::vector<long long> UnitsByKey(const std::string & mp) {
  std::vector<long long> v;
  size_t p = mp.find("mp_units_by_key");
  if(p == std::string::npos) return v;
  size_t e = mp.find('\n', p);
  std::istringstream is(mp.substr(p + strlen("mp_units_by_key"), e - p - strlen("mp_units_by_key")));
  long long x;
  while(is >> x) v.push_back(x);
  return v;
}

inline long long Units(const std::string & mp, size_t key) {
  std::vector<long long> v = UnitsByKey(mp);
  return key < v.size() ? v[key] : 0;
}

inline std::vector<booksim::FlowDesc> RingStep(uint64_t bytes) {
  std::vector<booksim::FlowDesc> f;
  for(int s = 0; s < 8; ++s) f.push_back(Flow(s, (s + 1) % 8, bytes));   // 3->4 and 7->0 cross the sockets
  return f;
}

inline std::vector<booksim::FlowDesc> AllToAll(uint64_t bytes) {
  std::vector<booksim::FlowDesc> f;
  for(int s = 0; s < 8; ++s)
    for(int d = 0; d < 8; ++d)
      if(s != d) f.push_back(Flow(s, d, bytes));
  return f;
}

// True if the engine starts with these overrides. Runs in a child process,
// because BookSim reports a configuration error by ending the process.
inline bool Starts(const Overrides & ov, bool quiet_stderr = false) {
  fflush(NULL);
  pid_t pid = fork();
  if(pid == 0) {
    QuietCout quiet;
    if(quiet_stderr && !freopen("/dev/null", "w", stderr)) _exit(0);
    booksim::Engine * e = booksim::Engine::Create(CFG, ov);
    _exit(e ? 0 : 3);
  }
  int status = 0;
  waitpid(pid, &status, 0);
  return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

inline Overrides With(Overrides ov, const char * key, const char * value) {
  ov.push_back(std::make_pair(key, value));
  return ov;
}

}  // namespace

#endif
