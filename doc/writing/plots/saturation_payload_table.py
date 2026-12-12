#!/usr/bin/env python3
"""The device table beside a saturation plot: `Op | GB/s`.

One module draws every saturation table, so they share type size, row pitch,
rules and column logic.  NC and NCP show the measured 63 B partial writes
(WOWrInv / WrInv) and the 64 B full-line controls (WOWrInvF / ItoMWr); every
other op is a full-line value.  Column widths are measured, and the renderer
right-aligns the table and gives the host plot the rest of the canvas.

Data:  <group>/saturation/data/partial_write_saturation.csv, written by
       extract_partial_write_saturation.py -- never typed here.
Used by plot_saturation_tables.py. [C62]
"""
import csv
from pathlib import Path

from matplotlib.lines import Line2D
from paperstyle import WRITE_ABBREVIATIONS

# ── parameters: edit here ────────────────────────────────────────────────────
PAYLOAD = (("lo8", "8 B"), ("lo32", "32 B"), ("lo63", "63 B"),
           ("full64", "64 B"))
DASH = "—"
HEADER = "GB/s"        # the unit alone names the bandwidth column
HEADER_ROWS = 1
PITCH_IN = 0.39        # one text row; 26 pt glyph boxes are 0.34 in tall
MIN_PITCH_IN = 0.345   # below this two rows' glyph boxes touch -- refuse
PAD_IN = 0.03          # air on each side of a column's widest cell
GAP_IN = 0.10          # host plot box -> table
RIGHT = 0.995          # table right edge, figure fraction
BODY_GAP_IN = 0.07     # air between a rule and the body rows (2026-09-16) [C63]
RULE_LW = 1.2          # top / header / bottom rules
GROUP_LW = 0.8         # the thin rule between Host Bias conditions
CONDITION_W_IN = 0.36  # the vertical condition label inside the Op column (Host Bias)


def load_partial(data_dir, figure, condition=None):
    """{label: {mask_id: table_cell}} for NC and NCP of one figure (and one
    Host Bias condition). Refuses a short or duplicated freeze."""
    path = Path(data_dir) / "partial_write_saturation.csv"
    with open(path) as f:
        rows = [r for r in csv.DictReader(f) if r["figure"] == figure
                and (condition is None or r["condition"] == condition)]
    out = {}
    for r in rows:
        out.setdefault(r["label"], {})[r["mask_id"]] = r["table_cell"]
    for label in ("NC", "NCP"):
        if sorted(out.get(label, {})) != sorted(m for m, _ in PAYLOAD):
            raise SystemExit(f"{path}: figure {figure} {condition or ''} {label}"
                             f" has masks {sorted(out.get(label, {}))}")
    return out


def cell_text(v):
    """A frozen table cell: '12.3', '>=12.3' (a generator-limited lower
    bound, drawn with the real sign) or '--' (fewer than 3 valid reps)."""
    v = str(v)
    if v == "--":
        return DASH
    return v.replace(">=", "≥")


def write_rows(label, payload):
    """Separate the partial opcode from its full-line control in the display."""
    partial, full = {"NC": ("WOWrInv", "WOWrInvF"),
                     "NCP": ("WrInv", "ItoMWr")}[label]
    return [(partial, [cell_text(payload["lo63"])]),
            (full, [cell_text(payload["full64"])])]


def path_spec(full_rows, partial):
    """P1-P4: eight operation rows. @full_rows is the
    device_op_saturation freeze [(label, gbs)]; its NC / NCP numbers are
    REPLACED by this campaign's same-image full64 controls."""
    rows = []
    for label, gbs in full_rows:
        if label in partial:
            rows.extend(write_rows(label, partial[label]))
        else:
            rows.append((label, ["%.1f" % gbs]))
    return dict(groups=[(None, rows)])


def hb_spec(conditions):
    """Host Bias: @conditions is [(cond_label, rdc_gbs, partial)] in print
    order; each operation label includes its condition."""
    groups = []
    for cond, rdc, partial in conditions:
        rows = [("RdC", ["%.1f" % rdc])]
        for label in ("NCP", "NC"):
            rows.extend(write_rows(label, partial[label]))
        groups.append((cond, rows))
    return dict(groups=groups)


def op_text(condition, label):
    return WRITE_ABBREVIATIONS.get(label, label)   # one line, never wrapped


def _width_in(fig, text, fs):
    t = fig.text(0, 0, text, fontsize=fs)
    fig.canvas.draw()
    w = t.get_window_extent(fig.canvas.get_renderer()).width / fig.dpi
    t.remove()
    return w


def columns(fig, spec, fs):
    """Measured widths in inches of the two columns: Op and BW (GB/s)."""
    labels = ["Op"] + [op_text(cond, lab) for cond, rows in spec["groups"]
                       for lab, _ in rows]
    values = [HEADER] + [cells[0] for _, rows in spec["groups"]
                         for _, cells in rows]
    widths = [max(_width_in(fig, s, fs) for s in col) + 2 * PAD_IN
              for col in (labels, values)]
    if any(cond for cond, _ in spec["groups"]):
        widths[0] += CONDITION_W_IN
    return widths


def measure(fig, spec, fs):
    """Total table width, inches."""
    return sum(columns(fig, spec, fs))


def draw(fig, spec, fs, ink, top, floor=0.0):
    """Draw the table right-aligned at RIGHT, top rule at @top, bottom rule no
    lower than @floor (figure fractions).  The row pitch shrinks from PITCH_IN
    if the rows must fit above @floor, never below MIN_PITCH_IN.
    Returns (left edge, [Text], bottom rule y). [C64]
    """
    W, H = fig.get_size_inches()
    widths = columns(fig, spec, fs)
    x = [RIGHT - sum(widths) / W]
    for w in widths:
        x.append(x[-1] + w / W)
    centers = [(a + b) / 2 for a, b in zip(x, x[1:])]

    def row_span(cond, label):
        return op_text(cond, label).count("\n") + 1

    lines = HEADER_ROWS + sum(row_span(cond, label)
                              for cond, rows in spec["groups"]
                              for label, _ in rows)
    pitch_in = min(PITCH_IN, ((top - floor) * H - 2 * BODY_GAP_IN) / lines)
    if pitch_in < MIN_PITCH_IN:
        raise RuntimeError(f"{lines} table rows need {lines * MIN_PITCH_IN:.2f} in; "
                           f"{(top - floor) * H:.2f} in is free")
    pitch = pitch_in / H
    texts = []

    gap = BODY_GAP_IN / H

    def row_y(row):          # top edge of text row @row; body rows sit @gap lower
        return top - row * pitch - (gap if row >= HEADER_ROWS else 0)

    def put(cx, row, s, **kw):
        texts.append(fig.text(cx, row_y(row) - 0.5 * pitch, s, fontsize=fs,
                              color=ink, ha="center", va="center", **kw))

    def rule(y, x0, x1, lw):
        fig.add_artist(Line2D([x0, x1], [y, y], transform=fig.transFigure,
                              color=ink, linewidth=lw, solid_capstyle="butt"))

    rule(top, x[0], x[-1], RULE_LW)
    put(centers[0], (HEADER_ROWS - 1) / 2, "Op")
    put(centers[1], (HEADER_ROWS - 1) / 2, HEADER, linespacing=0.95)
    rule(top - HEADER_ROWS * pitch, x[0], x[-1], RULE_LW)
    row = HEADER_ROWS
    for gi, (cond, rows) in enumerate(spec["groups"]):
        if gi:
            rule(row_y(row), x[0], x[-1], GROUP_LW)
        condition_width = CONDITION_W_IN / W if cond else 0
        if cond:
            texts.append(fig.text(x[0] + condition_width / 2,
                                  row_y(row) - sum(row_span(cond, label) for label, _ in rows) / 2 * pitch,
                                  ' '.join(cond.split()), rotation=90,
                                  fontsize=fs, color=ink, ha="center", va="center"))
        for label, cells in rows:
            span = row_span(cond, label)
            center_row = row + (span - 1) / 2
            put(centers[0] + condition_width / 2, center_row, op_text(cond, label),
                linespacing=0.95)
            put(centers[1], center_row, cells[0])
            row += span
    bottom = row_y(row) - gap
    rule(bottom, x[0], x[-1], RULE_LW)
    return x[0], texts, bottom


def check(fig, texts, gap_pt=1.0):
    """No two table texts overlap and every one sits on the canvas."""
    fig.canvas.draw()
    r = fig.canvas.get_renderer()
    boxes = [t.get_window_extent(r) for t in texts]
    W, H = fig.bbox.width, fig.bbox.height
    gap = gap_pt * fig.dpi / 72
    for i, a in enumerate(boxes):
        if a.x0 < 0 or a.y0 < 0 or a.x1 > W or a.y1 > H:
            raise RuntimeError(f"table text leaves the canvas: {texts[i].get_text()!r}")
        for j in range(i + 1, len(boxes)):
            b = boxes[j]
            if not (a.x1 + gap <= b.x0 or b.x1 + gap <= a.x0
                    or a.y1 <= b.y0 or b.y1 <= a.y0):
                raise RuntimeError("table texts overlap: %r / %r"
                                   % (texts[i].get_text(), texts[j].get_text()))
    return boxes
