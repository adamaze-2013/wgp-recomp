"""Tile several raw frames written by `wgp.exe --shot` into one PNG contact sheet.
Usage: sheet.py PREFIX F1,F2,... OUT.png [columns]"""
import pathlib
import struct
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import png  # noqa: E402

W, H = 320, 240

prefix, frames, dst = sys.argv[1], [int(f) for f in sys.argv[2].split(",")], sys.argv[3]
cols = int(sys.argv[4]) if len(sys.argv) > 4 else 4
rows_n = (len(frames) + cols - 1) // cols
out = [bytearray(W * cols * 3) for _ in range(H * rows_n)]
for i, f in enumerate(frames):
    data = pathlib.Path(f"{prefix}{f}.raw").read_bytes()
    ox, oy = (i % cols) * W, (i // cols) * H
    for y in range(H):
        line = out[oy + y]
        for x in range(W):
            (px,) = struct.unpack_from("<I", data, (y * W + x) * 4)
            j = (ox + x) * 3
            line[j:j + 3] = bytes(((px >> 16) & 255, (px >> 8) & 255, px & 255))
png.write_png(dst, W * cols, H * rows_n, out)
print("wrote", dst, "frames", frames)
