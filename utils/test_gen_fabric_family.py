#!/usr/bin/env python3
# Copyright (c) 2026, Jiaqi Lou
"""Checks of utils/gen_fabric_family.py on the 39 layouts of the 100-lane
family: every switch within 100 lanes, the expected maximum per layout, GPU
counts and numbering, twin NTBs symmetric, ring degrees, and the written
topology parsed back by utils/place_search.py.

    python3 utils/test_gen_fabric_family.py
"""
import os
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import gen_fabric_family as gf  # noqa: E402
import place_search  # noqa: E402

# (gpus, width, topo, R, l, gt, gl, expected max lanes)
LAYOUTS = [
    (8, 8, "tree", 1, 0, 4, 0, 48), (8, 8, "mesh", 1, 0, 4, 0, 64),
    (8, 8, "tree", 2, 0, 2, 0, 32), (8, 8, "mesh", 2, 0, 2, 0, 48), (8, 8, "torus", 2, 0, 2, 0, 64),
    (16, 8, "tree", 1, 0, 8, 0, 80), (16, 8, "mesh", 1, 0, 8, 0, 96),
    (16, 8, "tree", 2, 0, 4, 0, 48), (16, 8, "mesh", 2, 0, 4, 0, 64), (16, 8, "torus", 2, 0, 4, 0, 80),
    (32, 8, "tree", 2, 0, 8, 0, 80), (32, 8, "mesh", 2, 0, 8, 0, 96),
    (32, 8, "tree", 4, 0, 4, 0, 48), (32, 8, "mesh", 4, 0, 4, 0, 64), (32, 8, "torus", 4, 0, 4, 0, 96),
    (64, 8, "tree", 4, 0, 8, 0, 80), (64, 8, "mesh", 4, 0, 8, 0, 96),
    (64, 8, "tree", 4, 2, 0, 4, 48), (64, 8, "mesh", 4, 2, 0, 4, 64), (64, 8, "torus", 4, 2, 0, 4, 96),
    (8, 16, "tree", 1, 0, 4, 0, 80), (8, 16, "mesh", 1, 0, 4, 0, 96),
    (8, 16, "tree", 2, 0, 2, 0, 48), (8, 16, "mesh", 2, 0, 2, 0, 64), (8, 16, "torus", 2, 0, 2, 0, 80),
    (16, 16, "tree", 2, 0, 4, 0, 80), (16, 16, "mesh", 2, 0, 4, 0, 96),
    (16, 16, "tree", 4, 0, 2, 0, 48), (16, 16, "mesh", 4, 0, 2, 0, 64), (16, 16, "torus", 4, 0, 2, 0, 96),
    (32, 16, "tree", 4, 0, 4, 0, 80), (32, 16, "mesh", 4, 0, 4, 0, 96),
    (32, 16, "tree", 4, 2, 0, 2, 48), (32, 16, "mesh", 4, 2, 0, 2, 64), (32, 16, "torus", 4, 2, 0, 2, 96),
    (64, 16, "tree", 4, 1, 4, 4, 96), (64, 16, "mesh", 2, 4, 0, 4, 96),
    (6, 8, "tree", 1, 1, 1, 2, 40), (6, 8, "mesh", 1, 1, 1, 2, 56),
]

checks = [0, 0]


def check(ok, msg):
    checks[0] += 1
    if not ok:
        checks[1] += 1
        print("FAIL", msg)


def main():
    assert len(LAYOUTS) == 39
    tmp = tempfile.mkdtemp(prefix="gff_")
    for n, w, topo, R, l, gt, gl, lanes in LAYOUTS:
        fab = gf.Family(n, w, R, l, gt, gl, topo)
        tag = "g%d x%d %s R%d l%d" % (n, w, topo, R, l)
        use = fab.lanes()
        check(max(use.values()) == lanes, "%s: max lanes %d, expected %d" % (tag, max(use.values()), lanes))
        check(max(use.values()) <= 100, "%s: over 100 lanes" % tag)
        placed = sorted(g for gl_ in fab.gpus.values() for g in gl_)
        check(placed == list(range(n)), "%s: GPUs not 0..%d" % (tag, n - 1))
        first_socket1 = min(g for sw, gl_ in fab.gpus.items() if fab.socket_of[sw] == 1 for g in gl_) if n > 1 else 0
        check(first_socket1 == n // 2, "%s: socket 1 does not start at GPU %d" % (tag, n // 2))
        links = fab.links()
        cross = [(a, b) for _, a, b, k in links if k == "ntb_cross"]
        for a, b in cross:
            check(fab.socket_of[a] == 0 and fab.socket_of[b] == 1 and fab.level_of[a] == fab.level_of[b]
                  and fab.gpus[a] is not None and len(fab.gpus[a]) == len(fab.gpus[b]),
                  "%s: NTB %d-%d is not a twin pair" % (tag, a, b))
        check(len(cross) == (fab.n_sw // 2 if topo != "tree" else 0), "%s: %d cross NTBs" % (tag, len(cross)))
        ring = [(a, b) for _, a, b, k in links if k == "ntb_ring"]
        deg = {}
        for a, b in ring:
            deg[a] = deg.get(a, 0) + 1
            deg[b] = deg.get(b, 0) + 1
            check(fab.socket_of[a] == fab.socket_of[b] and fab.level_of[a] == fab.level_of[b],
                  "%s: ring link %d-%d joins different sockets or levels" % (tag, a, b))
            check(abs(a - b) == 1 or len(ring) > 2, "%s: ring link %d-%d not between consecutive ids" % (tag, a, b))
        if topo == "torus":
            for s in (0, 1):
                ups = [fab.upper(s, i) for i in range(R)]
                want = 0 if R == 1 else (1 if R == 2 else 2)
                for u in ups:
                    check(deg.get(u, 0) == want, "%s: upper %d ring degree %d, expected %d" % (tag, u, deg.get(u, 0), want))
                leaves = [fab.leaf(s, i, j) for i in range(R) for j in range(l)]
                want = 0 if len(leaves) <= 1 else (1 if len(leaves) == 2 else 2)
                for v in leaves:
                    check(deg.get(v, 0) == want, "%s: leaf %d ring degree %d, expected %d" % (tag, v, deg.get(v, 0), want))
        else:
            check(not ring, "%s: ring links on a %s" % (tag, topo))
        # write and parse back
        r = subprocess.run([sys.executable, os.path.join(os.path.dirname(__file__), "gen_fabric_family.py"),
                            "--gpus", str(n), "--width", str(w), "--root-ports", str(R), "--leaves", str(l),
                            "--gpus-upper", str(gt), "--gpus-leaf", str(gl), "--topo", topo, "-o", tmp],
                           capture_output=True, text=True)
        check(r.returncode == 0, "%s: generator failed: %s" % (tag, r.stderr.strip()))
        name = "g%d_x%d_%s_sw%d" % (n, w, topo, fab.n_sw)
        t = place_search.parse_topology(os.path.join(tmp, name + ".txt"))
        check(len(t.switches) == fab.n_sw + 2, "%s: parsed %d routers, expected %d" % (tag, len(t.switches), fab.n_sw + 2))
        check(len(t.node_switch) == n + 1, "%s: parsed %d nodes, expected %d" % (tag, len(t.node_switch), n + 1))
        cfg = open(os.path.join(tmp, name + ".cfg")).read()
        check(("cross_once" in cfg) == (topo != "tree"), "%s: route filter in cfg wrong" % tag)
    # a layout over the budget is refused
    r = subprocess.run([sys.executable, os.path.join(os.path.dirname(__file__), "gen_fabric_family.py"),
                        "--gpus", "64", "--width", "16", "--root-ports", "4", "--leaves", "0", "--gpus-upper", "8",
                        "--topo", "mesh", "-o", tmp], capture_output=True, text=True)
    check(r.returncode != 0 and "lanes" in r.stderr, "over-budget layout was not refused")
    print("%d checks, %d failed" % tuple(checks))
    return 1 if checks[1] else 0


if __name__ == "__main__":
    sys.exit(main())
