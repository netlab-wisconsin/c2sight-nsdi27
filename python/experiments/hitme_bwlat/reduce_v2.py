#!/usr/bin/env python3
"""hitme_bwlat v2 (work order 2026-09-02 E3): hit vs no-entry, and OSB under load.

v1 ran the HIT construction only, with the `H` counter pass only.  v2 adds
  (a) the NO-ENTRY control (`--construct flush`, which v1 §1.1 proved
      deallocates the entry), so every rung has a matched pair, and
  (b) the `S` pass (SNOOP_RESP.RSPI / SNOOPS_SENT / OSB_BCST / HITME_HIT) and
      the `Q` pass (TOR_OCCUPANCY/INSERTS over RRQ|PRQ, RRQ inserts, HITME_HIT).

It answers two questions the figure needs:
  H0/H1  does `osb_bcst/op` fall as same-CHA HitMe turnover rises?
  the pair does the HIT construction beat the NO-ENTRY one at any rung?

Per-cell medians first, then per-rung medians over the cells, per the v1
reducer's rule; p25/p75 over the cell medians, never mean +/- sd.

Usage:  reduce_v2.py <campaign dir>      (default log/hitme_bwlat/v2_20260902)
"""
import csv, os, statistics as st, sys, collections

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
RUNS = {("hit", "H"): "p2_hit", ("noentry", "H"): "p2_noentry",
        ("hit", "S"): "p2_hit_S", ("noentry", "S"): "p2_noentry_S",
        ("hit", "Q"): "p2_hit_Q", ("noentry", "Q"): "p2_noentry_Q"}
RATE_ORDER = ["parked", "0.10", "0.20", "0.35", "0.5", "0.75", "unpaced"]
U_GHZ = 2.3      # uncore, MSR 0x620 = 0x1717


def pct(v, q):
    if not v:
        return None
    v = sorted(v)
    k = max(0, min(len(v) - 1, int(round(q * (len(v) - 1)))))
    return v[k]


def f(r, k):
    try:
        return float(r[k])
    except (KeyError, TypeError, ValueError):
        return None


def load(base):
    """cells[(construct, pass, path, rel, rate, rep)] = dict of aggregates."""
    cells = {}
    counts = collections.Counter()
    for (construct, pas), sub in RUNS.items():
        path = os.path.join(base, sub, "result.csv")
        if not os.path.exists(path):
            print("  (missing %s)" % path)
            continue
        for r in csv.DictReader(open(path, newline="")):
            if r["cell_id"].split(".")[-1] != pas:
                continue
            key = (construct, pas, r["probe_path"], r["cha_rel"],
                   r["pressure_target_frac"], r["rep"])
            c = cells.setdefault(key, {"lat": [], "delta": [], "meta": r,
                                       "adm": 0, "n": 0})
            c["n"] += 1
            counts[(construct, pas)] += 1
            if r["admitted"] == "1":
                c["adm"] += 1
            # Latency samples: keep them all.  The no-entry arm fails
            # G_PROBE_HIT by construction (it HAS no entry), so filtering on
            # `admitted` would delete the control.
            ns, d = f(r, "sample_ns"), f(r, "delta_sample_ns")
            if ns is not None:
                c["lat"].append(ns)
            if d is not None:
                c["delta"].append(d)
    return cells, counts


def cell_counters(cells):
    """Per-cell per-op counter figures, taken from the cell's first row (they
    are window totals repeated on every sample row)."""
    out = {}
    for key, c in cells.items():
        r = c["meta"]
        ops = f(r, "sample_ops") or 0.0
        nsamp = c["n"]
        denom = ops * nsamp if ops else None
        g = {}
        # The probe burst is `probe_n` one-shot lines; the counters are window
        # totals, so per-op means per probe access.
        for name, col in (("hit", "cha_hit"), ("dir", "cha_dir"),
                          ("lookup", "cha_lookup"), ("snp_i", "cha_snoop_rsp_i"),
                          ("snoops_or_torins", "cha_tor_ins"),
                          ("osb_or_toroc", "cha_tor_occ"),
                          ("rrq_ins", "cha_rrq_ins")):
            v = f(r, col)
            g[name] = v
        g["p50"] = st.median(c["lat"]) if c["lat"] else None
        g["delta"] = st.median(c["delta"]) if c["delta"] else None
        g["adm_frac"] = c["adm"] / c["n"] if c["n"] else 0.0
        out[key] = g
    return out


def main():
    base = sys.argv[1] if len(sys.argv) > 1 else \
        os.path.join(REPO, "log", "hitme_bwlat", "v2_20260902")
    cells, counts = load(base)
    print("rows per (construct, pass): %s" % dict(counts))
    cc = cell_counters(cells)

    outdir = os.path.join(base, "analysis")
    os.makedirs(outdir, exist_ok=True)

    # ---- Table 1: hit vs no-entry latency, per (path, rel, rate) ----------
    rows = []
    print("\n== hit vs no-entry (pass H), delta_p50 ns; median over 5 reps ==")
    print("%-9s %-5s %-8s %9s %9s %9s %9s %8s %8s" %
          ("path", "rel", "rate", "press", "hit d", "noent d", "hit-noent",
           "hitP50", "noentP50"))
    for path in ("InterC", "InterCD"):
        for rel in ("same", "diff"):
            for rate in RATE_ORDER:
                def gather(construct, pas, field):
                    v = [cc[k][field] for k in cc
                         if k[0] == construct and k[1] == pas and k[2] == path
                         and k[3] == rel and k[4] == rate
                         and cc[k][field] is not None]
                    return v
                dh, dn = gather("hit", "H", "delta"), gather("noentry", "H", "delta")
                ah, an = gather("hit", "H", "p50"), gather("noentry", "H", "p50")
                if not dh or not dn:
                    continue
                mh, mn = st.median(dh), st.median(dn)
                press = [f(cells[k]["meta"], "pressure_hit_mops") for k in cells
                         if k[0] == "hit" and k[1] == "H" and k[2] == path
                         and k[3] == rel and k[4] == rate]
                press = st.median([p for p in press if p is not None]) if press else 0.0
                hitop = gather("hit", "H", "hit")
                dirop = gather("noentry", "H", "dir")
                ops = f(cells[[k for k in cells if k[0] == "hit" and k[1] == "H"
                               and k[2] == path and k[3] == rel
                               and k[4] == rate][0]]["meta"], "sample_ops")
                nrm = lambda v: (st.median(v) / ops) if (v and ops) else None
                rows.append(dict(path=path, rel=rel, rate=rate,
                                 press_hit_mops=press, hit_delta=mh,
                                 noentry_delta=mn, diff=mh - mn,
                                 hit_per_op=nrm(hitop), dir_per_op=nrm(dirop),
                                 hit_p50=st.median(ah) if ah else None,
                                 noentry_p50=st.median(an) if an else None,
                                 hit_p25=pct(dh, .25), hit_p75=pct(dh, .75),
                                 noentry_p25=pct(dn, .25), noentry_p75=pct(dn, .75)))
                s = lambda v, w=9, p=2: (" " * (w - 1) + "-") if v is None else "%*.*f" % (w, p, v)
                print("%-9s %-5s %-8s %s %s %s %s %s %s" %
                      (path, rel, rate, s(press, 9, 1), s(mh, 9, 1), s(mn, 9, 1),
                       s(mh - mn, 9, 1),
                       s(st.median(ah) if ah else None, 8, 1),
                       s(st.median(an) if an else None, 8, 1)))

    with open(os.path.join(outdir, "hit_vs_noentry.csv"), "w", newline="") as fh:
        w = csv.DictWriter(fh, list(rows[0]))
        w.writeheader()
        w.writerows(rows)

    # ---- Table 2: the S pass -- does OSB back off? -----------------------
    print("\n== pass S: per probe access.  osb = OSB_BCST, snp = SNOOPS_SENT, "
          "rspi = SNOOP_RESP.RSPI ==")
    print("%-9s %-5s %-8s %-8s %9s %9s %9s %9s" %
          ("path", "rel", "rate", "constr", "osb/op", "snoops/op", "rspi/op",
           "hitme/op"))
    srows = []
    for construct in ("hit", "noentry"):
        for path in ("InterC", "InterCD"):
            for rel in ("same", "diff"):
                for rate in RATE_ORDER:
                    ks = [k for k in cc if k[0] == construct and k[1] == "S"
                          and k[2] == path and k[3] == rel and k[4] == rate]
                    if not ks:
                        continue
                    ops = f(cells[ks[0]]["meta"], "sample_ops")
                    med = lambda fl: st.median([cc[k][fl] for k in ks
                                                if cc[k][fl] is not None]) \
                        if any(cc[k][fl] is not None for k in ks) else None
                    nrm = lambda v: v / ops if (v is not None and ops) else None
                    osb = nrm(med("osb_or_toroc"))
                    snp = nrm(med("snoops_or_torins"))
                    rsp = nrm(med("snp_i"))
                    hme = nrm(med("hit"))
                    srows.append(dict(construct=construct, path=path, rel=rel,
                                      rate=rate, osb_per_op=osb, snoops_per_op=snp,
                                      rspi_per_op=rsp, hitme_per_op=hme))
                    s = lambda v: "        -" if v is None else "%9.3f" % v
                    print("%-9s %-5s %-8s %-8s %s %s %s %s" %
                          (path, rel, rate, construct, s(osb), s(snp), s(rsp), s(hme)))
    with open(os.path.join(outdir, "pass_s_osb.csv"), "w", newline="") as fh:
        w = csv.DictWriter(fh, list(srows[0]))
        w.writeheader()
        w.writerows(srows)

    # ---- Table 3: the Q pass -- TOR residency at the home CHA ------------
    print("\n== pass Q: home CHA TOR residency (RRQ|PRQ), ns at %.1f GHz ==" % U_GHZ)
    print("%-9s %-5s %-8s %-8s %10s %10s %10s" %
          ("path", "rel", "rate", "constr", "tor_res_ns", "tor_ins/op", "rrq/op"))
    qrows = []
    for construct in ("hit", "noentry"):
        for path in ("InterC", "InterCD"):
            for rel in ("same", "diff"):
                for rate in RATE_ORDER:
                    ks = [k for k in cc if k[0] == construct and k[1] == "Q"
                          and k[2] == path and k[3] == rel and k[4] == rate]
                    if not ks:
                        continue
                    ops = f(cells[ks[0]]["meta"], "sample_ops")
                    occ = [cc[k]["osb_or_toroc"] for k in ks if cc[k]["osb_or_toroc"]]
                    ins = [cc[k]["snoops_or_torins"] for k in ks if cc[k]["snoops_or_torins"]]
                    rrq = [cc[k]["rrq_ins"] for k in ks if cc[k]["rrq_ins"] is not None]
                    res = (st.median(occ) / st.median(ins) / U_GHZ) \
                        if (occ and ins and st.median(ins) > 0) else None
                    qrows.append(dict(construct=construct, path=path, rel=rel,
                                      rate=rate, tor_res_ns=res,
                                      tor_ins_per_op=(st.median(ins) / ops) if (ins and ops) else None,
                                      rrq_per_op=(st.median(rrq) / ops) if (rrq and ops) else None))
                    s = lambda v, w=10: (" " * (w - 1) + "-") if v is None else "%*.3f" % (w, v)
                    print("%-9s %-5s %-8s %-8s %s %s %s" %
                          (path, rel, rate, construct, s(res), s(qrows[-1]["tor_ins_per_op"]),
                           s(qrows[-1]["rrq_per_op"])))
    with open(os.path.join(outdir, "pass_q_tor.csv"), "w", newline="") as fh:
        w = csv.DictWriter(fh, list(qrows[0]))
        w.writeheader()
        w.writerows(qrows)
    print("\nwrote %s/{hit_vs_noentry,pass_s_osb,pass_q_tor}.csv" % outdir)


if __name__ == "__main__":
    sys.exit(main())
