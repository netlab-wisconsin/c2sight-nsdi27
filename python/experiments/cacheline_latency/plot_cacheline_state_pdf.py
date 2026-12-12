#!/usr/bin/env python3
"""Plot latency PDFs for a cacheline_state_lat sweep run.

A "test" fixes the start_state and the operation and wildcards the three node
axes (cacheline_home, start_state_node, operation_node):

    {*}.{*}_{start_state}.{*}_{operation}

Every concrete (home, start_node, op_node) combination under that pattern is a
"corner". For each of the 6 tests (start_state in {I, SE, M} x op in {R, W})
this script overlays one latency PDF (Gaussian KDE) per corner. The x axis is
the measured latency in ns (latency_ns column of each corner's latencies.csv).

Host cells (op_node in {S0,S1}) are TSC-timed; device cells (op_node==CXL) are
FPGA-PLD-clock timed. Both are already converted to ns, so they share the axis;
device corners are drawn dashed to keep the two timing sources distinguishable.

Usage:
    python3 plot_cacheline_state_pdf.py <run_dir> [--out <plots_dir>]
"""
from __future__ import annotations

import argparse
import csv
import os
import sys

import numpy as np
import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.lines import Line2D

# status values that carry a valid latency measurement. "valmismatch" is the
# device-seeded-M -> host-read case: the data-value check fails (the device, not
# the host, wrote the value) but the host read was still timed correctly.
VALID_STATUS = {"ok", "dev", "valmismatch"}

NODE_ORDER = {"S0": 0, "S1": 1, "CXL": 2, "HDM": 3}
# start_state as written in the CSV's start_state column ("S/E" is reported
# honestly per design_spec §3); slug() makes a filesystem-safe token for names.
START_STATES = ["I", "S/E", "S", "E", "M", "Sd"]   # S/E split: honest S and E plot as their own
                                                   # groups; Sd = host S + device co-sharer in S
OPS = ["R", "W"]

# device cache-hint variants (op_node=CXL only). Order + colours are shared by the
# bar plotter via import. Pre-variant runs have no dev_hint column -> fall back to
# the old single-hint defaults so those runs still plot.
# "rd_owned" is the device R-owned (RdOwn) corner. RdOwn requests the line "to be
# cached in any writeable state" (CXL spec 3.2.4.2.7) — an ownership acquisition,
# i.e. write intent — yet it is still a read. So it is shown in BOTH groups: with
# the reads (it IS a read) AND mirrored into the writes (write intent), under its
# own 'rd_owned' hint key so it never collides with the W-owned corner.
DEV_HINT_ORDER = {"nc": 0, "shared": 1, "owned": 2, "nc_push": 3, "rd_owned": 4}
LEGACY_DEV_HINT = {"R": "shared", "W": "owned"}

# Write device-ops reuse the read hint tokens "nc" and "owned", which is
# ambiguous in a write plot (WR_NC = WOWrInvF, WR_OWNED = RdOwnNoData). For the
# DISPLAY label of write corners ONLY, relabel those two so the label reads as a
# write:  nc -> nc_wr,  owned -> wr.  The underlying hint KEY is unchanged —
# colour (DEV_HINT_COLOR / SHADE_DEV), ordering (DEV_HINT_ORDER) and every lookup
# still key on "nc" / "owned"; this is purely the human-facing string. nc_push
# and rd_owned keep their names, and read corners are never remapped.
WRITE_HINT_DISPLAY = {"nc": "nc_wr", "owned": "wr"}


def disp_hint(op, hint):
    """Human-facing device cache-hint label. Write corners relabel the two
    ambiguous hints (nc -> nc_wr, owned -> wr); reads and nc_push / rd_owned are
    returned unchanged."""
    return WRITE_HINT_DISPLAY.get(hint, hint) if op == "W" else hint


def _remap_write_hint_seg(seg: str) -> str:
    """In a corner-name op segment '{node}_{op}[-{hint}]', relabel a WRITE hint
    for display: 'CXL_W-nc' -> 'CXL_W-nc_wr', 'CXL_W-owned' -> 'CXL_W-wr'.
    Non-write segments (no '_W-' with a mapped hint) are returned unchanged."""
    head, sep, hint = seg.partition("-")
    if not sep or not head.endswith("_W"):
        return seg
    return f"{head}-{WRITE_HINT_DISPLAY.get(hint, hint)}"


def slug(state: str) -> str:
    return state.replace("/", "")


# ── socket display remap (LABELS ONLY; data tokens/corner keys stay S0/S1) ────
# s0 = remote socket (RS), s1 = local socket (LS); CXL/HDM/state/op pass through.
_SOCK_DISP = {"S0": "RS", "S1": "LS"}


def disp_node(tok):
    """One node token for display only (S0->RS, S1->LS); CXL/HDM unchanged."""
    return _SOCK_DISP.get(tok, tok)


def disp_corner(name):
    """A full corner string for display only: remap each segment's socket prefix
    (S0->RS, S1->LS); CXL/state/op unchanged. Never write the result to a file."""
    def seg(s):
        return ("RS" + s[2:] if s.startswith("S0")
                else "LS" + s[2:] if s.startswith("S1") else s)
    return ".".join(seg(p) for p in str(name).split("."))


def display_corner(name: str) -> str:
    """Human-facing corner label. The I (Invalid) start_state fixes start_node=S0
    in this sweep, so the middle 'S0_I' segment carries no information for I_R/I_W
    corners — drop it: 'S1.S0_I.CXL_R-nc' -> 'S1.CXL_R-nc'. Write corners also get
    their hint relabelled ('CXL_W-nc' -> 'CXL_W-nc_wr', 'CXL_W-owned' -> 'CXL_W-wr')
    via _remap_write_hint_seg. Idempotent; leaves E/S/M corners (start_state
    meaningful) and already-2-segment names otherwise untouched."""
    p = name.split(".")
    if p:
        p[-1] = _remap_write_hint_seg(p[-1])   # op segment is always last
    return (f"{p[0]}.{p[-1]}"
            if len(p) == 3 and p[1].rsplit("_", 1)[-1] == "I" else ".".join(p))


def hint_key(h) -> int:
    return DEV_HINT_ORDER.get(h, 99)


def dev_hint_of(row) -> str | None:
    """The device cache hint for a CSV row, or None for host corners. Prefers an
    explicit dev_hint column, else parses the hint from the case name's op token
    (the per-line latencies.csv the C binary writes has no dev_hint column, so the
    hint must come from the name). Legacy unsuffixed device names -> old default."""
    if row.get("op_node") != "CXL":
        return None
    dh = (row.get("dev_hint") or "").strip()
    if dh and dh != "-":
        return dh
    seg = (row.get("case") or "").rsplit(".", 1)[-1]   # "{op_node}_{op}[-{hint}]"
    optok = seg.split("_", 1)[1] if "_" in seg else ""
    op, _, hint = optok.partition("-")                  # "R-nc" -> op="R", hint="nc"
    return hint or LEGACY_DEV_HINT.get(op or row.get("op"))


def hint_from_name(name: str) -> str | None:
    """Device hint encoded in a corner's directory name suffix
    ('HDM.CXL_I.CXL_R-nc' -> 'nc'), or None when the name has no suffix
    (host corners, and legacy single-hint runs)."""
    seg = name.rsplit(".", 1)[-1]                      # "{op_node}_{op}[-{hint}]"
    optok = seg.split("_", 1)[1] if "_" in seg else ""
    _, _, hint = optok.partition("-")
    return hint or None


def node_key(name: str) -> int:
    return NODE_ORDER.get(name, 99)


def read_corner(csv_path: str):
    """Return (meta dict, np.array of latency_ns) for one corner, or None."""
    lat = []
    meta = None
    with open(csv_path, newline="") as fh:
        rdr = csv.DictReader(fh)
        for row in rdr:
            if meta is None:
                meta = {
                    "case": row["case"],
                    "home": row["home"],
                    "start_node": row["start_node"],
                    "start_state": row["start_state"],
                    "op_node": row["op_node"],
                    "op": row["op"],
                    "dev_hint": dev_hint_of(row),
                    "timing_source": row["timing_source"],
                }
            if row["status"] not in VALID_STATUS:
                continue
            try:
                v = float(row["latency_ns"])
            except (ValueError, KeyError):
                continue
            if v > 0:
                lat.append(v)
    if meta is None or not lat:
        return None
    return meta, np.asarray(lat, dtype=float)


def gaussian_kde(samples: np.ndarray, grid: np.ndarray) -> np.ndarray:
    """Simple Gaussian KDE with Silverman bandwidth (no scipy dependency)."""
    n = samples.size
    std = samples.std(ddof=1) if n > 1 else 0.0
    q75, q25 = np.percentile(samples, [75, 25])
    iqr = q75 - q25
    spread = min(std, iqr / 1.349) if iqr > 0 else std
    if spread <= 0:
        spread = max(std, 1.0)
    bw = 0.9 * spread * n ** (-1.0 / 5.0)
    bw = max(bw, 0.75)  # floor so near-constant corners still render a curve
    # (grid x samples) kernel matrix; grids here are <=512 and n<=4096 -> fine.
    u = (grid[:, None] - samples[None, :]) / bw
    dens = np.exp(-0.5 * u * u).sum(axis=1) / (n * bw * np.sqrt(2.0 * np.pi))
    return dens


def collect_corners(run_dir: str):
    """Map (start_state, op) -> list of (meta, latencies) corners. Corner dirs
    live under <run_dir>/raw/ (current sweep layout); the run root is also
    scanned so legacy flat-layout runs keep plotting."""
    groups = {(s, o): [] for s in START_STATES for o in OPS}
    bases = [b for b in (os.path.join(run_dir, "raw"), run_dir) if os.path.isdir(b)]
    seen = set()
    for base in bases:
        for name in sorted(os.listdir(base)):
            if name in seen:
                continue
            d = os.path.join(base, name)
            csv_path = os.path.join(d, "latencies.csv")
            if not os.path.isdir(d) or not os.path.isfile(csv_path):
                continue
            seen.add(name)
            got = read_corner(csv_path)
            if got is None:
                print(f"  skip (no valid rows): {name}", file=sys.stderr)
                continue
            meta, lat = got
            # The C binary writes the case name into latencies.csv WITHOUT the
            # device-hint suffix, so the suffixed dir name is the authority:
            # without it every read variant collapses onto the legacy default
            # ('shared'; writes onto 'owned') and the variants overwrite each
            # other in the plot lookup, dropping nc / owned / nc_push bars.
            meta["case"] = name
            if meta["op_node"] == "CXL":
                meta["dev_hint"] = hint_from_name(name) or meta["dev_hint"]
            key = (meta["start_state"], meta["op"])
            # device R-owned = RdOwn = ownership acquisition (write intent), yet
            # still a read. Relabel its hint 'rd_owned' and show it in BOTH groups:
            # with the reads (it IS a read) AND mirrored into the writes (write
            # intent). The 'rd_owned' hint key keeps it from colliding with the
            # W-owned corner in either plot lookup.
            if meta["op_node"] == "CXL" and meta["op"] == "R" and meta["dev_hint"] == "owned":
                meta["dev_hint"] = "rd_owned"
                for k in (key, (meta["start_state"], "W")):
                    if k in groups:
                        groups[k].append((meta, lat))
                continue
            if key not in groups:
                print(f"  skip (unexpected state/op {key}): {name}", file=sys.stderr)
                continue
            groups[key].append((meta, lat))
    return groups


def plot_group(start_state, op, corners, out_path):
    """Overlay one KDE PDF per corner; x axis = latency ns."""
    # deterministic corner order: home, then start_node, then op_node
    corners = sorted(
        corners,
        key=lambda c: (
            node_key(c[0]["home"]),
            node_key(c[0]["start_node"]),
            node_key(c[0]["op_node"]),
            hint_key(c[0].get("dev_hint")),
        ),
    )

    pooled = np.concatenate([lat for _, lat in corners])
    lo = max(0.0, float(np.percentile(pooled, 0.2)))
    # robust upper bound so peaks stay visible despite long host tails; make
    # sure every corner's own bulk (its 99th pct) still fits on the axis.
    hi_pool = float(np.percentile(pooled, 99.0))
    hi_corner = max(float(np.percentile(lat, 99.0)) for _, lat in corners)
    hi = max(hi_pool, hi_corner) * 1.05
    if hi <= lo:
        hi = lo + 1.0
    grid = np.linspace(lo, hi, 512)

    colors = plt.cm.hsv(np.linspace(0.0, 0.95, len(corners)))

    fig, ax = plt.subplots(figsize=(13, 7.5))
    peaks = []
    for (meta, lat), color in zip(corners, colors):
        dens = gaussian_kde(lat, grid)
        peaks.append(dens.max())
        is_dev = meta["op_node"] == "CXL"
        ax.plot(
            grid,
            dens,
            color=color,
            lw=1.6,
            ls="--" if is_dev else "-",
            alpha=0.85,
            label="{case}  (med {med:.0f} ns, {src}, n={n})".format(
                case=disp_corner(display_corner(meta["case"])),
                med=float(np.median(lat)),
                src=meta["timing_source"],
                n=lat.size,
            ),
        )

    # Device (FPGA) ops have very low variance -> tall, narrow KDE spikes that
    # squash the broad host distributions. Cap the y-axis so the bulk of the
    # corners stay readable; annotate how many peaks were clipped.
    peaks = np.asarray(peaks)
    y_cap = float(np.percentile(peaks, 70)) * 1.6
    clipped = int(np.sum(peaks > y_cap))
    if clipped and peaks.max() > 2.0 * y_cap:
        ax.set_ylim(0, y_cap)
        ax.text(
            0.99, 0.50,
            f"{clipped} corner(s) peak above axis\n(tall+narrow = very low "
            f"variance;\nsee legend medians)",
            transform=ax.transAxes, ha="right", va="top", fontsize=7,
            color="0.35", style="italic",
        )
    else:
        ax.set_ylim(bottom=0)

    ax.set_xlim(lo, hi)
    ax.set_xlabel("latency (ns)")
    ax.set_ylabel("probability density (1/ns)")
    ax.set_title(
        "Latency PDF  —  test  *.*_{st}.*_{op}   "
        "({n} corners)".format(st=slug(start_state), op=op, n=len(corners))
    )
    ax.grid(True, alpha=0.25)

    leg = ax.legend(
        fontsize=6.4,
        loc="upper left",
        bbox_to_anchor=(1.01, 1.0),
        borderaxespad=0.0,
        ncol=1,
        title="corner  (home.startnode_state.opnode_op)",
        title_fontsize=7,
    )
    leg._legend_box.align = "left"
    ax.add_artist(leg)  # keep the corner legend when we add the style key below
    # solid/dashed key
    style_key = [
        Line2D([0], [0], color="0.3", ls="-", lw=1.6, label="host op (TSC)"),
        Line2D([0], [0], color="0.3", ls="--", lw=1.6, label="device op (FPGA)"),
    ]
    ax.legend(handles=style_key, fontsize=7, loc="upper right", framealpha=0.9)

    fig.tight_layout()
    fig.savefig(out_path, dpi=140, bbox_inches="tight")
    plt.close(fig)


DEV_HINT_COLOR = {"nc": "#d62728", "shared": "#1f77b4",
                  "owned": "#2ca02c", "nc_push": "#9467bd",
                  "rd_owned": "#8c564b"}


def plot_devhint_group(start_state, op, corners, out_path):
    """Dedicated device-hint view: pool every op_node=CXL corner's latencies by
    cache hint and overlay one KDE per hint, so the hint's effect on device
    latency is isolated from the home/start_node structure. Returns False (no
    file) when the (state, op) group has no device corners."""
    dev = [(m, lat) for m, lat in corners if m["op_node"] == "CXL" and m.get("dev_hint")]
    if not dev:
        return False
    by_hint = {}
    for m, lat in dev:
        by_hint.setdefault(m["dev_hint"], []).append(lat)
    pooled = {h: np.concatenate(v) for h, v in by_hint.items()}
    hints = sorted(pooled, key=hint_key)

    allv = np.concatenate(list(pooled.values()))
    lo = max(0.0, float(np.percentile(allv, 0.2)))
    hi = max(float(np.percentile(v, 99.0)) for v in pooled.values()) * 1.05
    if hi <= lo:
        hi = lo + 1.0
    grid = np.linspace(lo, hi, 512)

    fig, ax = plt.subplots(figsize=(11, 6.8))
    for h in hints:
        v = pooled[h]
        ax.plot(grid, gaussian_kde(v, grid), color=DEV_HINT_COLOR.get(h, "0.4"),
                lw=1.8, ls="--", alpha=0.9,
                label=f"{disp_hint(op, h)}  (med {float(np.median(v)):.0f} ns, "
                      f"n={v.size})")
    ax.set_xlim(lo, hi)
    ax.set_ylim(bottom=0)
    ax.set_xlabel("latency (ns)")
    ax.set_ylabel("probability density (1/ns)")
    ax.set_title("Device-op latency PDF by cache hint  —  *.*_{st}.CXL_{op}  "
                 "(pooled over home x start_node)".format(st=slug(start_state), op=op))
    ax.grid(True, alpha=0.25)
    ax.legend(title="device hint", fontsize=8, title_fontsize=8, loc="upper right",
              framealpha=0.92)
    fig.tight_layout()
    fig.savefig(out_path, dpi=140, bbox_inches="tight")
    plt.close(fig)
    return True


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("run_dir", help="cacheline_state_lat_<timestamp> run directory")
    ap.add_argument("--out", default=None,
                    help="output dir for PNGs (default: <run_dir>/plots)")
    args = ap.parse_args(argv)

    run_dir = os.path.abspath(args.run_dir)
    if not os.path.isdir(run_dir):
        ap.error(f"not a directory: {run_dir}")
    out_dir = args.out or os.path.join(run_dir, "plots")
    os.makedirs(out_dir, exist_ok=True)

    print(f"reading corners from {run_dir}")
    groups = collect_corners(run_dir)

    made = []
    for st in START_STATES:
        for op in OPS:
            corners = groups[(st, op)]
            if not corners:
                print(f"  no corners for *.*_{st}.*_{op}, skipping")
                continue
            out_path = os.path.join(out_dir, f"pdf_{slug(st)}_{op}.png")
            plot_group(st, op, corners, out_path)
            made.append((st, op, len(corners), out_path))
            print(f"  wrote {out_path}  ({len(corners)} corners)")
            dev_path = os.path.join(out_dir, f"pdf_devhint_{slug(st)}_{op}.png")
            if plot_devhint_group(st, op, corners, dev_path):
                made.append((st, op, 0, dev_path))
                print(f"  wrote {dev_path}  (device-hint comparison)")

    print(f"\n{len(made)} plot(s) written to {out_dir}")


if __name__ == "__main__":
    main()
