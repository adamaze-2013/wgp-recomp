"""Show the TC0100SCN text layer from a video RAM dump as ASCII.
The game's print routine writes (attribute << 8 | character) words, 64 per row."""
import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
TEXT_BASE = 0x4000   # 0x304000 in the main CPU's address space
COLS, ROWS = 64, 32  # 0x80 bytes per row

data = (ROOT / "build/coverage/main_scn.bin").read_bytes()
first, last = int(sys.argv[1]) if len(sys.argv) > 1 else 0, int(sys.argv[2]) if len(sys.argv) > 2 else ROWS
for row in range(first, last):
    base = TEXT_BASE + row * COLS * 2
    chars = data[base + 1:base + COLS * 2:2]
    line = "".join(chr(c) if 0x20 <= c < 0x7F else " " for c in chars).rstrip()
    print(f"{row:2d}|{line}")
