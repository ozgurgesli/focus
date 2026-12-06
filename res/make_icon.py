"""Generates res/focus.ico: a focus-target ring (16, 24, 32, 48 px, PNG-compressed). Run: python3 res/make_icon.py"""
import struct, math, os, zlib

def image(n):
    px = []
    c = (n - 1) / 2.0
    for y in range(n - 1, -1, -1):          # BMP rows are bottom-up
        for x in range(n):
            d = math.hypot(x - c, y - c) / (n / 2.0)
            # outer ring 0.72..0.95, centre dot < 0.32; 1px soft edge
            def band(lo, hi):
                e = 1.0 / n * 2
                return max(0.0, min(1.0, (d - lo) / e + 0.5, (hi - d) / e + 0.5))
            a = max(band(0.70, 0.95), band(-1, 0.32))
            r, g, b = (0x2E, 0xC4, 0xB6)     # teal
            px.append(struct.pack('<BBBB', b, g, r, int(a * 255)))
    xor = b''.join(px)
    and_row = ((n + 31) // 32) * 4
    andmask = b'\0' * and_row * n
    hdr = struct.pack('<IiiHHIIiiII', 40, n, n * 2, 1, 32, 0, len(xor) + len(andmask), 0, 0, 0, 0)
    return hdr + xor + andmask

def png(n):
    """Same pixels as image(), PNG-compressed (Windows Vista+ reads PNG icon entries)."""
    raw = image(n)[40:40 + n * n * 4]
    rows = [raw[i * n * 4:(i + 1) * n * 4] for i in range(n)][::-1]      # BMP is bottom-up, PNG top-down
    data = b''.join(b'\0' + bytes(r[j + k] for j in range(0, len(r), 4) for k in (2, 1, 0, 3)) for r in rows)
    def chunk(t, d):
        return struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d) & 0xffffffff)
    return (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', n, n, 8, 6, 0, 0, 0))
            + chunk(b'IDAT', zlib.compress(data, 9)) + chunk(b'IEND', b''))

sizes = [16, 24, 32, 48]
imgs = [png(n) for n in sizes]
out = struct.pack('<HHH', 0, 1, len(sizes))
off = 6 + 16 * len(sizes)
for n, im in zip(sizes, imgs):
    out += struct.pack('<BBBBHHII', n, n, 0, 0, 1, 32, len(im), off)
    off += len(im)
out += b''.join(imgs)
open(os.path.join(os.path.dirname(__file__), 'focus.ico'), 'wb').write(out)
