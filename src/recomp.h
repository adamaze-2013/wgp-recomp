#ifndef WGP_RECOMP_H
#define WGP_RECOMP_H

/* Runtime support for C code generated from the 68000 programs by tools/codegen.py.
   Flag behaviour follows Musashi exactly (including cases the 68000 leaves
   undefined), because Musashi is the reference the verifier compares against. */

#include <stdint.h>

typedef struct m68k_cpu {
    uint32_t d[8], a[8];
    uint32_t pc;
    uint16_t sr;            /* trace/supervisor/interrupt mask; the flags live below */
    uint8_t x, n, z, v, c;
    int32_t cycles;         /* remaining cycle budget */
    int32_t cur_base;       /* base cycles of the instruction being executed */
    uint32_t insns;         /* instructions executed by generated code */
    uint8_t need_interp;    /* stopped at an instruction only the interpreter runs */
    uint8_t single_step;    /* return to the dispatcher after every instruction */
} m68k_cpu;

typedef void (*recomp_fn)(m68k_cpu *c);

/* The same bus the interpreter uses (cpu.c), so devices behave identically. */
unsigned int m68k_read_memory_8(unsigned int address);
unsigned int m68k_read_memory_16(unsigned int address);
unsigned int m68k_read_memory_32(unsigned int address);
void m68k_write_memory_8(unsigned int address, unsigned int value);
void m68k_write_memory_16(unsigned int address, unsigned int value);
void m68k_write_memory_32(unsigned int address, unsigned int value);
/* Musashi's per-opcode 68000 cycle counts and per-vector exception cycles. */
extern unsigned char m68ki_cycles[][0x10000];
extern const unsigned char m68ki_exception_cycle_table[5][256];
#define EXC_CYCLES(vector) ((int32_t)m68ki_exception_cycle_table[0][vector])

/* Called by generated code after it changes SR (cpu.c): takes a pending interrupt
   the new mask allows straight away, as the 68000 (and Musashi) does. */
void recomp_sr_changed(m68k_cpu *c);

#define RD8(a) ((uint32_t)m68k_read_memory_8((uint32_t)(a) & 0xFFFFFF))
#define RD16(a) ((uint32_t)m68k_read_memory_16((uint32_t)(a) & 0xFFFFFF))
#define RD32(a) ((uint32_t)m68k_read_memory_32((uint32_t)(a) & 0xFFFFFF))
#define WR8(a, v) m68k_write_memory_8((uint32_t)(a) & 0xFFFFFF, (uint32_t)(v) & 0xFF)
#define WR16(a, v) m68k_write_memory_16((uint32_t)(a) & 0xFFFFFF, (uint32_t)(v) & 0xFFFF)
#define WR32(a, v) m68k_write_memory_32((uint32_t)(a) & 0xFFFFFF, (uint32_t)(v))

/* Generated code charges an instruction's base cycles before running it; Musashi
   charges them after. cur_base lets the device timing (cpu.c) see the count
   Musashi would see mid-instruction. */
#define CYC(op) (c->cycles -= (c->cur_base = m68ki_cycles[0][op]), c->insns++)
#define SEXT8(v) ((uint32_t)(int32_t)(int8_t)(v))
#define SEXT16(v) ((uint32_t)(int32_t)(int16_t)(v))

static inline uint32_t msb_of(int bits) { return bits == 32 ? 0x80000000u : bits == 16 ? 0x8000u : 0x80u; }
static inline uint32_t mask_of(int bits) { return bits == 32 ? 0xFFFFFFFFu : bits == 16 ? 0xFFFFu : 0xFFu; }

/* Write a byte/word/long into a data register, keeping the untouched upper bits. */
static inline void set_dreg(m68k_cpu *c, int n, uint32_t v, int bits)
{
    uint32_t m = mask_of(bits);
    c->d[n] = (c->d[n] & ~m) | (v & m);
}

static inline void set_nz(m68k_cpu *c, uint32_t r, int bits)
{
    r &= mask_of(bits);
    c->n = (r & msb_of(bits)) != 0;
    c->z = r == 0;
}

/* MOVE, AND, OR, EOR, NOT, TST, CLR, EXT, SWAP, MULx: N and Z from the result,
   V and C cleared, X untouched. */
static inline void logic_flags(m68k_cpu *c, uint32_t r, int bits)
{
    set_nz(c, r, bits);
    c->v = 0;
    c->c = 0;
}

static inline uint32_t op_add(m68k_cpu *c, uint32_t s, uint32_t d, int bits)
{
    uint32_t m = mask_of(bits), msb = msb_of(bits);
    s &= m;
    d &= m;
    uint64_t r64 = (uint64_t)s + d;
    uint32_t r = (uint32_t)r64 & m;
    c->n = (r & msb) != 0;
    c->z = r == 0;
    c->v = ((s ^ r) & (d ^ r) & msb) != 0;
    c->c = c->x = (uint8_t)((r64 >> bits) & 1);
    return r;
}

/* d - s */
static inline uint32_t op_sub(m68k_cpu *c, uint32_t s, uint32_t d, int bits)
{
    uint32_t m = mask_of(bits), msb = msb_of(bits);
    s &= m;
    d &= m;
    uint32_t r = (d - s) & m;
    c->n = (r & msb) != 0;
    c->z = r == 0;
    c->v = ((s ^ d) & (r ^ d) & msb) != 0;
    c->c = c->x = s > d;
    return r;
}

static inline void op_cmp(m68k_cpu *c, uint32_t s, uint32_t d, int bits)
{
    uint32_t m = mask_of(bits), msb = msb_of(bits);
    s &= m;
    d &= m;
    uint32_t r = (d - s) & m;
    c->n = (r & msb) != 0;
    c->z = r == 0;
    c->v = ((s ^ d) & (r ^ d) & msb) != 0;
    c->c = s > d;
}

static inline uint32_t op_neg(m68k_cpu *c, uint32_t d, int bits)
{
    return op_sub(c, d, 0, bits);
}

/* Shifts and rotates, one bit at a time (counts are small). A count of zero
   clears C (X kept) and leaves the operand unchanged. */
static inline uint32_t op_shift(m68k_cpu *c, uint32_t d, unsigned count, int bits, int kind, int left)
{
    /* kind: 0 = arithmetic, 1 = logical, 3 = rotate */
    uint32_t m = mask_of(bits), msb = msb_of(bits);
    d &= m;
    c->v = 0;
    if (count == 0) {
        c->c = 0;
        set_nz(c, d, bits);
        return d;
    }
    for (unsigned i = 0; i < count; i++) {
        if (left) {
            uint32_t out = (d & msb) != 0;
            uint32_t nd = (d << 1) & m;
            if (kind == 3)
                nd |= out;
            if (kind == 0 && ((nd ^ d) & msb))
                c->v = 1;
            c->c = (uint8_t)out;
            d = nd;
        } else {
            uint32_t out = d & 1;
            uint32_t nd = d >> 1;
            if (kind == 0)
                nd |= d & msb;
            else if (kind == 3)
                nd |= out ? msb : 0;
            c->c = (uint8_t)out;
            d = nd;
        }
    }
    if (kind != 3)
        c->x = c->c;
    set_nz(c, d, bits);
    return d;
}

static inline int test_cond(const m68k_cpu *c, int cc)
{
    switch (cc) {
    case 0: return 1;
    case 1: return 0;
    case 2: return !c->c && !c->z;
    case 3: return c->c || c->z;
    case 4: return !c->c;
    case 5: return c->c;
    case 6: return !c->z;
    case 7: return c->z;
    case 8: return !c->v;
    case 9: return c->v;
    case 10: return !c->n;
    case 11: return c->n;
    case 12: return c->n == c->v;
    case 13: return c->n != c->v;
    case 14: return !c->z && c->n == c->v;
    default: return c->z || c->n != c->v;
    }
}

static inline uint16_t get_sr(const m68k_cpu *c)
{
    return (uint16_t)((c->sr & 0xA700) | c->x << 4 | c->n << 3 | c->z << 2 | c->v << 1 | c->c);
}

static inline void set_ccr(m68k_cpu *c, uint32_t v)
{
    c->x = (v >> 4) & 1;
    c->n = (v >> 3) & 1;
    c->z = (v >> 2) & 1;
    c->v = (v >> 1) & 1;
    c->c = v & 1;
}

static inline void set_sr(m68k_cpu *c, uint32_t v)
{
    c->sr = (uint16_t)(v & 0xA700);
    set_ccr(c, v);
}

/* Exception entry: returns the old SR, enters supervisor mode, clears trace. */
static inline uint16_t exc_enter(m68k_cpu *c)
{
    uint16_t sr = get_sr(c);
    c->sr = (uint16_t)((c->sr & ~0x8000u) | 0x2000u);
    return sr;
}

/* 68000 three-word exception frame: PC, then SR on top. */
static inline void exc_push(m68k_cpu *c, uint32_t pc, uint16_t sr)
{
    c->a[7] -= 4;
    WR32(c->a[7], pc);
    c->a[7] -= 2;
    WR16(c->a[7], sr);
}

/* Extra cycles of MULU (2 per set bit of the 16-bit source) and MULS (2 per change
   between adjacent bits of the sign-extended source), as Musashi counts them. */
static inline int32_t mulu_cycles(uint32_t x)
{
    int32_t n = 0;
    for (uint32_t y = x & 0xFFFF; y; y >>= 1)
        if (y & 1)
            n += 2;
    return n;
}

static inline int32_t muls_cycles(uint32_t x)
{
    int32_t n = 0;
    uint32_t f = 0;
    for (uint32_t y = SEXT16(x); y; y >>= 1)
        if ((y & 1) != f) {
            n += 2;
            f = 1 - f;
        }
    return n;
}

/* DIVU/DIVS with a non-zero divisor (zero divides go to the interpreter). On
   overflow only V is set, as in Musashi. */
static inline void op_divu(m68k_cpu *c, int dn, uint32_t src)
{
    uint32_t q = c->d[dn] / src, r = c->d[dn] % src;
    if (q < 0x10000) {
        c->z = q == 0;
        c->n = (q & 0x8000) != 0;
        c->v = 0;
        c->c = 0;
        c->d[dn] = (q & 0xFFFF) | (r << 16);
    } else {
        c->v = 1;
    }
}

static inline void op_divs(m68k_cpu *c, int dn, uint32_t src)
{
    int32_t s = (int16_t)src;
    if (c->d[dn] == 0x80000000u && s == -1) {
        c->z = 1;
        c->n = 0;
        c->v = 0;
        c->c = 0;
        c->d[dn] = 0;
        return;
    }
    int32_t q = (int32_t)c->d[dn] / s, r = (int32_t)c->d[dn] % s;
    if (q == (int16_t)q) {
        c->z = q == 0;
        c->n = (q & 0x8000) != 0;
        c->v = 0;
        c->c = 0;
        c->d[dn] = ((uint32_t)q & 0xFFFF) | ((uint32_t)r << 16);
    } else {
        c->v = 1;
    }
}

#endif
