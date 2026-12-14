#!/usr/bin/env python3
# Copyright (c) 2026, Jiaqi Lou
"""Check the flow tester's stall guard (--stall-cycles).

A window without a completed flow counts as a stall only when no link carried
a flit in it either, so a healthy run may go far longer than the window
without a completion.

  1. One 2 MiB flow over a Gen4 x8 port needs about 160 k cycles. With
     --stall-cycles 1000 it must still complete, with the same result as
     without the option.
  2. --stall-cycles 0 disables the guard; same result again.
  3. An idle wait for a trace release is not a stall: a flow released at
     t = 10 ms must not trip --stall-cycles 100000, with --no-ff or with
     fast-forward.

A genuine stall cannot be staged from a trace alone: the driver refuses
dependency cycles, and deadlock_abort_cycles fires first on a routing deadlock.

    tests/stall_guard_check.py --bin src/tools/booksim_flowtest
"""

import argparse
import os
import re
import sys
import tempfile

from flowtest_util import ROOT, base_cfg, run_flowtest, write_case

CFG = base_cfg(output_buffer_size=16)

TOPO = """router 0 node 0 lat 1 gen 4 width 8
router 0 node 1 lat 1 gen 4 width 8
"""


def run(args, tmp, name, trace_lines, extra):
    cfg_path, trace_path = write_case(tmp, name, TOPO, CFG, "\n".join(trace_lines) + "\n")
    out = run_flowtest(args.bin, cfg_path, trace_path, extra, args.timeout)
    return out.returncode, out.stdout + out.stderr


def stat(text, key):
    m = re.search(r"^%s\s+(\d+)" % re.escape(key), text, re.M)
    return int(m.group(1)) if m else None


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--bin", default=os.path.join(ROOT, "src", "tools", "booksim_flowtest"))
    ap.add_argument("--timeout", type=int, default=600)
    args = ap.parse_args()
    fails = []
    with tempfile.TemporaryDirectory() as tmp:
        trace = ["0 0 1 2097152"]
        rc0, t0 = run(args, tmp, "plain", trace, [])
        if rc0 != 0 or stat(t0, "flows completed") is None or "FAILED" in t0:
            fails.append("plain run failed:\n" + t0[-1500:])
        base = stat(t0, "makespan")
        if base is None or base < 150000:
            fails.append("plain makespan %s is not the ~160 k cycles a 2 MiB flow needs on Gen4 x8" % base)

        rc1, t1 = run(args, tmp, "window", trace, ["--stall-cycles", "1000"])
        if rc1 != 0 or "giving up" in t1:
            fails.append("--stall-cycles 1000 gave up on a healthy long flow:\n" + t1[-800:])
        elif stat(t1, "makespan") != base:
            fails.append("--stall-cycles 1000 changed the makespan: %s vs %s" % (stat(t1, "makespan"), base))

        rc2, t2 = run(args, tmp, "off", trace, ["--stall-cycles", "0"])
        if rc2 != 0 or stat(t2, "makespan") != base:
            fails.append("--stall-cycles 0 (guard off) differs: exit %d makespan %s vs %s" % (rc2, stat(t2, "makespan"), base))

        late = ["0 0 1 4096 at=10000000"]
        rc3, t3 = run(args, tmp, "late", late, ["--no-ff", "--stall-cycles", "100000"])
        if rc3 != 0 or "giving up" in t3:
            fails.append("a flow released at 10 ms with --no-ff tripped the guard (an idle wait is not a stall):\n" + t3[-800:])
        elif stat(t3, "flows completed") != 1:
            fails.append("late flow did not complete:\n" + t3[-800:])
        rc4, t4 = run(args, tmp, "late_ff", late, ["--stall-cycles", "100000"])   # same with the fast-forward jump
        if rc4 != 0 or "giving up" in t4 or stat(t4, "flows completed") != 1:
            fails.append("a flow released at 10 ms tripped the guard after the fast-forward jump:\n" + t4[-800:])
    if fails:
        print("\n".join("FAIL: " + f for f in fails))
        sys.exit(1)
    print("stall_guard_check: OK (long flow completes under a 1000-cycle window; guard off; idle wait not a stall)")


if __name__ == "__main__":
    main()
