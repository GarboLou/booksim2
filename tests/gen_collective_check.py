#!/usr/bin/env python3
# Copyright (c) 2026, Jiaqi Lou
"""Check the collective schedules that utils/gen_collective.py emits.

For ring, binomial tree (tree) and NCCL's double binary tree (dbtree), at
2..32 ranks:

  1. Every dependency names an earlier flow, so the schedule is acyclic.
  2. All three move 2(N-1) x S bytes in total.
  3. Per-rank send volume: 2(N-1)S/N on the ring, at most 2S with dbtree,
     log2(N) x S at the root of the binomial tree.
  4. Data reaches everyone through the dependency edges.
  5. nccl_btree matches NCCL's shape: rank 0 is the root, parent and child
     pointers agree, the tree spans all ranks, and with an even count no rank
     has two children in both trees.
  6. --order relabels ranks without changing volumes or dependencies.
  7. In the ring passes (ring, allgather, reducescatter) every flow after the
     first step waits for the previous step's chunk into its rank (after) and
     its rank's own previous send (after_sent).
  8. alltoall_skewed: skew 1 with one iteration is the plain alltoall; the
     hottest receiver takes skew times the mean receive; iteration k+1 waits
     for the rank's own flows of iteration k; the seed fixes the trace.
  9. alltoall moves N(N-1) blocks of S/N under each schedule (concurrent,
     chain, rounds), with the dependencies that schedule defines.

    tests/gen_collective_check.py
"""

import math
import os
import subprocess
import sys

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
GEN = os.path.join(ROOT, "utils", "gen_collective.py")
sys.path.insert(0, os.path.join(ROOT, "utils"))
import gen_collective as gc  # noqa: E402
import trace_io  # noqa: E402


def generate(algo, n, size, extra=()):
    """{flow id: (src, dst, bytes, after, after_sent)} of the trace the generator prints."""
    out = subprocess.run([sys.executable, GEN, "-n", str(n), "-a", algo, "-s", str(size)]
                         + list(extra), capture_output=True, text=True, check=True)
    flows = {}
    for line in out.stdout.splitlines():
        f = trace_io.parse_line(line)
        if f is not None:
            flows[f.id] = (f.src, f.dst, f.bytes, f.after, f.after_sent)
    return flows


def reaches_all(flows, n):
    """True when every rank's data reaches every rank, through dependencies or
    through later sends by a rank that received it."""
    by_dst = {}
    for fid, (src, dst, nbytes, after, after_sent) in flows.items():
        by_dst.setdefault(dst, []).append(fid)
    # knows[fid] = set of ranks whose data the flow may carry
    knows = {}
    for fid in sorted(flows):
        src, dst, nbytes, after, after_sent = flows[fid]
        k = {src}
        for a in after:
            k |= knows[a]
        # anything the source received before this flow could be folded in
        for prev in by_dst.get(src, []):
            if prev < fid:
                k |= knows[prev]
        knows[fid] = k
    for r in range(n):
        last = max(by_dst.get(r, [-1]))
        if last < 0:
            return False
        have = {r}
        for fid in by_dst[r]:
            have |= knows[fid]
        if have != set(range(n)):
            return False
    return True


def main():
    fails = []
    size = 1 << 20
    for n in (2, 3, 4, 5, 8, 16, 32):
        for algo in ("ring", "tree", "dbtree"):
            flows = generate(algo, n, size)
            for fid, (src, dst, nbytes, after, after_sent) in flows.items():
                if any(a >= fid or a not in flows for a in after + after_sent):
                    fails.append("%s n=%d: flow %d depends on a later or missing flow" % (algo, n, fid))
                    break
                if src == dst or nbytes <= 0:
                    fails.append("%s n=%d: degenerate flow %d" % (algo, n, fid))
            total = sum(f[2] for f in flows.values())
            sent = [0] * n
            for src, dst, nbytes, after, after_sent in flows.values():
                sent[src] += nbytes
            # in step k ring rank i sends chunk (i - k) mod N: over 2(N-1)
            # steps every chunk twice, except the two after its own once
            if algo == "ring":
                c = gc._split(size, n)
                want = [2 * size - c[(i + 1) % n] - c[(i + 2) % n] for i in range(n)]
                if sent != want:
                    fails.append("ring n=%d: per-rank bytes %s, want %s" % (n, sent, want))
            elif algo == "dbtree":
                if max(sent) > 2 * size:
                    fails.append("dbtree n=%d: a rank sends %d, more than 2 x S" % (n, max(sent)))
                if n >= 4 and n % 2 == 0 and max(sent) < 2 * size - 2 * n:
                    fails.append("dbtree n=%d: busiest rank sends %d, expected about 2 x S" % (n, max(sent)))
            elif n & (n - 1) == 0:
                if sent[0] != int(math.log2(n)) * size:
                    fails.append("tree n=%d: root sends %d, want log2(N) x S" % (n, sent[0]))
            # an AllReduce moves 2(N-1) x S whatever the algorithm, to the byte
            want_total = 2 * (n - 1) * size
            if total != want_total:
                fails.append("%s n=%d: total bytes %d, want %d" % (algo, n, total, want_total))
            if not reaches_all(flows, n):
                fails.append("%s n=%d: some rank's data does not reach every rank" % (algo, n))
            # flows without a dependency: the ring's first sends (one per rank), the binomial
            # tree's first reduce level (N/2), the leaves' first chunk in each binary tree
            free = sum(1 for f in flows.values() if not f[3] and not f[4])
            if algo == "ring":
                want_free = n
            elif algo == "tree":
                want_free = n // 2
            else:
                want_free = sum(1 for tr in gc.nccl_double_btree(n) for r in range(n)
                                if not tr[r][1] and tr[r][0] >= 0)
            if free != want_free:
                fails.append("%s n=%d: %d flows start unconditionally, want %d" % (algo, n, free, want_free))
            print("%-7s n=%2d: %4d flows, total %d B, per-rank max %d B, %s"
                  % (algo, n, len(flows), total, max(sent),
                     "reaches all" if reaches_all(flows, n) else "INCOMPLETE"))

    # tree shape
    for n in (2, 3, 4, 7, 8, 16, 32):
        t1, t2 = gc.nccl_double_btree(n)
        for name, t in (("tree1", t1), ("tree2", t2)):
            roots = [r for r in range(n) if t[r][0] < 0]
            if len(roots) != 1:
                fails.append("%s n=%d: %d roots" % (name, n, len(roots)))
                continue
            for r in range(n):
                p, ch = t[r]
                if p >= 0 and r not in t[p][1]:
                    fails.append("%s n=%d: rank %d's parent %d does not list it" % (name, n, r, p))
                for c in ch:
                    if t[c][0] != r:
                        fails.append("%s n=%d: child %d of %d points to %d" % (name, n, c, r, t[c][0]))
                if len(ch) > 2:
                    fails.append("%s n=%d: rank %d has %d children" % (name, n, r, len(ch)))
            seen = set()
            stack = [roots[0]]
            while stack:
                r = stack.pop()
                if r in seen:
                    fails.append("%s n=%d: cycle at %d" % (name, n, r))
                    break
                seen.add(r)
                stack.extend(t[r][1])
            if seen != set(range(n)):
                fails.append("%s n=%d: tree spans %d of %d ranks" % (name, n, len(seen), n))
        if t1[0][0] != -1:
            fails.append("tree1 n=%d: root is %d, want 0" % (n, [r for r in range(n) if t1[r][0] < 0]))
        if n % 2 == 0:
            both = [r for r in range(n) if len(t1[r][1]) == 2 and len(t2[r][1]) == 2]
            if both:
                fails.append("n=%d: ranks %s have two children in both trees" % (n, both))

    # placement relabels only
    order = "0,8,1,9,2,10,3,11,4,12,5,13,6,14,7,15"
    for algo in ("ring", "tree", "dbtree"):
        a = generate(algo, 16, size)
        b = generate(algo, 16, size, ["--order", order])
        perm = [int(x) for x in order.split(",")]
        if len(a) != len(b):
            fails.append("%s: --order changed the flow count" % algo)
            continue
        for fid in a:
            sa, da, ba, aa, sa2 = a[fid]
            sb, db, bb, ab, sb2 = b[fid]
            if (perm[sa], perm[da], ba, aa, sa2) != (sb, db, bb, ab, sb2):
                fails.append("%s: --order changed flow %d beyond relabelling" % (algo, fid))
                break

    # ring passes: one send in flight per rank
    for n in (2, 3, 4, 8, 32):
        for algo, steps in (("ring", 2 * (n - 1)), ("allgather", n - 1), ("reducescatter", n - 1)):
            flows = generate(algo, n, size)
            if len(flows) != steps * n:
                fails.append("%s n=%d: %d flows, want %d" % (algo, n, len(flows), steps * n))
                continue
            ids = sorted(flows)
            for k in range(1, steps):
                for f in ids[k * n:(k + 1) * n]:
                    src, dst, nbytes, after, after_sent = flows[f]
                    prev = ids[(k - 1) * n:k * n]
                    want_in = [g for g in prev if flows[g][1] == src]
                    want_out = [g for g in prev if flows[g][0] == src]
                    if after != want_in or after_sent != want_out:
                        fails.append("%s n=%d: flow %d waits for %s / sent %s, want %s / %s (chunk in, own send)"
                                     % (algo, n, f, after, after_sent, want_in, want_out))
                        break
            if algo != "ring":
                total = sum(f[2] for f in flows.values())
                if total != (n - 1) * size:
                    fails.append("%s n=%d: total bytes %d, want %d" % (algo, n, total, (n - 1) * size))
            print("%-13s n=%2d: %4d flows, two dependencies per flow after step 0" % (algo, n, len(flows)))

    # a payload the rank count does not divide: no byte is dropped
    for n, odd in ((8, 15), (6, 1 << 20), (3, 1000), (5, 4099)):
        for algo, factor in (("ring", 2), ("tree", 2), ("dbtree", 2), ("allgather", 1),
                             ("reducescatter", 1), ("alltoall", 1)):
            total = sum(f[2] for f in generate(algo, n, odd).values())
            if total != factor * (n - 1) * odd:
                fails.append("%s n=%d S=%d: total bytes %d, want %d" % (algo, n, odd, total, factor * (n - 1) * odd))
    print("remainders: every algorithm moves its full payload when N does not divide S")

    # hier_ring: a broadcast waits for the reduction. With one group there is
    # no leader ring, and the leader's broadcast waits for its group's sends.
    one = generate("hier_ring", 4, size, ["-g", "4"])
    reduce_ids = sorted(f for f, v in one.items() if v[1] == 0)
    for f, (src, dst, nbytes, after, after_sent) in one.items():
        if src == 0 and sorted(after) != reduce_ids:
            fails.append("hier_ring one group: broadcast %d waits for %s, want the reductions %s" % (f, after, reduce_ids))
    two = generate("hier_ring", 8, size, ["-g", "4"])
    if not reaches_all(two, 8) or not reaches_all(one, 4):
        fails.append("hier_ring: some rank's data does not reach every rank")
    if any(not after for f, (src, dst, nbytes, after, after_sent) in two.items() if f >= 6 and src in (0, 4) and dst not in (0, 4)):
        fails.append("hier_ring two groups: a broadcast does not wait for the leader ring")
    # hier_ring volumes: every non-leader sends its whole buffer and gets a
    # whole buffer back; the leaders add a ring AllReduce over S
    for n, grp, s_ in ((8, 4, 1024), (16, 4, 1 << 20), (4, 4, 4096), (12, 4, 1000), (6, 4, 999)):
        flows = generate("hier_ring", n, s_, ["-g", str(grp)])
        leaders = set(range(0, n, grp))
        sent = [0] * n
        recv = [0] * n
        for src, dst, nbytes, after, after_sent in flows.values():
            sent[src] += nbytes
            recv[dst] += nbytes
        for r in range(n):
            if r not in leaders and (sent[r] != s_ or recv[r] != s_):
                fails.append("hier_ring n=%d: rank %d sends %d and receives %d, want S = %d both ways"
                             % (n, r, sent[r], recv[r], s_))
        # every leader-ring step waits for the sending leader's own group:
        # its partial sum is in everything it sends
        for f, (src, dst, nbytes, after, after_sent) in flows.items():
            if src in leaders and dst in leaders:
                own = [c for c, v in flows.items() if v[1] == src and v[0] not in leaders]
                if not set(own) <= set(after):
                    fails.append("hier_ring n=%d: leader %d's ring send %d waits for %s, not for its group's "
                                 "contributions %s" % (n, src, f, after, own))
                    break
        g_ = n - len(leaders)
        want = 2 * g_ * s_ + 2 * (len(leaders) - 1) * s_
        if sum(sent) != want:
            fails.append("hier_ring n=%d S=%d: total bytes %d, want %d" % (n, s_, sum(sent), want))
    print("hier_ring: ring steps and broadcasts wait for the reductions; every rank sends S and gets S back")

    # all-to-all schedules
    for n in (2, 3, 4, 8, 16, 32):
        for sched in ("concurrent", "chain", "rounds"):
            flows = generate("alltoall", n, size, ["--a2a-sched", sched])
            block = gc._split(size, n)      # block j goes to rank j
            sent = [0] * n
            recv = [0] * n
            for src, dst, nbytes, after, after_sent in flows.values():
                sent[src] += nbytes
                recv[dst] += nbytes
            if len(flows) != n * (n - 1) or any(f[2] != block[f[1]] for f in flows.values()):
                fails.append("alltoall %s n=%d: want %d flows, block j to rank j" % (sched, n, n * (n - 1)))
            if sent != [size - block[i] for i in range(n)] or recv != [(n - 1) * block[j] for j in range(n)]:
                fails.append("alltoall %s n=%d: a rank does not send S less its own block" % (sched, n))
            pairs = set((f[0], f[1]) for f in flows.values())
            if len(pairs) != n * (n - 1):
                fails.append("alltoall %s n=%d: a pair is served twice or not at all" % (sched, n))
            # step k is flows k*n .. k*n+n-1 in emission order
            ids = sorted(flows)
            steps = [ids[k * n:(k + 1) * n] for k in range(n - 1)]
            for k, step in enumerate(steps):
                if sorted(flows[f][0] for f in step) != list(range(n)) or \
                        sorted(flows[f][1] for f in step) != list(range(n)):
                    fails.append("alltoall %s n=%d: step %d is not a permutation" % (sched, n, k))
                    break
                for f in step:
                    after = flows[f][3]
                    if sched == "concurrent" and after:
                        fails.append("alltoall concurrent n=%d: flow %d has a dependency" % (n, f))
                    elif sched == "rounds" and sorted(after) != (steps[k - 1] if k else []):
                        fails.append("alltoall rounds n=%d: flow %d does not wait for the whole previous step" % (n, f))
                    elif sched == "chain":
                        want = [g for g in (steps[k - 1] if k else []) if flows[g][0] == flows[f][0]]
                        if sorted(after) != want:
                            fails.append("alltoall chain n=%d: flow %d does not wait for its rank's previous flow" % (n, f))
            print("alltoall %-10s n=%2d: %4d flows, %d B per block" % (sched, n, len(flows), block[-1]))

    # skewed, iterated all-to-all
    plain = generate("alltoall", 8, size)
    skew1 = generate("alltoall_skewed", 8, size, ["--a2a-skew", "1", "--iterations", "1"])
    if [(v[0], v[1], v[2]) for v in plain.values()] != [(v[0], v[1], v[2]) for v in skew1.values()]:
        fails.append("alltoall_skewed skew 1 differs from alltoall")
    for n, skew in ((8, 2.0), (16, 4.0), (32, 8.0)):
        its = 3
        a = generate("alltoall_skewed", n, size, ["--a2a-skew", str(skew), "--iterations", str(its), "--seed", "5"])
        b = generate("alltoall_skewed", n, size, ["--a2a-skew", str(skew), "--iterations", str(its), "--seed", "5"])
        c = generate("alltoall_skewed", n, size, ["--a2a-skew", str(skew), "--iterations", str(its), "--seed", "6"])
        if a != b:
            fails.append("alltoall_skewed n=%d: same seed gives a different trace" % n)
        if [v[2] for v in a.values()] == [v[2] for v in c.values()]:
            fails.append("alltoall_skewed n=%d: a different seed gives the same sizes" % n)
        per = n * (n - 1)
        if len(a) != its * per:
            fails.append("alltoall_skewed n=%d: %d flows, want %d" % (n, len(a), its * per))
            continue
        ids = sorted(a)
        for k in range(its):
            blk = ids[k * per:(k + 1) * per]
            recv = [0] * n
            sent = [0] * n
            for f in blk:
                src, dst, nbytes, after, after_sent = a[f]
                recv[dst] += nbytes
                sent[src] += nbytes
            mean = sum(recv) / n
            if abs(max(recv) / mean - skew) > 0.02 * skew:
                fails.append("alltoall_skewed n=%d it=%d: max/mean receive %.3f, want %.1f" % (n, k, max(recv) / mean, skew))
            # sender i dispatches S over N experts and keeps its own share: it
            # sends S - S w_i, and the receiver of the hot expert gets (N-1) S w_hot
            if any(abs(sent[i] + recv[i] / (n - 1) - size) > n for i in range(n)):
                fails.append("alltoall_skewed n=%d it=%d: sent + own share != S" % (n, k))
            if k:
                prevblk = set(ids[(k - 1) * per:k * per])
                for f in blk:
                    src = a[f][0]
                    want = sorted(g for g in prevblk if a[g][0] == src or a[g][1] == src)
                    if sorted(a[f][3]) != want:
                        fails.append("alltoall_skewed n=%d it=%d: flow %d waits for %d flows, want its rank's %d" % (n, k, f, len(a[f][3]), len(want)))
                        break
            else:
                if any(a[f][3] for f in blk):
                    fails.append("alltoall_skewed n=%d: iteration 0 has dependencies" % n)
        print("alltoall_skewed n=%2d skew %g: %d iterations, %d flows, max/mean receive %.2f" % (n, skew, its, len(a), max(recv) / mean))

    for f in fails:
        print("FAIL: " + f)
    if fails:
        sys.exit(1)
    print("OK")


if __name__ == "__main__":
    main()
