"""Compare instructions executed under the interpreter (build/coverage) with the
static trace (build/trace). Executed code the tracer missed is a tracer gap."""
import pathlib
import re

ROOT = pathlib.Path(__file__).resolve().parent.parent
INSN = re.compile(r"^\s+([0-9A-F]{6})\s", re.M)


def ranges(addrs):
    out, start, prev = [], None, None
    for a in sorted(addrs):
        if start is None:
            start = prev = a
        elif a - prev > 16:
            out.append((start, prev))
            start = a
        prev = a
    if start is not None:
        out.append((start, prev))
    return out


for cpu in ("main", "sub"):
    traced = {int(a, 16) for a in INSN.findall((ROOT / "build/trace" / f"{cpu}.asm").read_text())}
    executed = {}
    for line in (ROOT / "build/coverage" / f"{cpu}.txt").read_text().split("\n"):
        if line:
            a, n = line.split()[:2]
            executed[int(a, 16)] = int(n)
    missed = set(executed) - traced
    print(f"== {cpu}: executed {len(executed)} instruction addresses, traced {len(traced)}; "
          f"executed but NOT traced: {len(missed)}")
    for s, e in ranges(missed)[:15]:
        print(f"   gap {s:06X}-{e:06X}")
    hot = sorted(executed.items(), key=lambda kv: -kv[1])[:6]
    print("   hottest:", ", ".join(f"{a:06X}x{n}" for a, n in hot))
