# Copyright (c) 2026, Jiaqi Lou
"""What the two-socket fabric generators share (gen_dual_socket.py,
gen_two_socket.py, gen_fabric_family.py, gen_fabric_space.py): the base
config, the config and topology lines they write alike, the link options and
the write-out of <name>.txt and <name>.cfg.

Every function returns text exactly as it is written into the files, so a
change here changes the output of every generator that calls it.
"""
import os

_CFG_BODY = """topology            = pcinet;
network_file        = {topo};
routing_function    = min;
sim_type            = flow;

num_vcs             = 4;
vc_buf_size         = 32;
output_buffer_size  = {obuf};             // must be finite whenever any link is derated{obuf_note}

// Unit system: 1 flit = 64 B, 1 cycle = 1 ns, so Gen5 x16 == 1 flit/cycle.
flit_bytes              = 64;
pcie_mps                = 256;       // TODO calibrate from lspci -vv
pcie_tlp_overhead_bytes = 24;        // header + sequence + LCRC + framing
max_queued_packets      = 8;

credit_delay     = 2;
routing_delay    = 0;
vc_alloc_delay   = 1;
sw_alloc_delay   = 1;
st_final_delay   = 1;
vc_allocator     = islip;
sw_allocator     = islip;
alloc_iters      = 2;
"""


def base_cfg(header, obuf_note=""):
    """A str.format template with {desc}, {topo} and {obuf}: the generator's own '//' header
    lines, then the shared settings. obuf_note extends the output_buffer_size comment."""
    return header + _CFG_BODY.replace("{obuf_note}", obuf_note)


def ring_pairs(ids):
    """Neighbour pairs of a ring over the given ids: one link for two switches,
    a closed ring for more (the closing pair last), nothing for one."""
    if len(ids) < 2:
        return []
    pairs = [(ids[k], ids[k + 1]) for k in range(len(ids) - 1)]
    if len(ids) > 2:
        pairs.append((ids[-1], ids[0]))
    return pairs


# --- topology lines ---------------------------------------------------------

def link_credits(spec):
    """' ph P pd_bytes D' for a --*-credits value 'P,D', '' for None."""
    if spec is None:
        return ""
    ph, pd = [int(x) for x in spec.split(",")]
    return " ph %d pd_bytes %d" % (ph, pd)


def upi_credits_note(args):
    """The UPI credits as the topology header line names them, '' when
    neither --upi-ph nor --upi-pd-bytes is given."""
    if args.upi_ph is None and args.upi_pd_bytes is None:
        return ""
    return " credits ph %s pd_bytes %s" % (args.upi_ph, args.upi_pd_bytes)


def upi_link(a, b, args):
    """The UPI link line. --upi-ph / --upi-pd-bytes become the per-link credit
    attributes ph / pd_bytes, a pool of its own for the UPI receivers."""
    credits = ""
    if args.upi_ph is not None:
        credits += " ph %d" % args.upi_ph
    if args.upi_pd_bytes is not None:
        credits += " pd_bytes %d" % args.upi_pd_bytes
    return "router %d router %d link_type transparent lat %d cpf %d%s" % (a, b, args.upi_lat, args.upi_cpf, credits)


def placeholder_lines(rc0, node, attrs):
    """The inert NVSwitch placeholder node SimCCL needs, on RC_0."""
    return ["# Node %d: inert NVSwitch placeholder required by SimCCL (carries no traffic)" % node,
            "router %d node %d lat 1%s" % (rc0, node, attrs)]


def topology_body(fab, args, n_gpus, lanes, gpu_attrs, uplink_attrs, ntb_attrs):
    """The topology lines below a generator's own header lines: per-switch comment lines, router
    domains, GPU ports, every link of fab.links() and the placeholder node. lanes is fab.lanes();
    the *_attrs are the ' gen G width W' text of GPU ports, of uplinks and of NTB links."""
    lines = []
    for sw in sorted(fab.socket_of):
        lines.append("# switch %d socket %d level %s lanes %d" % (sw, fab.socket_of[sw], fab.level_of[sw], lanes[sw]))
    for sw in sorted(fab.socket_of):
        lines.append("router %d domain %d" % (sw, fab.socket_of[sw]))
    lines += ["router %d domain 0" % fab.rc[0], "router %d domain 1" % fab.rc[1]]
    lines.append("# GPUs")
    for sw in sorted(fab.gpus):
        for g in fab.gpus[sw]:
            lines.append("router %d node %d lat %d%s" % (sw, g, args.gpu_lat, gpu_attrs))
    last = None
    for comment, a, b, kind in fab.links():
        if comment != last:
            lines.append("# " + comment)
            last = comment
        if kind == "rc":
            lines.append("router %d router %d link_type transparent lat %d%s%s"
                         % (a, b, args.rc_lat, uplink_attrs, link_credits(args.rc_credits)))
        elif kind == "lower":
            lines.append("router %d router %d link_type transparent lat %d%s%s"
                         % (a, b, args.lower_lat, uplink_attrs, link_credits(args.lower_credits)))
        elif kind == "upi":
            lines.append(upi_link(a, b, args))
        else:
            lines.append("router %d router %d port_type ntb link_type nontransparent lat %d%s%s"
                         % (a, b, args.ntb_lat, ntb_attrs, link_credits(args.ntb_credits)))
    return lines + placeholder_lines(fab.rc[0], n_gpus, gpu_attrs)


# --- config lines -----------------------------------------------------------

def switch_latency_cfg(ns):
    """The pcinet_switch_latency line; nothing for 0, which leaves the default."""
    return "pcinet_switch_latency = %d;\n" % ns if ns else ""


def domain_roots_cfg(rc):
    return "pcinet_domain_roots = {%d,%d};   // RC0, RC1\n" % (rc[0], rc[1])


def cross_once_cfg(rc):
    """The cross_once route filter, rooted at the two root complexes."""
    return "pcinet_route_filter = cross_once;\n" + domain_roots_cfg(rc)


def min_routing_cfg(tree, rc):
    """The routing lines under routing_function min: a tree takes the
    cross_first tiebreak and no filter, an NTB fabric cross_last and the
    cross_once filter."""
    if tree:
        return "pcinet_min_tiebreak = cross_first;\n"
    return "pcinet_min_tiebreak = cross_last;\n" + cross_once_cfg(rc)


def root_and_placeholder_cfg(cfg, args, rc, placeholder):
    """cfg with the lines of --root-latency and --inert-placeholder added."""
    if args.root_latency >= 0:
        # The root complex has its own traversal delay. The key needs the roots named, so a config
        # without the cross_once block gets them here.
        if "pcinet_domain_roots" not in cfg:
            cfg += domain_roots_cfg(rc)
        cfg += "pcinet_root_latency = %d;   // --root-latency\n" % args.root_latency
    if args.inert_placeholder:
        # With the key the flow tester leaves the placeholder node out of path enumeration and the
        # dependency check. Not for a topology that gets real endpoints added above the GPUs.
        cfg += "pcinet_inert_nodes  = {%d};   // --inert-placeholder\n" % placeholder
    return cfg


# --- command line -----------------------------------------------------------

def add_link_arguments(ap, obuf_help):
    """The link and switch options of gen_fabric_family and gen_fabric_space."""
    ap.add_argument("--upi-cpf", type=int, default=1, help="UPI cycles per flit: 1 = 64 GB/s")
    ap.add_argument("--upi-lat", type=int, default=30, help="UPI latency, ns")
    ap.add_argument("--upi-ph", type=int, default=None, help="posted header credits of the UPI link (attribute ph)")
    ap.add_argument("--upi-pd-bytes", type=int, default=None, help="posted data credits of the UPI link in bytes")
    ap.add_argument("--rc-lat", type=int, default=2, help="root-port link latency, ns")
    ap.add_argument("--ntb-lat", type=int, default=20, help="NTB link latency, ns (placeholder)")
    ap.add_argument("--gpu-lat", type=int, default=1, help="GPU port link latency, ns (default 1)")
    ap.add_argument("--lower-lat", type=int, default=2, help="upper-to-leaf (switch-to-switch transparent) link latency, ns (default 2)")
    ap.add_argument("--root-latency", type=int, default=-1,
                    help="pcinet_root_latency: traversal delay of a root complex, ns (-1, the default: the switch latency; writes nothing)")
    ap.add_argument("--rc-credits", default=None, help="ph,pd_bytes of every root-port link (default: the config's pools)")
    ap.add_argument("--ntb-credits", default=None, help="ph,pd_bytes of every NTB link (default: the config's pools)")
    ap.add_argument("--lower-credits", default=None, help="ph,pd_bytes of every upper-to-leaf link (default: the config's pools)")
    ap.add_argument("--output-buffer-size", type=int, default=16, help=obuf_help)
    ap.add_argument("--switch-latency", type=int, default=100, help="pcinet_switch_latency, ns (0: default)")
    ap.add_argument("--inert-placeholder", action="store_true",
                    help="write pcinet_inert_nodes = {N} for the NVSwitch placeholder node (off by default; "
                         "leave it off when real endpoints are added)")


def add_output_arguments(ap, name_help="file stem (default derived from the options)"):
    ap.add_argument("-o", "--out", required=True, help="output directory")
    ap.add_argument("--name", help=name_help)


# --- write-out --------------------------------------------------------------

def write_fabric(out_dir, name, topo, config_for, absolute_outside):
    """Write out_dir/<name>.txt (the topology text) and out_dir/<name>.cfg, the text of
    config_for(network_file). network_file is relative to the working directory when the file is
    inside it; outside it, absolute with absolute_outside, else as joined from out_dir."""
    os.makedirs(out_dir, exist_ok=True)
    topo_path = os.path.join(out_dir, name + ".txt")
    with open(topo_path, "w") as f:
        f.write(topo)
    network_file = os.path.relpath(os.path.abspath(topo_path), os.getcwd())
    if network_file.startswith(".."):
        network_file = os.path.abspath(topo_path) if absolute_outside else topo_path
    with open(os.path.join(out_dir, name + ".cfg"), "w") as f:
        f.write(config_for(network_file))
