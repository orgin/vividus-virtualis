#!/usr/bin/env python3
# rfbshot.py OUT.ppm [port]: one full frame from QEMU's VNC server (127.0.0.1:port, default 5905;
# no auth, raw encoding, shared). With -display egl-headless QEMU's screendump has no surface:
# this reads the picture VNC viewers get.
import socket, struct, sys
out = sys.argv[1]; port = int(sys.argv[2]) if len(sys.argv) > 2 else 5905
s = socket.create_connection(('127.0.0.1', port), timeout=10)
def rx(n):
    b = b''
    while len(b) < n:
        d = s.recv(n - len(b))
        if not d: raise EOFError
        b += d
    return b
rx(12); s.sendall(b'RFB 003.008\n')
n = rx(1)[0]; types = rx(n)
assert 1 in types, types
s.sendall(b'\x01'); assert struct.unpack('>I', rx(4))[0] == 0
s.sendall(b'\x01')
w, h = struct.unpack('>HH', rx(4)); rx(16); nl = struct.unpack('>I', rx(4))[0]; rx(nl)
# 32 bpp, depth 24, little-endian, true colour, r/g/b max 255, shifts 16/8/0
s.sendall(struct.pack('>BxxxBBBBHHHBBBxxx', 0, 32, 24, 0, 1, 255, 255, 255, 16, 8, 0))
s.sendall(struct.pack('>BxHi', 2, 1, 0))
s.sendall(struct.pack('>BBHHHH', 3, 0, 0, 0, w, h))
fb = bytearray(w * h * 3)
got = 0
while got < w * h:
    t = rx(1)[0]
    if t != 0:
        raise SystemExit(f'message type {t}')
    rx(1); nr = struct.unpack('>H', rx(2))[0]
    for _ in range(nr):
        x, y, rw, rh, enc = struct.unpack('>HHHHi', rx(12))
        if enc == 0:
            data = rx(rw * rh * 4)
            for j in range(rh):
                row = data[j * rw * 4:(j + 1) * rw * 4]
                o = ((y + j) * w + x) * 3
                fb[o:o + rw * 3:3] = row[2::4]
                fb[o + 1:o + rw * 3:3] = row[1::4]
                fb[o + 2:o + rw * 3:3] = row[0::4]
            got += rw * rh
        elif enc == -223:  # desktop size
            raise SystemExit('desktop resized')
        else:
            raise SystemExit(f'encoding {enc}')
open(out, 'wb').write(b'P6 %d %d 255\n' % (w, h) + bytes(fb))
print(out, w, h)
