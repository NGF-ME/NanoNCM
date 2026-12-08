/* nn_font.h — load an "NFT1" font (tools/mkfont.py) as an LVGL font. */
#ifndef NN_FONT_H
#define NN_FONT_H
#include <stdint.h>
#include "lvgl.h"

/* `data` must stay valid while the font is in use (e.g. a service asset).
   Returns NULL if the blob is not a valid NFT1 file. `fallback` may be NULL. */
lv_font_t *nn_font_from_blob(const void *data, uint32_t len, const lv_font_t *fallback);
/* The same file held in parts of `part_size` bytes (nanoncm asset_parts): the
   glyph tables must lie in part 0; glyph bitmaps are copied out per glyph. */
lv_font_t *nn_font_from_parts(const void *const *parts, uint32_t part_size, uint32_t len,
                              const lv_font_t *fallback);
void       nn_font_free(lv_font_t *font);
#endif
