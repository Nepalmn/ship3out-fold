#ifndef SHIP_CLASSIC_RASTER_H
#define SHIP_CLASSIC_RASTER_H

#include "wipe/gpu.h"

/* Borrow the display worker's decoded VRAM, not the simulation GPU's VRAM.
 * Rasterize the new OT into its native display page, preserving texture reads
 * from previous pages. The caller owns the VRAM and RGB row storage. */
void classic_raster_begin(uint16_t *pixels, ColourMode mode);
/* Optional second target, tightly packed. Textures and feedback stay native. */
void classic_raster_scale(uint16_t *pixels, uint8_t *rgb, int x, int y, int width, int height, int scale);
void classic_raster_words(const uint32_t *words, unsigned count);
void classic_raster_rgb(uint8_t *out, int pitch, int x, int y, int width, int height);

#endif
