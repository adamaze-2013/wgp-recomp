# wgp-recomp

A static recompiler and native Windows runtime for Taito's 1989 arcade racer
*World Grand Prix* (MAME set `wgp`, World version). The two 68000 programs are
traced, translated to C and compiled into a native executable; video, sound and
inputs are reimplemented around them.

**No ROM data is included.** You need your own copy of the `wgp` ROM set
(`wgp.zip`, as used by MAME). Everything derived from it (extracted ROM images,
generated C, disassembly, frame and audio dumps) is written to `build/`, which is
not part of the repository.

## Status

- Both 68000 CPUs run as recompiled C: 100% of the main CPU's traced code and
  99.9% of the sub CPU's (4 rare instruction sites fall back to the Musashi
  interpreter).
- Every recompiled instruction can be checked against Musashi (`--verify`); a
  2-minute session of attract mode, coin-up and racing checks 283 million
  instructions with no mismatches, and RAM matches the interpreter on every frame.
- Video: palette, the three rotating/zooming road layers, rotated/scaled sprites
  and the TC0100SCN tilemaps.
- Sound: the Z80 sound program, YM2610 (FM, SSG, ADPCM-A/B) and the TC0140SYT link.
- Release build: about 1,445 frames per second headless with `--recomp` (24x real
  time). The sound program's idle loop is recorded once and replayed instead of
  executed, exactly (audio output is byte-identical); the two 68000s, the Z80 and
  the YM2610 now each take a similar share of the time.

## Building (Windows)

Requirements: [LLVM-MinGW](https://github.com/mstorsjo/llvm-mingw), CMake, Ninja
and Python 3. SDL2 is downloaded by CMake at configure time (pinned by hash).

```powershell
# 1. Point the tools at your ROM set (or copy wgp.zip into the project folder)
$env:WGP_ZIP = "C:\path\to\wgp.zip"

# 2. Extract the ROMs, trace both programs and generate C (all into build/)
python tools/romload.py
python tools/trace.py
python tools/codegen.py

# 3. Configure and build (optimised)
cmake -S . -B build/cmake-rel -G Ninja -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_BUILD_TYPE=Release
cmake --build build/cmake-rel

# 4. Run the recompiled game
.\build\cmake-rel\wgp.exe --recomp
```

Re-run `cmake -S . -B build/cmake-rel` after regenerating code with `codegen.py`.

### Controls

5 coin, 1 start, arrow keys steer / accelerate / brake, A / Z shift up / down,
9 service, Esc quits.

## Command-line options

| Option | Purpose |
|---|---|
| `--recomp` | Run the recompiled code (default is the Musashi interpreter). |
| `--verify` | Recompiled code, every instruction checked against Musashi. |
| `--shot F1,F2,... PREFIX` | Headless: write the listed frames as raw XRGB8888 (`tools/frame2png.py` converts). |
| `--input "coin@2500:10,..."` | Scripted controls for headless runs. |
| `--wav FILE` | Record a headless run's audio. |
| `--profile` | Time per component (CPUs, sound, renderer) for a headless run. |
| `--interp N` | Run N frames headless and write execution coverage to `build/coverage`. |
| `--hash-frames`, `--watch ADDR`, `--log-pc ADDR`, `--read-stats`, `--dsw A B` | Debugging aids. |

## Layout

- `tools/` - Python: ROM extraction, 68000 decoder and tracer, C code generator,
  coverage/gap analysis and image helpers.
- `src/` - C runtime: dual-CPU dispatcher and memory map (`cpu.c`), video
  (`render.c`), sound board (`sound.c`, `ym2610.cpp`), SDL front end (`main.c`).
- `third_party/` - vendored dependencies with their licenses and pinned versions:
  [Musashi](https://github.com/kstenerud/Musashi) (MIT, includes SoftFloat),
  [ymfm](https://github.com/aaronsgiles/ymfm) (BSD-3-Clause),
  [chips](https://github.com/floooh/chips) `z80.h` (zlib).

Hardware details were cross-checked against the MAME driver documentation; no MAME
code is included.
