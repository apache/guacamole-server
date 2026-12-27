"""Measure Linux server process trees. Pass web and guacd parent PIDs."""

from pathlib import Path
from statistics import median
import sys
import time


def sample(roots):
    pending = set(roots)
    visited = set()
    totals = dict(Pss=0, Rss=0, SwapPss=0)
    while pending:
        pid = pending.pop()
        visited.add(pid)
        proc = Path('/proc', str(pid))
        for children in (proc / 'task').glob('*/children'):
            pending.update(set(map(int, children.read_text().split())) - visited)
        fields = {}
        for line in (proc / 'smaps_rollup').read_text().splitlines():
            key, _, value = line.partition(':')
            if key in totals:
                fields[key] = int(value.split()[0])
        for key in totals:
            totals[key] += fields[key]
    return totals


if __name__ == '__main__':
    if len(sys.argv) != 3:
        sys.exit('Usage: python3 tests/memory.py WEB_PID GUACD_PID')
    roots = list(map(int, sys.argv[1:]))
    rows = []
    for _ in range(10):
        rows.append(sample(roots))
        time.sleep(0.5)
    for field in rows[0]:
        print(field, round(median(row[field] for row in rows) / 1024, 1), 'MiB')
