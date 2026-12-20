"""Convert a raw XRGB8888 frame written by `wgp.exe --shot` to PNG (scaled up 2x)."""
import pathlib
import struct
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import png  # noqa: E402

W, H, SCALE = 320, 240, 2

src, dst = sys.argv[1], sys.argv[2]
data = pathlib.Path(src).read_bytes()
rows = []
for y in range(H):
    line = bytearray()
    for x in range(W):
        (px,) = struct.unpack_from("<I", data, (y * W + x) * 4)
        rgb = bytes(((px >> 16) & 255, (px >> 8) & 255, px & 255))
        line += rgb * SCALE
    rows.extend([bytes(line)] * SCALE)
png.write_png(dst, W * SCALE, H * SCALE, rows)
print("wrote", dst)
