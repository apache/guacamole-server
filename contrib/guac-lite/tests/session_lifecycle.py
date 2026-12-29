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

"""Session lifetime checks using a disposable database and mock guacd only."""

import hashlib
import json
import os
from pathlib import Path
import socket
import sqlite3
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse
import urllib.request
import base64

from websocket_smoke import instruction, read_instruction, recv_frame, send_frame


ROOT = Path(__file__).resolve().parents[1]


def wait_for(predicate, seconds=5):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        if predicate():
            return
        time.sleep(0.02)
    raise AssertionError("condition did not become true before deadline")


class MockGuacd:
    def __init__(self):
        self.listener = socket.socket()
        self.listener.bind(("127.0.0.1", 0))
        self.listener.listen()
        self.port = self.listener.getsockname()[1]
        self.connections = []
        self.errors = []
        self.stopped = threading.Event()
        self.threads = []
        self.acceptor = threading.Thread(target=self.accept, daemon=True)
        self.acceptor.start()

    def accept(self):
        self.listener.settimeout(0.2)
        while not self.stopped.is_set():
            try:
                conn, _ = self.listener.accept()
            except socket.timeout:
                continue
            except OSError:
                return
            state = {"instructions": [], "closed": False}
            self.connections.append(state)
            thread = threading.Thread(target=self.serve, args=(conn, state), daemon=True)
            self.threads.append(thread)
            thread.start()

    def serve(self, conn, state):
        try:
            conn.settimeout(15)
            fields, buffer = read_instruction(conn, b"")
            assert fields[0] == "select"
            conn.sendall(instruction(["args", "VERSION_1_5_0"]))
            while True:
                fields, buffer = read_instruction(conn, buffer)
                if fields[0] == "connect":
                    break
            conn.sendall(instruction(["ready", "mock-session"]))
            while True:
                fields, buffer = read_instruction(conn, buffer)
                state["instructions"].append(fields)
                if fields[0] == "syncstate":
                    conn.sendall(instruction(["sync", "0"]))
        except RuntimeError as exc:
            if str(exc) != "guacd closed during handshake":
                self.errors.append(str(exc))
        except ConnectionResetError:
            pass
        except Exception as exc:
            self.errors.append(str(exc))
        finally:
            state["closed"] = True
            conn.close()

    def close(self):
        self.stopped.set()
        self.listener.close()
        self.acceptor.join(2)
        for thread in self.threads:
            thread.join(2)


def main(mode="default"):
    binary = Path(sys.argv[1] if len(sys.argv) > 1 else ROOT / "guac-lite").resolve()
    mock = MockGuacd()
    process = None
    sockets = []
    with tempfile.TemporaryDirectory(prefix="guac-lifecycle-") as directory:
        work = Path(directory)
        (work / 'ssh.json').write_text(json.dumps(dict(name='ssh', connectionForms=[dict(name='network', fields=[])])))
        db = sqlite3.connect(work / "test.db")
        db.executescript((ROOT / "schema/sqlite/001-init.sql").read_text())
        db.execute("INSERT INTO guacamole_entity(name,type) VALUES('review','USER')")
        db.execute("INSERT INTO guacamole_user(entity_id,password_hash,password_date) "
                   "VALUES(1,?,CURRENT_TIMESTAMP)", (hashlib.sha256(b"test").digest(),))
        db.execute("INSERT INTO guacamole_connection(connection_name,protocol) VALUES('test','ssh')")
        db.execute("INSERT INTO guacamole_connection_permission(entity_id,connection_id,permission) "
                   "VALUES(1,1,'READ')")
        db.commit()
        db.close()
        with socket.socket() as probe:
            probe.bind(("127.0.0.1", 0))
            port = probe.getsockname()[1]
        settings = {
            "default": "session-persistence: true\nsession-cross-browser: true\nsession-thumbnails: true\n",
            "disabled": "",
            "limited": ("session-persistence: true\nmax-sessions-per-user: 1\nsession-cross-browser: false\n"
                        "session-thumbnails: false\ndetached-session-timeout-seconds: 3\n")
        }
        (work / "properties").write_text(
            settings[mode] +
            f"database-backend: sqlite\nsqlite-path: {work / 'test.db'}\n"
            f"guacd-hostname: 127.0.0.1\nguacd-port: {mock.port}\napi-session-timeout: 0\n"
            f"protocols-dir: {work}\n")
        base = f"http://127.0.0.1:{port}"
        log = open(work / "server.log", "w+")
        try:
            process = subprocess.Popen([str(binary), "-c", str(work / "properties"),
                                        "-w", str(ROOT / "web"), "-b", "127.0.0.1", "-p", str(port)],
                                       stdout=log, stderr=log)

            def started():
                assert process.poll() is None, "test server exited"
                try:
                    with urllib.request.urlopen(base + "/api/languages", timeout=0.2):
                        return True
                except OSError:
                    return False

            wait_for(started)
            with urllib.request.urlopen(base + "/api/tokens", b"username=review&password=test") as response:
                token = json.load(response)["authToken"]

            def active():
                request = urllib.request.Request(base + "/api/session/data/sqlite/activeConnections",
                                                 headers={"Guacamole-Token": token})
                with urllib.request.urlopen(request, timeout=2) as response:
                    return json.load(response)

            def connect(uuid=None, reject=False, handoff=False):
                query = urllib.parse.urlencode({"token": token, "GUAC_DATA_SOURCE": "sqlite",
                    "GUAC_HANDOFF": int(handoff), "GUAC_ID": uuid or "1", "GUAC_TYPE": "a" if uuid else "c",
                    "GUAC_WIDTH": "1024", "GUAC_HEIGHT": "768", "GUAC_DPI": "288" if uuid else "96"})
                conn = socket.create_connection(("127.0.0.1", port), timeout=5)
                sockets.append(conn)
                key = base64.b64encode(os.urandom(16)).decode()
                conn.sendall((f"GET /websocket-tunnel?{query} HTTP/1.1\r\nHost: localhost\r\n"
                    "Upgrade: websocket\r\nConnection: Upgrade\r\n"
                    f"Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n"
                    "Sec-WebSocket-Protocol: guacamole\r\n\r\n").encode())
                header = b""
                while not header.endswith(b"\r\n\r\n"):
                    byte = conn.recv(1)
                    assert byte, "closed before WebSocket upgrade"
                    header += byte
                assert b" 101 " in header.split(b"\r\n")[0]
                if reject:
                    try:
                        kind, payload = recv_frame(conn)
                        assert kind == 8, "unexpected session acceptance"
                    except RuntimeError as error:
                        assert str(error) == "WebSocket closed before frame"
                    conn.close()
                    return
                kind, payload = recv_frame(conn)
                assert kind == 1 and payload.startswith(b"0.,")
                assigned = payload.split(b".", 2)[2].split(b";", 1)[0].decode()
                if uuid:
                    assert assigned == uuid
                return conn, assigned

            with urllib.request.urlopen(base + "/session-policy.js", timeout=3) as response:
                flags = response.read().decode()
                assert 'persistent:' + str(mode != "disabled").lower() in flags
                assert 'thumbnails:' + str(mode == "default").lower() in flags
                assert response.headers['Cache-Control'] == 'no-store'
            conn, uuid = connect()
            if mode != "default":
                wait_for(lambda: uuid in active())
                conn.close()
                if mode == "disabled":
                    wait_for(lambda: not active(), seconds=2)
                    print("persistence disabled closes the session")
                    return
                original_token = token
                with urllib.request.urlopen(base + "/api/tokens", b"username=review&password=test") as response:
                    token = json.load(response)["authToken"]
                assert token != original_token
                assert active()[uuid]['connectable'] is False
                connect(uuid, reject=True, handoff=True)
                connect(reject=True)
                token = original_token
                reopened, _ = connect(uuid)
                time.sleep(3.2)
                assert uuid in active(), "expiry was not cancelled on resume"
                reopened.close()
                wait_for(lambda: not active(), seconds=6)
                assert mock.connections[0]["closed"]
                fresh, next_uuid = connect()
                assert next_uuid != uuid
                fresh.close()
                print("login isolation, capacity, timeout, cancellation and slot reuse passed")
                return
            send_frame(conn, instruction(["", "ping", "123"]) + instruction(["size", "1234", "900"]))
            wait_for(lambda: mock.connections and ["size", "1234", "900"] in mock.connections[0]["instructions"])
            assert active()[uuid]["startDate"] > 1_000_000_000_000
            time.sleep(17)  # Exceed guacd's input timeout without browser traffic.
            assert uuid in active()
            state = mock.connections[0]
            assert not state["closed"] and len(state["instructions"]) >= 3
            print("silent attached browser survives upstream timeout", flush=True)
            conn.close()
            before = len(state["instructions"])
            wait_for(lambda: len(state["instructions"]) > before, seconds=7)
            # A fresh login must still be able to retrieve resumed protocol metadata.
            with urllib.request.urlopen(base + "/api/tokens", b"username=review&password=test") as response:
                token = json.load(response)["authToken"]
            resumed, _ = connect(uuid)
            assert len(mock.connections) == 1, "reattach created another upstream session"
            wait_for(lambda: ["syncstate"] in state["instructions"])
            assert ["size", "1234", "900", "96"] in state["instructions"]
            request = urllib.request.Request(base + f"/api/session/tunnels/{uuid}/protocol",
                                             headers={"Guacamole-Token": token})
            with urllib.request.urlopen(request, timeout=2) as response:
                protocol = json.load(response)
            assert protocol["name"] == "ssh" and protocol["connectionForms"]
            assert protocol["initialDpi"] == 96
            # A background reconnect cannot take over a live session.
            with urllib.request.urlopen(base + "/api/tokens", b"username=review&password=test") as response:
                token = json.load(response)["authToken"]
            connect(uuid, reject=True)
            moved, _ = connect(uuid, handoff=True)
            assert len(mock.connections) == 1
            send_frame(moved, instruction(["size","811","613"]))
            wait_for(lambda: ["size","811","613"] in state["instructions"])
            resumed.close()
            assert uuid in active()
            resumed, _ = connect(uuid, handoff=True)
            moved.close()
            send_frame(resumed, instruction(["size","812","614"]))
            wait_for(lambda: ["size","812","614"] in state["instructions"])
            print("live handoff in both directions with one upstream session passed", flush=True)
            send_frame(resumed, instruction(["disconnect"]))
            resumed.close()
            wait_for(lambda: not active())
            print("detached heartbeat, UUID resume, and explicit close passed", flush=True)

            # Exercise reader/worker/WebSocket completion in varying orders.
            for index in range(30):
                conn, uuid = connect()
                if index % 2:
                    send_frame(conn, instruction(["disconnect"]))
                conn.close()
            wait_for(lambda: len(mock.connections) == 31)
            attached, _ = connect()
            process.terminate()
            assert process.wait(timeout=10) == 0, "shutdown failed"
            mock.close()
            assert not mock.errors, mock.errors
            print("concurrent cleanup and shutdown with attached/detached sessions passed", flush=True)
        finally:
            for conn in sockets:
                conn.close()
            if process and process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()
            mock.close()
            log.seek(0)
            output = log.read()
            log.close()
            if sys.exc_info()[0] or "ERROR: AddressSanitizer" in output or "runtime error:" in output:
                print(output, file=sys.stderr)
                if not sys.exc_info()[0]:
                    raise AssertionError("sanitizer reported an error")


if __name__ == "__main__":
    for mode in ("disabled", "limited", "default"):
        main(mode)
