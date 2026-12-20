#include "sound.h"

#include "cpu.h"
#include "profile.h"
#include "ym2610.h"

#include <string.h>

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-parameter"
#pragma clang diagnostic ignored "-Wsign-compare"
#endif
#define CHIPS_IMPL
#include "z80.h"
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

#define Z80_CLOCK 4000000
#define CPU_PER_Z80 (CPU_CLOCK / Z80_CLOCK)
#define YM_PER_Z80 (YM_CLOCK / Z80_CLOCK)

/* Z80 memory map. */
#define BANK_BASE 0x4000
#define BANK_SIZE 0x4000
#define RAM_BASE 0xC000
#define RAM_SIZE 0x2000
#define YM_BASE 0xE000
#define LINK_PORT 0xE200
#define LINK_COMM 0xE201
#define BANK_SELECT 0xF200

/* TC0140SYT status bits: commands waiting for the Z80 (ports 0-1, 2-3) and
   replies waiting for the sub CPU. */
#define LINK_PORT01_FULL 0x01
#define LINK_PORT23_FULL 0x02
#define LINK_REPLY01_FULL 0x04
#define LINK_REPLY23_FULL 0x08

static z80_t z80;
static uint64_t pins;
static uint8_t z80_rom[0x10000];
static uint8_t z80_ram[RAM_SIZE];
static int bank;
static int z80_held; /* reset asserted by the link */
static int cycle_remainder;
static uint32_t sample_remainder;

static struct {
    uint8_t main_mode, sub_mode;
    uint8_t to_z80[4], to_main[4];
    uint8_t status;
    int nmi_enabled;
} link;

#define RING_FRAMES 32768
static int16_t ring[RING_FRAMES * 2];
static unsigned ring_read, ring_write;

static int nmi_line(void)
{
    return (link.status & (LINK_PORT01_FULL | LINK_PORT23_FULL)) && link.nmi_enabled;
}

/* --- TC0140SYT, sub CPU (master) side. Data moves 4 bits at a time; the mode
   register selects which nibble the next access touches. --- */

void sound_link_port_w(uint8_t data)
{
    link.main_mode = data & 0x0F;
}

void sound_link_comm_w(uint8_t data)
{
    data &= 0x0F;
    switch (link.main_mode) {
    case 0:
    case 2:
        link.to_z80[link.main_mode++] = data;
        break;
    case 1:
        link.to_z80[link.main_mode++] = data;
        link.status |= LINK_PORT01_FULL;
        break;
    case 3:
        link.to_z80[link.main_mode++] = data;
        link.status |= LINK_PORT23_FULL;
        break;
    case 4:
        /* Non-zero holds the Z80 in reset; zero releases it to restart. */
        if (data) {
            z80_held = 1;
        } else if (z80_held) {
            z80_held = 0;
            pins = z80_reset(&z80);
        }
        break;
    default:
        break;
    }
}

uint8_t sound_link_comm_r(void)
{
    uint8_t res = 0;
    switch (link.main_mode) {
    case 0:
    case 2:
        res = link.to_main[link.main_mode++];
        break;
    case 1:
        link.status &= (uint8_t)~LINK_REPLY01_FULL;
        res = link.to_main[link.main_mode++];
        break;
    case 3:
        link.status &= (uint8_t)~LINK_REPLY23_FULL;
        res = link.to_main[link.main_mode++];
        break;
    case 4:
        res = link.status;
        break;
    default:
        break;
    }
    return res;
}

/* --- TC0140SYT, Z80 (slave) side. --- */

static void link_slave_comm_w(uint8_t data)
{
    data &= 0x0F;
    switch (link.sub_mode) {
    case 0:
    case 2:
        link.to_main[link.sub_mode++] = data;
        break;
    case 1:
        link.to_main[link.sub_mode++] = data;
        link.status |= LINK_REPLY01_FULL;
        break;
    case 3:
        link.to_main[link.sub_mode++] = data;
        link.status |= LINK_REPLY23_FULL;
        break;
    case 5:
        link.nmi_enabled = 0;
        break;
    case 6:
        link.nmi_enabled = 1;
        break;
    default:
        break;
    }
}

static uint8_t link_slave_comm_r(void)
{
    uint8_t res = 0;
    switch (link.sub_mode) {
    case 0:
    case 2:
        res = link.to_z80[link.sub_mode++];
        break;
    case 1:
        link.status &= (uint8_t)~LINK_PORT01_FULL;
        res = link.to_z80[link.sub_mode++];
        break;
    case 3:
        link.status &= (uint8_t)~LINK_PORT23_FULL;
        res = link.to_z80[link.sub_mode++];
        break;
    case 4:
        res = link.status;
        break;
    default:
        break;
    }
    return res;
}

/* --- Z80 memory map. --- */

static uint8_t z80_read(uint16_t addr)
{
    if (addr < BANK_BASE)
        return z80_rom[addr];
    if (addr < BANK_BASE + BANK_SIZE)
        return z80_rom[bank * BANK_SIZE + (addr - BANK_BASE)];
    if (addr - RAM_BASE < RAM_SIZE)
        return z80_ram[addr - RAM_BASE];
    if ((addr & ~3u) == YM_BASE)
        return ym_read(addr & 3);
    if (addr == LINK_COMM)
        return link_slave_comm_r();
    return 0;
}

static void z80_write(uint16_t addr, uint8_t data)
{
    if (addr - RAM_BASE < RAM_SIZE)
        z80_ram[addr - RAM_BASE] = data;
    else if ((addr & ~3u) == YM_BASE)
        ym_write(addr & 3, data);
    else if (addr == LINK_PORT)
        link.sub_mode = data & 0x0F;
    else if (addr == LINK_COMM)
        link_slave_comm_w(data);
    else if (addr == BANK_SELECT)
        bank = data & 3;
    /* Pan control (0xE400-0xE403) and other writes are not emulated. */
}

static void ring_push(const int16_t *samples, int n)
{
    for (int i = 0; i < n; i++) {
        unsigned w = ring_write % RING_FRAMES;
        ring[2 * w] = samples[2 * i];
        ring[2 * w + 1] = samples[2 * i + 1];
        ring_write++;
        if (ring_write - ring_read > RING_FRAMES)
            ring_read = ring_write - RING_FRAMES;
    }
}

int sound_init(const rom_image *z80_program, const rom_image *adpcm_a, const rom_image *adpcm_b)
{
    if (z80_program->size > sizeof z80_rom)
        return -1;
    memcpy(z80_rom, z80_program->data, z80_program->size);
    if (ym_init(adpcm_a->data, adpcm_a->size, adpcm_b->data, adpcm_b->size) != 0)
        return -1;
    memset(&link, 0, sizeof link);
    bank = 0;
    z80_held = 0;
    pins = z80_init(&z80);
    return 0;
}

void sound_shutdown(void)
{
    ym_shutdown();
}

void sound_run(int cpu_cycles)
{
    cycle_remainder += cpu_cycles;
    int ticks = cycle_remainder / CPU_PER_Z80;
    cycle_remainder %= CPU_PER_Z80;

    prof_begin(PROF_SOUND_Z80);
    if (!z80_held) {
        for (int i = 0; i < ticks; i++) {
            pins = ym_irq() ? pins | Z80_INT : pins & ~Z80_INT;
            pins = nmi_line() ? pins | Z80_NMI : pins & ~Z80_NMI;
            pins = z80_tick(&z80, pins);
            if (pins & Z80_MREQ) {
                uint16_t addr = Z80_GET_ADDR(pins);
                /* Z80_SET_DATA expands to a block, so these branches need braces. */
                if (pins & Z80_RD) {
                    Z80_SET_DATA(pins, z80_read(addr));
                } else if (pins & Z80_WR) {
                    z80_write(addr, Z80_GET_DATA(pins));
                }
            } else if ((pins & (Z80_IORQ | Z80_M1)) == (Z80_IORQ | Z80_M1)) {
                /* Interrupt acknowledge: no device drives the bus. */
                Z80_SET_DATA(pins, 0xFF);
            } else if ((pins & Z80_IORQ) && (pins & Z80_RD)) {
                Z80_SET_DATA(pins, 0xFF);
            }
        }
    }

    prof_end(PROF_SOUND_Z80);

    prof_begin(PROF_SOUND_YM);
    ym_advance(ticks * YM_PER_Z80);

    /* Produce output samples at the chip's rate for the elapsed time. */
    sample_remainder += (uint32_t)ticks * ym_sample_rate();
    int n = (int)(sample_remainder / Z80_CLOCK);
    sample_remainder %= Z80_CLOCK;
    int16_t buf[64 * 2];
    while (n > 0) {
        int chunk = n > 64 ? 64 : n;
        ym_generate(buf, chunk);
        ring_push(buf, chunk);
        n -= chunk;
    }
    prof_end(PROF_SOUND_YM);
}

unsigned sound_sample_rate(void)
{
    return ym_sample_rate();
}

int sound_take_samples(int16_t *out, int max)
{
    int n = 0;
    while (n < max && ring_read != ring_write) {
        unsigned r = ring_read % RING_FRAMES;
        out[2 * n] = ring[2 * r];
        out[2 * n + 1] = ring[2 * r + 1];
        ring_read++;
        n++;
    }
    return n;
}
