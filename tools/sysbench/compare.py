#!/usr/bin/env python3
"""compare.py <a.log> <b.log>: sysbench results side by side (best time of each operation, us)."""
import sys


def read(path):
    rows = (line.split() for line in open(path, errors="replace") if line.startswith("sysbench "))
    return {r[1]: int(r[2]) for r in rows if len(r) == 4}


a, b = read(sys.argv[1]), read(sys.argv[2])
print("%-15s%10s%10s  ratio" % ("operation", "a", "b"))
for op in a:
    if op in b:
        print("%-15s%10.2f%10.2f%7.1f" % (op, a[op] / 1000, b[op] / 1000, b[op] / max(a[op], 1)))
