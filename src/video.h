#ifndef WGP_VIDEO_H
#define WGP_VIDEO_H

#include <stdint.h>

/* WGP's visible screen area, as emitted by the original video hardware. */
#define WGP_SCREEN_W 320
#define WGP_SCREEN_H 240

int video_init(int scale);
void video_shutdown(void);
/* Present one frame of XRGB8888 pixels; returns 0 when the user closes the window. */
int video_present(const uint32_t *pixels);

#endif
