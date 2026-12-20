"""List 64 KB regions of a main CPU address-space dump (build/coverage/main_space.bin)
that hold data, skipping ROM and work RAM. Shows what the game has written to hardware."""
import pathlib

ROOT = pathlib.Path(__file__).resolve().parent.parent
SKIP = [(0x000000, 0x040000), (0x080000, 0x100000), (0x100000, 0x110000)]

data = (ROOT / "build/coverage/main_space.bin").read_bytes()
for base in range(0, len(data), 0x10000):
    if any(s <= base < e for s, e in SKIP):
        continue
    chunk = data[base:base + 0x10000]
    words = [i for i in range(0, len(chunk), 2) if chunk[i] or chunk[i + 1]]
    if words:
        print(f"  {base:06X}-{base + 0xFFFF:06X}: {len(words):5d} non-zero words, "
              f"first at {base + words[0]:06X}, last at {base + words[-1]:06X}")
