#ifndef WGP_SOUND_H
#define WGP_SOUND_H

#include "rom.h"

#include <stdint.h>

/* Sound board: a 4 MHz Z80 running the sound program, a YM2610, and the TC0140SYT
   link through which the sub CPU sends it commands. */
int sound_init(const rom_image *z80_rom, const rom_image *adpcm_a, const rom_image *adpcm_b);
void sound_shutdown(void);
/* Advance the sound board by this many 16 MHz 68000 cycles. */
void sound_run(int cpu_cycles);

/* Sub CPU side of the TC0140SYT (0x200001 port select, 0x200003 data). */
void sound_link_port_w(uint8_t data);
void sound_link_comm_w(uint8_t data);
uint8_t sound_link_comm_r(void);

/* Output rate, and up to max interleaved stereo samples produced since the last
   call. Older samples are dropped if nobody collects them. */
unsigned sound_sample_rate(void);
int sound_take_samples(int16_t *out, int max);

#endif
