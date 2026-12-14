"""Shared parser/writer for the booksim_flowtest trace format.

Trace line format (see src/tools/booksim_flowtest.cpp):
    <id> <src> <dst> <bytes> [after=<id>[,<id>...]] [after_sent=<id>[,<id>...]]
                            [at=<ns>] [class=P|NP|Cpl|Read]

'#' starts a comment (a whole line, or trailing on a data line).

after= waits for the named flows to be received, after_sent= for them to have
left their source (issue order inside one sender).

class= is the PCIe ordering class (Posted/Non-Posted/Completion). It selects
the VC range and credit pool only; PCIe ordering rules are not enforced.
Omitted = untagged, which takes the configuration's pcie_default_class.
class=Read makes the flow a read transaction: dst pulls the bytes from src
with Non-Posted requests and src answers with Completions.
"""

PCIE_CLASSES = ("P", "NP", "Cpl", "Read")


class Flow:
    __slots__ = ("id", "src", "dst", "bytes", "after", "after_sent", "at", "pcie_class")

    def __init__(self, id, src, dst, bytes, after=None, at=0, pcie_class=None, after_sent=None):
        self.id = id
        self.src = src
        self.dst = dst
        self.bytes = bytes
        self.after = list(after) if after else []
        self.after_sent = list(after_sent) if after_sent else []
        self.at = at
        self.pcie_class = pcie_class  # None, "P", "NP", "Cpl" or "Read"

    def format(self):
        """The trace line, fields in the grammar's order; dependency ids
        sorted and without duplicates."""
        parts = [str(self.id), str(self.src), str(self.dst), str(int(self.bytes))]
        if self.after:
            parts.append("after=" + ",".join(str(a) for a in sorted(set(self.after))))
        if self.after_sent:
            parts.append("after_sent=" + ",".join(str(a) for a in sorted(set(self.after_sent))))
        if self.at:
            parts.append("at=%d" % self.at)
        if self.pcie_class:
            parts.append("class=" + self.pcie_class)
        return " ".join(parts)


def parse_line(line):
    """Parse one trace line (comment already allowed inline). Returns a Flow,
    or None if the line is blank/comment-only."""
    hash_pos = line.find("#")
    if hash_pos != -1:
        line = line[:hash_pos]
    tok = line.split()
    if not tok:
        return None
    if len(tok) < 4:
        raise ValueError("trace line needs at least <id> <src> <dst> <bytes>: %r" % line)

    fid = int(tok[0])
    src = int(tok[1])
    dst = int(tok[2])
    nbytes = int(tok[3])
    after = []
    after_sent = []
    at = 0
    pcie_class = None
    for extra in tok[4:]:
        if extra.startswith("after="):
            after = [int(x) for x in extra[len("after="):].split(",") if x]
        elif extra.startswith("after_sent="):
            after_sent = [int(x) for x in extra[len("after_sent="):].split(",") if x]
        elif extra.startswith("at="):
            at = int(extra[len("at="):])
        elif extra.startswith("class="):
            v = extra[len("class="):]
            if v not in PCIE_CLASSES:
                raise ValueError("unknown class %r in line %r (expected P, NP, Cpl or Read)" % (v, line))
            pcie_class = v
        else:
            raise ValueError("unknown trace field %r in line %r" % (extra, line))
    return Flow(fid, src, dst, nbytes, after, at, pcie_class, after_sent)


def parse(path):
    """Read a trace file, return (header_lines, list[Flow])."""
    header_lines = []
    flows = []
    with open(path) as f:
        for raw in f:
            stripped = raw.strip()
            if stripped.startswith("#"):
                header_lines.append(stripped.lstrip("#").strip())
                continue
            flow = parse_line(raw)
            if flow is not None:
                flows.append(flow)
    return header_lines, flows


def write_lines(out, lines, header):
    """Write a trace file from formatted flow lines (Flow.format()), in the
    given order. `header` is a single descriptive line (or list of lines); a
    fixed column legend follows it (it does not list after_sent)."""
    headers = [header] if isinstance(header, str) else list(header)
    for h in headers:
        out.write("# %s\n" % h)
    out.write("# id src dst bytes [after=...] [at=ns] [class=P|NP|Cpl]\n")
    for line in lines:
        out.write(line + "\n")


def write(out, flows, header):
    """Write a trace file. `header` is a single descriptive line (or list of
    lines); `flows` is an iterable of Flow, written in the given order."""
    write_lines(out, (flow.format() for flow in flows), header)
