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

The default listener is 127.0.0.1 on port 8082. The example overrides the
port to 8081. `make` checks for libwebsockets, json-c, OpenSSL and SQLite
through pkg-config before compiling. Override CC, CFLAGS, CPPFLAGS, LDFLAGS,
PKG_CONFIG or PYTHON as needed. `make clean` removes the local executables.

## Trust and compatibility boundaries

* **Deployment.** This directory builds independently of the top-level
  project. It does not install a service, modify guacd or package browser
  assets. The browser talks HTTP and WebSocket to the C process. Each
  tunnel uses a separate connection to guacd. Keep both listeners private.
  The optional certificate and key settings protect the browser listener.
* **Authentication.** Local SQLite users sign in with a password. The
  prototype checks the disabled flag and the stored SHA-256 password digest
  using the uppercase hexadecimal salt when present. This compatibility
  format lacks an adaptive password work factor. Use disposable accounts.
  Bearer tokens live in memory. The default lifetime is 10080 minutes.
  Restarting the service drops tokens and in-memory tunnel state.
* **Authorization.** A direct READ grant permits a connection without giving
  the browser access to its saved parameter values. Fetching connection or
  sharing-profile parameters requires UPDATE or system ADMINISTER. Treat
  editors as trusted with credentials and with guacd-side file paths.
  User-group membership and permission management are partial. Do not
  assume effective nested grants or administrative behavior match JDBC.
* **Storage.** SQLite is embedded in the web process. The schema stores
  users, permissions, connection definitions and connection history.
  Connection and profile parameters may contain plaintext credentials.
  Protect the database, its directory, journals and backups. The test schema
  does not migrate an existing database.
* **Quick Connect.** Ad-hoc connections belong to the creating login.
  Only hostname, port, username and password are allowed by default.
  An empty allowlist permits all parameters. Denied names take precedence.
  Parameter filtering does not constrain network destinations.
* **Sessions.** Retention, attachment across logins and thumbnails are
  disabled by default. Explicitly enabling retention requires compatible
  browser and daemon support for reattachment and display replay.
  Cross-login attachment requires the same user. The detached timeout
  and per-user limit are unlimited at zero. Set finite limits for tests.
* **Feature coverage.** SSH, Telnet, VNC and RDP are the intended targets.
  This web tier does not load Java extensions or implement external identity
  providers. Editing sharing profiles does not establish end-to-end guest
  sharing support. Connection history is metadata, separate from recordings
  written by guacd. Recording playback, transfers, sharing and extension
  compatibility require separate integration testing.

Keep this prototype on an isolated network. Maintainers should decide whether
a standalone implementation belongs in this repository and which API and
authorization guarantees must be shared before production consideration.

## Observed server memory

A disposable 32-bit ARMv7 Linux environment used this standalone executable
built with GCC and -Os, a development guacd and a separately built browser
client. Session retention and thumbnails were disabled. Each value is the
median in MiB across ten samples spaced approximately 0.5 seconds apart.
The SSH workload used a single loopback test endpoint.

| Workload | Resident PSS | Summed RSS | SwapPss |
| --- | ---: | ---: | ---: |
| Fresh loopback stack, no sessions | 7.2 | 12.9 | 0.0 |
| Same stack, one browser-connected SSH session | 17.1 | 33.4 | 0.0 |

Run `python3 tests/memory.py WEB_PID GUACD_PID` with permission to read the
processes' Linux smaps_rollup files. Include the two parent PIDs only. The
script follows their children. SQLite runs inside the web process. PSS
apportions shared pages across processes. Summed RSS can count shared pages
multiple times. Swap is reported separately. Browser, connection targets,
external proxies, kernel allocations and non-mapped filesystem cache are
outside the measurement.
These snapshots do not establish peak requirements, scaling or savings
relative to Java. Desktop dimensions, graphics and host memory pressure matter.
