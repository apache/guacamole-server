# Licensed to the Apache Software Foundation (ASF) under one
# or more contributor license agreements.  See the NOTICE file
# distributed with this work for additional information
# regarding copyright ownership.  The ASF licenses this file
# to you under the Apache License, Version 2.0 (the
# "License"); you may not use this file except in compliance
# with the License.  You may obtain a copy of the License at
#
#   http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing,
# software distributed under the License is distributed on an
# "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
# KIND, either express or implied.  See the License for the
# specific language governing permissions and limitations
# under the License.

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
