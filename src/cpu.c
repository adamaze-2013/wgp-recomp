#include "cpu.h"

#include "m68k.h"
#include "profile.h"
#include "recomp.h"
#include "sound.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Bring-up memory model: a flat 16 MB space per CPU with the program ROM mapped
   read-only at 0, plus the shared RAM window. Devices are intercepted below;
   everything else behaves as plain RAM. */
#define ADDR_MASK 0xFFFFFF
#define SPACE_SIZE 0x1000000
#define SHARED_BASE 0x140000
#define SHARED_SIZE 0x4000
/* Main CPU data ROM (c32-10.9) is mapped read-only here. */
#define MAIN_DATA_BASE 0x80000
/* TC0220IOC on the main CPU, data on the high byte. Port n is at IOC_BASE + 2n:
   0 DSW A, 1 DSW B, 2 IN0, 3 IN1, 4 coin counters/lockout (write), 7 IN2. */
#define IOC_BASE 0x180000
#define IOC_SIZE 0x10
/* Main CPU control latch: bit 0 runs the sub CPU (0 holds it in reset), bit 1
   drives the cabinet vibration. WGP writes the value in the upper byte. */
#define CPUA_CTRL 0x1C0000
/* ADC0809 for steering and pedals, data on the low byte. Writing to channel n's
   address starts a conversion; its end raises main CPU IRQ6. */
#define ADC_BASE 0x200000
#define ADC_SIZE 0x10
/* About 64 clocks of the ADC's 500 kHz clock. */
#define ADC_CONVERSION_CYCLES 2048
/* Screen rotation registers: write the register number to ROT_SELECT, then its
   value to ROT_DATA. */
#define ROT_DATA 0x600000
#define ROT_SELECT 0x600002
/* Sub CPU side of the TC0140SYT sound link: port select and data, low byte. */
#define SOUND_LINK_PORT 0x200001
#define SOUND_LINK_COMM 0x200003
/* Sub CPU LAN (cabinet link) area. Its status register reads 0x0400 when the
   cabinet runs standalone; the game halts with a LAN error otherwise. */
#define LAN_STATUS 0x380000
/* Sub CPU IRQ6 comes from a timer armed at vblank. */
#define SUB_IRQ6_DELAY 199500
/* The CPUs share RAM, so they are interleaved finely (about 1/30000 s). */
#define SLICE_CYCLES 533
#define NO_EVENT -1

typedef struct {
    uint8_t *space;
    size_t rom_size;
    uint32_t data_base, data_size; /* read-only data ROM, if any */
    uint8_t context[1024];
    unsigned int irq_pending; /* bit n set: IRQ level n asserted until acknowledged */
    uint32_t *exec_count;     /* per 16-bit word of ROM */
    uint32_t *first_from;     /* per word of ROM: the instruction executed just before
                                 this one, the first time it ran */
    uint32_t last_pc;
    uint32_t work_ram_base, work_ram_size;
    uint16_t *read_count; /* per 16-bit word of address space, outside ROM/work RAM */
} cpu_state;

static cpu_state cpus[CPU_COUNT];
static uint8_t shared_ram[SHARED_SIZE];
static cpu_id active;

static int sub_running;
static int sub_reset_pending;

static uint8_t inputs[8] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
static uint8_t adc_input[8] = { 0x00, 0x40, 0xC0, 0xBF, 0xFF, 0x00, 0x00, 0x00 };
static uint8_t adc_result;
static int adc_channel;

static uint16_t rotate_regs[8];
static int rotate_select;

/* Frame-relative cycle position, and pending timed interrupts. */
static int slice_start;
static int adc_irq_at = NO_EVENT;
static int sub_irq6_at = NO_EVENT;

/* Debugging state. */
static unsigned int log_pc = 0xFFFFFFFF;
static int log_hits;
static unsigned int watch_addr = 0xFFFFFFFF;
static int watch_hits;
static unsigned int watch_last_read[CPU_COUNT][2] = { { 0x100, 0x100 }, { 0x100, 0x100 } };

static int recomp_cycles_run(void);

static int now(void)
{
    return slice_start + recomp_cycles_run();
}

static unsigned int highest_irq(unsigned int pending)
{
    for (int level = 7; level > 0; level--)
        if (pending & (1u << level))
            return (unsigned int)level;
    return 0;
}

int wgp_int_ack(int level)
{
    cpus[active].irq_pending &= ~(1u << level);
    m68k_set_irq(highest_irq(cpus[active].irq_pending));
    return (int)M68K_INT_ACK_AUTOVECTOR;
}

static void cpua_ctrl_write(unsigned int data)
{
    if ((data & 0xFF00) && !(data & 0xFF))
        data >>= 8;
    int run = data & 1;
    if (run && !sub_running)
        sub_reset_pending = 1;
    sub_running = run;
}

static uint8_t *byte_at(unsigned int addr)
{
    if (addr - SHARED_BASE < SHARED_SIZE)
        return &shared_ram[addr - SHARED_BASE];
    return &cpus[active].space[addr];
}

static unsigned int device_read(unsigned int addr, int *handled)
{
    *handled = 1;
    if (active == CPU_MAIN) {
        if (addr - IOC_BASE < IOC_SIZE)
            return inputs[(addr - IOC_BASE) >> 1];
        if (addr - ADC_BASE < ADC_SIZE)
            return addr & 1 ? adc_result : 0xFF;
    } else if ((addr & ~1u) == LAN_STATUS) {
        return addr & 1 ? 0x00 : 0x04;
    } else if (addr == SOUND_LINK_COMM) {
        return sound_link_comm_r();
    } else if ((addr & ~3u) == (SOUND_LINK_PORT & ~3u)) {
        return 0;
    }
    *handled = 0;
    return 0;
}

/* Returns 1 if a device consumed the write. Word writes arrive as two bytes. */
static int device_write(unsigned int addr, unsigned int value)
{
    if (active == CPU_MAIN) {
        if (addr - ADC_BASE < ADC_SIZE) {
            if (addr & 1) {
                adc_channel = (int)((addr - ADC_BASE) >> 1) & 7;
                adc_result = adc_input[adc_channel];
                adc_irq_at = now() + ADC_CONVERSION_CYCLES;
            }
            return 1;
        }
        if (addr - IOC_BASE < IOC_SIZE)
            return 1;
        if ((addr & ~1u) == ROT_SELECT) {
            if (addr & 1)
                rotate_select = (int)(value & 7);
            return 1;
        }
        if ((addr & ~1u) == ROT_DATA) {
            uint16_t *r = &rotate_regs[rotate_select];
            *r = addr & 1 ? (uint16_t)((*r & 0xFF00) | (value & 0xFF))
                          : (uint16_t)((*r & 0x00FF) | (value & 0xFF) << 8);
            return 1;
        }
    } else if ((addr & ~1u) == LAN_STATUS) {
        return 1;
    } else if (addr == SOUND_LINK_PORT) {
        sound_link_port_w((uint8_t)value);
        return 1;
    } else if (addr == SOUND_LINK_COMM) {
        sound_link_comm_w((uint8_t)value);
        return 1;
    } else if ((addr & ~3u) == (SOUND_LINK_PORT & ~3u)) {
        return 1;
    }
    return 0;
}

/* Bus recording for the verifier. While a recompiled instruction runs, every byte
   accessed is recorded; Musashi then replays the same instruction against the
   recording instead of the real bus, so devices with side effects are touched once. */
enum { BUS_NORMAL, BUS_RECORD, BUS_REPLAY };
typedef struct {
    uint32_t addr;
    uint8_t value, write, used;
} bus_event;
#define BUS_LOG_SIZE 512
static int bus_mode;
static bus_event bus_log[BUS_LOG_SIZE], replay_log[BUS_LOG_SIZE];
static int bus_len, replay_len;
static uint32_t replay_bad_read = 0xFFFFFFFF;

static void bus_note(bus_event *log, int *len, uint32_t addr, unsigned int value, int write)
{
    if (*len < BUS_LOG_SIZE)
        log[(*len)++] = (bus_event){ addr & ADDR_MASK, (uint8_t)value, (uint8_t)write, 0 };
}

static unsigned int replay_read8(uint32_t addr)
{
    for (int i = 0; i < bus_len; i++) {
        bus_event *e = &bus_log[i];
        if (!e->write && !e->used && e->addr == addr) {
            e->used = 1;
            return e->value;
        }
    }
    replay_bad_read = addr;
    return 0;
}

static unsigned int read8(unsigned int addr)
{
    addr &= ADDR_MASK;
    cpu_state *c = &cpus[active];
    /* ROM never changes and has no side effects, so the verifier reads it directly:
       Musashi fetches its instructions through here, generated code does not. */
    if (bus_mode != BUS_NORMAL && (addr < c->rom_size || addr - c->data_base < c->data_size))
        return c->space[addr];
    if (bus_mode == BUS_REPLAY)
        return replay_read8(addr);
    if (c->read_count && addr >= c->rom_size && addr - c->work_ram_base >= c->work_ram_size
        && addr - c->data_base >= c->data_size && c->read_count[addr >> 1] < 0xFFFF)
        c->read_count[addr >> 1]++;
    int handled;
    unsigned int value = device_read(addr, &handled);
    if (!handled)
        value = *byte_at(addr);
    /* Polling loops would flood the log, so a read is only logged when it returns
       something different from that CPU's previous read of the same byte. */
    if ((addr & ~1u) == watch_addr && watch_hits < 100000 && value != watch_last_read[active][addr & 1]) {
        watch_hits++;
        watch_last_read[active][addr & 1] = value;
        printf("watch: %s pc=%06X read %02X from %06X\n", active == CPU_MAIN ? "main" : "sub",
               m68k_get_reg(NULL, M68K_REG_PPC), value, addr);
    }
    if (bus_mode == BUS_RECORD)
        bus_note(bus_log, &bus_len, addr, value, 0);
    return value;
}

static void write8(unsigned int addr, unsigned int value)
{
    addr &= ADDR_MASK;
    if (bus_mode == BUS_REPLAY) {
        bus_note(replay_log, &replay_len, addr, value, 1);
        return;
    }
    if (bus_mode == BUS_RECORD)
        bus_note(bus_log, &bus_len, addr, value, 1);
    if ((addr & ~1u) == watch_addr && watch_hits < 100000) {
        watch_hits++;
        printf("watch: %s pc=%06X wrote %02X to %06X\n", active == CPU_MAIN ? "main" : "sub",
               m68k_get_reg(NULL, M68K_REG_PPC), value & 0xFF, addr);
    }
    const cpu_state *c = &cpus[active];
    if (addr < c->rom_size || addr - c->data_base < c->data_size)
        return;
    if (device_write(addr, value))
        return;
    *byte_at(addr) = (uint8_t)value;
}

unsigned int m68k_read_memory_8(unsigned int addr) { return read8(addr); }
unsigned int m68k_read_memory_16(unsigned int addr) { return read8(addr) << 8 | read8(addr + 1); }
unsigned int m68k_read_memory_32(unsigned int addr)
{
    return m68k_read_memory_16(addr) << 16 | m68k_read_memory_16(addr + 2);
}
void m68k_write_memory_8(unsigned int addr, unsigned int value)
{
    if (active == CPU_MAIN && (addr & ADDR_MASK & ~1u) == CPUA_CTRL && bus_mode != BUS_REPLAY) {
        if (bus_mode == BUS_RECORD)
            bus_note(bus_log, &bus_len, addr, value, 1);
        cpua_ctrl_write(addr & 1 ? value & 0xFF : (value & 0xFF) << 8);
        return;
    }
    write8(addr, value);
}
void m68k_write_memory_16(unsigned int addr, unsigned int value)
{
    if (active == CPU_MAIN && (addr & ADDR_MASK) == CPUA_CTRL && bus_mode != BUS_REPLAY) {
        if (bus_mode == BUS_RECORD) {
            bus_note(bus_log, &bus_len, addr, value >> 8, 1);
            bus_note(bus_log, &bus_len, addr + 1, value, 1);
        }
        cpua_ctrl_write(value & 0xFFFF);
        return;
    }
    write8(addr, value >> 8);
    write8(addr + 1, value);
}
void m68k_write_memory_32(unsigned int addr, unsigned int value)
{
    m68k_write_memory_16(addr, value >> 16);
    m68k_write_memory_16(addr + 2, value);
}
unsigned int m68k_read_disassembler_8(unsigned int addr) { return m68k_read_memory_8(addr); }
unsigned int m68k_read_disassembler_16(unsigned int addr) { return m68k_read_memory_16(addr); }
unsigned int m68k_read_disassembler_32(unsigned int addr) { return m68k_read_memory_32(addr); }

static void switch_to(cpu_id id)
{
    if (id == active)
        return;
    m68k_get_context(cpus[active].context);
    active = id;
    m68k_set_context(cpus[active].context);
}

static void print_regs(const char *why)
{
    printf("%s %s pc=%06X sr=%04X\n  d:", active == CPU_MAIN ? "main" : "sub", why,
           m68k_get_reg(NULL, M68K_REG_PC), m68k_get_reg(NULL, M68K_REG_SR));
    for (int r = 0; r < 8; r++)
        printf(" %08X", m68k_get_reg(NULL, (m68k_register_t)(M68K_REG_D0 + r)));
    printf("\n  a:");
    for (int r = 0; r < 8; r++)
        printf(" %08X", m68k_get_reg(NULL, (m68k_register_t)(M68K_REG_A0 + r)));
    printf("\n");
}

void wgp_instruction_hook(unsigned int pc)
{
    if (bus_mode == BUS_REPLAY)
        return;
    cpu_state *c = &cpus[active];
    pc &= ADDR_MASK;
    if (pc < c->rom_size) {
        if (c->exec_count[pc >> 1]++ == 0)
            c->first_from[pc >> 1] = c->last_pc;
    }
    c->last_pc = pc;
    if (pc == log_pc && log_hits < 20) {
        log_hits++;
        print_regs("hit");
    }
}

int cpu_init(const rom_image *main_rom, const rom_image *main_data, const rom_image *sub_rom)
{
    const rom_image *roms[CPU_COUNT] = { main_rom, sub_rom };
    static const uint32_t ram_base[CPU_COUNT] = { 0x100000, 0x100000 };
    static const uint32_t ram_size[CPU_COUNT] = { 0x10000, 0x4000 };

    if (m68k_context_size() > sizeof cpus[0].context) {
        fprintf(stderr, "Musashi context (%u bytes) larger than buffer\n", m68k_context_size());
        return -1;
    }
    if (MAIN_DATA_BASE + main_data->size > SPACE_SIZE)
        return -1;
    m68k_init();
    for (int i = 0; i < CPU_COUNT; i++) {
        cpu_state *c = &cpus[i];
        c->space = calloc(SPACE_SIZE, 1);
        c->exec_count = calloc(roms[i]->size / 2, sizeof *c->exec_count);
        c->first_from = calloc(roms[i]->size / 2, sizeof *c->first_from);
        if (!c->space || !c->exec_count || !c->first_from)
            return -1;
        memcpy(c->space, roms[i]->data, roms[i]->size);
        c->rom_size = roms[i]->size;
        c->work_ram_base = ram_base[i];
        c->work_ram_size = ram_size[i];
        if (i == CPU_MAIN) {
            memcpy(c->space + MAIN_DATA_BASE, main_data->data, main_data->size);
            c->data_base = MAIN_DATA_BASE;
            c->data_size = (uint32_t)main_data->size;
        }

        active = (cpu_id)i;
        m68k_set_cpu_type(M68K_CPU_TYPE_68000);
        m68k_pulse_reset();
        m68k_get_context(c->context);
    }
    /* Both CPUs run from power-on; the main CPU's boot code then holds the sub
       CPU in reset and releases it again through the control latch. */
    sub_running = 1;
    sub_reset_pending = 0;
    active = CPU_SUB;
    switch_to(CPU_MAIN);
    return 0;
}

/* --- Recompiled execution ---------------------------------------------------
   Generated code (build/gen, from tools/codegen.py) runs on m68k_cpu state. The
   dispatcher looks up the generated function for each pc; interrupts, exceptions
   and instructions the generator leaves out run one at a time on Musashi, with the
   state copied across. In verify mode every generated instruction is re-run on
   Musashi against the recorded bus traffic and the results compared. */

static int recomp_mode; /* RECOMP_OFF, RECOMP_ON or RECOMP_VERIFY */
static m68k_cpu rcpu[CPU_COUNT];
static recomp_fn *rtable[CPU_COUNT];
static int32_t exec_start_cycles;
static int in_interp_step;
static long verify_checked, verify_failed;
/* Why the dispatcher handed control to Musashi: an instruction the generator leaves
   out, a pending interrupt, or an address with no generated code. */
enum { FALLBACK_INSN, FALLBACK_IRQ, FALLBACK_NO_CODE, FALLBACK_KINDS };
static long fallbacks[CPU_COUNT][FALLBACK_KINDS];
static uint32_t last_no_code[CPU_COUNT];

#ifdef WGP_HAVE_RECOMP
void recomp_register_main(recomp_fn *table);
void recomp_register_sub(recomp_fn *table);
#endif

static void ctx_to_musashi(const m68k_cpu *c)
{
    for (int i = 0; i < 8; i++)
        m68k_set_reg((m68k_register_t)(M68K_REG_D0 + i), c->d[i]);
    for (int i = 0; i < 7; i++)
        m68k_set_reg((m68k_register_t)(M68K_REG_A0 + i), c->a[i]);
    /* WGP never leaves supervisor mode, so A7 is always the supervisor stack. */
    m68k_set_reg(M68K_REG_SR, get_sr(c));
    m68k_set_reg(M68K_REG_A7, c->a[7]);
    m68k_set_reg(M68K_REG_PC, c->pc);
}

static void ctx_from_musashi(m68k_cpu *c)
{
    for (int i = 0; i < 8; i++) {
        c->d[i] = m68k_get_reg(NULL, (m68k_register_t)(M68K_REG_D0 + i));
        c->a[i] = m68k_get_reg(NULL, (m68k_register_t)(M68K_REG_A0 + i));
    }
    c->pc = m68k_get_reg(NULL, M68K_REG_PC) & ADDR_MASK;
    set_sr(c, m68k_get_reg(NULL, M68K_REG_SR));
}

/* Take interrupt `level` on the active CPU, exactly as Musashi does: acknowledge,
   enter supervisor mode with the mask raised to the level, read the autovector
   (vector 15 if it is zero), stack PC and SR, and charge the exception cycles. */
static long native_irqs[CPU_COUNT];

static void take_interrupt(m68k_cpu *c, unsigned level)
{
    native_irqs[active]++;
    wgp_int_ack((int)level);
    unsigned vector = 24 + level;
    uint16_t sr = exc_enter(c);
    c->sr = (uint16_t)((c->sr & ~0x0700u) | (level << 8));
    uint32_t new_pc = RD32(vector << 2);
    if (!new_pc)
        new_pc = RD32(15 << 2);
    exc_push(c, c->pc, sr);
    c->pc = new_pc & ADDR_MASK;
    c->cycles -= EXC_CYCLES(vector);
}

void recomp_sr_changed(m68k_cpu *c)
{
    unsigned level = highest_irq(cpus[active].irq_pending);
    if (level && level > ((c->sr >> 8) & 7u))
        take_interrupt(c, level);
}

/* After m68k_pulse_reset, Musashi's next m68k_execute only consumes the reset
   time and runs nothing. Consume it now; like the interpreter, the CPU's next slice
   is shortened by that time. Only valid right after a reset: otherwise
   m68k_execute always runs at least one instruction. */
static int32_t reset_debt[CPU_COUNT];

static void consume_reset_cycles(cpu_id id)
{
    reset_debt[id] += m68k_execute(0);
}

/* Run exactly one instruction (or take a pending interrupt) on Musashi. */
static void interp_step(cpu_id id)
{
    m68k_cpu *c = &rcpu[id];
    ctx_to_musashi(c);
    m68k_set_irq(highest_irq(cpus[id].irq_pending));
    in_interp_step = 1;
    int used = m68k_execute(1);
    in_interp_step = 0;
    ctx_from_musashi(c);
    c->cycles -= used;
    c->need_interp = 0;
}

static int writes_match(char *why, size_t why_size)
{
    /* Compare the last value written to each address. */
    for (int pass = 0; pass < 2; pass++) {
        const bus_event *a = pass ? replay_log : bus_log, *b = pass ? bus_log : replay_log;
        int alen = pass ? replay_len : bus_len, blen = pass ? bus_len : replay_len;
        for (int i = 0; i < alen; i++) {
            if (!a[i].write)
                continue;
            int va = -1, vb = -1;
            for (int j = 0; j < alen; j++)
                if (a[j].write && a[j].addr == a[i].addr)
                    va = a[j].value;
            for (int j = 0; j < blen; j++)
                if (b[j].write && b[j].addr == a[i].addr)
                    vb = b[j].value;
            if (va != vb) {
                snprintf(why, why_size, "write to %06X: generated %d, Musashi %d", a[i].addr,
                         pass ? vb : va, pass ? va : vb);
                return 0;
            }
        }
    }
    for (int i = 0; i < bus_len; i++)
        if (!bus_log[i].write && !bus_log[i].used) {
            snprintf(why, why_size, "generated code read %06X, Musashi did not", bus_log[i].addr);
            return 0;
        }
    if (replay_bad_read != 0xFFFFFFFF) {
        snprintf(why, why_size, "Musashi read %06X, generated code did not", replay_bad_read);
        return 0;
    }
    return 1;
}

/* Run one generated instruction, then the same instruction on Musashi from the same
   starting state against the recorded bus traffic, and compare. */
static void verify_step(cpu_id id, recomp_fn fn)
{
    m68k_cpu *c = &rcpu[id];
    m68k_cpu before = *c;
    unsigned pending_before = cpus[id].irq_pending;
    bus_len = 0;
    bus_mode = BUS_RECORD;
    fn(c);
    bus_mode = BUS_NORMAL;
    if (c->insns == before.insns)
        return; /* stopped before executing anything (needs the interpreter) */

    unsigned pending_after = cpus[id].irq_pending;
    cpus[id].irq_pending = pending_before;
    ctx_to_musashi(&before);
    m68k_set_irq(highest_irq(pending_before));
    replay_len = 0;
    replay_bad_read = 0xFFFFFFFF;
    bus_mode = BUS_REPLAY;
    m68k_execute(1);
    bus_mode = BUS_NORMAL;
    m68k_cpu ref = before;
    ctx_from_musashi(&ref);
    unsigned pending_ref = cpus[id].irq_pending;
    cpus[id].irq_pending = pending_after;

    char why[160] = "";
    for (int i = 0; i < 8 && !why[0]; i++) {
        if (c->d[i] != ref.d[i])
            snprintf(why, sizeof why, "D%d: generated %08X, Musashi %08X", i, c->d[i], ref.d[i]);
        else if (c->a[i] != ref.a[i])
            snprintf(why, sizeof why, "A%d: generated %08X, Musashi %08X", i, c->a[i], ref.a[i]);
    }
    if (!why[0] && c->pc != ref.pc)
        snprintf(why, sizeof why, "PC: generated %06X, Musashi %06X", c->pc, ref.pc);
    if (!why[0] && get_sr(c) != get_sr(&ref))
        snprintf(why, sizeof why, "SR: generated %04X, Musashi %04X", get_sr(c), get_sr(&ref));
    if (!why[0] && pending_ref != pending_after)
        snprintf(why, sizeof why, "pending IRQs: generated %X, Musashi %X", pending_after, pending_ref);
    if (!why[0])
        writes_match(why, sizeof why);

    verify_checked++;
    if (why[0]) {
        if (verify_failed < 40) {
            unsigned op = (unsigned)(cpus[id].space[before.pc] << 8 | cpus[id].space[before.pc + 1]);
            printf("verify: %s %06X (opcode %04X): %s\n", id == CPU_MAIN ? "main" : "sub", before.pc, op, why);
        }
        verify_failed++;
    }
}

static void recomp_execute(cpu_id id, int budget)
{
    m68k_cpu *c = &rcpu[id];
    /* Like m68k_execute: a fresh budget per slice, overshoot not carried over. */
    c->cycles = budget - reset_debt[id];
    exec_start_cycles = c->cycles;
    reset_debt[id] = 0;
    while (c->cycles > 0) {
        unsigned level = highest_irq(cpus[id].irq_pending);
        recomp_fn fn = c->pc < cpus[id].rom_size ? rtable[id][c->pc >> 1] : NULL;
        if (level && level > ((c->sr >> 8) & 7u)) {
            take_interrupt(c, level);
            continue;
        }
        if (c->need_interp || !fn) {
            if (c->need_interp)
                fallbacks[id][FALLBACK_INSN]++;
            else {
                fallbacks[id][FALLBACK_NO_CODE]++;
                last_no_code[id] = c->pc;
            }
            interp_step(id);
            continue;
        }
        if (recomp_mode == RECOMP_VERIFY)
            verify_step(id, fn);
        else
            fn(c);
    }
}

int cpu_set_recomp(int mode)
{
#ifdef WGP_HAVE_RECOMP
    if (mode != RECOMP_OFF) {
        for (int i = 0; i < CPU_COUNT; i++) {
            if (!rtable[i])
                rtable[i] = calloc(cpus[i].rom_size / 2, sizeof *rtable[i]);
            if (!rtable[i])
                return -1;
            switch_to((cpu_id)i);
            memset(&rcpu[i], 0, sizeof rcpu[i]);
            consume_reset_cycles((cpu_id)i); /* cpu_init has just reset both CPUs */
            ctx_from_musashi(&rcpu[i]);
            rcpu[i].single_step = mode == RECOMP_VERIFY;
        }
        recomp_register_main(rtable[CPU_MAIN]);
        recomp_register_sub(rtable[CPU_SUB]);
        switch_to(CPU_MAIN);
    }
    recomp_mode = mode;
    return 0;
#else
    (void)mode;
    return mode == RECOMP_OFF ? 0 : -1;
#endif
}

/* Cycles the active CPU has run in the current slice, in either mode. */
static int recomp_cycles_run(void)
{
    if (recomp_mode != RECOMP_OFF)
        return in_interp_step ? exec_start_cycles - rcpu[active].cycles + m68k_cycles_run()
                              : exec_start_cycles - rcpu[active].cycles - rcpu[active].cur_base;
    return m68k_cycles_run();
}

void cpu_print_verify_summary(void)
{
    if (recomp_mode == RECOMP_VERIFY)
        printf("verify: %ld instructions checked against Musashi, %ld mismatches\n", verify_checked, verify_failed);
    if (recomp_mode != RECOMP_OFF)
        for (int i = 0; i < CPU_COUNT; i++)
            printf("recomp: %s took %ld interrupts natively; fell back to Musashi for %ld unsupported "
                   "instructions and %ld steps without generated code (last at %06X)\n",
                   i == CPU_MAIN ? "main" : "sub", native_irqs[i], fallbacks[i][FALLBACK_INSN],
                   fallbacks[i][FALLBACK_NO_CODE], last_no_code[i]);
}

void cpu_run_frame(void)
{
    /* Vblank starts the frame: IRQ4 on both CPUs, and the sub CPU's IRQ6 timer. */
    cpus[CPU_MAIN].irq_pending |= 1u << 4;
    cpus[CPU_SUB].irq_pending |= 1u << 4;
    sub_irq6_at = SUB_IRQ6_DELAY;

    for (slice_start = 0; slice_start < CPU_FRAME_CYCLES; slice_start += SLICE_CYCLES) {
        int slice_end = slice_start + SLICE_CYCLES;
        if (adc_irq_at != NO_EVENT && adc_irq_at < slice_end) {
            cpus[CPU_MAIN].irq_pending |= 1u << 6;
            adc_irq_at = NO_EVENT;
        }
        if (sub_irq6_at != NO_EVENT && sub_irq6_at < slice_end) {
            cpus[CPU_SUB].irq_pending |= 1u << 6;
            sub_irq6_at = NO_EVENT;
        }
        for (int i = 0; i < CPU_COUNT; i++) {
            if (i == CPU_SUB && !sub_running)
                continue;
            switch_to((cpu_id)i);
            if (i == CPU_SUB && sub_reset_pending) {
                m68k_pulse_reset();
                cpus[CPU_SUB].irq_pending = 0;
                sub_reset_pending = 0;
                if (recomp_mode != RECOMP_OFF) {
                    consume_reset_cycles(CPU_SUB);
                    ctx_from_musashi(&rcpu[CPU_SUB]);
                    rcpu[CPU_SUB].need_interp = 0;
                }
            }
            int section = i == CPU_MAIN ? PROF_MAIN_CPU : PROF_SUB_CPU;
            prof_begin(section);
            if (recomp_mode != RECOMP_OFF) {
                recomp_execute((cpu_id)i, SLICE_CYCLES);
            } else {
                m68k_set_irq(highest_irq(cpus[i].irq_pending));
                m68k_execute(SLICE_CYCLES);
            }
            prof_end(section);
        }
        sound_run(SLICE_CYCLES);
    }
    /* An ADC conversion still running at the end of the frame finishes early in the next. */
    if (adc_irq_at != NO_EVENT)
        adc_irq_at = adc_irq_at > CPU_FRAME_CYCLES ? adc_irq_at - CPU_FRAME_CYCLES : 0;
    switch_to(CPU_MAIN);
}

/* FNV-1a over both CPUs' work RAM and the shared RAM, for comparing runs. */
uint32_t cpu_ram_hash(void)
{
    uint32_t h = 2166136261u;
    for (int i = 0; i < CPU_COUNT; i++)
        for (uint32_t a = 0; a < cpus[i].work_ram_size; a++)
            h = (h ^ cpus[i].space[cpus[i].work_ram_base + a]) * 16777619u;
    for (uint32_t a = 0; a < SHARED_SIZE; a++)
        h = (h ^ shared_ram[a]) * 16777619u;
    return h;
}

const uint8_t *cpu_main_space(void)
{
    return cpus[CPU_MAIN].space;
}

const uint16_t *cpu_rotate_regs(void)
{
    return rotate_regs;
}

void cpu_set_input(int port, uint8_t value)
{
    if (port >= 0 && port < 8)
        inputs[port] = value;
}

void cpu_set_adc(int channel, uint8_t value)
{
    if (channel >= 0 && channel < 8)
        adc_input[channel] = value;
}

void cpu_set_dsw(unsigned int a, unsigned int b)
{
    inputs[0] = (uint8_t)a;
    inputs[1] = (uint8_t)b;
}

int cpu_write_coverage(const char *dir)
{
    static const char *names[CPU_COUNT] = { "main", "sub" };
    for (int i = 0; i < CPU_COUNT; i++) {
        char path[512];
        snprintf(path, sizeof path, "%s/%s.txt", dir, names[i]);
        FILE *f = fopen(path, "w");
        if (!f) {
            fprintf(stderr, "cannot write %s\n", path);
            return -1;
        }
        for (size_t w = 0; w < cpus[i].rom_size / 2; w++)
            if (cpus[i].exec_count[w])
                fprintf(f, "%06zX %u %06X\n", w * 2, cpus[i].exec_count[w], cpus[i].first_from[w]);
        fclose(f);
    }
    return 0;
}

void cpu_set_log_pc(unsigned int pc)
{
    log_pc = pc;
}

void cpu_set_watch(unsigned int addr)
{
    watch_addr = addr & ADDR_MASK & ~1u;
}

int cpu_dump(cpu_id id, unsigned int addr, unsigned int size, const char *path)
{
    if (addr + size > SPACE_SIZE)
        return -1;
    FILE *f = fopen(path, "wb");
    if (!f)
        return -1;
    fwrite(cpus[id].space + addr, 1, size, f);
    fclose(f);
    return 0;
}

void cpu_print_state(void)
{
    for (int i = 0; i < CPU_COUNT; i++) {
        if (i == CPU_SUB && !sub_running) {
            printf("sub held in reset\n");
            continue;
        }
        switch_to((cpu_id)i);
        print_regs("final");
    }
    switch_to(CPU_MAIN);
}

void cpu_enable_read_stats(void)
{
    for (int i = 0; i < CPU_COUNT; i++)
        if (!cpus[i].read_count)
            cpus[i].read_count = calloc(SPACE_SIZE / 2, sizeof *cpus[i].read_count);
}

void cpu_print_read_stats(int top)
{
    static const char *names[CPU_COUNT] = { "main", "sub" };
    for (int i = 0; i < CPU_COUNT; i++) {
        uint16_t *rc = cpus[i].read_count;
        if (!rc)
            continue;
        printf("%s: most-read addresses outside ROM/work RAM\n", names[i]);
        for (int n = 0; n < top; n++) {
            uint32_t best = 0, best_w = 0;
            for (uint32_t w = 0; w < SPACE_SIZE / 2; w++)
                if (rc[w] > best) {
                    best = rc[w];
                    best_w = w;
                }
            if (!best)
                break;
            printf("  %06X  %u%s\n", best_w * 2, best, best == 0xFFFF ? "+" : "");
            rc[best_w] = 0;
        }
    }
}
