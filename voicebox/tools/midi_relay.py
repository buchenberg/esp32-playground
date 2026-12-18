#!/usr/bin/env python3
"""midi_relay — bridge a Mac-side MIDI keyboard to voicebox over WebSocket.

    uv run --with mido --with python-rtmidi tools/midi_relay.py
    uv run --with mido --with python-rtmidi tools/midi_relay.py --host 192.168.0.82
    uv run --with mido --with python-rtmidi tools/midi_relay.py --host voicebox-esp32.local --input "KeyLab"

(or:  pip3 install mido python-rtmidi  in a venv, then  python3 tools/midi_relay.py)

The board speaks the same protocol as the page's in-browser bridge: a TEXT
"midi" frame on ws://<host>:81/ws registers the control role, then 3-byte
binary frames [status & 0xf0, note, velocity].  Web MIDI in the browser needs
a secure context, which http://<ip> is not — this relay has no such rule.
"""

import argparse
import base64
import hashlib
import os
import socket
import struct
import sys

GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"


def die(msg):
    print(f"midi_relay: {msg}", file=sys.stderr)
    sys.exit(1)


def ws_connect(host, port):
    sock = socket.create_connection((host, port), timeout=10)
    key = base64.b64encode(os.urandom(16)).decode()
    req = (f"GET /ws HTTP/1.1\r\nHost: {host}:{port}\r\n"
           "Upgrade: websocket\r\nConnection: Upgrade\r\n"
           f"Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n")
    sock.sendall(req.encode())
    resp = b""
    while b"\r\n\r\n" not in resp:
        chunk = sock.recv(4096)
        if not chunk:
            die("handshake failed: connection closed")
        resp += chunk
    head = resp.split(b"\r\n\r\n", 1)[0].decode(errors="replace")
    if "101" not in head.split("\r\n")[0]:
        die(f"handshake failed: {head.splitlines()[0]}")
    accept = base64.b64encode(
        hashlib.sha1((key + GUID).encode()).digest()).decode()
    if accept not in head:
        die("handshake failed: bad accept key")
    return sock


def ws_send_text(sock, text):
    payload = text.encode()
    head = bytes([0x81])  # FIN + text
    mask = os.urandom(4)
    n = len(payload)
    if n < 126:
        head += bytes([0x80 | n])
    elif n < 65536:
        head += bytes([0x80 | 126]) + struct.pack(">H", n)
    else:
        head += bytes([0x80 | 127]) + struct.pack(">Q", n)
    masked = bytes(b ^ mask[i % 4] for i, b in enumerate(payload))
    sock.sendall(head + mask + masked)


def ws_send_binary(sock, data):
    payload = bytes(data)
    head = bytes([0x82])  # FIN + binary
    mask = os.urandom(4)
    n = len(payload)
    if n < 126:
        head += bytes([0x80 | n])
    else:
        head += bytes([0x80 | 126]) + struct.pack(">H", n)
    masked = bytes(b ^ mask[i % 4] for i, b in enumerate(payload))
    sock.sendall(head + mask + masked)


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--host", default="192.168.0.82",
                    help="board hostname or ip (default: %(default)s)")
    ap.add_argument("--port", default=81, type=int,
                    help="websocket port (default: %(default)s)")
    ap.add_argument("--input", default=None,
                    help="substring of the MIDI input name to use")
    args = ap.parse_args()

    try:
        import mido
    except ImportError:
        die("mido/python-rtmidi missing:  pip3 install mido python-rtmidi")

    names = mido.get_input_names()
    if not names:
        die("no MIDI inputs — connect the keyboard first")
    chosen = [n for n in names if args.input and args.input.lower() in n.lower()]
    if args.input and not chosen:
        die(f"no input matches {args.input!r}; have: {names}")
    target = chosen[0] if chosen else names[0]
    others = [n for n in names if n != target]

    sock = ws_connect(args.host, args.port)
    ws_send_text(sock, "midi")
    print(f"midi_relay: {target} -> ws://{args.host}:{args.port}/ws")
    if others:
        print(f"midi_relay: ignoring {', '.join(others)} (--input to pick)")

    with mido.open_input(target) as inp:
        try:
            for msg in inp:
                if msg.type in ("note_on", "note_off"):
                    status = 0x90 if (msg.type == "note_on" and msg.velocity > 0) else 0x80
                    ws_send_binary(sock, [status, msg.note, msg.velocity])
                    kind = "on " if status == 0x90 else "off"
                    print(f"  note {kind} {msg.note:3d} vel {msg.velocity:3d}")
                elif msg.type == "control_change":
                    ws_send_binary(sock, [0xB0, msg.control, msg.value])
                # other messages (clock, aftertouch, ...) are not mapped yet
        except KeyboardInterrupt:
            print("\nmidi_relay: bye")
        except (BrokenPipeError, ConnectionResetError):
            die("board closed the connection")
        finally:
            sock.close()


if __name__ == "__main__":
    main()
