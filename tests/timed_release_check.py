#!/usr/bin/env python3
# Copyright (c) 2026, Jiaqi Lou
"""Check release times of booksim_flowtest flows that carry at=<ns>.

Same two-switch chain as after_sent_check. Flows:

  flow 0  unconditional
  flow 1  at=5000            injected at 5000, no earlier
  flow 2  at=100 after=0     release time already past when flow 0 is
                             received, so injected right after flow 0's t_done
  flow 3  at=200000 after=0  dependency met long before its release time, so
                             injected at 200000
  flow 4  at=3000            a second timed flow out of order in the trace
  flows 5..  many small timed flows at increasing times (a background stream)

Run once with fast-forward on and once with --no-ff; every injection and
completion time must agree, and the ordering in the trace must not matter.

    tests/timed_release_check.py --bin src/tools/booksim_flowtest
"""

import argparse
import os
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from after_sent_check import ROOT, SLACK, run  # noqa: E402


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=os.path.join(ROOT, "src", "tools", "booksim_flowtest"))
    args = ap.parse_args()
    fails = []
    lines = ["0 0 1 65536", "1 0 1 4096 at=5000", "2 0 1 4096 at=100 after=0",
             "3 0 1 4096 at=200000 after=0", "4 0 1 4096 at=3000"]
    # 400 background flows of 1 KiB from GPU 1 to GPU 0 every 500 ns, listed
    # in reverse so the heap, not the trace order, decides the release order.
    for i in reversed(range(400)):
        lines.append("%d 1 0 1024 at=%d" % (5 + i, 1000 + 500 * i))
    trace = "\n".join(lines) + "\n"
    with tempfile.TemporaryDirectory() as d:
        results = {}
        for tag, extra in (("ff", []), ("noff", ["--no-ff"])):
            r, f = run(args.bin, d, trace, extra)
            if r.returncode != 0 or not r.stdout.rstrip().endswith("OK"):
                fails.append("%s run failed:\n%s%s" % (tag, r.stdout[-800:], r.stderr[-400:]))
            results[tag] = f
        f = results.get("ff") or {}
        if f:
            print("flow 0 done %d; injections: 1 at %d, 2 at %d, 3 at %d, 4 at %d"
                  % (f[0]["t_done"], f[1]["t_inject"], f[2]["t_inject"], f[3]["t_inject"], f[4]["t_inject"]))
            if not (5000 <= f[1]["t_inject"] <= 5000 + SLACK):
                fails.append("at=5000 injected at %d" % f[1]["t_inject"])
            if not (f[0]["t_done"] <= f[2]["t_inject"] <= f[0]["t_done"] + SLACK):
                fails.append("past release time with dependency: injected at %d, flow 0 done %d"
                             % (f[2]["t_inject"], f[0]["t_done"]))
            if not (200000 <= f[3]["t_inject"] <= 200000 + SLACK):
                fails.append("future release time with dependency met: injected at %d" % f[3]["t_inject"])
            if not (3000 <= f[4]["t_inject"] <= 3000 + SLACK):
                fails.append("at=3000 injected at %d" % f[4]["t_inject"])
            bad = [i for i in range(400) if not (1000 + 500 * i <= f[5 + i]["t_inject"] <= 1000 + 500 * i + SLACK)]
            if bad:
                fails.append("%d background flows released off their time, first id %d at %d"
                             % (len(bad), 5 + bad[0], f[5 + bad[0]]["t_inject"]))
        if results.get("ff") and results.get("noff") and results["ff"] != results["noff"]:
            diff = [i for i in results["ff"] if results["ff"][i] != results["noff"][i]]
            fails.append("fast-forward changes results for %d flows, first id %d: %s vs %s"
                         % (len(diff), diff[0], results["ff"][diff[0]], results["noff"][diff[0]]))
    for x in fails:
        print("FAIL: " + x)
    if fails:
        sys.exit(1)
    print("OK")


if __name__ == "__main__":
    main()
