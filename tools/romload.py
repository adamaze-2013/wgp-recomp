"""Load the wgp (World) program ROMs from the user's MAME zip.
ROM data is never written into the repo; outputs go to build/ (gitignored)."""
import os, sys, zipfile, struct, pathlib

# Your own wgp.zip (MAME "wgp" World set): set WGP_ZIP, pass the path as the first
# argument, or put wgp.zip in the project folder. ROMs are never part of the repo.
DEFAULT_ZIP = os.environ.get("WGP_ZIP", str(pathlib.Path(__file__).resolve().parent.parent / "wgp.zip"))

# 68000 program ROMs are split even/odd byte lanes (MAME ROM_LOAD16_BYTE).
CPUS = {
    "main": ("c32-25++.12", "c32-31++.13"),
    "sub":  ("c32-28+.64",  "c32-27+.63"),
}
Z80 = "c32-24.34"
# Main CPU data ROM at 0x80000-0xFFFFF (pointer tables etc.), stored with each
# 16-bit word byte-swapped (MAME ROM_LOAD16_WORD_SWAP).
MAIN_DATA = "c32-10.9"
MAIN_DATA_BASE = 0x80000

# Graphics. All tiles are 4 bits per pixel, packed two pixels per byte.
# PIV (road/scenery layer) tiles, 16x16, low nibble = left pixel: four ROMs
# interleaved one 16-bit word at a time (MAME ROM_LOAD64_WORD).
PIV = ("c32-01.12", "c32-02.11", "c32-03.10", "c32-04.9")
# Sprite tiles, 16x16, low nibble = left pixel: two pairs of ROMs, each pair
# interleaved by 16-bit word (ROM_LOAD32_WORD); the second pair follows the first.
SPRITES = (("c32-05.71", "c32-06.70"), ("c32-07.69", "c32-08.68"))
# TC0100SCN background tiles, 8x8, high nibble = left pixel, word-swapped.
SCN = "c32-09.16"
# YM2610 sample ROMs: ADPCM-A (short sound effects) and ADPCM-B (longer samples).
ADPCM_A = "c32-11.8"
ADPCM_B = "c32-12.7"

def interleave(even: bytes, odd: bytes) -> bytes:
    out = bytearray(len(even) * 2)
    out[0::2] = even
    out[1::2] = odd
    return bytes(out)

def word_swap(data: bytes) -> bytes:
    out = bytearray(len(data))
    out[0::2] = data[1::2]
    out[1::2] = data[0::2]
    return bytes(out)


def interleave_words(chunks):
    """One 16-bit word from each chunk in turn."""
    n = len(chunks)
    out = bytearray(sum(len(c) for c in chunks))
    for i, c in enumerate(chunks):
        for w in range(0, len(c), 2):
            out[w * n + i * 2:w * n + i * 2 + 2] = c[w:w + 2]
    return bytes(out)


def load(zip_path=DEFAULT_ZIP):
    with zipfile.ZipFile(zip_path) as z:
        roms = {cpu: interleave(z.read(e), z.read(o)) for cpu, (e, o) in CPUS.items()}
        roms["z80"] = z.read(Z80)
        roms["main_data"] = word_swap(z.read(MAIN_DATA))
        roms["piv"] = interleave_words([z.read(n) for n in PIV])
        roms["sprites"] = b"".join(interleave_words([z.read(a), z.read(b)]) for a, b in SPRITES)
        roms["scn"] = word_swap(z.read(SCN))
        roms["adpcm_a"] = z.read(ADPCM_A)
        roms["adpcm_b"] = z.read(ADPCM_B)
    return roms

def vectors(rom: bytes):
    ssp, pc = struct.unpack(">II", rom[:8])
    return ssp, pc

if __name__ == "__main__":
    roms = load(sys.argv[1] if len(sys.argv) > 1 else DEFAULT_ZIP)
    out = pathlib.Path(__file__).resolve().parent.parent / "build" / "rom"
    out.mkdir(parents=True, exist_ok=True)
    for name, data in roms.items():
        (out / f"{name}.bin").write_bytes(data)
        if name in CPUS:
            ssp, pc = vectors(data)
            irqs = struct.unpack(">7I", data[0x64:0x80])
            print(f"{name}: {len(data):#x} bytes  SSP={ssp:#010x}  PC={pc:#010x}")
            print("   autovector IRQ1-7:", " ".join(f"{v:#x}" for v in irqs))
        else:
            print(f"{name}: {len(data):#x} bytes")
