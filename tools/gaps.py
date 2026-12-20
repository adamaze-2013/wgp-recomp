"""Classify code the interpreter executed but the static trace missed.
For each gap (run of executed-but-untraced instructions) the entry instruction's
first predecessor is decoded to show how execution got there, which tells which
pattern the tracer needs to learn."""
import collections
import json
import pathlib
import re
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import m68k  # noqa: E402
import romload  # noqa: E402

ROOT = pathlib.Path(__file__).resolve().parent.parent
INSN = re.compile(r"^\s+([0-9A-F]{6})\s", re.M)


def load_coverage(cpu):
    executed = {}
    for line in (ROOT / "build/coverage" / f"{cpu}.txt").read_text().split("\n"):
        if line:
            a, n, pred = line.split()
            executed[int(a, 16)] = (int(n), int(pred, 16))
    return executed


def gap_starts(executed, traced, rom):
    """Executed, untraced addresses whose sequential predecessor is not also an
    executed, untraced instruction that falls through to them."""
    missed = set(executed) - traced
    starts = []
    for a in sorted(missed):
        pred = executed[a][1]
        if pred in missed:
            try:
                ins = m68k.decode(rom, pred)
                if pred + ins.size == a and ins.flow not in (m68k.JUMP, m68k.RET, m68k.IJUMP):
                    continue
            except m68k.DecodeError:
                pass
        starts.append(a)
    return missed, starts


def classify(rom, executed, traced, start):
    pred = executed[start][1]
    try:
        ins = m68k.decode(rom, pred)
    except m68k.DecodeError as e:
        return "undecodable predecessor", pred, str(e)
    if pred + ins.size == start and ins.flow in (m68k.SEQ, m68k.COND, m68k.CALL, m68k.ICALL):
        kind = "falls through from traced code" if pred in traced else "falls through"
        return kind, pred, ins.text
    if start in ins.targets:
        return "direct branch (tracer should have followed)", pred, ins.text
    if ins.flow in (m68k.IJUMP, m68k.ICALL):
        return f"indirect {ins.text.split()[0]} via {ins.ea_kind}", pred, ins.text
    if ins.flow == m68k.RET:
        call = call_before(rom, start)
        if ins.text == "rts" and call is None:
            return "rts to a computed address (routine changed its return address)", pred, ins.text
        if ins.text == "rts":
            return f"rts to after a traced call at {call.addr:06X} ({call.text})", pred, ins.text
        return f"return ({ins.text}) to a new address: task start or exception return", pred, ins.text
    if ins.text.startswith("trap"):
        return "trap (system call return)", pred, ins.text
    return "interrupt or exception entry", pred, ins.text


def call_before(rom, a):
    """The call instruction ending exactly at a, if any (the call site a return
    address belongs to)."""
    for back in (2, 4, 6):
        try:
            ins = m68k.decode(rom, a - back)
        except m68k.DecodeError:
            continue
        if ins.size == back and ins.flow in (m68k.CALL, m68k.ICALL):
            return ins
    return None


def internal(rom, executed, missed, a):
    """True if a was first reached from untraced code by fall-through or a direct
    branch, i.e. it is inside an untraced region rather than an entry to one."""
    pred = executed[a][1]
    if pred not in missed:
        return False
    try:
        ins = m68k.decode(rom, pred)
    except m68k.DecodeError:
        return False
    falls = pred + ins.size == a and ins.flow in (m68k.SEQ, m68k.COND, m68k.CALL, m68k.ICALL)
    return falls or a in ins.targets


def resumes_untraced(rom, missed, a, ins_pred):
    """A return (rts/rte) into a is not a tracer miss when it resumes code that was
    itself untraced: the call site before a (rts), or the instruction before a (rte)."""
    if ins_pred.flow != m68k.RET:
        return False
    call = call_before(rom, a)
    if ins_pred.text == "rts":
        return call is not None and call.addr in missed
    for back in (2, 4, 6, 8, 10):
        if a - back in missed:
            try:
                ins = m68k.decode(rom, a - back)
            except m68k.DecodeError:
                continue
            if ins.size == back:
                return True
    return False


for cpu in ("main", "sub"):
    rom = romload.load()[cpu]
    traced = {int(a, 16) for a in INSN.findall((ROOT / "build/trace" / f"{cpu}.asm").read_text())}
    executed = load_coverage(cpu)
    missed = set(executed) - traced
    entries = []
    for a in sorted(missed):
        if internal(rom, executed, missed, a):
            continue
        try:
            pred_ins = m68k.decode(rom, executed[a][1])
        except m68k.DecodeError:
            pred_ins = None
        if pred_ins and resumes_untraced(rom, missed, a, pred_ins):
            continue
        entries.append(a)
    kinds = collections.defaultdict(list)
    for e in entries:
        kind, pred, text = classify(rom, executed, traced, e)
        kinds[kind].append((e, pred, text))
    print(f"== {cpu}: {len(missed)} untraced instructions reached through {len(entries)} entries")
    for kind, items in sorted(kinds.items(), key=lambda kv: -len(kv[1])):
        print(f"  {len(items):4d}  {kind}")
        for e, pred, text in items[:6]:
            print(f"          {e:06X}  <- {pred:06X}  {text}")
