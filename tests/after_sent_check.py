#!/usr/bin/env python3
# Copyright (c) 2026, Jiaqi Lou
"""Check the two dependency kinds of booksim_flowtest traces.

Two switches in a chain, one GPU on each (Gen4 x8), joined by a slow long
link (Gen4 x16 with a 2000 cycle latency), so a flow's last byte leaves the
source long before it arrives. Three 64 KiB writes from GPU 0 to GPU 1:

  flow 0  unconditional
  flow 1  after_sent=0  must be injected as soon as flow 0 has left GPU 0,
          i.e. its t_inject is at most a few cycles past flow 0's t_sent and
          well before flow 0's t_done
  flow 2  after=0       must be injected only once flow 0 has been received,
          i.e. its t_inject is at most a few cycles past flow 0's t_done

Then the same with a flow that names both kinds (after=0 after_sent=1): it
waits for the later of the two events. A trace naming an unknown id in
after_sent is rejected.

    tests/after_sent_check.py --bin src/tools/booksim_flowtest
"""

import argparse
import csv
import os
import sys
import tempfile

from flowtest_util import CFG, ROOT, run_flowtest, write_case

TOPO = """router 0 node 0 lat 1 gen 4 width 8
router 1 node 1 lat 1 gen 4 width 8
router 0 router 1 lat 2000 gen 4 width 16
"""

SLACK = 8  # cycles between the releasing event and the dependent injection


def run(binary, workdir, trace_text, extra=()):
    """Run the trace on the chain, with any extra flow tester options. Returns the CompletedProcess and
    {trace id: {t_inject, t_sent, t_done}} (empty when the run failed)."""
    cfg, trace = write_case(workdir, "chain", TOPO, CFG, trace_text)
    csvf = os.path.join(workdir, "flows.csv")
    r = run_flowtest(binary, cfg, trace, ["--csv", csvf] + list(extra))
    rows = {}
    if r.returncode == 0:
        with open(csvf, newline="") as f:
            for row in csv.DictReader(f):
                rows[int(row["trace_id"])] = {k: int(row[k]) for k in ("t_inject", "t_sent", "t_done")}
    return r, rows


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=os.path.join(ROOT, "src", "tools", "booksim_flowtest"))
    args = ap.parse_args()
    fails = []
    with tempfile.TemporaryDirectory() as d:
        r, f = run(args.bin, d, "0 0 1 65536\n1 0 1 65536 after_sent=0\n2 0 1 65536 after=0\n")
        if r.returncode != 0 or not r.stdout.rstrip().endswith("OK"):
            fails.append("three-flow run failed:\n" + r.stdout[-800:] + r.stderr[-400:])
        else:
            print("flow 0 sent %d done %d; flow 1 inject %d; flow 2 inject %d"
                  % (f[0]["t_sent"], f[0]["t_done"], f[1]["t_inject"], f[2]["t_inject"]))
            if f[0]["t_done"] - f[0]["t_sent"] < 2000:
                fails.append("link latency not visible: sent %d done %d" % (f[0]["t_sent"], f[0]["t_done"]))
            if not (f[0]["t_sent"] <= f[1]["t_inject"] <= f[0]["t_sent"] + SLACK):
                fails.append("after_sent released at %d, want right after t_sent %d" % (f[1]["t_inject"], f[0]["t_sent"]))
            if f[1]["t_inject"] >= f[0]["t_done"]:
                fails.append("after_sent waited for the receive (%d >= %d)" % (f[1]["t_inject"], f[0]["t_done"]))
            if not (f[0]["t_done"] <= f[2]["t_inject"] <= f[0]["t_done"] + SLACK):
                fails.append("after released at %d, want right after t_done %d" % (f[2]["t_inject"], f[0]["t_done"]))

        r, f = run(args.bin, d, "0 0 1 65536\n1 0 1 65536 after_sent=0\n2 0 1 65536 after=0 after_sent=1\n")
        if r.returncode != 0 or not r.stdout.rstrip().endswith("OK"):
            fails.append("mixed-kind run failed:\n" + r.stdout[-800:] + r.stderr[-400:])
        else:
            later = max(f[0]["t_done"], f[1]["t_sent"])
            print("mixed: flow 0 done %d, flow 1 sent %d, flow 2 inject %d" % (f[0]["t_done"], f[1]["t_sent"], f[2]["t_inject"]))
            if not (later <= f[2]["t_inject"] <= later + SLACK):
                fails.append("both kinds: released at %d, want right after %d" % (f[2]["t_inject"], later))

        r, f = run(args.bin, d, "0 0 1 65536\n1 0 1 65536 after_sent=7\n")
        if r.returncode == 0 or "unknown flow 7" not in (r.stdout + r.stderr):
            fails.append("unknown after_sent id was not rejected")

        # A number that is not a whole decimal token, or a 0-byte flow, stops the run with its trace line.
        for text, what in (("0 0 1 64KiB\n", "byte count '64KiB'"), ("0 0 1 1e6\n", "byte count '1e6'"),
                           ("0 GPU3 1 4096\n", "source node 'GPU3'"), ("0 0 -1 4096\n", "destination node '-1'"),
                           ("x 0 1 4096\n", "flow id 'x'"), ("0 0 1 4096 at=5ns\n", "release time '5ns'"),
                           ("0 0 1 4096\n1 0 1 4096 after=0x0\n", "flow id '0x0'"),
                           ("0 0 1 99999999999999999999\n", "byte count"), ("0 0 1 0\n", "carries 0 bytes")):
            r, f = run(args.bin, d, text)
            if r.returncode == 0 or what not in (r.stdout + r.stderr) or "trace line" not in (r.stdout + r.stderr):
                fails.append("malformed trace %r was not rejected with %r:\n%s" % (text, what, (r.stdout + r.stderr)[-300:]))
        print("malformed numbers and 0-byte flows are rejected with their trace line")

    for x in fails:
        print("FAIL: " + x)
    if fails:
        sys.exit(1)
    print("OK")


if __name__ == "__main__":
    main()
