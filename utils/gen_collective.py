#!/usr/bin/env python3
"""Generate collective communication schedules as booksim_flowtest traces.

The output is a dependency graph of point-to-point transfers. It covers the
textbook algorithms, for running booksim_flowtest without SimAI.

Trace line format (see src/tools/booksim_flowtest.cpp):
    <id> <src> <dst> <bytes> [after=<id>,...] [after_sent=<id>,...] [at=<ns>] [class=P|NP|Cpl]

`after` waits for the named flows to be received (a data dependency);
`after_sent` waits for them to have left their source (issue order inside one
sender). The ring passes (ring, allgather, reducescatter), the broadcast of
tree and both directions of dbtree use `after_sent` to keep one transfer in
flight per rank and direction, as one NCCL channel does. hier_ring, alltoall
and alltoall_skewed emit `after` only.
"""

import argparse
import sys

import trace_io


def _dep(flow_id):
    """Return [flow_id] when flow_id is not None, else None."""
    return None if flow_id is None else [flow_id]


def _ring_deps(prev, rank, dst):
    """What a ring step waits for, as (after, after_sent): the chunk the rank
    received last step and the rank's own last send (prev[dst])."""
    return _dep(prev.get(rank)), _dep(prev.get(dst))


def _split(total, parts):
    """`total` bytes as `parts` pieces that add up to it exactly: the first
    total % parts pieces are one byte longer."""
    q, r = divmod(total, parts)
    return [q + (1 if k < r else 0) for k in range(parts)]


class Trace:
    def __init__(self, perm=None):
        self.lines = []
        self.next_id = 0
        self.perm = perm  # perm[logical_rank] -> physical node id, or None

    def add(self, src, dst, nbytes, after=None, at=None, pcie_class=None, after_sent=None):
        if self.perm:
            src, dst = self.perm[src], self.perm[dst]
        if src == dst or nbytes <= 0:
            return None
        fid = self.next_id
        self.next_id += 1
        self.lines.append(trace_io.Flow(fid, src, dst, nbytes, after, at, pcie_class, after_sent).format())
        return fid

    def emit(self, out, header):
        trace_io.write_lines(out, self.lines, header)


def ring_allreduce(t, n, total_bytes):
    """Bandwidth-optimal ring: N-1 reduce-scatter steps then N-1 all-gather
    steps, each moving one 1/N chunk to the next rank. In step k rank i sends
    chunk (i - k) mod N, so every step moves the whole buffer to the byte."""
    r = list(range(n))
    m = len(r)
    if m < 2:
        return []
    chunks = _split(total_bytes, m)
    prev = {}                      # rank -> flow it must wait on
    last = []
    for step in range(2 * (m - 1)):
        cur = {}
        for i in range(m):
            src, dst = r[i], r[(i + 1) % m]
            # rank i forwards only after receiving from rank i-1 last step,
            # and after its own last send has been issued
            after, after_sent = _ring_deps(prev, r[i], dst)
            cur[dst] = t.add(src, dst, chunks[(i - step) % m], after=after, after_sent=after_sent)
        prev = cur
        last = [f for f in cur.values() if f is not None]
    return last


def hierarchical_ring_allreduce(t, n, total_bytes, group):
    """Two-level AllReduce: every rank sends its buffer S to its group's leader
    (the group's first rank), the leaders run a ring AllReduce over the
    partial sums in 1/L chunks, and each leader sends S back to its group."""
    groups = [list(range(g, min(g + group, n))) for g in range(0, n, group)]

    # phase 1: reduce within each group toward its leader
    ready = []
    for g in groups:
        leader = g[0]
        deps = [f for f in (t.add(m, leader, total_bytes) for m in g[1:])
                if f is not None]
        ready.append((leader, deps))

    # phase 2: ring all-reduce across the leaders
    leaders = [g[0] for g in groups]
    inter = []
    local = dict(ready)            # leader -> its group's contributions
    if len(leaders) > 1:
        chunks = _split(total_bytes, len(leaders))
        prev = {}                  # leader -> what it received in the previous step
        for step in range(2 * (len(leaders) - 1)):
            cur = {}
            for i in range(len(leaders)):
                src, dst = leaders[i], leaders[(i + 1) % len(leaders)]
                # A leader's partial sum is in everything it sends, so every
                # ring step waits for its group's contributions.
                dep = local[src] + prev.get(src, [])
                f = t.add(src, dst, chunks[(i - step) % len(leaders)], after=dep if dep else None)
                # a transfer that is not emitted hands its own wait on
                cur[dst] = [f] if f is not None else dep
            prev = cur
        inter = [f for v in prev.values() for f in v if f is not None]

    # phase 3: leaders send the result back once the leader ring is done; with
    # a single group the broadcast waits for the group's own reduction
    last = []
    for g in groups:
        leader = g[0]
        deps = inter if inter else local[leader]
        for m in g[1:]:
            f = t.add(leader, m, total_bytes, after=deps if deps else None)
            if f is not None:
                last.append(f)
    return last


def binomial_tree_allreduce(t, n, total_bytes):
    """Latency-optimal: binomial reduce to rank 0, then binomial broadcast.
    log2(N) steps each way, versus the ring's 2(N-1)."""
    # reduce
    done = {}
    dist = 1
    while dist < n:
        new = {}
        for i in range(0, n, dist * 2):
            partner = i + dist
            if partner < n:
                dep = [d for d in (done.get(i), done.get(partner))
                       if d is not None]
                new[i] = t.add(partner, i, total_bytes, after=dep if dep else None)
        done.update({k: v for k, v in new.items() if v is not None})
        dist *= 2
    root_dep = done.get(0)

    # broadcast: a sender serves its children one after another, farthest
    # subtree first, so its port carries one transfer at a time
    have = {0: root_dep}
    sent = {}
    last = []
    dist //= 2
    while dist >= 1:
        for i in range(0, n, dist * 2):
            partner = i + dist
            if partner < n and i in have:
                f = t.add(i, partner, total_bytes, after=_dep(have[i]),
                          after_sent=_dep(sent.get(i)))
                have[partner] = f
                if f is not None:
                    sent[i] = f
                    last.append(f)
        dist //= 2
    return last


def nccl_btree(n, rank):
    """NCCL's binary tree over ranks 0..n-1: rank 0 is the root and every other
    rank hangs off the rank that differs from it in its lowest set bit. Returns
    (parent, children) with parent -1 at the root. Mirrors ncclGetBtree."""
    bit = 1
    while bit < n:
        if bit & rank:
            break
        bit <<= 1
    if rank == 0:
        return -1, ([bit >> 1] if n > 1 else [])
    up = (rank ^ bit) | (bit << 1)
    if up >= n:
        up = rank ^ bit
    low = bit >> 1
    d0 = -1 if low == 0 else rank - low
    d1 = -1 if low == 0 else rank + low
    while d1 >= n:
        d1 = -1 if low == 0 else rank + low
        low >>= 1
    return up, [d for d in (d0, d1) if d >= 0]


def nccl_double_btree(n):
    """NCCL's two complementary binary trees (ncclGetDtree), each a dict
    rank -> (parent, children). With an even rank count the second tree mirrors
    the first, so an interior rank of one tree is a leaf in the other; with an
    odd count it is the first shifted by one rank."""
    t1 = {r: nccl_btree(n, r) for r in range(n)}
    if n % 2 == 0:
        def mirror(x):
            return -1 if x < 0 else n - 1 - x
        t2 = {}
        for r in range(n):
            p, ch = nccl_btree(n, n - 1 - r)
            t2[r] = (mirror(p), [mirror(c) for c in ch])
    else:
        def shift(x):
            return -1 if x < 0 else (x + 1) % n
        t2 = {}
        for r in range(n):
            p, ch = nccl_btree(n, (r - 1) % n)
            t2[r] = (shift(p), [shift(c) for c in ch])
    return [t1, t2]


def double_binary_tree_allreduce(t, n, total_bytes, chunks):
    """NCCL's tree AllReduce over two binary trees, each reducing half of the
    buffer up to its root and broadcasting the result back down, pipelined in
    `chunks` pieces per tree. A rank forwards a chunk once it has arrived from
    its children (up) or its parent (down) and its previous chunk on that link
    has left. Every rank sends at most 2 x S. The trees branch; NCCL's real
    intra-node tree is a chain of the ranks."""
    if n < 2:
        return []
    halves = _split(total_bytes, 2)            # an odd byte goes to the first tree
    chunks = max(1, min(chunks, halves[1]))
    last = []
    for tree, half in zip(nccl_double_btree(n), halves):
        pieces = _split(half, chunks)
        root = [r for r in range(n) if tree[r][0] < 0][0]
        # ranks ordered deepest first for the reduce, root first for the broadcast
        depth = {root: 0}
        order = [root]
        for r in order:
            for c in tree[r][1]:
                depth[c] = depth[r] + 1
                order.append(c)
        prev_up = {}      # rank -> its up-send of the previous chunk
        prev_down = {}    # (rank, child) -> its down-send of the previous chunk
        for piece in pieces:
            up = {}
            for r in reversed(order):
                deps = [up[c] for c in tree[r][1] if up.get(c) is not None]
                parent = tree[r][0]
                if parent >= 0:
                    up[r] = t.add(r, parent, piece, after=deps if deps else None,
                                  after_sent=_dep(prev_up.get(r)))
                    prev_up[r] = up[r]
                else:
                    down = {r: deps}
            for r in order:
                for c in tree[r][1]:
                    deps = list(down[r])
                    f = t.add(r, c, piece, after=deps if deps else None,
                              after_sent=_dep(prev_down.get((r, c))))
                    prev_down[(r, c)] = f
                    down[c] = [f] if f is not None else []
                    if f is not None and not tree[c][1]:
                        last.append(f)
    return last


def allgather(t, n, total_bytes):
    """Ring all-gather: N-1 steps of one 1/N chunk each. In step k rank i
    forwards chunk (i - k) mod N, so each step moves S to the byte."""
    chunks = _split(total_bytes, n)
    prev = {}
    for step in range(n - 1):
        cur = {}
        for i in range(n):
            src, dst = i, (i + 1) % n
            after, after_sent = _ring_deps(prev, i, dst)
            cur[dst] = t.add(src, dst, chunks[(i - step) % n], after=after, after_sent=after_sent)
        prev = cur
    return [f for f in prev.values() if f is not None]


def reducescatter(t, n, total_bytes):
    """Ring reduce-scatter: the first half of a ring all-reduce."""
    chunks = _split(total_bytes, n)
    prev = {}
    for step in range(n - 1):
        cur = {}
        for i in range(n):
            src, dst = i, (i + 1) % n
            after, after_sent = _ring_deps(prev, i, dst)
            cur[dst] = t.add(src, dst, chunks[(i - step) % n], after=after, after_sent=after_sent)
        prev = cur
    return [f for f in prev.values() if f is not None]


def alltoall_destinations(i, n, order):
    """Destination order for rank i. With `naive` (ascending) every source
    starts on rank 0, an incast; `shift` (i+1, i+2, ...) and `xor`
    (i^1, i^2, ...) make each step a permutation."""
    if order == "naive":
        return [j for j in range(n) if j != i]
    if order == "shift":
        return [(i + k) % n for k in range(1, n)]
    if order == "xor":
        return [i ^ k for k in range(1, n)]
    raise ValueError("unknown all-to-all order %r" % order)


def alltoall(t, n, total_bytes, order="shift", sched="concurrent"):
    """Direct all-to-all: every rank sends block j of its buffer (1/N of it) to
    rank j. Flows are emitted step by step (step k = the k-th destination of
    every rank) and the schedule decides what a flow waits for:

      concurrent  nothing; all N(N-1) flows are released at once
      chain       rank i's step k+1 flow waits for its own step k flow
      rounds      every step k+1 flow waits for all N step k flows
    """
    blocks = _split(total_bytes, n)
    dests = [alltoall_destinations(i, n, order) for i in range(n)]
    out = []
    prev_round = []            # flow ids of the previous step, for rounds
    prev_own = [None] * n      # rank -> its previous flow, for chain
    for k in range(n - 1):
        cur_round = []
        for i in range(n):
            if sched == "rounds":
                after = prev_round if prev_round else None
            elif sched == "chain":
                after = _dep(prev_own[i])
            else:
                after = None
            f = t.add(i, dests[i][k], blocks[dests[i][k]], after=after)
            if f is not None:
                out.append(f)
                cur_round.append(f)
                prev_own[i] = f
        prev_round = cur_round
    return out


def skew_weights(n, max_over_mean):
    """Expert-popularity weights w_0 >= w_1 >= ... summing to 1 with a geometric
    tail, chosen so the hottest expert's share is max_over_mean times the mean
    share 1/N. max_over_mean = 1 is uniform; it cannot exceed N."""
    if max_over_mean <= 1.0:
        return [1.0 / n] * n
    if max_over_mean >= n:
        raise ValueError("max/mean must be below the rank count %d" % n)
    target = max_over_mean / n
    lo, hi = 0.0, 1.0            # w_0 = (1-q)/(1-q^N) decreases from 1 to 1/N as q goes 0 -> 1
    for _ in range(200):
        q = (lo + hi) / 2
        w0 = (1 - q) / (1 - q ** n)
        if w0 > target:
            lo = q
        else:
            hi = q
    q = (lo + hi) / 2
    w = [q ** j for j in range(n)]
    tot = sum(w)
    return [x / tot for x in w]


def alltoall_skewed(t, n, total_bytes, max_over_mean, iterations, seed, order="shift"):
    """A sequence of expert-parallel All-to-Alls with skewed sizes. Rank j hosts
    expert j; each sender splits total_bytes over the experts by a popularity
    weight, and a seeded permutation picks the hot experts anew per iteration.
    A rank starts its next iteration when all of its own sends and receives of
    the previous one have arrived. Iteration k is the contiguous id block
    k x N(N-1) .. (k+1) x N(N-1) - 1."""
    import random
    rng = random.Random(seed)
    base = skew_weights(n, max_over_mean)
    prev_out = {}      # rank -> flows it sent in the previous iteration
    prev_in = {}       # rank -> flows it received in the previous iteration
    out = []
    for it in range(iterations):
        perm = list(range(n))
        rng.shuffle(perm)
        w = [base[perm[j]] for j in range(n)]     # weight of expert (rank) j this iteration
        cur_out = {i: [] for i in range(n)}
        cur_in = {i: [] for i in range(n)}
        dests = [alltoall_destinations(i, n, order) for i in range(n)]
        # step order (the k-th destination of every rank together), as alltoall
        # emits it, so skew 1 with one iteration is that trace line for line
        for k in range(n - 1):
            for i in range(n):
                j = dests[i][k]
                deps = prev_out.get(i, []) + prev_in.get(i, [])
                nbytes = int(round(total_bytes * w[j]))
                f = t.add(i, j, nbytes, after=deps if deps else None)
                if f is not None:
                    out.append(f)
                    cur_out[i].append(f)
                    cur_in[j].append(f)
        prev_out, prev_in = cur_out, cur_in
    return out


ALGORITHMS = {
    "ring":         lambda t, a: ring_allreduce(t, a.nodes, a.size),
    "hier_ring":    lambda t, a: hierarchical_ring_allreduce(t, a.nodes, a.size, a.group),
    "tree":         lambda t, a: binomial_tree_allreduce(t, a.nodes, a.size),
    "dbtree":       lambda t, a: double_binary_tree_allreduce(t, a.nodes, a.size, a.chunks),
    "allgather":    lambda t, a: allgather(t, a.nodes, a.size),
    "reducescatter":lambda t, a: reducescatter(t, a.nodes, a.size),
    "alltoall":     lambda t, a: alltoall(t, a.nodes, a.size, a.a2a_order, a.a2a_sched),
    "alltoall_skewed": lambda t, a: alltoall_skewed(t, a.nodes, a.size, a.a2a_skew, a.iterations,
                                                    a.seed, a.a2a_order),
}


def main():
    ap = argparse.ArgumentParser(
        description="Generate a collective schedule as a booksim_flowtest trace.")
    ap.add_argument("-n", "--nodes", type=int, required=True,
                    help="number of ranks (must match the topology's node count)")
    ap.add_argument("-s", "--size", type=int, default=1 << 20,
                    help="collective buffer size in bytes per rank (default 1 MiB)")
    ap.add_argument("-a", "--algo", choices=sorted(ALGORITHMS), default="ring")
    ap.add_argument("-g", "--group", type=int, default=4,
                    help="ranks per switch group, for hier_ring (default 4)")
    ap.add_argument("--chunks", type=int, default=None,
                    help="pipeline pieces per tree for dbtree (default N/2, so a piece "
                         "is about the ring's 1/N chunk)")
    ap.add_argument("--order", default=None,
                    help="comma-separated physical node id for each logical rank, "
                         "e.g. 0,1,2,3,6,7,4,5 means logical rank 0 sits on node 0, "
                         "rank 1 on node 1, etc. Models GPU placement and applies to "
                         "every algorithm, not just the ring-shaped ones.")
    ap.add_argument("--a2a-order", choices=["shift", "xor", "naive"], default="shift",
                    help="destination order of each rank in alltoall (default shift). "
                         "naive is ascending, which makes every source start on rank 0 "
                         "(an incast).")
    ap.add_argument("--a2a-sched", choices=["concurrent", "rounds", "chain"], default="concurrent",
                    help="what an alltoall flow waits for (default concurrent, all at once): "
                         "rounds = step k+1 waits for every step k flow (pairwise exchange "
                         "with a barrier); chain = waits only for the same rank's previous "
                         "flow (each rank walks its destination list on its own)")
    ap.add_argument("--a2a-skew", type=float, default=1.0,
                    help="alltoall_skewed: the hottest expert's share over the mean share "
                         "(1 = uniform; must be below the rank count); geometric tail")
    ap.add_argument("--iterations", type=int, default=1,
                    help="alltoall_skewed: number of back-to-back All-to-Alls, each with a "
                         "fresh permutation of which expert is hot")
    ap.add_argument("--seed", type=int, default=1, help="alltoall_skewed: random seed")
    ap.add_argument("-o", "--out", default="-", help="output file, or - for stdout")
    args = ap.parse_args()

    if args.nodes < 2:
        sys.exit("need at least 2 ranks")
    if args.algo == "alltoall" and args.a2a_order == "xor" and args.nodes & (args.nodes - 1):
        sys.exit("--a2a-order xor needs a power-of-two rank count")
    if args.size < args.nodes:
        sys.exit("size must be at least one byte per rank")
    if args.algo == "alltoall_skewed":
        if args.a2a_skew < 1.0 or args.a2a_skew >= args.nodes:
            sys.exit("--a2a-skew must be at least 1 and below the rank count")
        if args.iterations < 1:
            sys.exit("--iterations must be at least 1")
    if args.chunks is None:
        args.chunks = max(1, args.nodes // 2)
    if args.chunks < 1:
        sys.exit("--chunks must be at least 1")

    args.order_list = None
    if args.order:
        args.order_list = [int(x) for x in args.order.split(",")]
        if sorted(args.order_list) != list(range(args.nodes)):
            sys.exit("--order must be a permutation of 0..%d" % (args.nodes - 1))

    t = Trace(perm=args.order_list)
    ALGORITHMS[args.algo](t, args)
    if not t.lines:
        sys.exit("algorithm produced no transfers")

    header = ("%s%s, %d ranks, %d B per rank, %d flows%s"
              % (args.algo,
                 (" %s %s" % (args.a2a_order, args.a2a_sched)) if args.algo == "alltoall" else
                 (" skew %g iterations %d seed %d" % (args.a2a_skew, args.iterations, args.seed))
                 if args.algo == "alltoall_skewed" else "",
                 args.nodes, args.size, t.next_id,
                 (", order " + args.order) if args.order else ""))
    if args.out == "-":
        t.emit(sys.stdout, header)
    else:
        with open(args.out, "w") as f:
            t.emit(f, header)
        sys.stderr.write("%s -> %s\n" % (header, args.out))


if __name__ == "__main__":
    main()
