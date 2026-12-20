"""Crop a region of a raw frame from `wgp.exe --shot` and save it enlarged.
Usage: crop.py IN.raw OUT.png X Y W H [scale]"""
import pathlib
import struct
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import png  # noqa: E402

SW = 320
src, dst = sys.argv[1], sys.argv[2]
x0, y0, w, h = (int(v) for v in sys.argv[3:7])
scale = int(sys.argv[7]) if len(sys.argv) > 7 else 4
data = pathlib.Path(src).read_bytes()
rows = []
for y in range(y0, y0 + h):
    line = bytearray()
    for x in range(x0, x0 + w):
        (px,) = struct.unpack_from("<I", data, (y * SW + x) * 4)
        line += bytes(((px >> 16) & 255, (px >> 8) & 255, px & 255)) * scale
    rows.extend([bytes(line)] * scale)
png.write_png(dst, w * scale, h * scale, rows)
print("wrote", dst)
