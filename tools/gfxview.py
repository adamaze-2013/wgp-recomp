"""Render raw graphics ROMs as 4bpp greyscale bitmaps to identify their layout.
Each ROM is drawn as packed nibbles (high nibble = left pixel), 8 bytes per 16-pixel
row, in columns of 16x16 tiles, so tile structure shows up when the guess is right."""
import pathlib
import sys
import zipfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import png  # noqa: E402
import romload  # noqa: E402

ROOT = pathlib.Path(__file__).resolve().parent.parent
OUT = ROOT / "build" / "gfx"


def render_packed(data, tiles_wide=32, tile_rows=32, offset=0):
    """Draw tiles_wide x tile_rows 16x16 tiles from data, 128 bytes per tile."""
    w, h = tiles_wide * 16, tile_rows * 16
    rows = [bytearray(w * 3) for _ in range(h)]
    for t in range(tiles_wide * tile_rows):
        base = offset + t * 128
        tx, ty = (t % tiles_wide) * 16, (t // tiles_wide) * 16
        for y in range(16):
            for xb in range(8):
                b = data[base + y * 8 + xb] if base + y * 8 + xb < len(data) else 0
                for k, nib in enumerate((b >> 4, b & 15)):
                    v = nib * 17
                    i = (tx + xb * 2 + k) * 3
                    rows[ty + y][i:i + 3] = bytes((v, v, v))
    return w, h, rows


if __name__ == "__main__":
    z = zipfile.ZipFile(sys.argv[1] if len(sys.argv) > 1 else romload.DEFAULT_ZIP)
    for name in ("c32-01.12", "c32-02.11", "c32-03.10", "c32-04.9",
                 "c32-05.71", "c32-06.70", "c32-07.69", "c32-08.68", "c32-09.16"):
        w, h, rows = render_packed(z.read(name), offset=0x10000)
        png.write_png(OUT / f"raw_{name.split('.')[0]}.png", w, h, rows)
        print("wrote", f"raw_{name.split('.')[0]}.png")


def interleave_words(chunks):
    """ROM_LOAD64_WORD style: one 16-bit word from each ROM in turn."""
    out = bytearray(sum(len(c) for c in chunks))
    n = len(chunks)
    for i, c in enumerate(chunks):
        for w in range(0, len(c), 2):
            out[(w * n) + i * 2:(w * n) + i * 2 + 2] = c[w:w + 2]
    return bytes(out)


def render_sets(zip_path=romload.DEFAULT_ZIP):
    z = zipfile.ZipFile(zip_path)
    sets = {
        "set_01-04": ("c32-01.12", "c32-02.11", "c32-03.10", "c32-04.9"),
        "set_05-08": ("c32-05.71", "c32-06.70", "c32-07.69", "c32-08.68"),
    }
    for label, names in sets.items():
        data = interleave_words([z.read(n) for n in names])
        w, h, rows = render_packed(data, offset=0x40000)
        png.write_png(OUT / f"{label}.png", w, h, rows)
        print("wrote", f"{label}.png")


def interleave_bytes(chunks):
    out = bytearray(sum(len(c) for c in chunks))
    for i, c in enumerate(chunks):
        out[i::len(chunks)] = c
    return bytes(out)


def render_pairs(zip_path=romload.DEFAULT_ZIP):
    z = zipfile.ZipFile(zip_path)
    for a, b in (("c32-05.71", "c32-06.70"), ("c32-06.70", "c32-05.71"), ("c32-07.69", "c32-08.68")):
        pair = [z.read(a), z.read(b)]
        tag = f"{a[:6]}+{b[4:6]}"
        for kind, data in (("byte", interleave_bytes(pair)), ("word", interleave_words(pair))):
            w, h, rows = render_packed(data, offset=0x20000)
            png.write_png(OUT / f"pair_{tag}_{kind}.png", w, h, rows)
            print("wrote", f"pair_{tag}_{kind}.png")
