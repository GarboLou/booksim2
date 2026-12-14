#!/usr/bin/env python3
# Copyright (c) 2026, Jiaqi Lou
"""utils/gen_two_socket.py, end to end through booksim_flowtest:

  1. At 8 GPUs with one root port per socket it writes the same topology
     lines as utils/gen_dual_socket.py for plain, NTB and mesh, placements
     A and B.
  2. 16 and 32 GPUs with Gen4 x8 GPU ports, an x16 fabric and 100 ns per
     switch: GPU ports at cpf 4, fabric links at cpf 2, UPI at cpf 1, and the
     expected number of one-way links for each NTB set.
  3. Routes, from the switches one TLP crosses (RCs count), with UPI only,
     top NTBs, the mesh and the intra-socket ring.
  4. Bandwidth: one switch-local flow runs at 12.8 B/cycle under Gen4 x8;
     flows over NTBs of different columns do not slow each other; four x8
     flows over one x16 NTB take twice as long as one.
  5. --switch-latency and --tiebreak land in the .cfg; bad combinations are
     refused.
  6. --updown: the ring fabrics have a cyclic min dependency graph without it
     and an acyclic one with it, rooted at RC0; routes stay on the ring where
     up*/down* allows.
  7. cross_last: acyclic on the tree and mesh fabrics; cross-socket flows
     from lower switches spread over two uplinks instead of sharing one.
  8. cross_once: acyclic on the ring, full-mesh and bipartite fabrics, rooted
     at RC0 and RC1; routes use the NTB loops where the rule allows.
  9. Torus and star fabrics are acyclic under cross_once; routes use the
     spine between lower switches and between sockets, and the RC toward a
     top switch.
 10. The lane budget: a fabric within 100 lanes per switch passes, one above
     it warns.

    tests/gen_two_socket_check.py --bin src/tools/booksim_flowtest
"""

import argparse
import os
import subprocess
import sys
import tempfile

from flowtest_util import ROOT, flowtest, link_cpfs, stat

GEN = os.path.join(ROOT, "utils", "gen_two_socket.py")
OLD = os.path.join(ROOT, "utils", "gen_dual_socket.py")


def run_gen(tmp, name, extra, gen=GEN, expect_ok=True):
    cmd = [sys.executable, gen, "-o", tmp, "--name", name] + extra
    out = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True)
    if expect_ok and out.returncode != 0:
        sys.exit("FAIL: %s\n%s%s" % (" ".join(cmd), out.stdout, out.stderr))
    return out


def gen(tmp, name, extra):
    run_gen(tmp, name, extra)
    return os.path.join(tmp, name + ".cfg")


def topo_lines(path):
    with open(path) as f:
        return sorted(l.strip() for l in f if l.strip() and not l.startswith("#"))


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", required=True)
    ap.add_argument("--timeout", type=int, default=300)
    args = ap.parse_args()
    args.bin = os.path.abspath(args.bin)
    fails = []

    def check(ok, what):
        print("%s %s" % ("ok  " if ok else "FAIL", what))
        if not ok:
            fails.append(what)

    # routes weigh 100 ns per switch, so the intra-socket NTB ring wins
    cal = ["--gen", "4", "--width", "8", "--fabric-width", "16", "--switch-latency", "100"]
    with tempfile.TemporaryDirectory() as tmp:
        # 1. same topology as gen_dual_socket.py at 8 GPUs
        same_vals = ["--upi-cpf", "1", "--upi-lat", "30", "--rc-lat", "2", "--ntb-lat", "20"]
        for pl in ("A", "B"):
            for old_flags, ntb in ((["--switches", "4"], "none"), (["--switches", "4", "--ntb"], "top"),
                                   (["--switches", "4", "--mesh"], "mesh")):
                a = "old_%s_%s" % (pl, ntb)
                b = "new_%s_%s" % (pl, ntb)
                run_gen(tmp, a, old_flags + ["--placement", pl] + same_vals + cal[:6], gen=OLD)
                run_gen(tmp, b, ["--gpus", "8", "--root-ports", "1", "--placement", pl, "--ntb", ntb]
                        + same_vals + cal)
                la, lb = topo_lines(os.path.join(tmp, a + ".txt")), topo_lines(os.path.join(tmp, b + ".txt"))
                check(la == lb, "8 GPUs, placement %s, ntb %s: same lines as gen_dual_socket (%d)"
                      % (pl, ntb, len(la)))

        # 2. link rates and counts at 16 and 32 GPUs
        cfgs = {}
        for n, r in ((16, 2), (32, 4)):
            for ntb, ring in (("none", False), ("top", False), ("mesh", False), ("mesh", True)):
                key = (n, ntb, ring)
                flags = ["--gpus", str(n), "--root-ports", str(r), "--ntb", ntb] + cal
                if ring:
                    flags.append("--intra-ring")
                cfgs[key] = gen(tmp, "ts%d_%s%s" % (n, ntb, "_ring" if ring else ""), flags)
                cpf = link_cpfs(flowtest(args, tmp, cfgs[key], [(0, 1, 256)]))
                n_sw = 4 * r
                upi = {(n_sw, n_sw + 1), (n_sw + 1, n_sw)}
                gpu_ports = {k: v for k, v in cpf.items() if k[0] == "n"}
                fabric = {k: v for k, v in cpf.items() if k[0] != "n" and k not in upi}
                # one-way links: 2r root ports + 2r lower links, + r top NTBs, + r lower NTBs,
                # + ring links: 2 sockets x (r-1 or r when the ring closes)
                want = 4 * r + (r if ntb in ("top", "mesh") else 0) + (r if ntb == "mesh" else 0)
                if ring:
                    want += 2 * (r if r > 2 else r - 1)
                check(len(gpu_ports) == n + 1 and set(gpu_ports.values()) == {4},
                      "%d GPUs %s%s: %d GPU ports at cpf 4" % (n, ntb, " ring" if ring else "", len(gpu_ports)))
                check(len(fabric) == 2 * want and set(fabric.values()) == {2}
                      and cpf.get((n_sw, n_sw + 1)) == 1,
                      "%d GPUs %s%s: %d one-way fabric links at cpf 2, UPI at cpf 1 (want %d)"
                      % (n, ntb, " ring" if ring else "", len(fabric), 2 * want))

        # 3. routes
        def hops(key, s, d):
            return stat(flowtest(args, tmp, cfgs[key], [(s, d, 256)]), "tlp_switches_mean")

        for (s, d), want in {(0, 8): {"none": 4, "top": 2, "mesh": 2},
                             (2, 10): {"none": 6, "top": 4, "mesh": 2},
                             (2, 6): {"none": 5, "top": 5, "mesh": 5}}.items():
            for ntb, w in want.items():
                h = hops((16, ntb, False), s, d)
                check(h == w, "16 GPUs %s: G%d -> G%d crosses %g switches (want %d)" % (ntb, s, d, h, w))
        h = hops((16, "mesh", True), 2, 6)
        check(h == 2, "16 GPUs mesh + ring: G2 -> G6 crosses %g switches (want 2)" % h)
        h = hops((32, "mesh", True), 2, 14)
        check(h == 2, "32 GPUs mesh + ring: G2 -> G14 closes the ring, %g switches (want 2)" % h)
        h = hops((32, "mesh", False), 2, 14)
        check(h == 5, "32 GPUs mesh, no ring: G2 -> G14 goes through the RC, %g switches (want 5)" % h)

        # 4. bandwidth
        mib = 1 << 20
        t1 = stat(flowtest(args, tmp, cfgs[(32, "mesh", False)], [(0, 1, mib)]), "makespan")
        check(abs(mib / t1 - 12.8) < 0.2, "32 GPUs: one flow on a switch runs at %.2f B/cycle (want 12.8)" % (mib / t1))
        # top NTB of column 0 is T(0,0)-T(1,0): G0 -> G16; column 1 is T(0,1)-T(1,1): G4 -> G20
        t2 = stat(flowtest(args, tmp, cfgs[(32, "top", False)], [(0, 16, mib), (4, 20, mib)]), "makespan")
        check(abs(t2 - t1) < 0.02 * t1, "32 GPUs top NTBs: two flows on different columns take %.0f (one: %.0f)" % (t2, t1))
        # an x16 NTB carries two x8 flows; four on one column halve, four over two columns do not
        same = [(0, 16, mib), (1, 17, mib), (2, 18, mib), (3, 19, mib)]
        split = [(0, 16, mib), (1, 17, mib), (4, 20, mib), (5, 21, mib)]
        t3 = stat(flowtest(args, tmp, cfgs[(32, "top", False)], same), "makespan")
        t4 = stat(flowtest(args, tmp, cfgs[(32, "top", False)], split), "makespan")
        check(abs(t3 - 2 * t1) < 0.1 * t1, "32 GPUs top NTBs: four flows on one column take %.0f, about twice one (%.0f)" % (t3, t1))
        check(abs(t4 - t1) < 0.05 * t1, "32 GPUs top NTBs: four flows over two columns take %.0f (one: %.0f)" % (t4, t1))

        # 5. cfg keys and refusals
        cfg = gen(tmp, "keys", ["--gpus", "16", "--root-ports", "2", "--switch-latency", "100",
                                "--tiebreak", "cross_first"])
        text = open(cfg).read()
        check("pcinet_switch_latency = 100;" in text and "pcinet_min_tiebreak = cross_first;" in text,
              "--switch-latency and --tiebreak are written into the .cfg")
        bad = [["--gpus", "9", "--root-ports", "1"],
               ["--gpus", "12", "--root-ports", "2"],
               ["--gpus", "16", "--root-ports", "2", "--placement", "A", "--no-lower"],
               ["--gpus", "8", "--root-ports", "1", "--intra-ring"],
               ["--gpus", "8", "--root-ports", "1", "--ntb", "mesh", "--no-lower"],
               ["--gpus", "8", "--root-ports", "1", "--gpu-switches", "0,1,2"],
               ["--gpus", "8", "--root-ports", "1", "--gen", "4"]]
        for flags in bad:
            out = run_gen(tmp, "bad", flags, expect_ok=False)
            check(out.returncode != 0, "refused: %s" % " ".join(flags))

        # 6. up*/down*: the ring fabrics are cyclic under plain min and acyclic under the filter
        for n, r in ((16, 2), (32, 4)):
            plain = cfgs[(n, "mesh", True)]
            ud = gen(tmp, "ts%d_ring_ud" % n, ["--gpus", str(n), "--root-ports", str(r), "--ntb", "mesh",
                                              "--intra-ring", "--updown"] + cal)
            out_plain = flowtest(args, tmp, plain, [(0, 1, 256)], overrides=["pcinet_deadlock_avoidance=none"])
            out_ud = flowtest(args, tmp, ud, [(0, 1, 256)])
            check("graph is CYCLIC" in out_plain and "graph is acyclic" in out_ud,
                  "%d GPUs mesh + ring: cyclic under min, acyclic with --updown" % n)
            check("pcinet_updown_root = %d" % (4 * r) in open(ud).read(), "%d GPUs: --updown roots at RC0 (router %d)" % (n, 4 * r))
            cfgs[(n, "ring_ud", True)] = ud
        # socket 0's lowers L(0,0)=8 .. L(0,3)=14 ring in id order: G2 (L00) -> G6 (L01) descends along the ring
        h = hops((32, "ring_ud", True), 2, 6)
        check(h == 2, "32 GPUs ring + updown: G2 -> G6 stays on the ring, %g switches (want 2)" % h)
        # G14 (L03) -> G2 (L00): the closing link L03 -> L00 is an up hop, allowed
        h = hops((32, "ring_ud", True), 14, 2)
        check(h == 2, "32 GPUs ring + updown: G14 -> G2 takes the closing link, %g switches (want 2)" % h)
        # G2 (L00) -> G14 (L03): the closing link descends 8 -> 14, allowed too
        h = hops((32, "ring_ud", True), 2, 14)
        check(h == 2, "32 GPUs ring + updown: G2 -> G14 takes the closing link, %g switches (want 2)" % h)

        # 7. cross_last: acyclic on the tree and mesh fabrics, and cross-socket traffic from a lower
        # switch climbs in its own socket instead of crossing low and climbing in the far socket
        for n, ntb in ((16, "top"), (16, "mesh"), (32, "top"), (32, "mesh")):
            out = flowtest(args, tmp, cfgs[(n, ntb, False)], [(0, 1, 256)],
                           overrides=["pcinet_min_tiebreak=cross_last"])
            check("graph is acyclic" in out, "%d GPUs %s: acyclic under cross_last" % (n, ntb))
        # Under cross_first G2 -> G14 and G3 -> G15 cross low, then climb L(1,0) -> T(1,0) together with
        # G10 -> G12 and G11 -> G13: four x8 flows on one x16 link. Under cross_last they climb in socket 0.
        four = [(2, 14, mib), (3, 15, mib), (10, 12, mib), (11, 13, mib)]
        alone = stat(flowtest(args, tmp, cfgs[(16, "mesh", False)], four[:1]), "makespan")
        t_cf = stat(flowtest(args, tmp, cfgs[(16, "mesh", False)], four), "makespan")
        t_cl = stat(flowtest(args, tmp, cfgs[(16, "mesh", False)], four,
                             overrides=["pcinet_min_tiebreak=cross_last"]), "makespan")
        check(abs(t_cf - 2 * alone) < 0.1 * alone,
              "16 GPUs mesh, cross_first: four cross-socket flows share the far uplink, %.0f (alone %.0f)" % (t_cf, alone))
        check(abs(t_cl - alone) < 0.05 * alone,
              "16 GPUs mesh, cross_last: the same four flows take %.0f (alone %.0f)" % (t_cl, alone))

        # 8. cross_once: deadlock-free on every fabric with NTB loops, including the ring, the full
        # intra-socket mesh and the bipartite lower NTBs; routes use the loops where the rule allows
        co = {}
        for n, r, ntb, intra in ((16, 2, "mesh", "ring"), (16, 2, "bipartite", "none"),
                                 (32, 4, "mesh", "ring"), (32, 4, "mesh", "full"), (32, 4, "bipartite", "none")):
            key = (n, ntb, intra)
            co[key] = gen(tmp, "co%d_%s_%s" % (n, ntb, intra),
                          ["--gpus", str(n), "--root-ports", str(r), "--ntb", ntb, "--intra", intra,
                           "--tiebreak", "cross_last", "--route-filter", "cross_once"] + cal)
            out = flowtest(args, tmp, co[key], [(0, 1, 256)])
            check("graph is acyclic" in out and "socket roots: domain 0 -> router %d domain 1 -> router %d" % (4 * r, 4 * r + 1) in out,
                  "%d GPUs %s + intra %s: acyclic under cross_once, rooted at RC0 and RC1" % (n, ntb, intra))
        cfgs[(32, "ring_co", True)] = co[(32, "mesh", "ring")]
        cfgs[(32, "bip_co", False)] = co[(32, "bipartite", "none")]
        cfgs[(32, "full_co", False)] = co[(32, "mesh", "full")]
        h = hops((32, "ring_co", True), 2, 6)
        check(h == 2, "32 GPUs ring + cross_once: G2 -> G6 stays on the ring, %g switches (want 2)" % h)
        h = hops((32, "ring_co", True), 14, 2)
        check(h == 2, "32 GPUs ring + cross_once: G14 -> G2 takes the closing link, %g switches (want 2)" % h)
        h = hops((32, "ring_co", True), 2, 10)
        check(h == 3, "32 GPUs ring + cross_once: G2 -> G10 goes 8 -> 10 -> 12 along the ring, %g switches (want 3)" % h)
        h = hops((32, "ring_co", True), 2, 22)
        check(h == 3, "32 GPUs ring + cross_once: G2 -> G22 (L(1,1)) rides the ring then crosses, %g switches (want 3)" % h)
        h = hops((32, "bip_co", False), 2, 30)
        check(h == 2, "32 GPUs bipartite + cross_once: G2 -> G30 (L(1,3)) takes its own NTB, %g switches (want 2)" % h)
        h = hops((32, "bip_co", False), 2, 28)
        check(h == 5, "32 GPUs bipartite + cross_once: G2 -> G28 (T(1,3)) climbs and crosses at the top, %g switches (want 5)" % h)
        h = hops((32, "full_co", False), 2, 14)
        check(h == 2, "32 GPUs full intra mesh + cross_once: G2 -> G14 is one NTB hop, %g switches (want 2)" % h)
        # the cross_first funnel of check 7 does not exist under cross_once either
        t_co = stat(flowtest(args, tmp, co[(16, "mesh", "ring")], four), "makespan")
        check(abs(t_co - alone) < 0.05 * alone,
              "16 GPUs mesh + ring, cross_once: the four cross-socket flows take %.0f (alone %.0f)" % (t_co, alone))

        # 9. torus and star: acyclic under cross_once; a spine route climbs to the spine and descends
        for n, r, extra, name in ((32, 4, ["--ntb", "mesh", "--intra", "ring", "--top-ring"], "torus"),
                                  (32, 4, ["--ntb", "top", "--spine"], "star"),
                                  (16, 2, ["--ntb", "mesh", "--intra", "ring", "--spine"], "ring + star")):
            cfg = gen(tmp, "x%d_%s" % (n, name.replace(" + ", "_")),
                      ["--gpus", str(n), "--root-ports", str(r), "--tiebreak", "cross_last", "--route-filter", "cross_once"] + extra + cal)
            out = flowtest(args, tmp, cfg, [(0, 1, 256)])
            check("graph is acyclic" in out, "%d GPUs %s: acyclic under cross_once" % (n, name))
            cfgs[(n, name, False)] = cfg
        h = hops((32, "star", False), 2, 6)
        check(h == 3, "32 GPUs star: G2 -> G6 (L(0,0) -> L(0,1)) goes over the spine, %g switches (want 3)" % h)
        h = hops((32, "star", False), 2, 22)
        check(h == 4, "32 GPUs star: G2 -> G22 (L(1,1)) goes spine to spine, %g switches (want 4)" % h)
        h = hops((32, "star", False), 2, 4)
        check(h == 4, "32 GPUs star: G2 -> G4 (T(0,1)) climbs through the RC, not the spine, %g switches (want 4)" % h)
        h = hops((32, "torus", False), 0, 12)
        check(h == 2, "32 GPUs torus: G0 -> G12 (T(0,0) -> T(0,3)) takes the top ring's closing link, %g switches (want 2)" % h)

        # 10. lane budget
        out = run_gen(tmp, "lanes_ok", ["--gpus", "32", "--root-ports", "4", "--ntb", "mesh", "--intra-ring"] + cal)
        check("warning" not in out.stderr and "at most 80 of 100" in open(os.path.join(tmp, "lanes_ok.txt")).read(),
              "32 GPUs, mesh + ring at Gen4 x8 / x16 fabric: at most 80 lanes per switch")
        out = run_gen(tmp, "lanes_warn", ["--gpus", "32", "--root-ports", "2", "--no-lower", "--ntb", "top",
                                          "--intra-ring"] + cal)
        check("warning" in out.stderr, "32 GPUs on 4 switches warns about the lane budget")

    print("\n%d checks failed" % len(fails) if fails else "\nall checks passed")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
