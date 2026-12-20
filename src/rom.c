#include "rom.h"

#include <stdio.h>
#include <stdlib.h>

int rom_load(rom_image *img, const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "cannot open %s (run tools/romload.py first)\n", path);
        return -1;
    }
    fseek(f, 0, SEEK_END);
    img->size = (size_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    img->data = malloc(img->size);
    if (!img->data || fread(img->data, 1, img->size, f) != img->size) {
        fclose(f);
        rom_free(img);
        return -1;
    }
    fclose(f);
    return 0;
}

void rom_free(rom_image *img)
{
    free(img->data);
    img->data = NULL;
    img->size = 0;
}

/* 68000 is big-endian. */
uint32_t rom_read32(const rom_image *img, uint32_t addr)
{
    const uint8_t *p = img->data + addr;
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
