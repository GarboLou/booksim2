# Copyright (c) 2026, Jiaqi Lou
"""What the booksim_flowtest check scripts in this folder share: the base
config, writing a topology / config / trace into a work directory, running
the flow tester from the booksim2 root, and reading its output.
"""
import os
import re
import subprocess
import sys

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))


def base_cfg(output_buffer_size=4):
    """The pcinet flow config of the checks, with {topo} left for str.format."""
    return """topology = pcinet;
network_file = {topo};
routing_function = min;
sim_type = flow;
num_vcs = 4;
vc_buf_size = 32;
output_buffer_size = %d;
flit_bytes = 64;
pcie_mps = 256;
pcie_tlp_overhead_bytes = 24;
max_queued_packets = 8;
credit_delay = 2;
routing_delay = 0;
vc_alloc_delay = 1;
sw_alloc_delay = 1;
st_final_delay = 1;
vc_allocator = islip;
sw_allocator = islip;
alloc_iters = 2;
""" % output_buffer_size


CFG = base_cfg()


def write_case(workdir, name, topo, cfg, trace_text):
    """Write workdir/<name>.txt (topology), <name>.cfg (cfg with {topo}
    filled in) and <name>.trace; return (cfg path, trace path)."""
    topo_path = os.path.join(workdir, name + ".txt")
    cfg_path = os.path.join(workdir, name + ".cfg")
    trace_path = os.path.join(workdir, name + ".trace")
    with open(topo_path, "w") as f:
        f.write(topo)
    with open(cfg_path, "w") as f:
        f.write(cfg.format(topo=topo_path))
    with open(trace_path, "w") as f:
        f.write(trace_text)
    return cfg_path, trace_path


def run_flowtest(binary, cfg_path, trace_path, extra=(), timeout=300):
    """Run the flow tester from the booksim2 root; returns the CompletedProcess."""
    return subprocess.run([binary, cfg_path, trace_path] + list(extra), cwd=ROOT, capture_output=True,
                          text=True, timeout=timeout)


def flowtest(args, tmp, cfg, flows, overrides=(), expect_ok=True):
    """Run (src, dst, bytes) flows, all released at once, through an existing
    config. Returns stdout and exits with FAIL unless the run completed;
    with expect_ok=False returns the CompletedProcess whatever the result."""
    trace = os.path.join(tmp, "t.trace")
    with open(trace, "w") as f:
        for i, (s, d, b) in enumerate(flows):
            f.write("%d %d %d %d\n" % (i, s, d, b))
    out = run_flowtest(args.bin, cfg, trace, overrides, args.timeout)
    if not expect_ok:
        return out
    if out.returncode != 0 or not re.search(r"^OK$", out.stdout, re.M):
        sys.exit("FAIL: %s %s did not complete\n%s" % (cfg, flows, out.stdout[-2000:]))
    return out.stdout


def link_cpfs(text):
    """{(a, b): cpf} for router-router links and {('n', node): cpf} for GPU ports,
    from pcinet's parse listing."""
    cpf, head = {}, None
    for line in text.splitlines():
        m = re.match(r"^Router (\d+)", line)
        if m:
            head = int(m.group(1))
            continue
        m = re.match(r"^\s+Router (\d+) lat \d+ port_type \d+ cpf (\d+)", line)
        if m and head is not None:
            cpf[(head, int(m.group(1)))] = int(m.group(2))
        m = re.match(r"^\s+Node (\d+) lat \d+ cpf (\d+)", line)
        if m:
            cpf[("n", int(m.group(1)))] = int(m.group(2))
        if line.startswith("====") and "Node to Router" in line:
            break
    return cpf


def stat(text, key):
    """The number after `key` at the start of an output line."""
    return float(re.search(r"^%s\s+(\S+)" % key, text, re.M).group(1))
