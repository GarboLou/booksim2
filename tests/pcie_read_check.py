#!/usr/bin/env python3
# Copyright (c) 2026, Jiaqi Lou
"""Check read flows through booksim_flowtest's trace format.

A trace line tagged class=Read makes dst pull the bytes from src: header-only
Non-Posted requests one way, Completions the other. On tests/topo/torus4_x8:

  1. a ring of reads with dependencies (after=, after_sent=) completes, makes
     one request per pcie_mrrs bytes, and returns every PCIe credit;
  2. the same trace without tags and pcie_default_class=Read gives the same
     times, flow by flow;
  3. the same trace as writes is not slower, and the read costs at most a
     few percent more (the requests share the links with the data);
  4. fast-forward on and off agree;
  5. trace_io reads and writes the tag.

    tests/pcie_read_check.py --bin src/tools/booksim_flowtest
"""

import argparse
import csv
import os
import re
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from flowtest_util import ROOT, run_flowtest, stat  # noqa: E402
sys.path.insert(0, os.path.join(ROOT, "utils"))
import trace_io  # noqa: E402

CFG = os.path.join("tests", "topo", "torus4_x8.cfg")
BYTES = 1 << 20
MRRS = 4096


def ring(tag):
    """Two ring steps over 8 GPUs: step 2 of a sender waits for its step 1 to
    have left (after_sent) and for the data it forwards to have arrived (after)."""
    lines = []
    for s in range(8):
        lines.append("%d %d %d %d%s" % (s, s, (s + 1) % 8, BYTES, tag))
    for s in range(8):
        lines.append("%d %d %d %d after=%d after_sent=%d%s"
                     % (8 + s, s, (s + 1) % 8, BYTES, (s - 1) % 8, s, tag))
    return "\n".join(lines) + "\n"


def run(binary, workdir, name, text, extra=()):
    trace = os.path.join(workdir, name + ".trace")
    out_csv = os.path.join(workdir, name + ".csv")
    with open(trace, "w") as f:
        f.write(text)
    r = run_flowtest(binary, CFG, trace, ["--csv", out_csv] + list(extra))
    if r.returncode != 0 or not re.search(r"^OK$", r.stdout, re.M):
        sys.exit("FAIL: %s did not complete\n%s%s" % (name, r.stdout[-1500:], r.stderr[-500:]))
    with open(out_csv) as f:
        rows = {int(row["trace_id"]): row for row in csv.DictReader(f)}
    return r.stdout, rows


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=os.path.join(ROOT, "src", "tools", "booksim_flowtest"))
    args = ap.parse_args()
    fails = []
    with tempfile.TemporaryDirectory() as d:
        out_r, rows_r = run(args.bin, d, "read", ring(" class=Read"))
        out_d, rows_d = run(args.bin, d, "default", ring(""), ["pcie_default_class=Read"])
        out_w, rows_w = run(args.bin, d, "write", ring(""))
        out_n, rows_n = run(args.bin, d, "read_noff", ring(" class=Read"), ["--no-ff"])

        flows = 16
        want = flows * BYTES // MRRS
        if stat(out_r, "read_flows") != flows or stat(out_r, "read_requests") != want:
            fails.append("read run: %d flows, %d requests; want %d and %d"
                         % (stat(out_r, "read_flows"), stat(out_r, "read_requests"), flows, want))
        if "read_flows" in out_w:
            fails.append("a write run prints read statistics")
        if stat(out_r, "tlp_count") != stat(out_w, "tlp_count") + want:
            fails.append("read TLPs %d, want the write's %d plus %d requests"
                         % (stat(out_r, "tlp_count"), stat(out_w, "tlp_count"), want))
        times = lambda rows: [(i, rows[i]["t_inject"], rows[i]["t_sent"], rows[i]["t_done"]) for i in sorted(rows)]
        if times(rows_r) != times(rows_d):
            fails.append("pcie_default_class=Read differs from class=Read on every flow")
        if times(rows_r) != times(rows_n):
            fails.append("fast-forward changes a read run")
        # The source's lookup time: the run is slower, the requests are not,
        # and a clock jump over idle time must not skip a pending lookup.
        delay = ["pcie_completer_delay_ns=2000"]
        out_c, rows_c = run(args.bin, d, "read_delay", ring(" class=Read"), delay)
        out_cn, rows_cn = run(args.bin, d, "read_delay_noff", ring(" class=Read"), delay + ["--no-ff"])
        if times(rows_c) != times(rows_cn):
            fails.append("fast-forward changes a read run with a completer delay")
        # Two steps, each starting one lookup later (a few cycles either way
        # from where its TLPs then meet the others in the switches).
        if stat(out_c, "makespan") < stat(out_r, "makespan") + 2 * 2000 - 100:
            fails.append("completer delay of 2000 cycles: makespan %d against %d without"
                         % (stat(out_c, "makespan"), stat(out_r, "makespan")))
        # A request that waits behind earlier ones at the source is looked up
        # while it waits, so the round trip grows by less than the delay.
        if not (stat(out_r, "read_rtt_mean") < stat(out_c, "read_rtt_mean")
                <= stat(out_r, "read_rtt_mean") + 2000):
            fails.append("completer delay of 2000 cycles: round trip %s against %s without"
                         % (stat(out_c, "read_rtt_mean"), stat(out_r, "read_rtt_mean")))
        mk_r, mk_w = stat(out_r, "makespan"), stat(out_w, "makespan")
        print("makespan: write %d, read %d cycles (%+.2f%%)" % (mk_w, mk_r, 100.0 * (mk_r - mk_w) / mk_w))
        if not (mk_w < mk_r <= 1.05 * mk_w):
            fails.append("read makespan %d against write %d" % (mk_r, mk_w))
        for i in sorted(rows_r):
            if int(rows_r[i]["packets"]) != int(rows_w[i]["packets"]):
                fails.append("flow %d: %s data TLPs as a read, %s as a write"
                             % (i, rows_r[i]["packets"], rows_w[i]["packets"]))
                break
        # Step 2 of every sender starts after its dependencies, as for writes.
        for s in range(8):
            start = int(rows_r[8 + s]["t_inject"])
            if start < int(rows_r[(s - 1) % 8]["t_done"]) or start < int(rows_r[s]["t_sent"]):
                fails.append("flow %d released at %d before its dependencies" % (8 + s, start))

        # trace_io keeps the tag.
        path = os.path.join(d, "read.trace")
        _, parsed = trace_io.parse(path)
        if [f.pcie_class for f in parsed] != ["Read"] * flows:
            fails.append("trace_io.parse loses class=Read")
        if "\n".join(f.format() for f in parsed) + "\n" != ring(" class=Read"):
            fails.append("trace_io does not write the trace it read")

    if fails:
        print("FAIL")
        for f in fails:
            print("  " + f)
        sys.exit(1)
    print("OK")


if __name__ == "__main__":
    main()
