#include "render.h"

#include "rom.h"
#include "video.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Main CPU video memory map. */
#define PALETTE_BASE 0x700000
#define PALETTE_SIZE 4096
#define PIV_RAM_BASE 0x502000 /* word-addressed below as piv[n] */
#define PIV_CTRL_BASE 0x520000
#define SCN_RAM_BASE 0x300000
#define SCN_CTRL_BASE 0x320000

/* The road/scenery layers and sprites are drawn into a 1024x1024 buffer that is
   then rotated and scaled onto the screen. */
#define ROZ_SIZE 1024
#define ROZ_MASK (ROZ_SIZE - 1)
/* The hardware screen is 256 lines; lines 16-255 are visible. */
#define SCREEN_LINES 256
#define FIRST_VISIBLE_LINE 16

typedef struct {
    uint8_t *pixels; /* tile-major, 8 bits per pixel */
    int count;
    int size; /* tile width and height */
} tileset;

static tileset piv_tiles, sprite_tiles, scn_tiles;
static uint16_t roz_buffer[ROZ_SIZE * ROZ_SIZE]; /* palette indices */
static uint8_t roz_priority[ROZ_SIZE * ROZ_SIZE];
static uint32_t palette[PALETTE_SIZE];

static inline unsigned word_at(const uint8_t *space, uint32_t addr)
{
    return (unsigned)space[addr] << 8 | space[addr + 1];
}

static inline unsigned piv_word(const uint8_t *space, unsigned index)
{
    return word_at(space, PIV_RAM_BASE + 2 * index);
}

/* Decode packed 4bpp tiles: rows of size/2 bytes, two pixels per byte. */
static int decode_tiles(tileset *t, const rom_image *rom, int size, int low_nibble_first)
{
    int bytes_per_tile = size * size / 2;
    t->size = size;
    t->count = (int)(rom->size / (size_t)bytes_per_tile);
    t->pixels = malloc((size_t)t->count * size * size);
    if (!t->pixels)
        return -1;
    for (size_t i = 0; i < rom->size; i++) {
        uint8_t b = rom->data[i];
        uint8_t lo = b & 15, hi = b >> 4;
        t->pixels[2 * i] = low_nibble_first ? lo : hi;
        t->pixels[2 * i + 1] = low_nibble_first ? hi : lo;
    }
    return 0;
}

static int load_tiles(tileset *t, const char *path, int size, int low_nibble_first)
{
    rom_image rom;
    if (rom_load(&rom, path) != 0)
        return -1;
    int r = decode_tiles(t, &rom, size, low_nibble_first);
    rom_free(&rom);
    return r;
}

int render_init(void)
{
    if (load_tiles(&piv_tiles, "build/rom/piv.bin", 16, 1) != 0
        || load_tiles(&sprite_tiles, "build/rom/sprites.bin", 16, 1) != 0
        || load_tiles(&scn_tiles, "build/rom/scn.bin", 8, 0) != 0)
        return -1;
    return 0;
}

void render_shutdown(void)
{
    free(piv_tiles.pixels);
    free(sprite_tiles.pixels);
    free(scn_tiles.pixels);
}

/* RGBx_444: red in bits 15-12, green 11-8, blue 7-4. */
static void update_palette(const uint8_t *space)
{
    for (int i = 0; i < PALETTE_SIZE; i++) {
        unsigned w = word_at(space, PALETTE_BASE + 2 * i);
        unsigned r = (w >> 12) & 15, g = (w >> 8) & 15, b = (w >> 4) & 15;
        palette[i] = (r * 17) << 16 | (g * 17) << 8 | (b * 17);
    }
}

/* Draw PIV layer `layer` into the roz buffer. The first layer drawn is opaque; the
   others treat pen 0 as transparent. Each row of the 1024-line source can have its
   own horizontal zoom, scroll and colour offset, which is how the road is drawn. */
static void draw_piv_layer(const uint8_t *space, int layer, int opaque, uint8_t priority)
{
    unsigned raw_scrollx = word_at(space, PIV_CTRL_BASE + 2 * layer);
    unsigned a = (-raw_scrollx) & 0xFFFF;
    int scrollx = (int)((a & 0xF) | ((a & 0xFFE0) >> 1));
    unsigned scrolly = word_at(space, PIV_CTRL_BASE + 2 * (3 + layer));
    unsigned zoomy = (0xFF - (word_at(space, PIV_CTRL_BASE + 2 * (8 + layer)) & 0xFF)) << 9;
    unsigned map_base = (unsigned)layer * 0x1000;

    for (int y = 0; y < ROZ_SIZE; y++) {
        uint32_t y_index = (scrolly << 16) + (uint32_t)(16 + y) * zoomy;
        unsigned src_y = (y_index >> 16) & ROZ_MASK;

        unsigned row_ctrl = piv_word(space, 0x3400 + (unsigned)layer * 0x400 + src_y);
        uint32_t xstep = 0x10000 + (0x7F - (int)(row_ctrl & 0xFF)) * 0x100;
        unsigned row_colour = (((row_ctrl >> 8) & 0xE0) | ((row_ctrl >> 7) & 0x1E)) << 4;
        unsigned v = piv_word(space, 0x4000 + (unsigned)layer * 0x1000 + src_y);
        int rowscroll = (int)(((v >> 1) & 0x3F0) | (v & 0xF));

        uint32_t x_index = ((uint32_t)(scrollx + 32) << 16) - ((uint32_t)rowscroll << 16);
        uint16_t *dst = &roz_buffer[y * ROZ_SIZE];
        uint8_t *pri = &roz_priority[y * ROZ_SIZE];
        unsigned tile_row = (src_y >> 4) * 64, py = src_y & 15;

        for (int x = 0; x < ROZ_SIZE; x++, x_index += xstep) {
            unsigned src_x = (x_index >> 16) & ROZ_MASK;
            unsigned idx = map_base + tile_row + (src_x >> 4);
            unsigned code = piv_word(space, idx) & 0x3FFF;
            unsigned attr = piv_word(space, idx + 0x8000);
            unsigned tx = src_x & 15, ty = py;
            if (attr & 0x40)
                tx = 15 - tx;
            if (attr & 0x80)
                ty = 15 - ty;
            if ((int)code >= piv_tiles.count)
                continue;
            unsigned pen = piv_tiles.pixels[code * 256 + ty * 16 + tx];
            if (!pen && !opaque)
                continue;
            dst[x] = (uint16_t)(((attr & 0x3F) * 16 + pen + row_colour) & (PALETTE_SIZE - 1));
            pri[x] |= priority;
        }
    }
}

/* Sprites. The draw list at SPRITE_LIST holds one sprite number per slot (0 =
   empty). Each sprite is a 64x64 image built from a 4x4 grid of 16x16 tiles,
   taken from the sprite map and drawn rotated/scaled into the roz buffer. */
#define SPRITE_MAP_BASE 0x400000
#define SPRITE_RAM_BASE 0x40C000
#define SPRITE_LIST (SPRITE_RAM_BASE + 0x1C00)
#define SPRITE_SLOTS 0x200
#define PRI_SPRITE 0x80
#define PRI_UPPER_PIV (2 | 4)

static int isqrt(uint32_t n)
{
    uint32_t r = 0, bit = 1u << 30;
    while (bit > n)
        bit >>= 2;
    while (bit) {
        if (n >= r + bit) {
            n -= r + bit;
            r = (r >> 1) + bit;
        } else {
            r >>= 1;
        }
        bit >>= 2;
    }
    return (int)r;
}

/* Tile within the 64x64 image for source pixel (px, py): four 2x2 groups in
   Z order. */
static inline unsigned sprite_tile_slot(unsigned px, unsigned py)
{
    return ((px >> 4) & 1) | ((py >> 4) & 1) << 1 | ((px >> 5) & 1) << 2 | ((py >> 5) & 1) << 3;
}

static void draw_sprite(const uint8_t *space, unsigned num)
{
    uint32_t e = SPRITE_RAM_BASE + ((num << 3) & 0xFFF) * 2;
    int x = (int16_t)word_at(space, e);
    int ybase = (int16_t)word_at(space, e + 2);
    uint32_t map = SPRITE_MAP_BASE + ((word_at(space, e + 4) & 0x3FFF) << 2);
    int extent = (int)(word_at(space, e + 6) & 0x1FF) + 1;
    unsigned raw_ox = word_at(space, e + 8), raw_oy = word_at(space, e + 10);
    int32_t incxx = (int16_t)word_at(space, e + 12); /* 10 fractional bits */
    int32_t incxy = (int16_t)word_at(space, e + 14);

    if (raw_ox == 0xFFF6 && raw_oy == 0)
        return;
    uint32_t det = (uint32_t)(incxx * incxx + incxy * incxy);
    if (!det)
        return;
    if (extent > 64)
        extent = 64;

    /* Source offsets have 6 fractional bits; the +0x8000 centres the 64x64 image. */
    int32_t startx = (int16_t)raw_ox * 16 + 0x8000;
    int32_t starty = (int16_t)raw_oy * 16 + 0x8000;
    int size = 64 * 1024 / isqrt(det);
    if (size > extent)
        size = extent;
    int y = ybase - 16 + 12 - (64 - size) / 4;

    unsigned codes[16], attrs[16];
    for (int t = 0; t < 16; t++) {
        codes[t] = word_at(space, map + t * 4) & (unsigned)(sprite_tiles.count - 1);
        attrs[t] = word_at(space, map + t * 4 + 2);
    }

    for (int dy = 0; dy < extent; dy++) {
        int32_t u = startx - dy * incxy + (incxx - incxy) / 2;
        int32_t v = starty + dy * incxx + (incxy + incxx) / 2;
        unsigned row = (unsigned)(y + dy) & ROZ_MASK;
        for (int dx = 0; dx < extent; dx++, u += incxx, v += incxy) {
            int px = u >> 10, py = v >> 10;
            if (px < 0 || px > 63 || py < 0 || py > 63)
                continue;
            unsigned slot = sprite_tile_slot((unsigned)px, (unsigned)py);
            unsigned pen = sprite_tiles.pixels[codes[slot] * 256 + (py & 15) * 16 + (px & 15)];
            if (!pen)
                continue;
            unsigned col = (unsigned)(x + dx) & ROZ_MASK;
            uint8_t *pri = &roz_priority[row * ROZ_SIZE + col];
            /* A sprite already drawn here is on top; priority sprites sit behind the
               upper PIV layers. */
            if (*pri & PRI_SPRITE)
                continue;
            if ((attrs[slot] & 0x20) && (*pri & PRI_UPPER_PIV))
                continue;
            roz_buffer[row * ROZ_SIZE + col] = (uint16_t)((attrs[slot] & 0xF) * 16 + pen);
            *pri |= PRI_SPRITE;
        }
    }
}

static void draw_sprites(const uint8_t *space)
{
    for (int slot = SPRITE_SLOTS - 1; slot >= 0; slot--) {
        unsigned num = word_at(space, SPRITE_LIST + 2 * (uint32_t)slot);
        if (num)
            draw_sprite(space, num);
    }
}

/* Copy the roz buffer to the screen through the rotation registers. */
static void draw_rotated(const uint16_t *rot, uint16_t *screen)
{
    int32_t r0 = (int16_t)rot[0], r1 = (int16_t)rot[1];
    int32_t xx = (int16_t)rot[2], xy = (int16_t)rot[3];
    if (!xx && !xy)
        return;
    int32_t startx = r0 * 0x1000 + xx * 0x653 + xy * 0xC8 + (xx - xy) * 8;
    int32_t starty = r1 * 0x1000 + xy * 0x653 - xx * 0xC8 + (xy + xx) * 8;
    int32_t incxx = xx * 16, incxy = xy * 16, incyx = -xy * 16, incyy = xx * 16;

    for (int sy = FIRST_VISIBLE_LINE; sy < SCREEN_LINES; sy++) {
        int32_t cx = startx + sy * incyx, cy = starty + sy * incyy;
        uint16_t *dst = &screen[(sy - FIRST_VISIBLE_LINE) * WGP_SCREEN_W];
        for (int sx = 0; sx < WGP_SCREEN_W; sx++, cx += incxx, cy += incxy) {
            unsigned u = ((uint32_t)cx >> 16) & ROZ_MASK, v = ((uint32_t)cy >> 16) & ROZ_MASK;
            dst[sx] = roz_buffer[v * ROZ_SIZE + u];
        }
    }
}

/* TC0100SCN background layer: 64x64 map of 8x8 tiles, two words per tile
   (attribute: colour in bits 0-7, flip X/Y in bits 14/15; then tile code). */
static void draw_scn_bg(const uint8_t *space, int layer, uint16_t *screen)
{
    uint32_t map = SCN_RAM_BASE + (layer ? 0x8000 : 0x0000);
    unsigned scrollx = word_at(space, SCN_CTRL_BASE + 2 * layer);
    unsigned scrolly = word_at(space, SCN_CTRL_BASE + 2 * (3 + layer));
    unsigned bank = layer ? 0xC0 : 0x80;

    for (int sy = 0; sy < WGP_SCREEN_H; sy++) {
        unsigned y = (unsigned)(sy + FIRST_VISIBLE_LINE + (int)scrolly) & 511;
        for (int sx = 0; sx < WGP_SCREEN_W; sx++) {
            unsigned x = (unsigned)(sx - (int)scrollx) & 511;
            uint32_t entry = map + ((y >> 3) * 64 + (x >> 3)) * 4;
            unsigned attr = word_at(space, entry), code = word_at(space, entry + 2) & 0x3FFF;
            unsigned tx = x & 7, ty = y & 7;
            if (attr & 0x4000)
                tx = 7 - tx;
            if (attr & 0x8000)
                ty = 7 - ty;
            if ((int)code >= scn_tiles.count)
                continue;
            unsigned pen = scn_tiles.pixels[code * 64 + ty * 8 + tx];
            if (pen)
                screen[sy * WGP_SCREEN_W + sx] = (uint16_t)((((attr & 0xFF) + bank) & 0xFF) * 16 + pen);
        }
    }
}

/* TC0100SCN text layer: 64x64 map of one word per tile (character in bits 0-7,
   colour in bits 8-13, flip in 14/15). Characters are 2 bits per pixel, defined by
   the game in character RAM at +0x6000 (16 bytes each, planes in the two bytes of
   each row word). */
static void draw_scn_text(const uint8_t *space, uint16_t *screen)
{
    unsigned scrollx = word_at(space, SCN_CTRL_BASE + 4);
    unsigned scrolly = word_at(space, SCN_CTRL_BASE + 10);
    const uint8_t *chars = space + SCN_RAM_BASE + 0x6000;

    for (int sy = 0; sy < WGP_SCREEN_H; sy++) {
        unsigned y = (unsigned)(sy + FIRST_VISIBLE_LINE + (int)scrolly) & 511;
        for (int sx = 0; sx < WGP_SCREEN_W; sx++) {
            unsigned x = (unsigned)(sx - (int)scrollx) & 511;
            unsigned attr = word_at(space, SCN_RAM_BASE + 0x4000 + ((y >> 3) * 64 + (x >> 3)) * 2);
            unsigned tx = x & 7, ty = y & 7;
            if (attr & 0x4000)
                tx = 7 - tx;
            if (attr & 0x8000)
                ty = 7 - ty;
            const uint8_t *row = chars + (attr & 0xFF) * 16 + ty * 2;
            unsigned bit = 7 - tx;
            unsigned pen = ((row[0] >> bit) & 1) | (((row[1] >> bit) & 1) << 1);
            if (pen)
                screen[sy * WGP_SCREEN_W + sx] = (uint16_t)((((attr >> 8) & 0x3F) + 0x40) * 16 + pen);
        }
    }
}

void render_frame(const uint8_t *space, const uint16_t *rotate_regs, uint32_t *out)
{
    static uint16_t screen[WGP_SCREEN_W * WGP_SCREEN_H];

    update_palette(space);

    memset(roz_buffer, 0, sizeof roz_buffer);
    memset(roz_priority, 0, sizeof roz_priority);
    /* Control register 6 value 0x2D swaps layers 1 and 2. */
    int swap = (word_at(space, PIV_CTRL_BASE + 2 * 6) & 0xFF) == 0x2D;
    draw_piv_layer(space, 0, 1, 1);
    draw_piv_layer(space, swap ? 2 : 1, 0, 2);
    draw_piv_layer(space, swap ? 1 : 2, 0, 4);
    draw_sprites(space);

    memset(screen, 0, sizeof screen);
    draw_rotated(rotate_regs, screen);

    /* TC0100SCN: the bottom background layer is BG0 unless control bit 3 swaps them. */
    int bottom = (word_at(space, SCN_CTRL_BASE + 12) & 8) >> 3;
    draw_scn_bg(space, bottom, screen);
    draw_scn_bg(space, bottom ^ 1, screen);
    draw_scn_text(space, screen);

    for (int i = 0; i < WGP_SCREEN_W * WGP_SCREEN_H; i++)
        out[i] = palette[screen[i] & (PALETTE_SIZE - 1)];
}
