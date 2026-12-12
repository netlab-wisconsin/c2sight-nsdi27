#!/usr/bin/env python3
"""(slice, SF set) occupancy of the host_ws_knee antagonist at every W.

Design spec:   doc/specs/2026-09-11-fixed-rate-ws-rerun-ds.zh.md (rev 4)
Results owner: doc/opened_issues/fixed_rate_ws_rerun/README.md (Part A)

WHAT IT ANSWERS. The ladder's W is per core, but the snoop filter sees
(slice, set) pairs: 32 slices x 2048 sets (PA[16:6]), about 25 ways each.
With the measured SNC-off CHA hash, one set of one 2 MiB region reaches only
16 of the 32 slices. A buffer whose 32 per-core prefixes all start in 2 MiB
pages of the same parity therefore crowds half of the pairs and fills the SF
at half its capacity. This script recomputes, for every W of a run, where the
prefix lines really land -- from the page table the probe wrote -- so a knee
is read against the SF the construction actually had:

  pairs_used, lines per pair (mean / p99 / max), over_ways_frac (the share of
  lines that cannot fit: sum of max(lines - ways, 0) over pairs / lines), and
  the per-core L2 view (set = PA[16:6], 16 ways): l2_over_frac, the same share
  per core and L2 set. 4 KiB pages remove the SF skew and add L2 page
  colouring; both columns are printed so neither effect is hidden.

INPUTS. <run>/raw_data/host_pages.csv (buffer,virt_off,phys,bytes; written by
host_ws_knee_probe since rev 4) and the measured map, by default
log/cha_hash_verify/full64_20260822_032209/addr_map.txt: the SNC-off table
with its high part (doc/closed_issues/cha_hash_verify/). The W list comes
from <run>/result.csv.

    python3 python/experiments/sf_cliff_two_sided/sf_pair_occupancy.py <run>
"""

import argparse
import csv
import os
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
# The HDM run's map: the same low table and hi_delta[30..37] as the DRAM
# (full64) run, plus hi_delta[38]. Node 1's top windows set PA[38], so the
# full64 map refuses some pages there (run 20260911_173621_paced A4 did).
DEFAULT_MAP = os.path.join(REPO, "log", "cha_hash_verify",
                           "hdm_20260822_063050", "addr_map.txt")
SLICES, SETS = 32, 2048
LINE, PAGE4K = 64, 4096
CORES = 32
OUT_HEADER = ["w_bytes", "w_mib_core", "total_mib", "pairs_used",
              "pairs_total", "lines_per_pair_mean", "lines_per_pair_p99",
              "lines_per_pair_max", "over_ways_frac", "l2_over_frac",
              "ways", "l2_ways"]


def load_map(path):
    """The measured XOR map (plat_addr_map v1 text format), high part required."""
    m = {"delta": {}, "hidelta": {}, "c0": -1, "set_lo": 0, "set_hi": 0}
    with open(path) as f:
        for ln in f:
            p = ln.split()
            if not p or p[0].startswith("#"):
                continue
            if p[0] == "delta":
                m["delta"][int(p[1])] = int(p[2])
            elif p[0] == "hidelta":
                m["hidelta"][int(p[1])] = int(p[2])
            elif p[0] in ("c0", "set_lo", "set_hi"):
                m[p[0]] = int(p[1])
    if m["c0"] < 0 or not m["hidelta"]:
        raise SystemExit("REFUSED: %s has no high table (c0/hidelta): it "
                         "answers one 1 GiB window only" % path)
    missing = [b for b in range(6, 30) if b not in m["delta"]]
    if missing:
        raise SystemExit("REFUSED: %s lacks delta for PA bits %s" % (path, missing))
    if (m["set_lo"], m["set_hi"]) != (6, 16):
        raise SystemExit("REFUSED: %s gives the set index as PA[%d:%d]; this "
                         "script assumes PA[16:6]" % (path, m["set_hi"], m["set_lo"]))
    m["top_bit"] = max(m["hidelta"])
    return m


def cha_of(pa, m):
    """Slice of every PA, as plat_addr_cha_of() computes it with a high table."""
    pa = np.asarray(pa, dtype=np.uint64)
    if np.any(pa >> np.uint64(m["top_bit"] + 1)):
        raise SystemExit("REFUSED: a PA sets a bit above PA[%d], which the map "
                         "never measured" % m["top_bit"])
    c = np.full(pa.shape, m["c0"], dtype=np.int64)
    for b, d in list(m["delta"].items()) + list(m["hidelta"].items()):
        c ^= ((pa >> np.uint64(b)) & np.uint64(1)).astype(np.int64) * d
    return c


def set_of(pa):
    pa = np.asarray(pa, dtype=np.uint64)
    return ((pa >> np.uint64(6)) & np.uint64(SETS - 1)).astype(np.int64)


def load_pages(path, buffer="host"):
    virt, phys, nbytes = [], [], []
    with open(path) as f:
        for r in csv.DictReader(f):
            if r["buffer"] != buffer:
                continue
            virt.append(int(r["virt_off"]))
            phys.append(int(r["phys"], 0))
            nbytes.append(int(r["bytes"]))
    if not virt:
        raise SystemExit("REFUSED: %s has no %r rows" % (path, buffer))
    return (np.array(virt, dtype=np.uint64), np.array(phys, dtype=np.uint64),
            np.array(nbytes, dtype=np.uint64))


def page_table(virt, phys, nbytes):
    """PA of every 4 KiB virtual page of the buffer (a 2 MiB chunk expands)."""
    total = int((virt + nbytes).max())
    pt = np.zeros(total // PAGE4K, dtype=np.uint64)
    seen = np.zeros(total // PAGE4K, dtype=bool)
    for v, p, n in zip(virt, phys, nbytes):
        k, v0 = int(n) // PAGE4K, int(v) // PAGE4K
        pt[v0:v0 + k] = np.uint64(p) + np.arange(k, dtype=np.uint64) * np.uint64(PAGE4K)
        seen[v0:v0 + k] = True
    if not seen.all():
        raise SystemExit("REFUSED: the page table has holes (%d of %d pages)"
                         % (int(seen.sum()), seen.size))
    return pt


def prefix_pas(pt, cores, max_ws, w):
    """PA of every line the cores' W-byte prefixes touch (core p owns
    [p*max_ws, (p+1)*max_ws), as the probe lays it out)."""
    off = np.arange(0, w, LINE, dtype=np.uint64)
    base = np.arange(cores, dtype=np.uint64) * np.uint64(max_ws)
    all_off = (base[:, None] + off[None, :]).ravel()
    return pt[(all_off // np.uint64(PAGE4K)).astype(np.int64)] + \
        (all_off % np.uint64(PAGE4K))


def occupancy(pas, m, cores, ways, l2_ways):
    cha, st = cha_of(pas, m), set_of(pas)
    if cha.min() < 0 or cha.max() >= SLICES:
        raise SystemExit("REFUSED: the map gave slices outside 0..%d" % (SLICES - 1))
    cnt = np.bincount(cha * SETS + st, minlength=SLICES * SETS)
    used = cnt[cnt > 0]
    n = pas.size
    per_core = st.reshape(cores, -1)
    l2_over = sum(int(np.clip(np.bincount(per_core[c], minlength=SETS) - l2_ways,
                              0, None).sum()) for c in range(cores))
    return {"pairs_used": int(used.size), "pairs_total": SLICES * SETS,
            "lines_per_pair_mean": float(used.mean()),
            "lines_per_pair_p99": float(np.percentile(used, 99)),
            "lines_per_pair_max": int(cnt.max()),
            "over_ways_frac": float(np.clip(cnt - ways, 0, None).sum()) / n,
            "l2_over_frac": l2_over / n}


def ladder(run):
    ws = set()
    with open(os.path.join(run, "result.csv")) as f:
        for r in csv.DictReader(f):
            b = int(r.get("host_ws_bytes") or 0)
            if b > 0:
                ws.add(b)
    return sorted(ws)


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("run", help="one step's run directory (has result.csv)")
    ap.add_argument("--map", default=DEFAULT_MAP)
    ap.add_argument("--max-ws", type=int, default=4 << 20,
                    help="bytes per core the probe reserved (--host-max-ws-per-core)")
    ap.add_argument("--ways", type=int, default=25,
                    help="SF ways per set (local SF geometry: ~24-25)")
    ap.add_argument("--l2-ways", type=int, default=16)
    a = ap.parse_args()

    pages = os.path.join(a.run, "raw_data", "host_pages.csv")
    if not os.path.isfile(pages):
        raise SystemExit("REFUSED: %s is missing -- the run predates the rev-4 "
                         "probe, which is the first to write its page table" % pages)
    m = load_map(a.map)
    virt, phys, nbytes = load_pages(pages)
    if int(nbytes.sum()) != CORES * a.max_ws:
        raise SystemExit("REFUSED: the host buffer is %d bytes, not %d x %d"
                         % (int(nbytes.sum()), CORES, a.max_ws))
    pt = page_table(virt, phys, nbytes)
    rows = []
    for w in ladder(a.run):
        r = occupancy(prefix_pas(pt, CORES, a.max_ws, w), m, CORES, a.ways,
                      a.l2_ways)
        r.update(w_bytes=w, w_mib_core=w / 2**20, total_mib=CORES * w / 2**20,
                 ways=a.ways, l2_ways=a.l2_ways)
        rows.append(r)
    out_dir = os.path.join(a.run, "analysis")
    os.makedirs(out_dir, exist_ok=True)
    out = os.path.join(out_dir, "pair_occupancy.csv")
    with open(out, "w", newline="") as f:
        wr = csv.DictWriter(f, fieldnames=OUT_HEADER)
        wr.writeheader()
        for r in rows:
            wr.writerow({k: r[k] for k in OUT_HEADER})
    print("host pages: %d chunks, %d bytes; map %s" % (len(virt), int(nbytes.sum()),
                                                      os.path.relpath(a.map, REPO)))
    print("W MiB/core  total MiB  pairs used  lines/pair mean  p99  max  "
          "over %d ways  L2 over %d" % (a.ways, a.l2_ways))
    for r in rows:
        print("%9.2f  %9.0f  %10d  %15.1f  %3.0f  %3d  %11.4f  %9.4f" % (
            r["w_mib_core"], r["total_mib"], r["pairs_used"],
            r["lines_per_pair_mean"], r["lines_per_pair_p99"],
            r["lines_per_pair_max"], r["over_ways_frac"], r["l2_over_frac"]))
    print("wrote %s" % out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
