"""Check selected paper values at the precision shown in claims.csv."""
import csv
from decimal import Decimal
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def read(path):
    with path.open(newline="") as stream:
        return list(csv.DictReader(stream))


def calculate(claim):
    table = ROOT / "doc/writing/plots" / (claim["table"] + ".csv")
    filters = dict(pair.split("=", 1) for pair in claim["filters"].split())
    rows = [r for r in read(table) if all(r[k].replace(" ", "_") == v for k, v in filters.items())]
    op = claim["operation"]
    field = claim["field"]
    values = [Decimal(r[field]) for r in rows]
    if op == "max":
        return max(values)
    if op == "constant":
        value, = set(values)
        return value
    if op == "rung6-0":
        def at(n):
            val, = [Decimal(r[field]) for r in rows if r["rung"] == n]
            return val
        return at("6") - at("0")
    value, = values
    if op == "decimal":
        return value * 2**30 / 10**9
    if op == "value":
        return value
    raise ValueError(op)


def check():
    results = {}
    for claim in read(ROOT / "artifact/claims.csv"):
        key = claim["figure"] + " " + claim["quantity"]
        expected = Decimal(claim["expected"])
        value = calculate(claim)
        if value.quantize(expected) != expected:
            raise ValueError(f"{key} expected {expected}, got {value}")
        results[key] = str(value)
    return results


if __name__ == "__main__":
    print(f"Checked {len(check())} numeric anchors.")
