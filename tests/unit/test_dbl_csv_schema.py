"""device_bw_lat_probe.c: DBL_CSV_HEADER column count must equal the number of
conversions in emit_row()'s format string.  The header and the format are two
hand-maintained lists 1800 lines apart; nine times out of ten a new column is
added to one and not the other, and the CSV silently shifts.  This test reads
the C source, so it needs neither root nor the FPGA."""
import pathlib
import re

SRC = (pathlib.Path(__file__).resolve().parents[2]
       / "src/experiments/device_bw_lat/device_bw_lat_probe.c")

_LIT = re.compile(r'"((?:[^"\\]|\\.)*)"')


def _literals(chunk: str) -> str:
    """Concatenate adjacent C string literals, the way the preprocessor does.
    PRIu64 between two literals is not a literal, so it vanishes -- which is
    right: it expands to "lu" and carries no '%'."""
    return "".join(_LIT.findall(chunk))


def header_columns(src: str):
    m = re.search(r'#define DBL_CSV_HEADER \\\n(.*?)\n\n', src, re.S)
    assert m, "DBL_CSV_HEADER not found"
    return _literals(m.group(1)).split(",")


def emit_row_conversions(src: str) -> int:
    i = src.index("static void emit_row(")
    j = src.index("plat_report_csv_row(ctx->rep,", i)
    k = src.index("cfg->row->name", j)          # first argument after the format
    fmt = _literals(src[j:k]).replace("%%", "")
    return fmt.count("%")


def test_header_matches_format():
    src = SRC.read_text()
    cols = header_columns(src)
    assert len(cols) == emit_row_conversions(src), (
        f"{len(cols)} header columns vs {emit_row_conversions(src)} conversions")


def test_header_has_no_empty_or_duplicate_column():
    cols = header_columns(SRC.read_text())
    assert all(cols), cols
    assert len(set(cols)) == len(cols), [c for c in cols if cols.count(c) > 1]
