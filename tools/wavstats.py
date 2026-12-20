"""Summarise a 16-bit stereo WAV written by `wgp.exe --wav`: loudness per second,
peaks, clipping and stereo difference, to check audio output without listening."""
import array
import math
import sys
import wave

with wave.open(sys.argv[1], "rb") as w:
    rate, n = w.getframerate(), w.getnframes()
    samples = array.array("h", w.readframes(n))
if sys.byteorder == "big":
    samples.byteswap()

step = int(sys.argv[2]) if len(sys.argv) > 2 else 5  # seconds per printed row
clipped = sum(1 for s in samples if s in (32767, -32768))
print(f"{n / rate:.1f} s at {rate} Hz, peak {max(abs(s) for s in samples)}, "
      f"clipped {clipped} of {len(samples)} samples")
for sec in range(0, n // rate, step):
    chunk = samples[sec * rate * 2:(sec + step) * rate * 2]
    left, right = chunk[0::2], chunk[1::2]
    rms = math.sqrt(sum(s * s for s in chunk) / len(chunk))
    side = math.sqrt(sum((l - r) ** 2 for l, r in zip(left, right)) / len(left))
    silent = sum(1 for s in chunk if abs(s) < 16) / len(chunk)
    bar = "#" * int(rms / 400)
    print(f"  {sec:3d}-{sec + step:3d}s  rms {rms:7.0f}  L-R {side:6.0f}  near-silent {silent:5.1%}  {bar}")
