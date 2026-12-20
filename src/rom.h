#ifndef WGP_ROM_H
#define WGP_ROM_H

#include <stddef.h>
#include <stdint.h>

/* Program images extracted from the user's wgp.zip by tools/romload.py. */
typedef struct {
    uint8_t *data;
    size_t size;
} rom_image;

int rom_load(rom_image *img, const char *path);
void rom_free(rom_image *img);
uint32_t rom_read32(const rom_image *img, uint32_t addr);

#endif
