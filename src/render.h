#ifndef WGP_RENDER_H
#define WGP_RENDER_H

#include <stdint.h>

/* Load and decode the graphics ROMs extracted by tools/romload.py. */
int render_init(void);
void render_shutdown(void);
/* Draw one frame from the main CPU's address space (video RAM, palette, PIV and
   TC0100SCN registers) and the rotation registers into a WGP_SCREEN_W x
   WGP_SCREEN_H XRGB8888 framebuffer. */
void render_frame(const uint8_t *space, const uint16_t *rotate_regs, uint32_t *out);

#endif
