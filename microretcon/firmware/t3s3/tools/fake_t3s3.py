"""Fake T3-S3 — the hub-side dress rehearsal for the RNode door.

Dials crns's RNode-over-TCP listener (default VIP 192.168.0.14:7633; override with
argv host port) and answers the KISS control sequence EXACTLY as
src/rnode_main.cpp does. Verified 2026-12-28 against the live converged hub:
init answered, crnsd forwards live mesh packets as CMD_DATA, a reconnect
reclaims the same slot. Use after any door/hub change before touching the
board. Run: python3 tools/fake_t3s3.py [host] [port]
does (same command bytes, same echo shapes). Proves the device-side protocol
over the real VIP -> Traefik -> pod path before the board is flashed.

Prints every frame exchanged; exits 0 once the radio is provisioned
(the host's last init frame is answered and the link sits idle).
"""
import socket
import sys
import time

HOST = sys.argv[1] if len(sys.argv) > 1 else "192.168.0.14"
PORT = int(sys.argv[2]) if len(sys.argv) > 2 else 7633
FEND, FESC, TFEND, TFESC = 0xC0, 0xDB, 0xDC, 0xDD


def kiss_encode(cmd: int, payload: bytes) -> bytes:
    out = bytearray([FEND, cmd])
    for b in payload:
        if b == FESC:
            out += bytes([FESC, TFESC])
        elif b == FEND:
            out += bytes([FESC, TFEND])
        else:
            out.append(b)
    out.append(FEND)
    return bytes(out)


class Decoder:
    def __init__(self):
        self.buf = bytearray()
        self.escaped = False

    def feed(self, data: bytes):
        frames = []
        for b in data:
            if b == FEND:
                if self.buf:
                    if len(self.buf) >= 2:
                        frames.append((self.buf[0], bytes(self.buf[1:])))
                    self.buf = bytearray()
                    self.escaped = False
                continue
            if self.escaped:
                self.escaped = False
                if b == TFESC:
                    self.buf.append(FESC)
                elif b == TFEND:
                    self.buf.append(FEND)
                continue
            if b == FESC:
                self.escaped = True
                continue
            self.buf.append(b)
        return frames


def device_answer(cmd: int, payload: bytes):
    """The firmware's handle_host_frame, byte for byte."""
    if cmd == 0x08 and payload[:1] == b"\x73":
        return kiss_encode(0x08, b"\x46")
    if cmd == 0x50:
        return kiss_encode(0x50, bytes([2, 0]))
    if cmd == 0x48:
        return kiss_encode(0x48, b"\x80")
    if cmd == 0x49:
        return kiss_encode(0x49, b"\x81")
    if cmd in (0x01, 0x02) and len(payload) >= 4:
        return kiss_encode(cmd, payload[:4])
    if cmd in (0x03, 0x04, 0x05) and len(payload) >= 1:
        return kiss_encode(cmd, payload[:1])
    if cmd == 0x06:
        state = b"\x01" if (len(payload) == 0 or payload[:1] == b"\x01") else b"\x00"
        return kiss_encode(0x06, state)
    if cmd == 0x0F:
        return kiss_encode(0x0F, b"\x01")
    if cmd == 0x27:
        return kiss_encode(0x27, b"\x00\x64")
    return None


s = socket.create_connection((HOST, PORT), timeout=10)
print(f"[fake-t3s3] connected to {HOST}:{PORT}")
s.settimeout(0.5)
dec = Decoder()
answered, t0, last_rx = 0, time.time(), time.time()
while time.time() - t0 < 60:
    try:
        data = s.recv(4096)
        if not data:
            print("[fake-t3s3] host closed the connection"); break
        last_rx = time.time()
        for cmd, payload in dec.feed(data):
            print(f"[fake-t3s3] <- cmd=0x{cmd:02x} len={len(payload)} {payload.hex()}")
            ans = device_answer(cmd, payload)
            if ans:
                s.sendall(ans)
                answered += 1
                print(f"[fake-t3s3]    -> answered ({answered})")
    except socket.timeout:
        pass
    if answered >= 8 and time.time() - last_rx > 8:
        break
s.close()
ok = answered >= 6
print(f"[fake-t3s3] {'PASS' if ok else 'FAIL'}: {answered} control frames answered over the VIP door")
sys.exit(0 if ok else 1)
