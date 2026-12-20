#include "sound.h"

#include "cpu.h"
#include "profile.h"
#include "ym2610.h"

#include <stdlib.h>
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

/* Idle-loop fast-forward. The sound program's main loop (0x0068) polls the link
   status and its command queue. Within one time slice nothing it reads can change:
   commands arrive from the sub CPU, and the YM2610 timers advance, only between
   slices. So once a full lap brings the Z80 back to exactly the same state, with
   RAM back to its contents at the start of the lap (calls and pushes reuse stack
   slots with different values mid-lap) and without touching the YM2610 or moving
   link data, every later lap is identical until something outside the Z80 changes.

   A lap is longer than one CPU time slice, so laps cannot simply be skipped inside
   a slice. Instead the next lap is recorded tick by tick (CPU state, bus pins and
   the RAM bytes it changes), and from then on each slice only advances a position
   within that recording. When the link status, the YM2610 IRQ or the NMI line
   changes, the exact state at that position is rebuilt (R advanced by the laps
   that passed, the lap's partial RAM writes reapplied) and the Z80 runs normally.
   When it later returns to the loop head, the recording is reused if the CPU state
   matches it, every RAM byte the lap reads before writing holds the value seen
   while recording, and every byte it writes is back at its lap-start value. */
#define IDLE_LOOP_PC 0x0069 /* chips' pc is one past the opcode at an instruction boundary */
static struct {
    z80_t cpu;
    int bank;
    uint8_t sub_mode, status;
    long tick;
    int valid;
} idle;
static int idle_dirty; /* the current lap accessed the YM2610, moved link data or wrote too much RAM */
/* First value of each RAM byte the current lap changed, to check it is restored. */
#define LAP_LOG_SIZE 64
static struct {
    uint16_t offset;
    uint8_t value;
} lap_log[LAP_LOG_SIZE];
static int lap_log_len;

enum { IDLE_RUN, IDLE_RECORD, IDLE_REPLAY };
#define LAP_MAX_TICKS 4096
static int idle_mode;
static z80_t rec_head;        /* state at the loop head where the recording starts */
static uint64_t rec_head_pins;
static z80_t *rec_state;      /* state after each tick of the recorded lap */
static uint64_t *rec_pins;
static long rec_len, rec_pos; /* lap length in ticks; ticks recorded so far */
static long rec_r_delta;      /* R advance per lap */
#define REC_WRITES_MAX 256
static struct {
    long tick;
    uint16_t offset;
    uint8_t value;
} rec_writes[REC_WRITES_MAX];
static int rec_writes_len;
static long replay_phase, replay_laps; /* position in the lap, and full laps since replay started */
static long replay_r_offset;          /* R at replay start minus R at the recording's head */
static int rec_valid;                 /* a complete recording exists */
/* First access of each RAM byte during the recorded lap: the value read (if read
   first) or the lap-start value (if written first). */
#define REC_TOUCH_MAX 256
static struct {
    uint16_t offset;
    uint8_t value;
    uint8_t written_first;
} rec_touch[REC_TOUCH_MAX];
static int rec_touch_len;
static uint16_t touch_stamp[RAM_SIZE]; /* recording id that last touched each byte */
static uint16_t rec_id;

static void rec_note_access(uint16_t offset, uint8_t value, int write)
{
    if (touch_stamp[offset] == rec_id)
        return;
    touch_stamp[offset] = rec_id;
    if (rec_touch_len < REC_TOUCH_MAX)
        rec_touch[rec_touch_len++] = (typeof(rec_touch[0])){ offset, value, (uint8_t)write };
    else
        idle_dirty = 1;
}
static long tick_count;
static int ym_irq_line; /* cached ym_irq(); it only changes when the YM2610 is written or advanced */

#define RING_FRAMES 32768
static int16_t ring[RING_FRAMES * 2];
static unsigned ring_read, ring_write;

/* YM2610 output is generated lazily: samples owed for elapsed time are produced in
   one block just before the Z80 next accesses the chip (register writes must apply
   only to later samples, and status reads see the sample-playback end flags that
   generation updates), when audio is collected, or when the backlog grows large.
   Generation never changes the chip's IRQ line (that comes from its timers), so
   the result is identical to generating after every time slice. */
static int ym_owed;
static int in_z80_loop; /* for the profiler: a flush there is YM2610 time, not Z80 time */
static void ym_flush(void);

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
            idle.valid = 0;
            idle_mode = IDLE_RUN;
            rec_valid = 0;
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
    if (addr - RAM_BASE < RAM_SIZE) {
        if (idle_mode == IDLE_RECORD)
            rec_note_access((uint16_t)(addr - RAM_BASE), z80_ram[addr - RAM_BASE], 0);
        return z80_ram[addr - RAM_BASE];
    }
    if ((addr & ~3u) == YM_BASE) {
        idle_dirty = 1;
        ym_flush();
        return ym_read(addr & 3);
    }
    if (addr == LINK_COMM) {
        if (link.sub_mode != 4)
            idle_dirty = 1;
        return link_slave_comm_r();
    }
    return 0;
}

static void z80_write(uint16_t addr, uint8_t data)
{
    if (addr - RAM_BASE < RAM_SIZE) {
        uint16_t offset = (uint16_t)(addr - RAM_BASE);
        if (idle_mode == IDLE_RECORD)
            rec_note_access(offset, z80_ram[offset], 1);
        if (idle_mode == IDLE_RECORD && z80_ram[offset] != data) {
            if (rec_writes_len < REC_WRITES_MAX)
                rec_writes[rec_writes_len++] = (typeof(rec_writes[0])){ rec_pos, offset, data };
            else
                idle_dirty = 1;
        }
        if (z80_ram[offset] != data) {
            if (lap_log_len < LAP_LOG_SIZE)
                lap_log[lap_log_len++] = (typeof(lap_log[0])){ offset, z80_ram[offset] };
            else
                idle_dirty = 1;
        }
        z80_ram[offset] = data;
    } else if ((addr & ~3u) == YM_BASE) {
        ym_flush();
        ym_write(addr & 3, data);
        ym_irq_line = ym_irq();
        idle_dirty = 1;
    } else if (addr == LINK_PORT) {
        link.sub_mode = data & 0x0F;
    } else if (addr == LINK_COMM) {
        link_slave_comm_w(data);
        idle_dirty = 1;
    }
    else if (addr == BANK_SELECT)
        bank = data & 3;
    /* Pan control (0xE400-0xE403) and other writes are not emulated. */
}

static void ring_push(const int16_t *samples, int n);

static void ym_flush(void)
{
    static int16_t buf[1024 * 2];
    if (!ym_owed)
        return;
    if (in_z80_loop)
        prof_end(PROF_SOUND_Z80);
    prof_begin(PROF_SOUND_YM);
    while (ym_owed > 0) {
        int chunk = ym_owed > 1024 ? 1024 : ym_owed;
        ym_generate(buf, chunk);
        ring_push(buf, chunk);
        ym_owed -= chunk;
    }
    prof_end(PROF_SOUND_YM);
    if (in_z80_loop)
        prof_begin(PROF_SOUND_Z80);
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
    idle.valid = 0;
    idle_mode = IDLE_RUN;
    rec_state = malloc(LAP_MAX_TICKS * sizeof *rec_state);
    rec_pins = malloc(LAP_MAX_TICKS * sizeof *rec_pins);
    if (!rec_state || !rec_pins)
        return -1;
    return 0;
}

void sound_shutdown(void)
{
    ym_shutdown();
}

/* True if every RAM byte changed during the lap is back to its value at the start. */
static int lap_ram_restored(void)
{
    for (int i = 0; i < lap_log_len; i++) {
        int first = i;
        for (int j = 0; j < i; j++)
            if (lap_log[j].offset == lap_log[i].offset) {
                first = j;
                break;
            }
        if (z80_ram[lap_log[i].offset] != lap_log[first].value)
            return 0;
    }
    return 1;
}

static int idle_same_state(void)
{
    z80_t now = z80;
    now.r = idle.cpu.r; /* R advances every lap */
    return memcmp(&now, &idle.cpu, sizeof now) == 0 && bank == idle.bank && link.sub_mode == idle.sub_mode
        && link.status == idle.status;
}

static int lines_quiet(void)
{
    return !ym_irq_line && !nmi_line() && !(pins & (Z80_INT | Z80_NMI));
}

/* At the idle loop head (normal running): when the lap just finished was idle and
   repeated the previous one exactly, start recording the next lap. */
/* The recorded lap will repeat exactly from the current state. */
static int recording_applies(void)
{
    if (!rec_valid || !lines_quiet() || pins != rec_head_pins)
        return 0;
    z80_t now = z80;
    now.r = rec_head.r;
    if (memcmp(&now, &rec_head, sizeof now) != 0 || bank != idle.bank || link.sub_mode != idle.sub_mode
        || link.status != idle.status)
        return 0;
    for (int i = 0; i < rec_touch_len; i++)
        if (z80_ram[rec_touch[i].offset] != rec_touch[i].value)
            return 0;
    return 1;
}

static void start_replay(void)
{
    idle_mode = IDLE_REPLAY;
    replay_phase = 0;
    replay_laps = 0;
    replay_r_offset = (z80.r - rec_head.r) & 0x7F;
}

static void idle_at_head(void)
{
    if (idle_mode == IDLE_RUN && recording_applies()) {
        start_replay();
        return;
    }
    if (idle_mode == IDLE_RUN && idle.valid && !idle_dirty && lap_ram_restored() && lines_quiet()
        && idle_same_state()) {
        long lap = tick_count - idle.tick;
        if (lap > 0 && lap <= LAP_MAX_TICKS) {
            idle_mode = IDLE_RECORD;
            rec_valid = 0;
            rec_id++;
            rec_touch_len = 0;
            rec_head = z80;
            rec_head_pins = pins;
            rec_len = lap;
            rec_pos = 0;
            rec_writes_len = 0;
            rec_r_delta = (z80.r - idle.cpu.r) & 0x7F;
        }
    }
    idle.cpu = z80;
    idle.bank = bank;
    idle.sub_mode = link.sub_mode;
    idle.status = link.status;
    idle.tick = tick_count;
    idle.valid = 1;
    idle_dirty = 0;
    lap_log_len = 0;
}

/* After each tick while recording: store the state; when the lap is complete and
   ended exactly where it started, switch to replay. Returns 1 when replay starts. */
static int idle_record_tick(void)
{
    if (idle_dirty || !lines_quiet()) {
        idle_mode = IDLE_RUN;
        return 0;
    }
    rec_state[rec_pos] = z80;
    rec_pins[rec_pos] = pins;
    rec_pos++;
    if (rec_pos < rec_len)
        return 0;
    z80_t now = z80;
    now.r = rec_head.r;
    int same = z80_opdone(&z80) && memcmp(&now, &rec_head, sizeof now) == 0 && pins == rec_head_pins
        && lap_ram_restored() && bank == idle.bank && link.sub_mode == idle.sub_mode && link.status == idle.status;
    if (!same || ((z80.r - rec_head.r) & 0x7F) != rec_r_delta) {
        idle_mode = IDLE_RUN;
        return 0;
    }
    rec_valid = 1;
    start_replay();
    return 1;
}

/* Rebuild the exact Z80 state and RAM at the current replay position. */
static void idle_materialize(void)
{
    if (replay_phase == 0) {
        z80 = rec_head;
        pins = rec_head_pins;
    } else {
        z80 = rec_state[replay_phase - 1];
        pins = rec_pins[replay_phase - 1];
    }
    z80.r = (uint8_t)((z80.r & 0x80) | ((z80.r + replay_r_offset + replay_laps * rec_r_delta) & 0x7F));
    /* RAM is at its lap-start contents; reapply this lap's writes so far. */
    for (int i = 0; i < rec_writes_len && rec_writes[i].tick < replay_phase; i++)
        z80_ram[rec_writes[i].offset] = rec_writes[i].value;
    idle_mode = IDLE_RUN;
    idle.valid = 0;
    idle_dirty = 0;
    lap_log_len = 0;
}

static void idle_advance(long ticks)
{
    replay_phase += ticks;
    replay_laps += replay_phase / rec_len;
    replay_phase %= rec_len;
    tick_count += ticks;
}

void sound_run(int cpu_cycles)
{
    cycle_remainder += cpu_cycles;
    int ticks = cycle_remainder / CPU_PER_Z80;
    cycle_remainder %= CPU_PER_Z80;
    int ticks_left_run = 1; /* cleared when a replay covers the whole slice */

    prof_begin(PROF_SOUND_Z80);
    in_z80_loop = 1;
    ym_irq_line = ym_irq(); /* the timers advanced at the end of the last slice */
    if (!z80_held && idle_mode == IDLE_REPLAY) {
        if (!ym_irq_line && !nmi_line() && link.status == idle.status && link.sub_mode == idle.sub_mode
            && bank == idle.bank)
            idle_advance(ticks), ticks_left_run = 0;
        else
            idle_materialize();
    }
    if (!z80_held && ticks_left_run) {
        for (long i = 0; i < ticks; i++) {
            pins = ym_irq_line ? pins | Z80_INT : pins & ~Z80_INT;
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
            tick_count++;
            if (idle_mode == IDLE_RECORD) {
                if (idle_record_tick()) {
                    idle_advance(ticks - 1 - i); /* rest of this slice */
                    break;
                }
            } else if (z80.pc == IDLE_LOOP_PC && z80_opdone(&z80)) {
                idle_at_head();
                if (idle_mode == IDLE_REPLAY) {
                    idle_advance(ticks - 1 - i); /* rest of this slice */
                    break;
                }
            }
        }
    }

    in_z80_loop = 0;
    prof_end(PROF_SOUND_Z80);

    prof_begin(PROF_SOUND_YM);
    ym_advance(ticks * YM_PER_Z80);

    /* Produce output samples at the chip's rate for the elapsed time. */
    sample_remainder += (uint32_t)ticks * ym_sample_rate();
    ym_owed += (int)(sample_remainder / Z80_CLOCK);
    sample_remainder %= Z80_CLOCK;
    prof_end(PROF_SOUND_YM);
    if (ym_owed >= 2048)
        ym_flush();
}

unsigned sound_sample_rate(void)
{
    return ym_sample_rate();
}

int sound_take_samples(int16_t *out, int max)
{
    ym_flush();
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
