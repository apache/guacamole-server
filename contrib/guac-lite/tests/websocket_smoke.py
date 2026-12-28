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

"""Small dependency-free WebSocket/guacd bridge smoke test.

The native service must already be running against a disposable database. The
mock guacd validates the initial instruction sequence without contacting a
real remote desktop.
"""

import base64
import os
import socket
import sys
import threading
import urllib.parse


def instruction(fields):
    return b",".join((str(len(value)).encode() + b"." + value.encode())
                      for value in fields) + b";"


def read_instruction(conn, buffer):
    fields = []
    position = 0
    while True:
        while True:
            dot = buffer.find(b".", position)
            if dot >= 0:
                break
            chunk = conn.recv(8192)
            if not chunk:
                raise RuntimeError("guacd closed during handshake")
            buffer += chunk
        size = int(buffer[position:dot])
        value_start = dot + 1
        while len(buffer) < value_start + size + 1:
            chunk = conn.recv(8192)
            if not chunk:
                raise RuntimeError("guacd closed during handshake")
            buffer += chunk
        value_end = value_start + size
        fields.append(buffer[value_start:value_end].decode())
        delimiter = buffer[value_end]
        if delimiter == ord(";"):
            return fields, buffer[value_end + 1:]
        if delimiter != ord(","):
            raise RuntimeError("invalid Guacamole instruction")
        position = value_end + 1


def mock_guacd(port, error, state, started):
    try:
        listener = socket.socket()
        listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        listener.bind(("127.0.0.1", port))
        listener.listen(1)
        listener.settimeout(10)
        started.set()
        conn, _ = listener.accept()
        conn.settimeout(10)
        buffer = b""
        selected, buffer = read_instruction(conn, buffer)
        state.append(selected[0])
        if selected[0] != "select":
            raise RuntimeError("native service did not select a connection")
        conn.sendall(instruction(["args", "VERSION_1_5_0", "hostname", "port", "username"]))
        connected = False
        while not connected:
            fields, buffer = read_instruction(conn, buffer)
            state.append(fields[0])
            if fields[0] == "connect":
                connected = True
        conn.sendall(instruction(["ready", "mock-connection"]))
        conn.settimeout(3)
        try:
            conn.recv(1024)
        except socket.timeout:
            pass
        conn.close()
        listener.close()
    except Exception as exc:  # pragma: no cover - surfaced by the caller
        error.append(exc)


def recv_frame(conn):
    header = conn.recv(2)
    if len(header) != 2:
        raise RuntimeError("WebSocket closed before frame")
    length = header[1] & 0x7F
    if length == 126:
        length = int.from_bytes(conn.recv(2), "big")
    elif length == 127:
        length = int.from_bytes(conn.recv(8), "big")
    mask = conn.recv(4) if header[1] & 0x80 else None
    payload = bytearray()
    while len(payload) < length:
        payload.extend(conn.recv(length - len(payload)))
    if mask:
        payload = bytearray(byte ^ mask[i % 4] for i, byte in enumerate(payload))
    return header[0] & 0x0F, bytes(payload)


def send_frame(conn, payload, opcode=1, final=True):
    key = os.urandom(4)
    length = len(payload)
    first_byte = (0x80 if final else 0) | opcode
    if length < 126:
        header = bytes([first_byte, 0x80 | length])
    elif length < 65536:
        header = bytes([first_byte, 0x80 | 126]) + length.to_bytes(2, "big")
    else:
        header = bytes([first_byte, 0x80 | 127]) + length.to_bytes(8, "big")
    conn.sendall(header + key + bytes(byte ^ key[i % 4] for i, byte in enumerate(payload)))


def send_fragmented_text(conn, payload):
    midpoint = max(1, len(payload) // 2)
    send_frame(conn, payload[:midpoint], opcode=1, final=False)
    send_frame(conn, payload[midpoint:], opcode=0, final=True)


def main():
    if len(sys.argv) != 5:
        raise SystemExit("usage: websocket_smoke.py native-port guacd-port token connection-id")
    native_port, guacd_port = int(sys.argv[1]), int(sys.argv[2])
    token, connection_id = sys.argv[3], sys.argv[4]
    error = []
    state = []
    started = threading.Event()
    thread = threading.Thread(target=mock_guacd, args=(guacd_port, error, state, started), daemon=True)
    thread.start()
    if not started.wait(5):
        if error:
            raise error[0]
        raise RuntimeError("mock guacd did not start")

    key = base64.b64encode(os.urandom(16)).decode()
    query = urllib.parse.urlencode({
        "token": token, "GUAC_DATA_SOURCE": os.environ.get("GUAC_DATA_SOURCE", "sqlite"),
        "GUAC_ID": connection_id,
        "GUAC_TYPE": "c", "GUAC_WIDTH": "1024", "GUAC_HEIGHT": "768", "GUAC_DPI": "96",
        "GUAC_TIMEZONE": "UTC", "GUAC_AUDIO": "audio/L16;rate=44100,channels=2",
    })
    conn = socket.create_connection(("127.0.0.1", native_port), timeout=10)
    conn.sendall((
        f"GET /websocket-tunnel?{query} HTTP/1.1\r\n"
        f"Host: 127.0.0.1:{native_port}\r\n"
        "Upgrade: websocket\r\nConnection: Upgrade\r\n"
        f"Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n"
        "Sec-WebSocket-Protocol: guacamole\r\n\r\n"
    ).encode())
    response = b""
    while b"\r\n\r\n" not in response:
        response += conn.recv(4096)
    if b" 101 " not in response.split(b"\r\n", 1)[0]:
        raise RuntimeError("native service did not upgrade WebSocket")
    try:
        frame_type, payload = recv_frame(conn)
        if frame_type != 1 or not payload.startswith(b"0.,"):
            raise RuntimeError("native service did not send tunnel UUID")
        send_fragmented_text(conn, b"0.,4.ping,3.123;")
        frame_type, payload = recv_frame(conn)
        if frame_type != 1 or payload != b"0.,4.ping,3.123;":
            raise RuntimeError("native service did not answer internal ping")
    except Exception:
        thread.join(timeout=1)
        if error:
            raise error[0]
        if state:
            raise RuntimeError("native tunnel stopped after guacd instructions: " + ",".join(state))
        raise
    conn.close()
    thread.join(timeout=5)
    if error:
        raise error[0]
    print("native WebSocket/guacd bridge smoke test passed")


if __name__ == "__main__":
    main()
