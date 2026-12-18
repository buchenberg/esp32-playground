#!/usr/bin/env python3
"""stream_check — verify voicebox's WebSocket PCM stream without a browser.

Connects like the page does (ws://<host>:81/ws), parses the binary frames and
reports the effective byte rate against the expected 192 kB/s (48 kHz, int16,
stereo) plus the signal RMS.  Exits nonzero on a broken handshake, a silent
stream, or a rate that has collapsed.

    python3 tools/stream_check.py 192.168.0.82
"""

import base64
import hashlib
import os
import socket
import struct
import sys
import time

GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"


def handshake(sock):
    key = base64.b64encode(os.urandom(16)).decode()
    req = (
        "GET /ws HTTP/1.1\r\n"
        f"Host: {sock.getpeername()[0]}\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        f"Sec-WebSocket-Key: {key}\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n"
    )
    sock.sendall(req.encode())
    buf = b""
    while b"\r\n\r\n" not in buf:
        chunk = sock.recv(4096)
        if not chunk:
            sys.exit("stream_check: connection closed during handshake")
        buf += chunk
    head, _, rest = buf.partition(b"\r\n\r\n")
    if b"101" not in head.split(b"\r\n")[0]:
        sys.exit(f"stream_check: handshake refused: {head[:80]!r}")
    expect = base64.b64encode(hashlib.sha1((key + GUID).encode()).digest()).decode()
    if expect.encode() not in head:
        sys.exit("stream_check: bad Sec-WebSocket-Accept")
    return rest


def read_frame(sock, buf):
    while len(buf) < 2:
        buf += sock.recv(65536)
    fin_op = buf[0]
    op = fin_op & 0x0F
    if op == 0x8:  # close
        sys.exit("stream_check: server sent close")
    if op != 0x2:
        sys.exit(f"stream_check: expected binary frame, opcode {op}")
    masked = buf[1] & 0x80
    if masked:
        sys.exit("stream_check: server frames must not be masked")
    length = buf[1] & 0x7F
    off = 2
    if length == 126:
        while len(buf) < off + 2:
            buf += sock.recv(65536)
        length = struct.unpack(">H", buf[off:off + 2])[0]
        off += 2
    elif length == 127:
        while len(buf) < off + 8:
            buf += sock.recv(65536)
        length = struct.unpack(">Q", buf[off:off + 8])[0]
        off += 8
    while len(buf) < off + length:
        buf += sock.recv(65536)
    payload = buf[off:off + length]
    return payload, buf[off + length:]


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    host = sys.argv[1]
    sock = socket.create_connection((host, 81), timeout=5)
    buf = handshake(sock)
    # One masked "ready" text frame starts the stream (the board's WS
    # endpoint never speaks until the player announces its role: "ready"
    # for the audio tap, "midi" for a notes-only control client).
    payload = b"ready"
    mask = os.urandom(4)
    hello = bytes([0x81, 0x80 | len(payload)]) + mask + bytes(
        b ^ mask[i % 4] for i, b in enumerate(payload))
    sock.sendall(hello)
    # The synth is gated: after a keyboard session nothing is held and the
    # stream is legitimately silent.  Hold one note for the duration so the
    # check measures the path, not the gate state.
    note_on = bytes([0x90, 60, 100])
    mask = os.urandom(4)
    sock.sendall(bytes([0x82, 0x80 | len(note_on)]) + mask + bytes(
        b ^ mask[i % 4] for i, b in enumerate(note_on)))
    print(f"stream_check: handshake + ready + note-on sent, {host}:81")

    seconds = 3.0
    frames = 0
    total = 0
    peak = 0
    t0 = time.monotonic()
    while time.monotonic() - t0 < seconds:
        payload, buf = read_frame(sock, buf)
        frames += 1
        total += len(payload)
        samples = struct.unpack(f"<{len(payload) // 2}h", payload)
        peak = max(peak, max(abs(s) for s in samples))
    elapsed = time.monotonic() - t0
    note_off = bytes([0x80, 60, 0])
    mask = os.urandom(4)
    sock.sendall(bytes([0x82, 0x80 | len(note_off)]) + mask + bytes(
        b ^ mask[i % 4] for i, b in enumerate(note_off)))
    sock.close()

    rate = total / elapsed
    expected = 48000 * 4
    print(f"frames:  {frames} ({frames / elapsed:.0f}/s)")
    print(f"bytes:   {total} in {elapsed:.1f}s -> {rate:.0f} B/s "
          f"(expected {expected}, {100 * rate / expected:.0f}%)")
    print(f"peak:    {peak} ({20 * __import__('math').log10(max(peak, 1) / 32768):.1f} dBFS)")

    ok = True
    if not 0.7 * expected <= rate <= 1.3 * expected:
        print("FAIL: byte rate off")
        ok = False
    if peak < 1000:
        print("FAIL: stream is silent")
        ok = False
    print("PASS" if ok else "FAIL")
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
