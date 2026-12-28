#!/usr/bin/env python3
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

"""Exercise local API behavior using an isolated service and disposable SQLite DB."""

import hashlib
import http.client
import json
from pathlib import Path
import socket
import sqlite3
import subprocess
import sys
import tempfile
import time
import urllib.parse


ROOT = Path(__file__).resolve().parents[1]


def main():
    binary = Path(sys.argv[1] if len(sys.argv) > 1 else ROOT / "guac-lite").resolve()
    with tempfile.TemporaryDirectory(prefix="guac-api-") as directory:
        work = Path(directory)
        db = sqlite3.connect(work / "test.db")
        db.executescript((ROOT / "schema/sqlite/001-init.sql").read_text())
        for name in ("admin", "reader"):
            entity = db.execute("INSERT INTO guacamole_entity(name,type) VALUES(?,'USER')", (name,)).lastrowid
            db.execute("INSERT INTO guacamole_user(entity_id,password_hash,password_date) VALUES(?,?,CURRENT_TIMESTAMP)",
                       (entity, hashlib.sha256(b"test").digest()))
        db.execute("INSERT INTO guacamole_system_permission VALUES(1,'ADMINISTER')")
        db.execute("INSERT INTO guacamole_connection_group(connection_group_name) VALUES('parent')")
        db.execute("INSERT INTO guacamole_connection_group(connection_group_name,parent_id) VALUES('child',1)")
        db.execute("INSERT INTO guacamole_connection(connection_name,protocol,parent_id) VALUES('original','ssh',2)")
        db.execute("INSERT INTO guacamole_connection_permission VALUES(2,1,'READ')")
        db.execute("INSERT INTO guacamole_connection_parameter VALUES(1,'hostname','original-host')")
        db.execute("INSERT INTO guacamole_sharing_profile VALUES(1,'profile',1)")
        db.execute("INSERT INTO guacamole_sharing_profile_permission VALUES(2,1,'READ')")
        db.execute("INSERT INTO guacamole_sharing_profile_parameter VALUES(1,'password','fixture')")
        db.executemany("INSERT INTO guacamole_connection_history(user_id,username,connection_id,connection_name,start_date) "
                       "VALUES(1,'admin',1,?,'2020-01-02 03:04:05')", [(f"history-{i}",) for i in range(1500)])
        db.execute("CREATE TRIGGER fail_parameter BEFORE INSERT ON guacamole_connection_parameter "
                   "WHEN NEW.parameter_name='fail' BEGIN SELECT RAISE(ABORT,'regression failure'); END")
        db.commit()
        with socket.socket() as probe:
            probe.bind(("127.0.0.1", 0))
            port = probe.getsockname()[1]
        (work / "properties").write_text(
            f"database-backend: sqlite\nsqlite-path: {work / 'test.db'}\napi-session-timeout: 0\n"
            "bind-port: 0\nbind-host: invalid.local\nweb-root: /nonexistent\n")
        with open(work / "server.log", "w+") as log:
            process = subprocess.Popen([str(binary), "-c", str(work / "properties"),
                                        "-w", str(ROOT / "web"), "-b", "127.0.0.1", "-p", str(port)],
                                       stdout=log, stderr=log)
            connection = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
            try:
                for _ in range(100):
                    assert process.poll() is None, "server exited during startup"
                    try:
                        connection.connect()
                        break
                    except OSError:
                        time.sleep(0.05)
                token = None

                def request(method, path, value=None, expected=200, form=False):
                    headers = {"Guacamole-Token": token} if token else {}
                    data = None
                    if value is not None:
                        data = urllib.parse.urlencode(value) if form else json.dumps(value)
                        headers["Content-Type"] = "application/x-www-form-urlencoded" if form else "application/json"
                    connection.request(method, path, data, headers)
                    response = connection.getresponse()
                    body = response.read()
                    assert response.status == expected, (method, path, response.status, body[:500])
                    return json.loads(body)

                token = request("POST", "/api/tokens", {"username": "admin", "password": "test"}, form=True)["authToken"]
                prefix = "/api/session/data/sqlite"
                paths = [prefix + "/" + kind + "/1/parameters"
                         for kind in ("connections", "sharingProfiles")]
                assert request("GET", paths[0])["hostname"] == "original-host"
                assert request("GET", paths[1])["password"] == "fixture"
                for index in range(20):
                    name = f"team-{index}-é"
                    result = request("POST", prefix + "/userGroups", {"identifier": name})
                    assert result["identifier"] == name
                print("user-group creation and repeated HTTP requests passed", flush=True)

                details = {"name": "changed", "protocol": "ssh", "parameters": {"hostname": "changed", "fail": "x"}}
                request("PUT", prefix + "/connections/1", details, expected=500)
                assert db.execute("SELECT connection_name FROM guacamole_connection WHERE connection_id=1").fetchone()[0] == "original"
                assert db.execute("SELECT parameter_value FROM guacamole_connection_parameter WHERE connection_id=1").fetchall() == [("original-host",)]
                request("POST", prefix + "/connections", details, expected=500)
                assert db.execute("SELECT count(*) FROM guacamole_connection").fetchone()[0] == 1
                details["parameters"] = []
                request("PUT", prefix + "/connections/1", details, expected=500)
                assert db.execute("SELECT connection_name FROM guacamole_connection WHERE connection_id=1").fetchone()[0] == "original"
                request("POST", prefix + "/users", {"username": "bad", "password": "test", "attributes": []}, expected=500)
                assert not db.execute("SELECT 1 FROM guacamole_entity WHERE name='bad'").fetchall()
                request("PATCH", prefix + "/self/permissions", [{"op": None, "path": "/systemPermissions", "value": "CREATE_USER"}], expected=400)
                request("PUT", prefix + "/users/missing/password", {"oldPassword": "test", "newPassword": "changed"}, expected=404)
                assert request("GET", "/api/languages")["en"] == "English"
                print("failed writes roll back completely; malformed patches preserve service", flush=True)

                request("PUT", prefix + "/connectionGroups/1", {"name": "parent", "parentIdentifier": "2"}, expected=400)
                assert db.execute("SELECT parent_id FROM guacamole_connection_group WHERE connection_group_id=1").fetchone()[0] is None
                subtree = request("GET", prefix + "/connectionGroups/2/tree")
                assert subtree["identifier"] == "2" and len(subtree["childConnections"]) == 1
                request("GET", prefix + "/connectionGroups/999/tree", expected=404)
                history = request("GET", prefix + "/history/connections")
                assert len(history) == 1500 and all(row["startDate"] == 1577934245000 for row in history)
                assert not any(row["active"] for row in history)
                print("folder cycles, subtree selection, large responses, and history dates passed", flush=True)

                identifier = request("POST", "/api/session/ext/quickconnect/create", {
                    "uri": "ssh://a+b:p+q@[::1]:2222/?username=ignored&password=ignored&hostname=other"
                }, form=True)["identifier"]
                quick = "/api/session/data/quickconnect/connections/" + identifier
                parameters = request("GET", quick + "/parameters")
                assert parameters["username"] == "a+b" and parameters["password"] == "p+q"
                assert parameters["hostname"] == "other"
                assert request("GET", quick)["name"] == "ssh://a+b@other:2222/"
                identifier = request("POST", "/api/session/ext/quickconnect/create", {"uri": "ssh://[::1]:2222/"}, form=True)["identifier"]
                assert request("GET", "/api/session/data/quickconnect/connections/" + identifier)["name"] == "ssh://[::1]:2222/"
                print("Quick Connect credentials, duplicate parameters, and IPv6 passed", flush=True)

                token = request("POST", "/api/tokens", {"username": "reader", "password": "test"}, form=True)["authToken"]
                for path in paths:
                    request("GET", path, expected=403)
                request("GET", quick + "/parameters", expected=404)
                print("READ cannot disclose saved parameters or another login's Quick Connect data", flush=True)
                db.execute("INSERT INTO guacamole_connection_permission VALUES(2,1,'UPDATE')")
                db.execute("INSERT INTO guacamole_sharing_profile_permission VALUES(2,1,'UPDATE')")
                db.commit()
                assert request("GET", paths[0])["hostname"] == "original-host"
                assert request("GET", paths[1])["password"] == "fixture"
                print("UPDATE allows editing connection and profile parameters", flush=True)
                tree = request("GET", prefix + "/connectionGroups/ROOT/tree")
                assert tree["childConnectionGroups"][0]["childConnectionGroups"][0]["childConnections"][0]["identifier"] == "1"
                print("readable connections remain visible under their ancestor folders", flush=True)
            finally:
                connection.close()
                if process.poll() is None:
                    process.terminate()
                try:
                    code = process.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    process.kill()
                    code = process.wait()
                log.seek(0)
                output = log.read()
                db.close()
                failed = code != 0 or "ERROR: AddressSanitizer" in output or "runtime error:" in output
                if sys.exc_info()[0] or failed:
                    print(output, file=sys.stderr)
                if failed and not sys.exc_info()[0]:
                    raise AssertionError(f"test server failed: {code}")


if __name__ == "__main__":
    main()
