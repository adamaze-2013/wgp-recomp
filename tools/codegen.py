"""Generate C from the traced 68000 programs (runtime support in src/recomp.h).

Each traced function becomes one C function that can be entered at any of its
instruction addresses (a switch on c->pc), with a label per instruction. Branches
inside the function are gotos; everything that leaves it (calls, returns, jumps
elsewhere, exceptions) sets c->pc and returns to the dispatcher in cpu.c, so the
68000 stack stays the only stack and task switching, inline-data returns and
non-returning traps work unchanged. Instructions not implemented here stop with
need_interp set and are run by Musashi.

Cycle accounting matches Musashi exactly (the per-opcode table plus its run-time
extras, and a budget check after every instruction), so recompiled and interpreted
runs interleave the two CPUs and take interrupts at the same points.

Output goes to build/gen/ (derived from the ROM, so never part of the source tree)."""
import pathlib
import struct
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import m68k  # noqa: E402
import romload  # noqa: E402
import trace  # noqa: E402

ROOT = pathlib.Path(__file__).resolve().parent.parent
OUT = ROOT / "build" / "gen"
BITS = {"b": 8, "w": 16, "l": 32}
BYTES = {"b": 1, "w": 2, "l": 4}
MASK = {"b": "0xFFu", "w": "0xFFFFu", "l": "0xFFFFFFFFu"}
FUNCS_PER_FILE = 40

LOGIC = {"and": "&", "or": "|", "eor": "^"}


class Unsupported(Exception):
    pass


def u32(v):
    return f"{v & 0xFFFFFFFF:#x}u"


class FuncGen:
    def __init__(self, rom, cpu, addrs, insns):
        self.rom = rom
        self.cpu = cpu
        self.addrs = set(addrs)
        self.insns = insns
        self.tmp = 0

    def new(self):
        self.tmp += 1
        return f"t{self.tmp}"

    def word_after(self, ins, offset=2):
        return struct.unpack_from(">H", self.rom, ins.addr + offset)[0]

    # --- effective addresses -------------------------------------------------

    def index(self, e):
        kind, num = e.xreg[0], int(e.xreg[1])
        r = f"c->{kind}[{num}]"
        return f"SEXT16({r})" if e.xsize == "w" else r

    def address(self, e, sz, out):
        """Emit the address computation for a memory operand, applying pre-decrement
        and post-increment, and return a temp holding the address."""
        n = e.reg
        inc = 2 if n == 7 and sz == "b" else BYTES[sz]
        t = self.new()
        if e.mode == 2:
            out.append(f"uint32_t {t} = c->a[{n}];")
        elif e.mode == 3:
            out.append(f"uint32_t {t} = c->a[{n}]; c->a[{n}] += {inc};")
        elif e.mode == 4:
            out.append(f"c->a[{n}] -= {inc}; uint32_t {t} = c->a[{n}];")
        elif e.mode == 5:
            out.append(f"uint32_t {t} = c->a[{n}] + {u32(e.disp)};")
        elif e.mode == 6:
            out.append(f"uint32_t {t} = c->a[{n}] + {u32(e.disp)} + {self.index(e)};")
        elif e.mode == 7 and e.reg in (0, 1, 2):
            out.append(f"uint32_t {t} = {u32(e.addr)};")
        elif e.mode == 7 and e.reg == 3:
            out.append(f"uint32_t {t} = {u32(e.addr)} + {self.index(e)};")
        else:
            raise Unsupported("address of non-memory operand")
        return t

    def read(self, e, sz, out):
        """Return a C expression for the operand's value (masked to the size)."""
        if e.mode == 0:
            return f"(c->d[{e.reg}] & {MASK[sz]})"
        if e.mode == 1:
            return f"(c->a[{e.reg}] & {MASK[sz]})"
        if e.mode == 7 and e.reg == 4:
            return u32(e.imm & (0xFFFFFFFF >> (32 - BITS[sz])))
        a = self.address(e, sz, out)
        t = self.new()
        out.append(f"uint32_t {t} = RD{BITS[sz]}({a});")
        return t

    def location(self, e, sz, out):
        """A writable operand: ('d', n), ('a', n) or ('mem', address temp)."""
        if e.mode == 0:
            return ("d", e.reg)
        if e.mode == 1:
            return ("a", e.reg)
        if e.mode == 7 and e.reg == 4:
            raise Unsupported("write to immediate")
        return ("mem", self.address(e, sz, out))

    def load(self, loc, sz, out):
        kind, x = loc
        if kind == "d":
            return f"(c->d[{x}] & {MASK[sz]})"
        if kind == "a":
            return f"(c->a[{x}] & {MASK[sz]})"
        t = self.new()
        out.append(f"uint32_t {t} = RD{BITS[sz]}({x});")
        return t

    def store(self, loc, sz, value, out):
        kind, x = loc
        if kind == "d":
            out.append(f"set_dreg(c, {x}, {value}, {BITS[sz]});")
        elif kind == "a":
            out.append(f"c->a[{x}] = {value};")
        else:
            out.append(f"WR{BITS[sz]}({x}, {value});")

    # --- control flow ----------------------------------------------------------

    def goto(self, target):
        """Continue at target: a goto inside this function (yielding to the
        dispatcher when the cycle budget is spent or single-stepping), else exit."""
        if target in self.addrs:
            return [f"if (c->cycles <= 0 || c->single_step) {{ c->pc = {target:#x}; return; }}",
                    f"goto L_{target:06X};"]
        return [f"c->pc = {target:#x}; return;"]

    def exit_to(self, expr):
        return [f"c->pc = {expr}; return;"]

    def push32(self, value, out):
        out.append(f"c->a[7] -= 4; WR32(c->a[7], {value});")

    # --- instructions ----------------------------------------------------------

    def gen(self, ins):
        """Return (body lines, falls_through) for one instruction, or raise Unsupported."""
        op = ins.opcode
        mnem = ins.text.split()[0]
        base, _, sz = mnem.partition(".")
        eas = ins.eas
        nxt = ins.addr + ins.size
        out = []
        dn = (op >> 9) & 7

        if base == "nop":
            return out, True

        if base in ("move", "movea") and len(eas) == 2:
            v = self.read(eas[0], sz, out)
            if base == "movea":
                val = f"SEXT16({v})" if sz == "w" else v
                out.append(f"c->a[{eas[1].reg}] = {val};")
                return out, True
            t = self.new()
            out.append(f"uint32_t {t} = {v};")
            out.append(f"logic_flags(c, {t}, {BITS[sz]});")
            self.store(self.location(eas[1], sz, out), sz, t, out)
            return out, True

        if base == "moveq":
            out.append(f"c->d[{dn}] = SEXT8({op & 0xFF:#x}u); logic_flags(c, c->d[{dn}], 32);")
            return out, True

        if base == "lea":
            a = self.address(eas[0], "l", out)
            out.append(f"c->a[{dn}] = {a};")
            return out, True

        if base == "pea":
            a = self.address(eas[0], "l", out)
            self.push32(a, out)
            return out, True

        if base == "clr":
            self.store(self.location(eas[0], sz, out), sz, "0", out)
            out.append("c->n = 0; c->z = 1; c->v = 0; c->c = 0;")
            return out, True

        if base == "tst":
            v = self.read(eas[0], sz, out)
            out.append(f"logic_flags(c, {v}, {BITS[sz]});")
            return out, True

        if base in ("not", "neg"):
            loc = self.location(eas[0], sz, out)
            v = self.load(loc, sz, out)
            t = self.new()
            if base == "not":
                out.append(f"uint32_t {t} = ~{v} & {MASK[sz]}; logic_flags(c, {t}, {BITS[sz]});")
            else:
                out.append(f"uint32_t {t} = op_neg(c, {v}, {BITS[sz]});")
            self.store(loc, sz, t, out)
            return out, True

        if base == "ext":
            r = op & 7
            if sz == "w":
                out.append(f"set_dreg(c, {r}, SEXT8(c->d[{r}]), 16); logic_flags(c, c->d[{r}], 16);")
            else:
                out.append(f"c->d[{r}] = SEXT16(c->d[{r}]); logic_flags(c, c->d[{r}], 32);")
            return out, True

        if base == "swap":
            r = op & 7
            out.append(f"c->d[{r}] = (c->d[{r}] >> 16) | (c->d[{r}] << 16); logic_flags(c, c->d[{r}], 32);")
            return out, True

        if base == "exg":
            kind, rx, ry = op & 0x1F8, dn, op & 7
            x = f"c->a[{rx}]" if kind == 0x148 else f"c->d[{rx}]"
            y = f"c->d[{ry}]" if kind == 0x140 else f"c->a[{ry}]"
            t = self.new()
            out.append(f"uint32_t {t} = {x}; {x} = {y}; {y} = {t};")
            return out, True

        # ADD/SUB/AND/OR/EOR/CMP with a data register (opcode-encoded direction).
        if base in ("add", "sub", "and", "or", "eor", "cmp") and len(eas) == 1:
            opmode = (op >> 6) & 7
            bits = BITS[sz]
            if opmode < 3:
                s = self.read(eas[0], sz, out)
                d = f"(c->d[{dn}] & {MASK[sz]})"
                r = self.new()
                if base == "cmp":
                    out.append(f"op_cmp(c, {s}, {d}, {bits});")
                    return out, True
                if base in LOGIC:
                    out.append(f"uint32_t {r} = {s} {LOGIC[base]} {d}; logic_flags(c, {r}, {bits});")
                else:
                    out.append(f"uint32_t {r} = op_{base}(c, {s}, {d}, {bits});")
                out.append(f"set_dreg(c, {dn}, {r}, {bits});")
                return out, True
            loc = self.location(eas[0], sz, out)
            d = self.load(loc, sz, out)
            s = f"(c->d[{dn}] & {MASK[sz]})"
            r = self.new()
            if base in LOGIC:
                out.append(f"uint32_t {r} = {s} {LOGIC[base]} {d}; logic_flags(c, {r}, {bits});")
            else:
                out.append(f"uint32_t {r} = op_{base}(c, {s}, {d}, {bits});")
            self.store(loc, sz, r, out)
            return out, True

        if base in ("adda", "suba", "cmpa"):
            v = self.read(eas[0], sz, out)
            s = f"SEXT16({v})" if sz == "w" else v
            if base == "cmpa":
                out.append(f"op_cmp(c, {s}, c->a[{dn}], 32);")
            else:
                out.append(f"c->a[{dn}] {'+' if base == 'adda' else '-'}= {s};")
            return out, True

        if base in ("addi", "subi", "andi", "ori", "eori", "cmpi"):
            if ins.text.endswith(",ccr") or ins.text.endswith(",sr"):
                return self.gen_status_imm(ins, base, nxt)
            imm, dst = eas[0], eas[1]
            bits = BITS[sz]
            s = u32(imm.imm)
            if base == "cmpi":
                d = self.read(dst, sz, out)
                out.append(f"op_cmp(c, {s}, {d}, {bits});")
                return out, True
            loc = self.location(dst, sz, out)
            d = self.load(loc, sz, out)
            r = self.new()
            kind = base[:-1]
            if kind in LOGIC:
                out.append(f"uint32_t {r} = {s} {LOGIC[kind]} {d}; logic_flags(c, {r}, {bits});")
            else:
                out.append(f"uint32_t {r} = op_{kind}(c, {s}, {d}, {bits});")
            self.store(loc, sz, r, out)
            return out, True

        if base in ("addq", "subq"):
            data = dn or 8
            e = eas[0]
            if e.mode == 1:
                out.append(f"c->a[{e.reg}] {'+' if base == 'addq' else '-'}= {data};")
                return out, True
            loc = self.location(e, sz, out)
            d = self.load(loc, sz, out)
            r = self.new()
            out.append(f"uint32_t {r} = op_{base[:3]}(c, {data}, {d}, {BITS[sz]});")
            self.store(loc, sz, r, out)
            return out, True

        if mnem == "move" and ins.text.endswith(",ccr"):
            v = self.read(eas[0], "w", out)
            out.append(f"set_ccr(c, {v});")
            return out, True

        if ins.text.startswith("move sr,"):
            self.store(self.location(eas[0], "w", out), "w", "get_sr(c)", out)
            return out, True

        if base in ("mulu", "muls"):
            v = self.read(eas[0], "w", out)
            out.append(f"c->cycles -= {base}_cycles({v});")
            if base == "mulu":
                out.append(f"c->d[{dn}] = (c->d[{dn}] & 0xFFFF) * {v};")
            else:
                out.append(f"c->d[{dn}] = (uint32_t)((int32_t)(int16_t)c->d[{dn}] * (int32_t)(int16_t){v});")
            out.append(f"logic_flags(c, c->d[{dn}], 32);")
            return out, True

        if base in ("divu", "divs"):
            # A zero divisor raises an exception: leave that to the interpreter, which
            # is only safe when reading the operand has no side effects.
            if eas[0].mode in (3, 4):
                raise Unsupported("divide with (An)+/-(An)")
            v = self.read(eas[0], "w", out)
            t = self.new()
            out.append(f"uint32_t {t} = {v} & 0xFFFF;")
            out.append(f"if (!{t}) {{ c->insns--; c->cycles += m68ki_cycles[0][{op:#x}]; "
                       f"c->pc = {ins.addr:#x}; c->need_interp = 1; return; }}")
            out.append(f"op_{base}(c, {dn}, {t});")
            return out, True

        if base in ("asl", "asr", "lsl", "lsr", "rol", "ror"):
            kind = {"as": 0, "ls": 1, "ro": 3}[base[:2]]
            left = 1 if base.endswith("l") else 0
            if (op >> 6) & 3 == 3:  # memory form: one bit, word
                loc = self.location(eas[0], "w", out)
                v = self.load(loc, "w", out)
                r = self.new()
                out.append(f"uint32_t {r} = op_shift(c, {v}, 1, 16, {kind}, {left});")
                self.store(loc, "w", r, out)
                return out, True
            r, bits = op & 7, BITS[sz]
            count = f"(c->d[{dn}] & 63)" if op & 0x20 else str(dn or 8)
            t, n = self.new(), self.new()
            out.append(f"uint32_t {n} = {count}; c->cycles -= 2 * (int32_t){n};")
            out.append(f"uint32_t {t} = op_shift(c, c->d[{r}], {n}, {bits}, {kind}, {left});")
            out.append(f"set_dreg(c, {r}, {t}, {bits});")
            return out, True

        if base in ("btst", "bset", "bclr", "bchg"):
            bit = f"c->d[{dn}]" if op & 0x100 else f"{self.word_after(ins) & 0xFF}u"
            e = eas[0]
            modify = {"bset": "v | m", "bclr": "v & ~m", "bchg": "v ^ m"}.get(base)
            if e.mode == 0:
                out.append(f"{{ uint32_t m = 1u << ({bit} & 31), v = c->d[{e.reg}]; c->z = !(v & m);")
                if modify:
                    out.append(f"c->d[{e.reg}] = {modify};")
                out.append("}")
                return out, True
            if not modify:
                v = self.read(e, "b", out)
                out.append(f"c->z = !({v} & (1u << ({bit} & 7)));")
                return out, True
            loc = self.location(e, "b", out)
            v = self.load(loc, "b", out)
            out.append(f"{{ uint32_t m = 1u << ({bit} & 7), v = {v}; c->z = !(v & m);")
            self.store(loc, "b", f"({modify})", out)
            out.append("}")
            return out, True

        if base == "movem":
            return self.gen_movem(ins, sz), True

        if mnem.startswith("s") and len(eas) == 1 and (op & 0xF0C0) == 0x50C0 and ((op >> 3) & 7) != 1:
            cc = (op >> 8) & 15
            if eas[0].mode == 0:
                out.append(f"if (test_cond(c, {cc})) c->cycles -= 2;")
            self.store(self.location(eas[0], "b", out), "b", f"(test_cond(c, {cc}) ? 0xFFu : 0u)", out)
            return out, True

        if mnem.startswith("db"):
            cc, r = (op >> 8) & 15, op & 7
            target = ins.targets[0]
            out.append(f"if (!test_cond(c, {cc})) {{")
            out.append(f"uint32_t w = (c->d[{r}] - 1) & 0xFFFF; set_dreg(c, {r}, w, 16);")
            out.append("if (w != 0xFFFF) {")
            out.append("c->cycles += 2;")
            out.extend(self.goto(target))
            out.append("}")
            out.append("c->cycles -= 2;")
            out.append("}")
            return out, True

        if op >> 12 == 6:  # Bcc / BRA / BSR
            cc = (op >> 8) & 15
            target = ins.targets[0]
            if cc == 0:
                if target == ins.addr:
                    out.append(f"c->cycles %= m68ki_cycles[0][{op:#x}];")
                out.extend(self.goto(target))
                return out, False
            if cc == 1:
                self.push32(u32(nxt), out)
                out.extend(self.exit_to(f"{target:#x}"))
                return out, False
            out.append(f"if (test_cond(c, {cc})) {{")
            out.extend(self.goto(target))
            out.append("}")
            out.append("c->cycles += 2;" if (op & 0xFF) else "c->cycles -= 2;")
            return out, True

        if base in ("jmp", "jsr"):
            e = eas[0]
            if e.mode == 7 and e.reg in (0, 1, 2):
                target = e.addr & 0xFFFFFF
                if base == "jmp":
                    if target == ins.addr:
                        out.append(f"c->cycles %= m68ki_cycles[0][{op:#x}];")
                    out.extend(self.goto(target))
                    return out, False
                self.push32(u32(nxt), out)
                out.extend(self.exit_to(f"{target:#x}"))
                return out, False
            a = self.address(e, "l", out)
            if base == "jsr":
                self.push32(u32(nxt), out)
            else:
                out.append(f"if (({a} & 0xFFFFFF) == {ins.addr:#x}) c->cycles %= m68ki_cycles[0][{op:#x}];")
            out.extend(self.exit_to(a))
            return out, False

        if base == "rts":
            out.append("c->pc = RD32(c->a[7]); c->a[7] += 4; return;")
            return out, False

        if base == "trap":
            # The whole trap costs the exception cycles (Musashi undoes the base cost).
            vector = 32 + (op & 15)
            out.append("uint16_t sr = exc_enter(c);")
            out.append(f"exc_push(c, {u32(nxt)}, sr);")
            out.append(f"c->pc = RD32({vector * 4:#x}) & 0xFFFFFF;")
            out.append(f"c->cycles -= EXC_CYCLES({vector}) - m68ki_cycles[0][{op:#x}];")
            out.append("return;")
            return out, False

        if base == "rte":
            # Leaving supervisor mode would switch stacks: left to the interpreter
            # (WGP never does it).
            out.append("uint32_t nsr = RD16(c->a[7]), npc = RD32(c->a[7] + 2);")
            out.append(f"if (!(nsr & 0x2000)) {{ c->insns--; c->cycles += m68ki_cycles[0][{op:#x}]; "
                       f"c->pc = {ins.addr:#x}; c->need_interp = 1; return; }}")
            out.append("c->a[7] += 6; c->pc = npc & 0xFFFFFF; set_sr(c, nsr);")
            out.append("recomp_sr_changed(c); return;")
            return out, False

        raise Unsupported(mnem)

    def gen_status_imm(self, ins, base, nxt):
        """ORI/ANDI/EORI to CCR or SR. SR changes go back to the dispatcher so a newly
        unmasked interrupt can be taken; leaving supervisor mode goes to Musashi."""
        out = []
        op_c = {"ori": "|", "andi": "&", "eori": "^"}.get(base)
        if not op_c:
            raise Unsupported(f"{base} to status register")
        imm = self.word_after(ins)
        if ins.text.endswith(",ccr"):
            out.append(f"set_ccr(c, get_sr(c) {op_c} {imm & 0xFF:#x}u);")
            return out, True
        t = self.new()
        out.append(f"uint32_t {t} = get_sr(c) {op_c} {imm:#x}u;")
        out.append(f"if (!({t} & 0x2000)) {{ c->insns--; c->cycles += m68ki_cycles[0][{ins.opcode:#x}]; "
                   f"c->pc = {ins.addr:#x}; c->need_interp = 1; return; }}")
        out.append(f"set_sr(c, {t});")
        out.append(f"c->pc = {nxt:#x}; recomp_sr_changed(c); return;")
        return out, False

    def gen_movem(self, ins, sz):
        op = ins.opcode
        mask = self.word_after(ins)
        e = ins.eas[0]
        step = BYTES[sz]
        regs = [f"c->d[{i}]" if i < 8 else f"c->a[{i - 8}]" for i in range(16)]
        out = []
        extra = bin(mask).count("1") * (4 if sz == "w" else 8)
        if not op & 0x400:  # registers to memory
            if e.mode == 4:
                out.append(f"uint32_t ea = c->a[{e.reg}];")
                for i in range(16):
                    if mask & (1 << i):
                        out.append(f"ea -= {step}; WR{BITS[sz]}(ea, {regs[15 - i]});")
                out.append(f"c->a[{e.reg}] = ea;")
            else:
                a = self.address(e, sz, out)
                out.append(f"uint32_t ea = {a};")
                for i in range(16):
                    if mask & (1 << i):
                        out.append(f"WR{BITS[sz]}(ea, {regs[i]}); ea += {step};")
            out.append(f"c->cycles -= {extra};")
            return ["{"] + out + ["}"]
        # memory to registers (word loads are sign-extended)
        if e.mode == 3:
            out.append(f"uint32_t ea = c->a[{e.reg}];")
        else:
            a = self.address(e, sz, out)
            out.append(f"uint32_t ea = {a};")
        for i in range(16):
            if mask & (1 << i):
                val = "SEXT16(RD16(ea))" if sz == "w" else "RD32(ea)"
                out.append(f"{regs[i]} = {val}; ea += {step};")
        if e.mode == 3:
            out.append(f"c->a[{e.reg}] = ea;")
        out.append(f"c->cycles -= {extra};")
        return ["{"] + out + ["}"]


def generate_function(rom, cpu, entry, addrs, insns, stats):
    g = FuncGen(rom, cpu, addrs, insns)
    name = f"r_{cpu}_{entry:06X}"
    lines = [f"void {name}(m68k_cpu *c)", "{", "    switch (c->pc) {"]
    for a in addrs:
        lines.append(f"    case {a:#x}: goto L_{a:06X};")
    lines += ["    default: c->need_interp = 1; return;", "    }"]
    for i, a in enumerate(addrs):
        ins = insns[a]
        nxt = a + ins.size
        lines.append(f"L_{a:06X}: /* {ins.text} */")
        try:
            body, falls = g.gen(ins)
            stats["native"] += 1
        except Unsupported as why:
            stats["interp"] += 1
            stats["unsupported"][ins.text.split()[0]] = stats["unsupported"].get(ins.text.split()[0], 0) + 1
            lines.append(f"    c->pc = {a:#x}; c->need_interp = 1; return; /* {why} */")
            continue
        lines.append("    {")
        lines.append(f"    CYC({ins.opcode:#x});")
        lines += [f"    {l}" for l in body]
        if falls:
            following = addrs[i + 1] if i + 1 < len(addrs) else None
            lines.append(f"    if (c->cycles <= 0 || c->single_step) {{ c->pc = {nxt:#x}; return; }}")
            if nxt not in g.addrs:
                lines.append(f"    c->pc = {nxt:#x}; return;")
            elif following != nxt:
                lines.append(f"    goto L_{nxt:06X};")
        lines.append("    }")
    lines.append("}")
    return name, lines


def partition(analysis):
    """Function extents from the tracer, plus extra extents rooted at any traced
    instruction no extent covers, so every instruction has generated code."""
    insns = analysis["insns"]
    funcs = dict(analysis["funcs"])
    covered = set()
    for addrs in funcs.values():
        covered.update(addrs)
    calls = set(funcs)
    for a in sorted(insns):
        if a in covered:
            continue
        extra = trace.function_extents(insns, calls | {a})[a]
        funcs[a] = extra
        covered.update(extra)
    return funcs


def generate(cpu, rom):
    analysis = trace.analyse(cpu, rom)
    insns = analysis["insns"]
    funcs = partition(analysis)
    OUT.mkdir(parents=True, exist_ok=True)
    for old in OUT.glob(f"{cpu}_*.c"):
        old.unlink()

    stats = {"native": 0, "interp": 0, "unsupported": {}}
    names = {}
    owner = {}
    entries = sorted(funcs)
    for chunk_start in range(0, len(entries), FUNCS_PER_FILE):
        chunk = entries[chunk_start:chunk_start + FUNCS_PER_FILE]
        text = ['/* Generated by tools/codegen.py from the WGP program ROM. Do not edit. */',
                '#include "recomp.h"', ""]
        for entry in chunk:
            name, lines = generate_function(rom, cpu, entry, funcs[entry], insns, stats)
            names[entry] = name
            text += lines + [""]
            for a in funcs[entry]:
                # Prefer the function whose entry is closest before the address.
                if a not in owner or entry <= a and (owner[a] > a or entry > owner[a]):
                    owner[a] = entry
        (OUT / f"{cpu}_{chunk_start // FUNCS_PER_FILE:03d}.c").write_text("\n".join(text) + "\n")

    table = ['/* Generated by tools/codegen.py. Dispatch table: address -> generated function. */',
             '#include "recomp.h"', ""]
    table += [f"void {names[e]}(m68k_cpu *c);" for e in entries]
    table += ["", f"void recomp_register_{cpu}(recomp_fn *table)", "{"]
    table += [f"    table[{a >> 1:#x}] = {names[owner[a]]};" for a in sorted(owner)]
    table += ["}"]
    (OUT / f"{cpu}_table.c").write_text("\n".join(table) + "\n")

    total = stats["native"] + stats["interp"]
    top = sorted(stats["unsupported"].items(), key=lambda kv: -kv[1])[:12]
    print(f"{cpu}: {len(funcs)} functions, {total} instruction sites; native {stats['native']} "
          f"({100 * stats['native'] / total:.1f}%), interpreter {stats['interp']}")
    print("   left to the interpreter:", ", ".join(f"{m} x{n}" for m, n in top))


if __name__ == "__main__":
    roms = romload.load(sys.argv[1] if len(sys.argv) > 1 else romload.DEFAULT_ZIP)
    for cpu in ("main", "sub"):
        generate(cpu, roms[cpu])
