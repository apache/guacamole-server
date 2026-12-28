<!--
/*
 * Licensed to the Apache Software Foundation (ASF) under one
 * or more contributor license agreements.  See the NOTICE file
 * distributed with this work for additional information
 * regarding copyright ownership.  The ASF licenses this file
 * to you under the Apache License, Version 2.0 (the
 * "License"); you may not use this file except in compliance
 * with the License.  You may obtain a copy of the License at
 *
 *   http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing,
 * software distributed under the License is distributed on an
 * "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
 * KIND, either express or implied.  See the License for the
 * specific language governing permissions and limitations
 * under the License.
 */
-->

# Optional native web tier prototype

This standalone review prototype serves static assets, a subset of the web API
and WebSocket tunnels to guacd. It uses C and embedded SQLite. It does not
change the default build, require a JVM or launch a database server.

## Local evaluation

Use a disposable Linux environment with a C17 compiler, GNU Make, pkg-config,
libwebsockets, json-c, OpenSSL, SQLite development packages and Python 3.
From contrib/guac-lite run `make` followed by `make check`. The checks use
temporary SQLite fixtures and a simulated guacd. No production accounts,
running Guacamole installation or browser build are required for these tests.

For a manual experiment, use a private directory and initialize a new database
with `sqlite3 test.db < schema/sqlite/001-init.sql`. There is no default user.
See tests/api_regression.py for disposable test user creation. Copy
guacamole.properties.example and set sqlite-path to the absolute database path,
protocols-dir to the directory containing the client protocol JSON definitions,
and web-root to a separately assembled static frontend. Point guacd-hostname
and guacd-port at a local test daemon. Run `./guac-lite -c ./guacamole.properties`
as an unprivileged user. Keep the listener on loopback and use synthetic data.

The development frontend and protocol changes for retained sessions are
separate. Use the supplied configuration to leave resumption disabled.
The default configuration in the code was designed for that modified stack.
Compatibility with the unmodified browser still needs verification.

## Scope for discussion

The target protocols are SSH, Telnet, VNC and RDP. The prototype has its own
authentication, access checks, connection management, history and Quick Connect.
It has no Java extension support. Group permissions, sharing, recording, file
transfer, authentication, password storage, session policy, input validation
and migration all require review before production use. Do not reuse an
existing database or expose this prototype to untrusted networks.

## Observed server memory

Measurements on a single 32-bit ARMv7 Linux host with a modified development
client and guacd. The locally rebuilt web executable matched the tested
installation byte for byte. Each row reports medians in MiB across ten samples
roughly 0.5 seconds apart.

| Workload | Resident PSS | Summed RSS | SwapPss |
| --- | ---: | ---: | ---: |
| Fresh loopback stack, no sessions | 7.6 | 12.9 | 0.0 |
| Same stack, one browser-connected SSH session | 17.4 | 33.6 | 0.0 |
| Separate long-running stack, SSH and RDP | 96.4 | 102.4 | 37.6 |

Run `python3 tests/memory.py WEB_PID GUACD_PID` with permission to read the
processes' Linux smaps_rollup files. Include the two parent PIDs only. The
script follows their children. SQLite runs inside the web process. PSS
apportions shared pages across processes. Summed RSS can count shared pages
multiple times. Swap is reported separately. Browser, connection targets,
external proxies, kernel allocations and non-mapped filesystem cache are
outside the measurement. The mixed workload had substantial swap usage.
These snapshots do not establish peak requirements, scaling or savings
relative to Java. Desktop dimensions, graphics and host memory pressure matter.
