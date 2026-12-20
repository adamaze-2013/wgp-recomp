"""Motorola 68000 instruction decoder.

Decodes one instruction at a time and reports its length, text and control flow
(for the tracer), plus the opcode word and structured operands (for the C code
generator)."""
import struct
from dataclasses import dataclass, field

# Control-flow kinds.
SEQ = "seq"        # falls through to next instruction
COND = "cond"      # conditional branch: target + fallthrough
JUMP = "jump"      # unconditional jump to known target
CALL = "call"      # subroutine call to known target, then fallthrough
RET = "ret"        # rts / rte / rtr
IJUMP = "ijump"    # jump to computed address (needs a jump-table hint)
ICALL = "icall"    # call to computed address, then fallthrough
ILLEGAL = "illegal"

COND_NAMES = ["t", "f", "hi", "ls", "cc", "cs", "ne", "eq",
              "vc", "vs", "pl", "mi", "ge", "lt", "gt", "le"]
SIZE_BITS = {0: "b", 1: "w", 2: "l"}


class DecodeError(Exception):
    pass


@dataclass
class Ea:
    """One effective-address operand. mode/reg are the 68000 encoding (mode 7 uses
    reg 0-4 for abs.w, abs.l, d16(pc), d8(pc,Xn), #imm)."""
    mode: int
    reg: int
    size: str
    disp: int = 0          # d16(An), d8(An,Xn), d8(pc,Xn)
    addr: int = 0          # abs.w / abs.l / pc-relative resolved address
    imm: int = 0           # immediate value
    xreg: str = ""         # index register, e.g. "d3" or "a1"
    xsize: str = ""        # index register size, "w" or "l"


@dataclass
class Insn:
    addr: int
    size: int
    text: str
    flow: str = SEQ
    targets: list = field(default_factory=list)
    # Effective-address info of the jump/call operand, used for jump-table hints.
    ea_kind: str = ""
    opcode: int = 0
    eas: list = field(default_factory=list)  # Ea operands in encoding order


def s8(v):
    return v - 0x100 if v & 0x80 else v


def s16(v):
    return v - 0x10000 if v & 0x8000 else v


def s32(v):
    return v - 0x100000000 if v & 0x80000000 else v


def hexs(v):
    return f"-${-v:X}" if v < 0 else f"${v:X}"


class _Reader:
    def __init__(self, rom, addr):
        self.rom = rom
        self.start = addr
        self.pc = addr
        self.ea_kind = ""
        self.ea_target = None
        self.eas = []

    def w(self):
        if self.pc + 2 > len(self.rom):
            raise DecodeError("read past end of ROM")
        v = struct.unpack_from(">H", self.rom, self.pc)[0]
        self.pc += 2
        return v

    def l(self):
        return self.w() << 16 | self.w()

    def index(self, base_text, base_addr=None, ea=None):
        ext = self.w()
        if ext & 0x0700:
            raise DecodeError("full extension word (68020+)")
        reg = ("a" if ext & 0x8000 else "d") + str((ext >> 12) & 7)
        size = "l" if ext & 0x0800 else "w"
        d8 = s8(ext & 0xFF)
        if ea is not None:
            ea.xreg, ea.xsize, ea.disp = reg, size, d8
            if base_addr is not None:
                ea.addr = (base_addr + d8) & 0xFFFFFFFF
        if base_addr is not None:
            self.ea_target = base_addr + d8
            return f"${self.ea_target & 0xFFFFFF:X}(pc,{reg}.{size})"
        return f"{hexs(d8)}({base_text},{reg}.{size})"

    def ea(self, mode, reg, size):
        e = Ea(mode, reg, size)
        self.eas.append(e)
        text = self._ea(mode, reg, size, e)
        if mode == 7 and reg in (0, 1, 2):
            e.addr = self.ea_target & 0xFFFFFFFF
        return text

    def _ea(self, mode, reg, size, e):
        self.ea_target = None
        if mode == 0:
            self.ea_kind = "dreg"
            return f"d{reg}"
        if mode == 1:
            self.ea_kind = "areg"
            return f"a{reg}"
        if mode == 2:
            self.ea_kind = "ind"
            return f"(a{reg})"
        if mode == 3:
            self.ea_kind = "postinc"
            return f"(a{reg})+"
        if mode == 4:
            self.ea_kind = "predec"
            return f"-(a{reg})"
        if mode == 5:
            self.ea_kind = "disp"
            e.disp = s16(self.w())
            return f"{hexs(e.disp)}(a{reg})"
        if mode == 6:
            self.ea_kind = "index"
            return self.index(f"a{reg}", ea=e)
        if reg == 0:
            self.ea_kind = "abs"
            self.ea_target = s16(self.w()) & 0xFFFFFFFF
            return f"(${self.ea_target & 0xFFFFFF:X}).w"
        if reg == 1:
            self.ea_kind = "abs"
            self.ea_target = self.l()
            return f"(${self.ea_target & 0xFFFFFF:X}).l"
        if reg == 2:
            self.ea_kind = "pcrel"
            base = self.pc
            self.ea_target = base + s16(self.w())
            return f"${self.ea_target & 0xFFFFFF:X}(pc)"
        if reg == 3:
            self.ea_kind = "pcindex"
            return self.index("pc", self.pc, ea=e)
        if reg == 4:
            self.ea_kind = "imm"
            if size == "l":
                e.imm = self.l()
                return f"#${e.imm:X}"
            v = self.w()
            e.imm = (v & 0xFF) if size == "b" else v
            return f"#${e.imm:X}"
        raise DecodeError(f"invalid addressing mode 7/{reg}")


def _ea_fields(op):
    return (op >> 3) & 7, op & 7


def decode(rom, addr):
    r = _Reader(rom, addr)
    op = r.w()
    top = op >> 12
    mode, reg = _ea_fields(op)
    dn = (op >> 9) & 7
    flow, targets, text = SEQ, [], None

    def ea(size, m=mode, rg=reg):
        return r.ea(m, rg, size)

    if top == 0x0:
        if op & 0x0100 and mode == 1:
            size = "l" if op & 0x40 else "w"
            d16 = s16(r.w())
            if op & 0x80:
                text = f"movep.{size} d{dn},{hexs(d16)}(a{reg})"
            else:
                text = f"movep.{size} {hexs(d16)}(a{reg}),d{dn}"
        elif op & 0x0100:
            name = ["btst", "bchg", "bclr", "bset"][(op >> 6) & 3]
            text = f"{name} d{dn},{ea('b')}"
        elif (op >> 8) & 0xF == 8:
            name = ["btst", "bchg", "bclr", "bset"][(op >> 6) & 3]
            bit = r.w() & 0xFF
            text = f"{name} #{bit},{ea('b')}"
        else:
            kind = (op >> 9) & 7
            names = {0: "ori", 1: "andi", 2: "subi", 3: "addi", 5: "eori", 6: "cmpi"}
            if kind not in names:
                raise DecodeError(f"illegal opcode {op:04X}")
            name = names[kind]
            sbits = (op >> 6) & 3
            if op & 0x3F == 0x3C and kind in (0, 1, 5) and sbits in (0, 1):
                v = r.w()
                text = f"{name} #${v & 0xFF if sbits == 0 else v:X},{'ccr' if sbits == 0 else 'sr'}"
            else:
                if sbits == 3:
                    raise DecodeError(f"illegal opcode {op:04X}")
                size = SIZE_BITS[sbits]
                imm = r.ea(7, 4, size)
                text = f"{name}.{size} {imm},{ea(size)}"

    elif top in (1, 2, 3):
        size = {1: "b", 3: "w", 2: "l"}[top]
        src = ea(size)
        dmode = (op >> 6) & 7
        if dmode == 7 and dn > 1:
            raise DecodeError("invalid move destination")
        dst = r.ea(dmode, dn, size)
        text = f"{'movea' if dmode == 1 else 'move'}.{size} {src},{dst}"

    elif top == 0x4:
        if op == 0x4AFC:
            text, flow = "illegal", ILLEGAL
        elif op & 0xFFF0 == 0x4E40:
            text = f"trap #{op & 15}"
        elif op & 0xFFF8 == 0x4E50:
            text = f"link a{reg},#{hexs(s16(r.w()))}"
        elif op & 0xFFF8 == 0x4E58:
            text = f"unlk a{reg}"
        elif op & 0xFFF8 == 0x4E60:
            text = f"move a{reg},usp"
        elif op & 0xFFF8 == 0x4E68:
            text = f"move usp,a{reg}"
        elif op == 0x4E70:
            text = "reset"
        elif op == 0x4E71:
            text = "nop"
        elif op == 0x4E72:
            text = f"stop #${r.w():X}"
        elif op == 0x4E73:
            text, flow = "rte", RET
        elif op == 0x4E75:
            text, flow = "rts", RET
        elif op == 0x4E76:
            text = "trapv"
        elif op == 0x4E77:
            text, flow = "rtr", RET
        elif op & 0xFF80 == 0x4E80:
            is_jmp = op & 0x40
            operand = ea("l")
            text = f"{'jmp' if is_jmp else 'jsr'} {operand}"
            if r.ea_kind in ("abs", "pcrel"):
                flow = JUMP if is_jmp else CALL
                targets = [r.ea_target & 0xFFFFFF]
            else:
                flow = IJUMP if is_jmp else ICALL
        elif op & 0xF1C0 == 0x41C0:
            text = f"lea {ea('l')},a{dn}"
        elif op & 0xF1C0 == 0x4180:
            text = f"chk.w {ea('w')},d{dn}"
        elif op & 0xFFC0 == 0x40C0:
            text = f"move sr,{ea('w')}"
        elif op & 0xFFC0 == 0x44C0:
            text = f"move {ea('w')},ccr"
        elif op & 0xFFC0 == 0x46C0:
            text = f"move {ea('w')},sr"
        elif op & 0xF900 == 0x4000 and (op >> 6) & 3 != 3:
            name = {0x4000: "negx", 0x4200: "clr", 0x4400: "neg", 0x4600: "not"}[op & 0xFF00]
            size = SIZE_BITS[(op >> 6) & 3]
            text = f"{name}.{size} {ea(size)}"
        elif op & 0xFFC0 == 0x4800:
            text = f"nbcd {ea('b')}"
        elif op & 0xFFC0 == 0x4840:
            text = f"swap d{reg}" if mode == 0 else f"pea {ea('l')}"
        elif op & 0xFFB8 == 0x4880:
            text = f"ext.{'l' if op & 0x40 else 'w'} d{reg}"
        elif op & 0xFB80 == 0x4880:
            size = "l" if op & 0x40 else "w"
            mask = r.w()
            regs = _reglist(mask, reverse=(mode == 4))
            if op & 0x0400:
                text = f"movem.{size} {ea(size)},{regs}"
            else:
                text = f"movem.{size} {regs},{ea(size)}"
        elif op & 0xFFC0 == 0x4AC0:
            text = f"tas {ea('b')}"
        elif op & 0xFF00 == 0x4A00:
            size = SIZE_BITS[(op >> 6) & 3]
            text = f"tst.{size} {ea(size)}"
        else:
            raise DecodeError(f"illegal opcode {op:04X}")

    elif top == 0x5:
        sbits = (op >> 6) & 3
        if sbits == 3:
            cond = COND_NAMES[(op >> 8) & 15]
            if mode == 1:
                base = r.pc
                target = (base + s16(r.w())) & 0xFFFFFF
                text = f"db{cond} d{reg},${target:X}"
                flow, targets = COND, [target]
            else:
                text = f"s{cond} {ea('b')}"
        else:
            size = SIZE_BITS[sbits]
            data = dn or 8
            text = f"{'subq' if op & 0x100 else 'addq'}.{size} #{data},{ea(size)}"

    elif top == 0x6:
        cond = (op >> 8) & 15
        base = r.pc
        d8 = op & 0xFF
        disp = s16(r.w()) if d8 == 0 else s8(d8)
        target = (base + disp) & 0xFFFFFF
        name = {0: "bra", 1: "bsr"}.get(cond, "b" + COND_NAMES[cond])
        text = f"{name}{'.w' if d8 == 0 else '.s'} ${target:X}"
        flow = JUMP if cond == 0 else CALL if cond == 1 else COND
        targets = [target]

    elif top == 0x7:
        if op & 0x100:
            raise DecodeError(f"illegal opcode {op:04X}")
        text = f"moveq #{s8(op & 0xFF)},d{dn}"

    elif top in (0x8, 0x9, 0xB, 0xC, 0xD):
        opmode = (op >> 6) & 7
        base_name = {0x8: "or", 0x9: "sub", 0xB: "cmp", 0xC: "and", 0xD: "add"}[top]
        if top == 0x8 and opmode in (3, 7):
            text = f"{'divs' if opmode == 7 else 'divu'}.w {ea('w')},d{dn}"
        elif top == 0xC and opmode in (3, 7):
            text = f"{'muls' if opmode == 7 else 'mulu'}.w {ea('w')},d{dn}"
        elif top in (0x8, 0xC) and op & 0x1F0 == 0x100:
            name = "sbcd" if top == 0x8 else "abcd"
            text = f"{name} -(a{reg}),-(a{dn})" if mode & 1 else f"{name} d{reg},d{dn}"
        elif top == 0xC and op & 0x1F8 in (0x140, 0x148, 0x188):
            kind = op & 0x1F8
            rx = f"a{dn}" if kind == 0x148 else f"d{dn}"
            ry = f"d{reg}" if kind == 0x140 else f"a{reg}"
            text = f"exg {rx},{ry}"
        elif top in (0x9, 0xB, 0xD) and opmode in (3, 7):
            size = "l" if opmode == 7 else "w"
            text = f"{base_name}a.{size} {ea(size)},a{dn}"
        elif top in (0x9, 0xD) and opmode in (4, 5, 6) and mode in (0, 1):
            size = SIZE_BITS[opmode - 4]
            name = base_name + "x"
            text = f"{name}.{size} -(a{reg}),-(a{dn})" if mode else f"{name}.{size} d{reg},d{dn}"
        elif top == 0xB and opmode in (4, 5, 6):
            size = SIZE_BITS[opmode - 4]
            if mode == 1:
                text = f"cmpm.{size} (a{reg})+,(a{dn})+"
            else:
                text = f"eor.{size} d{dn},{ea(size)}"
        elif opmode < 3:
            size = SIZE_BITS[opmode]
            text = f"{base_name}.{size} {ea(size)},d{dn}"
        else:
            size = SIZE_BITS[opmode - 4]
            text = f"{base_name}.{size} d{dn},{ea(size)}"

    elif top == 0xE:
        names = ["as", "ls", "rox", "ro"]
        direction = "l" if op & 0x100 else "r"
        sbits = (op >> 6) & 3
        if sbits == 3:
            if op & 0x0800:
                raise DecodeError(f"illegal opcode {op:04X}")
            text = f"{names[(op >> 9) & 3]}{direction}.w {ea('w')}"
        else:
            size = SIZE_BITS[sbits]
            count = f"d{dn}" if op & 0x20 else f"#{dn or 8}"
            text = f"{names[(op >> 3) & 3]}{direction}.{size} {count},d{reg}"

    else:  # 0xA / 0xF line emulators
        text, flow = f"dc.w ${op:04X} ; line-{top:X} trap", ILLEGAL

    return Insn(addr, r.pc - addr, text, flow, targets, r.ea_kind if flow in (IJUMP, ICALL) else "",
                op, r.eas)


def _reglist(mask, reverse=False):
    if reverse:
        mask = int(f"{mask:016b}"[::-1], 2)
    names = [f"d{i}" for i in range(8)] + [f"a{i}" for i in range(8)]
    regs = [names[i] for i in range(16) if mask & (1 << i)]
    return "/".join(regs) if regs else "#0"
