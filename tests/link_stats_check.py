#!/usr/bin/env python3
# Copyright (c) 2026, Jiaqi Lou
"""Check the per-link utilization report (link_* lines and --links CSV).

Two switches in a chain, one GPU on each (Gen4 x8, 4 cycles per flit), joined
by a Gen4 x16 link (2 cycles per flit). One 64 KiB write from GPU 0 to GPU 1:

  1. Every link direction appears once in the CSV, with utilization in [0, 1].
  2. The three links on the path each carry exactly 256 TLPs x 5 flits = 1280
     flits; the three links in the other direction carry none.
  3. Utilization is flits x cycles-per-flit / elapsed cycles for every row
     (elapsed is the makespan plus the few cycles the engine runs to confirm
     it is idle), so the switch link shows half the utilization of the GPU
     links.
  4. link_util_max and link_busiest on stdout match the CSV, and the busiest
     link is one of the two GPU links (the slower ones).

Then two concurrent flows in opposite directions: both directions of every
link are busy, and utilization stays within [0, 1].

Then the sampled series (--link-series, --link-sample 1000): the windows
tile the run without gaps, every window's utilization is within [0, 1], and
the flits of each link summed over the windows equal the run total.

    tests/link_stats_check.py --bin src/tools/booksim_flowtest
"""

import argparse
import csv
import os
import re
import sys
import tempfile

from flowtest_util import CFG, run_flowtest, write_case

TOPO = """router 0 node 0 lat 1 gen 4 width 8
router 1 node 1 lat 1 gen 4 width 8
router 0 router 1 lat 2 gen 4 width 16
"""

FLITS_64K = (65536 // 256) * 5   # 256 TLPs of 256 B payload, 5 flits each


def run(args, tmp, name, trace_lines):
    cfg_path, trace_path = write_case(tmp, name, TOPO, CFG, "\n".join(trace_lines) + "\n")
    links_path = os.path.join(tmp, name + ".links.csv")
    out = run_flowtest(args.bin, cfg_path, trace_path, ["--links", links_path], args.timeout)
    if out.returncode != 0 or not out.stdout.rstrip().endswith("OK"):
        sys.exit("FAIL: %s exited %d\n%s" % (name, out.returncode, out.stdout[-2000:]))
    makespan = int(re.search(r"^makespan\s+(\d+)", out.stdout, re.M).group(1))
    elapsed = int(re.search(r"^link_elapsed\s+(\d+)", out.stdout, re.M).group(1))
    # the engine runs a few cycles past the last completion to confirm it is idle
    if not makespan <= elapsed <= makespan + 16:
        sys.exit("FAIL: %s: link_elapsed %d vs makespan %d" % (name, elapsed, makespan))
    makespan = elapsed
    util_max = float(re.search(r"^link_util_max\s+(\S+)", out.stdout, re.M).group(1))
    busiest = re.search(r"^link_busiest\s+(\S+) (\d+) -> (\d+)", out.stdout, re.M).groups()
    with open(links_path, newline="") as f:
        rows = list(csv.DictReader(f))
    return makespan, util_max, busiest, rows


def key(r):
    return (r["kind"], int(r["src"]), int(r["dst"]))


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", required=True)
    ap.add_argument("--timeout", type=int, default=120)
    args = ap.parse_args()
    args.bin = os.path.abspath(args.bin)
    fails = []

    with tempfile.TemporaryDirectory() as tmp:
        makespan, util_max, busiest, rows = run(args, tmp, "one_way", ["0 0 1 65536"])
        by = {key(r): r for r in rows}
        expect = {("node_to_switch", 0, 0), ("switch_to_node", 0, 0),
                  ("node_to_switch", 1, 1), ("switch_to_node", 1, 1),
                  ("pcie", 0, 1), ("pcie", 1, 0)}
        if set(by) != expect or len(rows) != len(expect):
            fails.append("link set %s, want %s" % (sorted(by), sorted(expect)))
        forward = [("node_to_switch", 0, 0), ("pcie", 0, 1), ("switch_to_node", 1, 1)]
        backward = [("node_to_switch", 1, 1), ("pcie", 1, 0), ("switch_to_node", 0, 0)]
        for k in forward:
            if k in by and int(by[k]["flits"]) != FLITS_64K:
                fails.append("%s carried %s flits, want %d" % (k, by[k]["flits"], FLITS_64K))
        for k in backward:
            if k in by and int(by[k]["flits"]) != 0:
                fails.append("%s carried %s flits, want 0" % (k, by[k]["flits"]))
        for r in rows:
            u = float(r["util"])
            want = int(r["flits"]) * int(r["cpf"]) / makespan
            if not 0.0 <= u <= 1.0 or abs(u - want) > 1e-5:
                fails.append("%s util %s, want %.6f" % (key(r), r["util"], want))
        gpu = by.get(("node_to_switch", 0, 0))
        sw = by.get(("pcie", 0, 1))
        if gpu and sw:
            if int(gpu["cpf"]) != 4 or int(sw["cpf"]) != 2:
                fails.append("cpf gpu %s switch %s, want 4 and 2" % (gpu["cpf"], sw["cpf"]))
            if abs(float(sw["util"]) * 2 - float(gpu["util"])) > 1e-5:
                fails.append("switch link util %s is not half the GPU link's %s"
                             % (sw["util"], gpu["util"]))
            if float(gpu["util"]) < 0.9:
                fails.append("GPU link util %s, expected above 0.9 for a lone flow"
                             % gpu["util"])
        top = max(rows, key=lambda r: float(r["util"]))
        if abs(float(top["util"]) - util_max) > 1e-3:
            fails.append("link_util_max %s but CSV max %s" % (util_max, top["util"]))
        if busiest[0] not in ("node_to_switch", "switch_to_node"):
            fails.append("busiest link is %s, want a GPU link" % (busiest,))
        print("one flow: makespan %d, GPU link util %.4f, switch link util %.4f, busiest %s"
              % (makespan, float(gpu["util"]) if gpu else -1,
                 float(sw["util"]) if sw else -1, " ".join(busiest)))

        makespan, util_max, busiest, rows = run(args, tmp, "two_way",
                                                ["0 0 1 65536", "1 1 0 65536"])
        for r in rows:
            u = float(r["util"])
            if int(r["flits"]) != FLITS_64K:
                fails.append("two-way %s carried %s flits, want %d"
                             % (key(r), r["flits"], FLITS_64K))
            if not 0.0 <= u <= 1.0:
                fails.append("two-way %s util %s out of range" % (key(r), r["util"]))
        print("two flows: makespan %d, max util %.4f" % (makespan, util_max))

    # sampled series tiles the run and sums to the totals
    with tempfile.TemporaryDirectory() as d:
        cfg, trace = write_case(d, "chain", TOPO, CFG, "0 0 1 65536\n1 1 0 65536\n")
        links = os.path.join(d, "links.csv"); series = os.path.join(d, "series.csv")
        r = run_flowtest(args.bin, cfg, trace, ["--links", links, "--link-series", series, "--link-sample", "1000"])
        if r.returncode != 0:
            fails.append("series run failed:\n" + r.stdout[-600:] + r.stderr[-300:])
        else:
            total = {}
            with open(links, newline="") as f:
                for row in csv.DictReader(f):
                    total[(row["kind"], row["src"], row["dst"])] = int(row["flits"])
            summed = {}
            windows = []
            with open(series, newline="") as f:
                for row in csv.DictReader(f):
                    lk = (row["kind"], row["src"], row["dst"])
                    summed[lk] = summed.get(lk, 0) + int(row["flits"])
                    u = float(row["util"])
                    if not (0.0 <= u <= 1.0 + 1e-9):
                        fails.append("series utilization %s out of range" % row["util"])
                    windows.append((int(row["t_end"]), int(row["window"])))
            if summed != total:
                fails.append("series flits do not sum to the run totals")
            ends = sorted(set(windows))
            for (t1, w1), (t2, w2) in zip(ends, ends[1:]):
                if t2 - w2 != t1:
                    fails.append("series windows leave a gap between %d and %d" % (t1, t2 - w2))
                    break
            print("series: %d windows, totals match" % len(ends))

    for f in fails:
        print("FAIL: " + f)
    if fails:
        sys.exit(1)
    print("OK")


if __name__ == "__main__":
    main()
