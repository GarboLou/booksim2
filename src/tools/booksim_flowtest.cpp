// $Id$

/*
 Copyright (c) 2026, Jiaqi Lou
 All rights reserved. Distributed under the same BSD license as BookSim; see
 LICENSE.md.
*/

// booksim_flowtest -- replay a collective communication schedule over a BookSim
// topology and report completion time. It uses the same flow-injection and
// completion-callback paths as the SimAI backend, with a hand-written or
// generated schedule (utils/gen_collective.py).
//
// Trace format, one flow per line, '#' starts a comment:
//
//     <id> <src> <dst> <bytes> [after=<id>[,<id>...]] [after_sent=<id>[,<id>...]]
//                             [at=<ns>] [class=P|NP|Cpl|Read]
//
// A flow is released when every flow in `after` has been fully received, every
// flow in `after_sent` has been fully injected by its source (arrived or not),
// and the clock has reached `at` (default 0).
//
// class= is the PCIe ordering class (Posted/Non-Posted/Completion), which
// selects the VC range and credit pool; ordering rules are not enforced.
// Omitted: the configuration's pcie_default_class. class=Read makes the flow a
// read transaction: dst pulls the bytes from src with Non-Posted requests and
// src answers with Completions (pcie_mrrs, pcie_read_tags).

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <queue>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "engine/booksim_engine.hpp"

namespace {

struct TraceFlow {
  long long        id;
  int              src;
  int              dst;
  unsigned long long bytes;
  unsigned long long at;
  int              pcie_class;  // 0=unset, 1=P, 2=NP, 3=Cpl, 4=Read -- see FlowDesc::pcie_class
  std::vector<long long> after;
  std::vector<long long> after_sent;

  int              deps_remaining;
  bool             released;
  booksim::FlowId  engine_id;
  unsigned long long t_done;

  TraceFlow() : id(-1), src(-1), dst(-1), bytes(0), at(0), pcie_class(0),
                deps_remaining(0), released(false),
                engine_id(booksim::kInvalidFlow), t_done(0) {}
};

std::vector<TraceFlow>          g_flows;
std::map<long long, size_t>     g_by_id;      // trace id -> index
std::map<booksim::FlowId, size_t> g_by_engine; // engine id -> index
std::vector<std::vector<size_t> > g_dependents;       // released by my receive
std::vector<std::vector<size_t> > g_dependents_sent;  // released by my send
size_t g_completed = 0;
unsigned long long g_last_completion = 0;
bool g_verbose = false;

void Die(const std::string & msg) {
  std::cerr << "booksim_flowtest: " << msg << std::endl;
  exit(2);
}

// A whole token as a decimal number in 0..max, or the run stops. Stricter than
// atoi and strtoull, which accept a token such as "64KiB" as 64.
unsigned long long ParseNumber(const std::string & s, int line_no, const char * what,
                               unsigned long long max) {
  bool ok = !s.empty() && s.size() <= 19;          // 19 digits fit in 63 bits
  for(size_t i = 0; ok && i < s.size(); ++i) ok = (s[i] >= '0' && s[i] <= '9');
  const unsigned long long v = ok ? strtoull(s.c_str(), NULL, 10) : 0;
  if(!ok || v > max) {
    std::ostringstream os;
    os << "trace line " << line_no << ": " << what << " '" << s
       << "' is not a whole number from 0 to " << max;
    Die(os.str());
  }
  return v;
}

const unsigned long long kMaxId   = 0x7fffffffffffffffULL;
const unsigned long long kMaxNode = 0x7fffffffULL;

void SplitCsv(const std::string & s, int line_no, std::vector<long long> & out) {
  std::string cur;
  for(size_t i = 0; i <= s.size(); ++i) {
    if(i == s.size() || s[i] == ',') {
      if(!cur.empty()) out.push_back((long long)ParseNumber(cur, line_no, "flow id", kMaxId));
      cur.clear();
    } else {
      cur += s[i];
    }
  }
}

void LoadTrace(const std::string & path) {
  std::ifstream in(path.c_str());
  if(!in.is_open()) Die("cannot open trace " + path);

  std::string line;
  int line_no = 0;
  while(std::getline(in, line)) {
    ++line_no;
    std::string::size_type hash = line.find('#');
    if(hash != std::string::npos) line = line.substr(0, hash);

    std::istringstream ss(line);
    std::vector<std::string> tok;
    std::string t;
    while(ss >> t) tok.push_back(t);
    if(tok.empty()) continue;
    if(tok.size() < 4) {
      std::ostringstream os;
      os << "trace line " << line_no << ": need at least <id> <src> <dst> <bytes>";
      Die(os.str());
    }

    TraceFlow f;
    f.id    = (long long)ParseNumber(tok[0], line_no, "flow id", kMaxId);
    f.src   = (int)ParseNumber(tok[1], line_no, "source node", kMaxNode);
    f.dst   = (int)ParseNumber(tok[2], line_no, "destination node", kMaxNode);
    f.bytes = ParseNumber(tok[3], line_no, "byte count", kMaxId);
    if(f.bytes == 0) {
      std::ostringstream os;
      os << "trace line " << line_no << ": flow " << f.id << " carries 0 bytes; "
         << "leave it out (and its id out of every after= list)";
      Die(os.str());
    }

    for(size_t i = 4; i < tok.size(); ++i) {
      if(tok[i].compare(0, 6, "after=") == 0) {
        SplitCsv(tok[i].substr(6), line_no, f.after);
      } else if(tok[i].compare(0, 11, "after_sent=") == 0) {
        SplitCsv(tok[i].substr(11), line_no, f.after_sent);
      } else if(tok[i].compare(0, 3, "at=") == 0) {
        f.at = ParseNumber(tok[i].substr(3), line_no, "release time", kMaxId);
      } else if(tok[i].compare(0, 6, "class=") == 0) {
        std::string v = tok[i].substr(6);
        if(v == "P") f.pcie_class = 1;
        else if(v == "NP") f.pcie_class = 2;
        else if(v == "Cpl") f.pcie_class = 3;
        else if(v == "Read") f.pcie_class = 4;
        else {
          std::ostringstream os;
          os << "trace line " << line_no << ": unknown class '" << v
             << "' (expected P, NP, Cpl or Read)";
          Die(os.str());
        }
      } else {
        std::ostringstream os;
        os << "trace line " << line_no << ": unknown field '" << tok[i] << "'";
        Die(os.str());
      }
    }

    if(g_by_id.count(f.id)) {
      std::ostringstream os;
      os << "trace line " << line_no << ": duplicate flow id " << f.id;
      Die(os.str());
    }
    g_by_id[f.id] = g_flows.size();
    g_flows.push_back(f);
  }

  // Resolve dependency edges now that every id is known. Both kinds count
  // toward deps_remaining; they differ only in which event releases them.
  g_dependents.resize(g_flows.size());
  g_dependents_sent.resize(g_flows.size());
  for(size_t i = 0; i < g_flows.size(); ++i) {
    for(int kind = 0; kind < 2; ++kind) {
      const std::vector<long long> & deps = kind ? g_flows[i].after_sent : g_flows[i].after;
      std::vector<std::vector<size_t> > & table = kind ? g_dependents_sent : g_dependents;
      for(size_t k = 0; k < deps.size(); ++k) {
        std::map<long long, size_t>::iterator it = g_by_id.find(deps[k]);
        if(it == g_by_id.end()) {
          std::ostringstream os;
          os << "flow " << g_flows[i].id << " depends on unknown flow " << deps[k];
          Die(os.str());
        }
        table[it->second].push_back(i);
        ++g_flows[i].deps_remaining;
      }
    }
  }
}

} // namespace

namespace {

booksim::Engine * g_engine = NULL;

// One --link-series row per link direction: the flits carried between the
// snapshots `prev` (at prev_t) and `cur` (at now), and the link's utilization.
void WriteSeriesRows(std::ostream & os, unsigned long long now, unsigned long long prev_t,
                     const std::vector<booksim::Engine::LinkCount> & cur,
                     const std::vector<booksim::Engine::LinkCount> & prev) {
  const unsigned long long window = now - prev_t;
  for(size_t i = 0; i < cur.size(); ++i) {
    const unsigned long long df = cur[i].flits - prev[i].flits;
    os << now << "," << window << "," << cur[i].kind << ","
       << cur[i].src << "," << cur[i].dst << "," << cur[i].cpf
       << "," << df << "," << std::setprecision(6)
       << ((double)df * (double)cur[i].cpf / (double)window) << "\n";
  }
}

// A flow is runnable once its dependencies are met and the clock has reached
// its `at` time. Flows with a release time wait in a min-heap keyed on it.
std::set<size_t> g_ready;   // dependency-satisfied, no release time pending
typedef std::pair<unsigned long long, size_t> TimedEntry;   // (at, index)
std::priority_queue<TimedEntry, std::vector<TimedEntry>, std::greater<TimedEntry> > g_timed;

void MarkReady(size_t idx) {
  if(g_flows[idx].at > 0) g_timed.push(TimedEntry(g_flows[idx].at, idx));
  else g_ready.insert(idx);
}

bool NothingRunnable() { return g_ready.empty() && g_timed.empty(); }

void OnRecv(booksim::FlowId id, void * /*user*/, uint64_t t, void * /*ctx*/) {
  std::map<booksim::FlowId, size_t>::iterator it = g_by_engine.find(id);
  if(it == g_by_engine.end()) return;
  size_t idx = it->second;

  g_flows[idx].t_done = t;
  ++g_completed;
  if(t > g_last_completion) g_last_completion = t;

  if(g_verbose) {
    std::cout << "  t=" << t << "  flow " << g_flows[idx].id << " ("
              << g_flows[idx].src << "->" << g_flows[idx].dst << ", "
              << g_flows[idx].bytes << " B) received" << std::endl;
  }

  for(size_t k = 0; k < g_dependents[idx].size(); ++k) {
    size_t d = g_dependents[idx][k];
    if(--g_flows[d].deps_remaining == 0) MarkReady(d);
  }
}

// The source has injected the flow's last byte: release the flows that only
// had to queue behind it at that sender.
void OnSend(booksim::FlowId id, void * /*user*/, uint64_t t, void * /*ctx*/) {
  std::map<booksim::FlowId, size_t>::iterator it = g_by_engine.find(id);
  if(it == g_by_engine.end()) return;
  size_t idx = it->second;
  if(g_verbose && !g_dependents_sent[idx].empty()) {
    std::cout << "  t=" << t << "  flow " << g_flows[idx].id << " sent" << std::endl;
  }
  for(size_t k = 0; k < g_dependents_sent[idx].size(); ++k) {
    size_t d = g_dependents_sent[idx][k];
    if(--g_flows[d].deps_remaining == 0) MarkReady(d);
  }
}

void Launch(size_t idx, unsigned long long now) {
  TraceFlow & f = g_flows[idx];
  booksim::FlowDesc d;
  d.src = f.src; d.dst = f.dst; d.bytes = f.bytes; d.cls = 0;
  d.pcie_class = f.pcie_class;
  // The trace id rides along as the opaque tag, so the --csv rows of a merged
  // run can be split per trace (utils/merge_traces.py). Not used for scheduling.
  d.user = reinterpret_cast<void*>(static_cast<intptr_t>(f.id));
  f.engine_id = g_engine->InjectFlow(d);
  f.released = true;
  g_by_engine[f.engine_id] = idx;
  if(g_verbose) {
    std::cout << "  t=" << now << "  flow " << f.id << " (" << f.src << "->"
              << f.dst << ", " << f.bytes << " B) injected" << std::endl;
  }
}

// Inject everything whose dependencies are met and whose release time has
// arrived. Returns the earliest future release time among flows that are ready
// but still waiting on the clock, or 0 if there is none.
unsigned long long ReleaseReady(unsigned long long now) {
  while(!g_timed.empty() && g_timed.top().first <= now) {
    const size_t idx = g_timed.top().second;
    g_timed.pop();
    Launch(idx, now);
  }
  for(std::set<size_t>::iterator it = g_ready.begin(); it != g_ready.end(); ++it) {
    Launch(*it, now);
  }
  g_ready.clear();
  return g_timed.empty() ? 0 : g_timed.top().first;
}

} // namespace

int main(int argc, char ** argv) {
  std::string config_file, trace_file, csv_file, links_file, series_file;
  unsigned long long sample_cycles = 100000;   // 100 us at 1 ns per cycle
  bool fast_forward = true;
  unsigned long long stall_limit = 200000000ull;   // --stall-cycles; 0 disables the stall guard
  std::vector<std::pair<std::string, std::string> > overrides;

  for(int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if(a == "--csv" && i + 1 < argc) {
      csv_file = argv[++i];
    } else if(a == "--links" && i + 1 < argc) {
      links_file = argv[++i];           // per-link utilization rows
    } else if(a == "--link-series" && i + 1 < argc) {
      series_file = argv[++i];          // per-link utilization per sample window
    } else if(a == "--link-sample" && i + 1 < argc) {
      sample_cycles = strtoull(argv[++i], NULL, 10);
    } else if(a == "--no-ff") {
      fast_forward = false;              // for the fast-forward equivalence test
    } else if(a == "--stall-cycles" && i + 1 < argc) {
      stall_limit = strtoull(argv[++i], NULL, 10);   // 0 disables the guard
    } else if(a == "-v") {
      g_verbose = true;
    } else if(a.find('=') != std::string::npos && !config_file.empty()
              && !trace_file.empty()) {
      std::string::size_type eq = a.find('=');
      overrides.push_back(std::make_pair(a.substr(0, eq), a.substr(eq + 1)));
    } else if(config_file.empty()) {
      config_file = a;
    } else if(trace_file.empty()) {
      trace_file = a;
    } else {
      Die("unexpected argument " + a);
    }
  }

  if(config_file.empty() || trace_file.empty()) {
    std::cerr << "usage: booksim_flowtest <config> <trace> [--csv f] [--links f] "
              << "[--link-series f [--link-sample cycles]] [--no-ff] [--stall-cycles n] [-v] [key=value ...]" << std::endl
              << "trace line: <id> <src> <dst> <bytes> [after=ids] [after_sent=ids] "
              << "[at=ns] [class=P|NP|Cpl|Read]" << std::endl;
    return 2;
  }

  LoadTrace(trace_file);
  if(g_flows.empty()) Die("trace contains no flows");

  g_engine = booksim::Engine::Create(config_file, overrides);
  if(!g_engine) Die("engine creation failed");
  // Release times in the trace are nanoseconds and the clock counts cycles:
  // convert once here, before any flow is marked ready.
  {
    const double ns_per_cycle = g_engine->NsPerCycle();
    if(ns_per_cycle <= 0.0) Die("ns_per_cycle must be positive");
    for(size_t i = 0; i < g_flows.size(); ++i) {
      if(g_flows[i].at > 0) {
        g_flows[i].at = g_engine->NsToCycles(g_flows[i].at);
      }
    }
    if(ns_per_cycle != 1.0) {
      std::cout << "flowtest: 1 cycle = " << ns_per_cycle << " ns; at=<ns> release times "
                << "converted to cycles; t_inject/t_sent/t_done in the CSV are cycles" << std::endl;
    }
  }
  g_engine->SetOnRecvComplete(&OnRecv, NULL);
  g_engine->SetOnSendComplete(&OnSend, NULL);

  // Rows stream in as flows complete. They go to <csv>.partial, renamed to
  // <csv> only if the run succeeds.
  std::ofstream csv_out;
  const std::string csv_partial = csv_file + ".partial";
  if(!csv_file.empty()) {
    csv_out.open(csv_partial.c_str());
    if(!csv_out.is_open()) Die("cannot write " + csv_partial);
    g_engine->SetFlowCsv(&csv_out);
  }

  const int nodes = g_engine->NumNodes();
  for(size_t i = 0; i < g_flows.size(); ++i) {
    if(g_flows[i].src < 0 || g_flows[i].src >= nodes ||
       g_flows[i].dst < 0 || g_flows[i].dst >= nodes) {
      std::ostringstream os;
      os << "flow " << g_flows[i].id << " references a node outside 0.."
         << (nodes - 1);
      Die(os.str());
    }
    if(g_flows[i].deps_remaining == 0) MarkReady(i);
  }
  if(NothingRunnable()) Die("every flow has an unmet dependency (cycle in the trace)");

  std::cout << "=== booksim_flowtest ===" << std::endl;
  std::cout << "config  " << config_file << std::endl;
  std::cout << "trace   " << trace_file << " (" << g_flows.size() << " flows, "
            << nodes << " nodes)" << std::endl;
  std::cout << "fast-forward " << (fast_forward ? "on" : "off") << std::endl;

  // Stall guard, the last resort for a lost completion event. A window
  // (stall_limit cycles) without a completion is a stall only if no link
  // carried a flit in it either: long flows may all complete at the end. The
  // flit count is sampled half a window after the last completion and must
  // have grown at the full window.
  unsigned long long last_progress = 0;
  unsigned long long last_flits = 0;
  bool have_flits = false;          // last_flits was sampled since the last completion
  size_t last_completed = 0;

  // Per-link time series: every sample_cycles, the flits each link carried
  // since the previous sample. A fast-forward jump can make a window longer,
  // so its length is written with the row.
  std::ofstream series_out;
  std::vector<booksim::Engine::LinkCount> prev_counts, cur_counts;
  unsigned long long prev_sample_t = 0;
  if(!series_file.empty()) {
    if(sample_cycles == 0) Die("--link-sample must be positive");
    series_out.open(series_file.c_str());
    if(!series_out.is_open()) Die("cannot write " + series_file);
    series_out << "t_end,window,kind,src,dst,cpf,flits,util" << std::endl;
    g_engine->LinkCounts(prev_counts);
  }

  while(g_completed < g_flows.size()) {
    unsigned long long now = g_engine->Time();
    if(series_out.is_open() && now >= prev_sample_t + sample_cycles) {
      g_engine->LinkCounts(cur_counts);
      WriteSeriesRows(series_out, now, prev_sample_t, cur_counts, prev_counts);
      prev_counts.swap(cur_counts);
      prev_sample_t = now;
    }
    unsigned long long next_at = ReleaseReady(now);

    if(g_engine->IsIdle()) {
      // Nothing in flight: waiting for a release time, or the remaining flows
      // are blocked on dependencies that can never resolve.
      if(next_at > now) {
        last_progress = now;              // idle until a trace release: waiting, not stalled
        have_flits = false;
        if(fast_forward) {
          g_engine->AdvanceTo(next_at);
          last_progress = next_at;
          continue;
        }
      } else if(NothingRunnable() && g_engine->FlowsOutstanding() == 0) {
        std::cerr << "booksim_flowtest: deadlock -- network idle with "
                  << (g_flows.size() - g_completed) << " flows incomplete and "
                  << "none runnable. Dependency cycle, or a completion was lost."
                  << std::endl;
        break;
      }
    }

    g_engine->Step();

    if(g_completed != last_completed) {
      last_completed = g_completed;
      last_progress = g_engine->Time();
      have_flits = false;
    } else if(stall_limit > 0 && !have_flits && g_engine->Time() - last_progress > stall_limit / 2) {
      last_flits = g_engine->TotalLinkFlits();
      have_flits = true;
    } else if(stall_limit > 0 && g_engine->Time() - last_progress > stall_limit) {
      const unsigned long long flits = g_engine->TotalLinkFlits();
      if(flits > last_flits) {          // links still moving: the flows are long, not stuck
        last_flits = flits;
        last_progress = g_engine->Time() - stall_limit / 2;   // next check half a window on
      } else {
        std::cerr << "booksim_flowtest: no completion and no flit carried in " << stall_limit
                  << " cycles; giving up. outstanding="
                  << g_engine->FlowsOutstanding() << std::endl;
        break;
      }
    }
  }

  // The last flits have retired but their credits are still travelling back
  // upstream. Step until the engine is idle, credits included.
  {
    unsigned long long guard = 0;
    while(!g_engine->IsIdle() && guard < 1000000ull) {
      g_engine->Step();
      ++guard;
    }
  }

  if(series_out.is_open()) {
    const unsigned long long now = g_engine->Time();
    if(now > prev_sample_t) {
      g_engine->LinkCounts(cur_counts);
      WriteSeriesRows(series_out, now, prev_sample_t, cur_counts, prev_counts);
    }
    series_out.close();
    std::cout << "per-link series      " << series_file << " (every " << sample_cycles
              << " cycles)" << std::endl;
  }

  unsigned long long makespan = g_last_completion;
  unsigned long long total_bytes = 0;
  for(size_t i = 0; i < g_flows.size(); ++i) total_bytes += g_flows[i].bytes;

  std::cout << std::endl << "--- results ---" << std::endl;
  std::cout << "flows completed      " << g_completed << " / " << g_flows.size()
            << std::endl;
  std::cout << "makespan             " << makespan << " cycles" << std::endl;
  std::cout << "total bytes moved    " << total_bytes << std::endl;
  if(makespan > 0) {
    // Bytes per cycle; at ns_per_cycle = 1 that is GB/s directly.
    double gbps = (double)total_bytes / (double)makespan;
    std::cout << "aggregate throughput " << gbps << " B/cycle" << std::endl;
  }

  // Exit-state check: a busy engine or an outstanding flow here means a
  // completion was lost.
  std::cout << "engine idle          " << (g_engine->IsIdle() ? "yes" : "NO")
            << std::endl;
  std::cout << "flows outstanding    " << g_engine->FlowsOutstanding()
            << std::endl;
  g_engine->DumpMultipathStats(std::cout);
  g_engine->DumpPacketStats(std::cout);
  if(!links_file.empty()) {
    std::ofstream links_out(links_file.c_str());
    if(!links_out.is_open()) Die("cannot write " + links_file);
    g_engine->DumpLinkStats(std::cout, &links_out);
    std::cout << "per-link csv         " << links_file << std::endl;
  } else {
    g_engine->DumpLinkStats(std::cout, NULL);
  }
  bool credits_ok = true;
  if(g_engine->PcieCreditsEnabled()) {
    credits_ok = g_engine->PcieCreditsIdle();
    std::cout << "pcie credits         " << (credits_ok ? "all returned" : "NOT RETURNED")
              << std::endl;
  }

  bool ok = (g_completed == g_flows.size()) && g_engine->IsIdle() &&
            (g_engine->FlowsOutstanding() == 0) && credits_ok;

  if(!csv_file.empty()) {
    g_engine->SetFlowCsv(NULL);
    csv_out.close();
    if(!csv_out) Die("cannot write " + csv_partial);
    if(ok) {
      if(std::rename(csv_partial.c_str(), csv_file.c_str()) != 0) {
        Die("cannot rename " + csv_partial + " to " + csv_file);
      }
      std::cout << "per-flow csv         " << csv_file << std::endl;
    } else {
      std::cout << "per-flow csv         NOT WRITTEN (run failed); rows of completed "
                << "flows are in " << csv_partial << std::endl;
    }
  }

  delete g_engine;
  g_engine = NULL;

  std::cout << (ok ? "OK" : "FAILED") << std::endl;
  return ok ? 0 : 1;
}
