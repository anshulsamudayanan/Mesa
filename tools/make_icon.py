#!/usr/bin/env python3
"""Generates assets/litewall.ico (16-256 px, PNG-compressed entries).

Pure standard library so it runs anywhere:  python3 tools/make_icon.py
The design: a rounded square with a soft blue->violet gradient and three
white "wave" lines, matching the app's calm built-in shaders.
"""
import math, struct, zlib, os

def render(size):
    px = bytearray()
    r = size * 0.22                      # corner radius
    for y in range(size):
        px.append(0)                     # PNG filter byte
        for x in range(size):
            fx, fy = x + 0.5, y + 0.5
            # rounded-rect coverage (signed distance, 1px AA)
            dx = max(r - fx, 0, fx - (size - r)); dy = max(r - fy, 0, fy - (size - r))
            d = math.hypot(dx, dy) - r if (dx > 0 and dy > 0) else max(-min(fx, size - fx, fy, size - fy), -r)
            a = max(0.0, min(1.0, 0.5 - d))
            t = fy / size
            cr, cg, cb = (0.25 + 0.35 * t, 0.45 - 0.15 * t, 0.95 - 0.10 * t)
            # three waves
            w = 0.0
            for i in range(3):
                cy = size * (0.36 + 0.16 * i) + size * 0.05 * math.sin(fx / size * 6.28 + i)
                w = max(w, max(0.0, 1.0 - abs(fy - cy) / max(1.0, size * 0.035)))
            cr, cg, cb = (cr + (1 - cr) * w, cg + (1 - cg) * w, cb + (1 - cb) * w)
            px += bytes((int(cr * 255), int(cg * 255), int(cb * 255), int(a * 255)))
    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xffffffff)
    ihdr = struct.pack(">IIBBBBB", size, size, 8, 6, 0, 0, 0)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(bytes(px), 9)) + chunk(b"IEND", b"")

sizes = [16, 20, 24, 32, 48, 64, 256]
images = [render(s) for s in sizes]
out = struct.pack("<HHH", 0, 1, len(sizes))
offset = 6 + 16 * len(sizes)
for s, img in zip(sizes, images):
    out += struct.pack("<BBBBHHII", s % 256, s % 256, 0, 0, 1, 32, len(img), offset)
    offset += len(img)
out += b"".join(images)
path = os.path.join(os.path.dirname(__file__), "..", "assets", "litewall.ico")
open(path, "wb").write(out)
print("wrote", os.path.normpath(path), len(out), "bytes")
