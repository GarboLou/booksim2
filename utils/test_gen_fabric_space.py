#!/usr/bin/env python3
# Copyright (c) 2026, Jiaqi Lou
"""Checks of utils/gen_fabric_space.py: lateral graphs (degrees, edge sets,
undefined sizes), leaf placement under the upper switches, lane accounting
against hand counts, the lane limit, switch and node numbering of the written
topology, the routing block of the config, and that a written design starts
in booksim_flowtest and delivers a one-TLP All-to-All (--bin; skipped when
the binary is missing).
    python3 utils/test_gen_fabric_space.py [--bin src/tools/booksim_flowtest]
"""
import argparse
import json
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import gen_fabric_space as gs  # noqa: E402

FAILS = []


def check(ok, msg):
    if not ok:
        FAILS.append(msg)


def degrees(edges, h):
    d = [0] * h
    for a, b in edges:
        d[a] += 1
        d[b] += 1
    return d


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--bin", default=os.path.join(HERE, "..", "src", "tools", "booksim_flowtest"))
    args = ap.parse_args()

    # no switch pair is declared twice: a lateral edge between an upper switch and its own leaf
    # is dropped and its lanes are not counted; every family, sizes with and without leaves
    for fam in gs.FAMILIES:
        for m, r in ((4, 1), (8, 1), (8, 2), (8, 4), (16, 1), (16, 2), (16, 4), (32, 4), (32, 16)):
            try:
                f = gs.Space(32, m, r, 8, 8, 8, fam)
            except ValueError:
                continue                      # the family does not exist at this size
            pairs = [(min(a, b), max(a, b)) for _, a, b, _ in f.links()]
            check(len(pairs) == len(set(pairs)), "%s m%d r%d declares a switch pair twice" % (fam, m, r))
            ntb_ends = sum(2 for _, a, b, k in f.links() if k.startswith("ntb"))
            up_ends = sum((a in f.gpus) + (b in f.gpus) for _, a, b, k in f.links() if k in ("rc", "lower"))
            spine_lanes = sum(v for sw, v in f.lanes().items() if sw not in f.gpus)
            gpu_sw_ntb_ends = ntb_ends - spine_lanes // 8
            check(sum(v for sw, v in f.lanes().items() if sw in f.gpus) == 32 * 8 + up_ends * 8 + gpu_sw_ntb_ends * 8,
                  "%s m%d r%d lanes are not the links actually built" % (fam, m, r))
    f = gs.Space(32, 16, 1, 8, 8, 8, "fullmesh")     # one upper and seven leaves per socket: K8 loses 7 edges per socket
    check(f.dropped_lateral() == 14 and f.counts().get("ntb_lateral") == 2 * (28 - 7), "fullmesh m16 r1 drops 14 lateral links")
    f = gs.Space(32, 8, 4, 8, 8, 8, "fullmesh")      # no leaves: nothing to drop
    check(f.dropped_lateral() == 0, "no leaves, no dropped link")

    # lateral graphs
    check(gs.lateral_edges("ring", 2) == [(0, 1)], "ring of 2 is one link")
    check(gs.lateral_edges("ring", 1) == [], "ring of 1 is empty")
    check(degrees(gs.lateral_edges("ring", 8), 8) == [2] * 8, "ring of 8 is 2-regular")
    check(degrees(gs.lateral_edges("chordal", 8), 8) == [3] * 8, "chordal ring of 8 is 3-regular")
    check((0, 4) in gs.lateral_edges("chordal", 8), "chordal ring of 8 has the antipodal chord 0-4")
    check(degrees(gs.lateral_edges("hypercube", 8), 8) == [3] * 8, "3-cube is 3-regular")
    check(set(gs.lateral_edges("hypercube", 4)) == {(0, 1), (0, 2), (1, 3), (2, 3)}, "2-cube edges by binary index")
    check(degrees(gs.lateral_edges("hyperx", 8), 8) == [4] * 8, "K4 x K2 is 4-regular")
    check(degrees(gs.lateral_edges("hyperx", 16), 16) == [6] * 16, "K4 x K4 is 6-regular")
    check(gs.hyperx_factors(8) == (4, 2) and gs.hyperx_factors(16) == (4, 4) and gs.hyperx_factors(2) is None,
          "hyperx factors 8 -> 4x2, 16 -> 4x4, 2 -> none")
    check(len(gs.lateral_edges("fullmesh", 8)) == 28, "K8 has 28 edges")
    check(set(gs.lateral_edges("chordal", 4)) == set(gs.lateral_edges("fullmesh", 4)), "chordal ring of 4 is K4")
    check(degrees(gs.lateral_edges("random", 8, seed=3, degree=3), 8) == [3] * 8, "random 3-regular over 8")
    for fam, h in (("chordal", 2), ("hypercube", 6), ("hyperx", 2), ("random", 3)):
        try:
            gs.lateral_edges(fam, h)
            check(False, "%s at h = %d should be undefined" % (fam, h))
        except ValueError:
            pass

    # layout and lanes, by hand
    f = gs.Space(32, 8, 4, 8, 16, 16, "ring")             # 4 per socket, all uppers, 4 GPUs each
    check(f.R == 4 and f.g == 4 and f.h == 4, "k32 m8 r4: h 4, g 4")
    check(all(v == 4 * 8 + 16 + 3 * 16 for v in f.lanes().values()), "ring switch: 32 GPU + 16 uplink + 3 NTB x16 = 96 lanes")
    check(f.lateral_degree() == 3 and f.counts() == {"rc": 8, "upi": 1, "ntb_lateral": 8, "ntb_cross": 4}, "ring link counts")
    f = gs.Space(32, 8, 2, 8, 16, 16, "hypercube")        # uppers 0,1 with leaves 2,3 below
    check(f.parent(2) == 0 and f.parent(3) == 1, "leaves spread over the uppers")
    lanes = f.lanes()
    # The 2-cube edges 0-2 and 1-3 join an upper switch and its own leaf and are dropped, lanes included:
    # each switch keeps one lateral NTB and its twin.
    check(f.dropped_lateral() == 4, "hypercube m8 r2 drops the two upper-leaf edges per socket")
    check(lanes[0] == 32 + 16 + 16 + 2 * 16 and lanes[2] == 32 + 16 + 2 * 16, "upper 96 lanes (one leaf below), leaf 80")
    f = gs.Space(32, 32, 1, 8, 16, 8, "spine")           # 16 per socket on one root port, 15 leaves under upper 0
    check(all(f.parent(i) == 0 for i in range(1, 16)), "one root port: every leaf under upper 0")
    lanes = f.lanes()
    check(lanes[0] == 8 + 16 + 15 * 16 + 8 and lanes[1] == 8 + 16 + 8, "upper 272, leaf 32 lanes with x8 NTB spine links")
    check(lanes[f.spine_id(0)] == 17 * 8 and f.rc == [34, 35], "spine 136 lanes (16 + twin), root complexes after the spines")
    f = gs.Space(32, 4, 2, 16, 8, 16, "global")
    check(f.counts()["ntb_cross"] == 4 and f.counts()["ntb_lateral"] == 2, "global over 4: 2 lateral, 4 cross links")
    check(gs.Space(32, 2, 1, 8, 16, 16, "twin").lanes() == {0: 16 * 8 + 16 + 16, 1: 16 * 8 + 16 + 16}, "twin m2: 160 lanes")
    check(gs.Space(32, 8, 16, 8, 8, 8, "tree").R == 4, "root ports capped at h")
    check(gs.Space(32, 8, 4, 8, 16, 16, "chordal").signature() == gs.Space(32, 8, 4, 8, 16, 16, "fullmesh").signature(),
          "chordal 4 and K4 share the link signature")
    check(gs.Space(32, 8, 4, 8, 16, 16, "ring").signature() != gs.Space(32, 8, 4, 8, 16, 16, "hypercube").signature(),
          "ring 4 and 2-cube differ as labelled graphs")
    for bad in ((32, 6, 1, 8, 16, 16, "ring"), (32, 8, 4, 4, 16, 16, "ring"), (33, 2, 1, 8, 16, 16, "tree")):
        try:
            gs.Space(*bad)
            check(False, "%s should be refused" % (bad,))
        except ValueError:
            pass

    # written files
    with tempfile.TemporaryDirectory() as tmp:
        gen = os.path.join(HERE, "gen_fabric_space.py")
        base = [sys.executable, gen, "--gpus", "32", "--gpu-width", "8", "--uplink-width", "16", "--ntb-width", "16", "-o", tmp]
        r = subprocess.run(base + ["--switches", "32", "--root-ports", "16", "--lateral", "fullmesh"], capture_output=True, text=True)
        check(r.returncode != 0 and "over the limit" in r.stdout + r.stderr, "K16 x16 per socket at m32 is refused over 256 lanes")
        r = subprocess.run(base + ["--switches", "8", "--root-ports", "2", "--lateral", "ring"], capture_output=True, text=True)
        check(r.returncode == 0, "ring m8 r2 written: " + r.stderr[-300:])
        info = json.loads(r.stdout.strip().splitlines()[-1]) if r.returncode == 0 else {}
        check(info.get("max_lanes") == 112 and info.get("cpu_lanes") == 64 and info.get("ntb_degree") == 3, "ring m8 r2 JSON lanes")
        topo = open(os.path.join(tmp, info["name"] + ".txt")).read().splitlines() if info else []
        routers = sorted(int(l.split()[1]) for l in topo if l.startswith("router") and l.split()[2] == "domain")
        nodes = sorted(int(l.split()[3]) for l in topo if l.startswith("router") and l.split()[2] == "node")
        check(routers == list(range(10)), "8 switches + 2 root complexes declared")
        check(nodes == list(range(33)), "GPUs 0..31 and the placeholder node 32")
        cfg = open(os.path.join(tmp, info["name"] + ".cfg")).read() if info else ""
        check("cross_last" in cfg and "cross_once" in cfg and "pcinet_domain_roots = {8,9}" in cfg, "NTB routing block")
        r = subprocess.run(base + ["--switches", "8", "--root-ports", "4", "--lateral", "tree"], capture_output=True, text=True)
        tcfg = open(os.path.join(tmp, "k32_m8_r4_w8_u16_l16_tree.cfg")).read() if r.returncode == 0 else ""
        check("cross_first" in tcfg and "cross_once" not in tcfg, "tree routing block")

        if os.path.exists(args.bin):
            vc0 = os.path.join(HERE, "vc0_config.py")
            cfg_path = os.path.join(tmp, info["name"] + ".cfg")
            vcfg = os.path.join(tmp, info["name"] + "_vc0.cfg")
            r = subprocess.run([sys.executable, vc0, cfg_path, "-o", vcfg], cwd=os.path.join(HERE, ".."), capture_output=True, text=True)
            check(r.returncode == 0, "vc0_config on the written config: " + r.stderr[-300:])
            trace = os.path.join(tmp, "a2a.trace")
            subprocess.run([sys.executable, os.path.join(HERE, "gen_collective.py"), "-n", "32", "-a", "alltoall", "-s", "8192", "-o", trace],
                           capture_output=True, text=True)
            r = subprocess.run([args.bin, vcfg, trace], capture_output=True, text=True, timeout=300)
            out = r.stdout + r.stderr
            check(r.returncode == 0 and "flows completed      992 / 992" in out and "acyclic" in out,
                  "ring m8 r2 one-TLP All-to-All runs, acyclic, 992 flows delivered:\n" + out[-600:])
        else:
            print("note: %s missing, simulator start check skipped" % args.bin)
    if FAILS:
        print("\n".join("FAIL: " + f for f in FAILS))
        sys.exit(1)
    print("test_gen_fabric_space: OK")


if __name__ == "__main__":
    main()
