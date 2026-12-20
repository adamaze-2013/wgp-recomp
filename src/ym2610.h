#ifndef WGP_YM2610_H
#define WGP_YM2610_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* YM2610 at 8 MHz with its ADPCM-A and ADPCM-B sample ROMs. */
#define YM_CLOCK 8000000

int ym_init(const uint8_t *adpcm_a, size_t adpcm_a_size, const uint8_t *adpcm_b, size_t adpcm_b_size);
void ym_shutdown(void);
/* Register access at offsets 0-3 (status/address, data, high status/address, high data). */
uint8_t ym_read(int offset);
void ym_write(int offset, uint8_t data);
/* Level of the chip's IRQ output (timer and ADPCM end-of-sample flags). */
int ym_irq(void);
/* Advance the chip's timers by this many 8 MHz input clocks. */
void ym_advance(int clocks);
/* Output sample rate, and generation of n interleaved stereo int16 samples. */
unsigned ym_sample_rate(void);
void ym_generate(int16_t *out, int n);

#ifdef __cplusplus
}
#endif

#endif
