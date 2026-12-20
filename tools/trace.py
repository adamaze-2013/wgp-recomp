"""Trace reachable 68000 code in the wgp program ROMs.

Starts at the reset PC and every exception vector, follows branches and calls,
and writes build/trace/<cpu>.asm (annotated listing) and <cpu>.json (for codegen).
Computed jumps/calls are listed so jump tables can be given manual hints."""
import json
import re
import pathlib
import struct
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import m68k  # noqa: E402
import romload  # noqa: E402

ROOT = pathlib.Path(__file__).resolve().parent.parent

# Per-CPU facts the tracer cannot infer on its own.
HINTS = {
    # Routines that read a 0-terminated string placed after the call, then
    # return to the next even address past the terminator.
    "main": {"inline_string_calls": {0x2A22},
             # trap #3 ends the current task: its handler clears the task's bit in
             # the scheduler mask and jumps into the scheduler, never returning.
             "noreturn_traps": {3}},
    "sub": {"inline_string_calls": set(), "noreturn_traps": set()},
}

LEA_ABS = re.compile(r"lea (?:\(\$([0-9A-F]+)\)\.[wl]|\$([0-9A-F]+)\(pc\)),a(\d)$")
TABLE_LOAD = re.compile(r"movea\.l \$0\(a(\d),d\d\.w\),a(\d)$")
TABLE_LOAD_PC = re.compile(r"movea\.l \$([0-9A-F]+)\(pc,d\d\.w\),a(\d)$")
JUMP_REG = re.compile(r"j(?:mp|sr) \(a(\d)\)$")
# Function pointers loaded into an address register (callbacks passed to routines
# that do jsr (aN)).
CALLBACK_LOAD = re.compile(r"(?:movea\.l #\$([0-9A-F]+)|lea \(\$([0-9A-F]+)\)\.l|lea \$([0-9A-F]+)\(pc\)),a(\d)$")
ROM_PTR_LOAD = re.compile(r"movea\.l \(\$([0-9A-F]+)\)\.[wl],a(\d)$")
# Code addresses stored as data: move.l #addr,<memory> and pea addr.
IMM_POINTER = re.compile(r"move\.l #\$([0-9A-F]+),(?![da]\d$)|pea \(\$([0-9A-F]+)\)\.l$|pea \$([0-9A-F]+)\(pc\)$")
VECTOR_NAMES = {1: "reset", 2: "bus_error", 3: "address_error", 4: "illegal",
                5: "zero_divide", 6: "chk", 7: "trapv", 8: "privilege", 9: "trace",
                10: "line_a", 11: "line_f", 24: "spurious",
                **{24 + n: f"irq{n}" for n in range(1, 8)},
                **{32 + n: f"trap{n}" for n in range(16)}}


def vector_entries(rom):
    entries = {}
    for n in range(1, 64):
        target = struct.unpack_from(">I", rom, n * 4)[0]
        if target & 1 or target >= len(rom) or target < 0x100:
            continue
        entries.setdefault(target, VECTOR_NAMES.get(n, f"vector{n}"))
    return entries


def skip_inline_string(rom, addr):
    while addr < len(rom) and rom[addr] != 0:
        addr += 1
    return (addr + 2) & ~1


def lea_target(ins):
    m = LEA_ABS.search(ins.text)
    if not m:
        return None, None
    return int(m.group(1) or m.group(2), 16), int(m.group(3))


def table_base(insns, order, pos, jump_reg):
    """Find the base of a table of 32-bit code pointers feeding jmp/jsr (aJ):
      movea.l table(pc,dK.w),aJ                        (PC-relative table)
      lea table,aB ... movea.l 0(aB,dK.w),aJ           (table in a register)"""
    base_reg = None
    for p in reversed(order[max(0, pos - 16):pos]):
        text = insns[p].text
        m = TABLE_LOAD_PC.search(text)
        if base_reg is None and m and int(m.group(2)) == jump_reg:
            return int(m.group(1), 16)
        m = TABLE_LOAD.search(text)
        if base_reg is None and m and int(m.group(2)) == jump_reg:
            base_reg = int(m.group(1))
            continue
        if base_reg is not None:
            base, reg = lea_target(insns[p])
            if base is not None and reg == base_reg:
                return base
    return None


def resolve_table(rom, insns, order, pos, jump_reg):
    """Returns (base, targets) for a pointer-table jump, or (None, [])."""
    base = table_base(insns, order, pos, jump_reg)
    if base is None:
        return None, []
    targets, a, limit = [], base, len(rom)
    while a + 4 <= len(rom) and a < limit and len(targets) < 256 and a not in insns:
        t = struct.unpack_from(">I", rom, a)[0]
        if t & 1 or t >= len(rom) or t < 0x100:
            break
        targets.append(t)
        if t > base:
            limit = min(limit, t)
        a += 4
    return base, targets


def rom_pointer_target(rom, insns, order, pos, jump_reg):
    """Match: movea.l (addr).w/.l,aJ ; jmp (aJ) where addr is in ROM (e.g. the reset vector)."""
    if pos == 0:
        return None
    m = ROM_PTR_LOAD.search(insns[order[pos - 1]].text)
    if not m or int(m.group(2)) != jump_reg:
        return None
    addr = int(m.group(1), 16)
    if addr + 4 > len(rom):
        return None
    t = struct.unpack_from(">I", rom, addr)[0]
    return t if not t & 1 and 0x100 <= t < len(rom) else None


def trap_follows(insns, addr, trap, lookahead=3):
    """True if `trap` is among the next few straight-line instructions after addr
    (the game sometimes puts a nop or another argument push in between)."""
    a = addr + insns[addr].size
    for _ in range(lookahead):
        ins = insns.get(a)
        if ins is None:
            return False
        if ins.text == trap:
            return True
        if ins.flow != m68k.SEQ:
            return False
        a += ins.size
    return False


def decodes_cleanly(rom, addr, count=4):
    """Minimal check for pointers known to be code: the first instructions decode."""
    for _ in range(count):
        try:
            ins = m68k.decode(rom, addr)
        except m68k.DecodeError:
            return False
        if ins.flow == m68k.ILLEGAL:
            return False
        if ins.flow in (m68k.JUMP, m68k.RET, m68k.IJUMP):
            return True
        addr += ins.size
    return True


def looks_like_text(rom, addr, span=16):
    chunk = rom[addr:addr + span]
    printable = sum(1 for b in chunk if 0x20 <= b < 0x7F or b in (0, 0x0D))
    return printable >= len(chunk) * 3 // 4


def looks_like_code(rom, addr, inline_calls, limit=64):
    """A candidate code pointer must not be text, and must decode cleanly along its
    linear path until it ends in a return or jump, with sane branch targets."""
    if looks_like_text(rom, addr):
        return False
    for _ in range(limit):
        try:
            ins = m68k.decode(rom, addr)
        except m68k.DecodeError:
            return False
        if ins.flow == m68k.ILLEGAL:
            return False
        if any(t & 1 or t >= len(rom) or t < 0x100 for t in ins.targets):
            return False
        if ins.flow in (m68k.JUMP, m68k.RET, m68k.IJUMP):
            return True
        if ins.flow == m68k.CALL and ins.targets[0] in inline_calls:
            addr = skip_inline_string(rom, addr + ins.size)
        else:
            addr += ins.size
    return False


def register_return_points(insns, reg):
    """Match: lea ret,aN ; bra/jmp routine ; [short failure path] ret: — the routine
    returns via jmp (aN). WGP's RAM tests put the return point up to 32 bytes past the jump."""
    points = []
    for a, ins in insns.items():
        target, r = lea_target(ins)
        if target is None or r != reg:
            continue
        nxt = insns.get(a + ins.size)
        if nxt and nxt.flow == m68k.JUMP and 0 <= target - (nxt.addr + nxt.size) <= 32:
            points.append(target)
    return points


def trace(rom, entries, hints, rejected=frozenset()):
    """Trace code from entries. Pointers guessed from data (task entries, stored
    pointers, callbacks) are followed unless listed in `rejected`. Each instruction's
    origin is the guessed pointer whose path first reached it, or None for code
    reached from vectors and direct control flow."""
    insns = {}
    origin = {}
    # Per guessed pointer: (rank, discovery order). Rank 1 = task entry (pea entry;
    # trap #1), rank 2 = other stored pointer or callback load. Higher is weaker.
    pointer_rank = {}
    calls = set(entries)
    labels = set(entries)
    work = [(e, None) for e in entries]
    errors, external = [], {}
    tables, reg_returns, data_pointers = {}, {}, {}
    inline_calls = hints["inline_string_calls"]
    noreturn = {f"trap #{n}" for n in hints["noreturn_traps"]}

    while True:
        while work:
            addr, org = work.pop()
            while addr not in insns:
                if addr & 1 or addr >= len(rom):
                    errors.append((addr, "target outside ROM or odd"))
                    break
                try:
                    ins = m68k.decode(rom, addr)
                except m68k.DecodeError as e:
                    errors.append((addr, str(e)))
                    break
                insns[addr] = ins
                origin[addr] = org
                for t in ins.targets:
                    if t >= len(rom):
                        external.setdefault(t, []).append(addr)
                        continue
                    labels.add(t)
                    if ins.flow == m68k.CALL:
                        calls.add(t)
                    work.append((t, org))
                if ins.flow in (m68k.JUMP, m68k.RET, m68k.IJUMP, m68k.ILLEGAL) or ins.text in noreturn:
                    break
                if ins.flow == m68k.CALL and ins.targets[0] in inline_calls:
                    addr = skip_inline_string(rom, addr + ins.size)
                    labels.add(addr)
                else:
                    addr += ins.size

        # Resolve computed jumps with what is known now, then trace any new code.
        order = sorted(insns)
        index = {a: i for i, a in enumerate(order)}
        return_points = {reg: register_return_points(insns, reg) for reg in (5, 6)}
        for a in order:
            m = IMM_POINTER.search(insns[a].text)
            if not m:
                continue
            t = int(m.group(1) or m.group(2) or m.group(3), 16)
            if t & 1 or not 0x100 <= t < len(rom) or t in insns or t in data_pointers or t in rejected:
                continue
            # pea entry ; trap #1 creates a task, so the pointer is certainly code;
            # other stored pointers need the stricter code heuristics.
            creates_task = insns[a].text.startswith("pea") and trap_follows(insns, a, "trap #1")
            if (creates_task and decodes_cleanly(rom, t)) or looks_like_code(rom, t, inline_calls):
                pointer_rank[t] = (1 if creates_task else 2, len(pointer_rank))
                data_pointers[t] = a
                labels.add(t)
                calls.add(t)
                work.append((t, t))
        # Callbacks: registers the program calls through but which no table or
        # return-point rule explains; pointers loaded into them may be code.
        callback_regs = set()
        for a in order:
            ins = insns[a]
            m = JUMP_REG.search(ins.text)
            if m and ins.flow in (m68k.IJUMP, m68k.ICALL) and a not in tables and a not in reg_returns:
                callback_regs.add(int(m.group(1)))
        for a in order:
            m = CALLBACK_LOAD.search(insns[a].text)
            if not m or int(m.group(4)) not in callback_regs:
                continue
            t = int(m.group(1) or m.group(2) or m.group(3), 16)
            if t & 1 or not 0x100 <= t < len(rom) or t in insns or t in data_pointers or t in rejected:
                continue
            if looks_like_code(rom, t, inline_calls):
                pointer_rank[t] = (2, len(pointer_rank))
                data_pointers[t] = a
                labels.add(t)
                calls.add(t)
                work.append((t, t))
        for a in order:
            ins = insns[a]
            # Register returns are rechecked every pass: newly traced code can add
            # more lea ret,aN setups for the same jmp (aN).
            if ins.flow not in (m68k.IJUMP, m68k.ICALL) or a in tables:
                continue
            m = JUMP_REG.search(ins.text)
            if not m:
                continue
            reg = int(m.group(1))
            base, targets = resolve_table(rom, insns, order, index[a], reg)
            direct = rom_pointer_target(rom, insns, order, index[a], reg)
            if direct is not None:
                base, targets = None, [direct]
            if targets:
                tables[a] = (base, targets)
                new = targets
                if ins.flow == m68k.ICALL:
                    calls.update(targets)
            elif ins.flow == m68k.IJUMP and reg in (5, 6):
                known = reg_returns.get(a, [])
                new = [t for t in return_points[reg] if t not in known]
                if not new:
                    continue
                reg_returns[a] = known + new
            else:
                continue
            for t in new:
                labels.add(t)
                if t not in insns:
                    work.append((t, origin.get(a)))
        if not work:
            break

    unresolved = [a for a in sorted(insns)
                  if insns[a].flow in (m68k.IJUMP, m68k.ICALL) and a not in tables and a not in reg_returns]

    # Instructions that start inside another instruction mean code/data confusion.
    overlaps = []
    covered = {}
    for a in sorted(insns):
        for b in range(a + 2, a + insns[a].size, 2):
            covered[b] = a
    for a in insns:
        if a in covered:
            overlaps.append((a, covered[a]))

    return (insns, calls, labels, unresolved, errors, external, overlaps, tables, reg_returns, data_pointers,
            origin, pointer_rank)


def function_extents(insns, calls):
    """Instructions reachable from each call target without crossing into another call."""
    funcs = {}
    for entry in sorted(calls):
        seen, work = set(), [entry]
        while work:
            a = work.pop()
            if a in seen or a not in insns:
                continue
            seen.add(a)
            ins = insns[a]
            if ins.flow in (m68k.SEQ, m68k.CALL, m68k.ICALL, m68k.COND):
                work.append(a + ins.size)
            if ins.flow in (m68k.COND, m68k.JUMP):
                work.extend(t for t in ins.targets if t not in calls or t == entry)
        funcs[entry] = sorted(seen)
    return funcs


def write_listing(path, rom, insns, calls, labels, entries, unresolved):
    unresolved = set(unresolved)
    lines, prev_end = [], None
    for a in sorted(insns):
        if prev_end is not None and a > prev_end:
            lines.append(f"\n; ---- {a - prev_end:#x} bytes not reached ({prev_end:06X}-{a - 1:06X}) ----\n")
        ins = insns[a]
        if a in calls:
            name = entries.get(a)
            lines.append(f"\nfunc_{a:06X}:" + (f"    ; vector: {name}" if name else ""))
        elif a in labels:
            lines.append(f"loc_{a:06X}:")
        words = " ".join(f"{struct.unpack_from('>H', rom, a + i)[0]:04X}" for i in range(0, ins.size, 2))
        note = "    ; UNRESOLVED computed target" if a in unresolved else ""
        lines.append(f"    {a:06X}  {words:<30} {ins.text}{note}")
        prev_end = a + ins.size
    path.write_text("\n".join(lines) + "\n")


def analyse(cpu, rom):
    """Trace one CPU's program and return everything known about its code."""
    entries = vector_entries(rom)
    # When two decoded paths overlap, one of them is data decoded as code. Blame the
    # least trusted side (direct control flow is never blamed; task entries beat
    # other guessed pointers; later guesses lose ties), reject it and trace again.
    rejected = set()
    while True:
        (insns, calls, labels, unresolved, errors, external, overlaps, tables, reg_returns, data_pointers,
         origin, pointer_rank) = trace(rom, entries, HINTS[cpu], frozenset(rejected))
        bad = set()
        for pair in overlaps:
            guessed = [origin.get(x) for x in pair if origin.get(x) is not None]
            if guessed:
                bad.add(max(guessed, key=lambda o: pointer_rank[o]))
        bad -= rejected
        if not bad:
            break
        rejected |= bad
    return {"entries": entries, "insns": insns, "calls": calls, "labels": labels, "unresolved": unresolved,
            "errors": errors, "external": external, "overlaps": overlaps, "tables": tables,
            "reg_returns": reg_returns, "data_pointers": data_pointers, "rejected": rejected,
            "funcs": function_extents(insns, calls)}


def run(cpu, rom):
    a = analyse(cpu, rom)
    entries, insns, calls, labels, unresolved = a["entries"], a["insns"], a["calls"], a["labels"], a["unresolved"]
    errors, external, overlaps, tables = a["errors"], a["external"], a["overlaps"], a["tables"]
    reg_returns, data_pointers, rejected, funcs = a["reg_returns"], a["data_pointers"], a["rejected"], a["funcs"]

    out = ROOT / "build" / "trace"
    out.mkdir(parents=True, exist_ok=True)
    write_listing(out / f"{cpu}.asm", rom, insns, calls, labels, entries, unresolved)

    code_bytes = sum(i.size for i in insns.values())
    report = {
        "cpu": cpu,
        "entries": {f"{a:06X}": n for a, n in sorted(entries.items())},
        "functions": {f"{a:06X}": len(v) for a, v in funcs.items()},
        "unresolved": [{"addr": f"{a:06X}", "text": insns[a].text, "ea": insns[a].ea_kind,
                        "context": [insns[p].text for p in sorted(insns) if a - 12 <= p < a]}
                       for a in unresolved],
        "errors": [{"addr": f"{a:06X}", "error": e} for a, e in errors],
        "external_targets": {f"{t:06X}": [f"{s:06X}" for s in src] for t, src in sorted(external.items())},
        "data_pointers": {f"{t:06X}": f"{a:06X}" for t, a in sorted(data_pointers.items())},
        "jump_tables": {f"{a:06X}": {"base": f"{b:06X}" if b is not None else None, "targets": [f"{t:06X}" for t in ts]}
                        for a, (b, ts) in sorted(tables.items())},
        "register_returns": {f"{a:06X}": [f"{t:06X}" for t in ts] for a, ts in sorted(reg_returns.items())},
        "rejected_pointers": [f"{t:06X}" for t in sorted(rejected)],
        "overlaps": [{"addr": f"{a:06X}", "inside": f"{b:06X}"} for a, b in overlaps],
        "instructions": len(insns),
        "code_bytes": code_bytes,
    }
    (out / f"{cpu}.json").write_text(json.dumps(report, indent=1))

    print(f"{cpu}: {len(entries)} vector entries, {len(funcs)} functions, {len(insns)} instructions, "
          f"{code_bytes:#x} code bytes ({100 * code_bytes / len(rom):.1f}% of ROM)")
    print(f"   jump tables resolved: {len(tables)} ({sum(len(t) for _, t in tables.values())} targets)   "
          f"register returns resolved: {len(reg_returns)}   "
          f"code pointers found in data: {len(data_pointers)} (rejected as data: {len(rejected)})")
    print(f"   unresolved computed jumps/calls: {len(unresolved)}   decode errors: {len(errors)}   "
          f"overlaps: {len(overlaps)}   calls outside ROM: {len(external)}")
    return report


if __name__ == "__main__":
    roms = romload.load(sys.argv[1] if len(sys.argv) > 1 else romload.DEFAULT_ZIP)
    for cpu in ("main", "sub"):
        run(cpu, roms[cpu])
