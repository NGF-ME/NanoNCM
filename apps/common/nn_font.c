/* nn_font.c — NFT1 blob -> lv_font_t backed by LVGL's fmt_txt renderer. */
#include <string.h>
#include <stdlib.h>
#include "nn_font.h"

typedef struct __attribute__((packed)) {
    char     magic[4];
    uint16_t px, line_height;
    int16_t  base_line;
    uint8_t  bpp, pad0;
    uint32_t glyph_cnt, cmap_num, dsc_off, cmap_off, list_off, bitmap_off, bitmap_size;
    int8_t   ul_pos;
    uint8_t  ul_thick;
    uint16_t pad1;
} nft_hdr_t;

typedef struct __attribute__((packed)) {
    uint32_t range_start;
    uint16_t range_length, glyph_id_start;
    uint32_t list_off;
    uint16_t list_length;
    uint8_t  type, pad;
} nft_cmap_t;

typedef struct {
    lv_font_t font;
    lv_font_fmt_txt_dsc_t dsc;
    lv_font_fmt_txt_cmap_t cmaps[];
} nn_font_t;

lv_font_t *nn_font_from_blob(const void *data, uint32_t len, const lv_font_t *fallback)
{
    const uint8_t *b = data;
    nft_hdr_t h;
    if (!b || len < sizeof h) return NULL;
    memcpy(&h, b, sizeof h);
    if (memcmp(h.magic, "NFT1", 4) || h.bpp != 4 || !h.cmap_num || h.cmap_num > 64 ||
        h.bitmap_off + h.bitmap_size > len ||
        h.dsc_off + (h.glyph_cnt + 1) * sizeof(lv_font_fmt_txt_glyph_dsc_t) > len ||
        h.cmap_off + h.cmap_num * sizeof(nft_cmap_t) > len)
        return NULL;
    nn_font_t *f = calloc(1, sizeof *f + h.cmap_num * sizeof(lv_font_fmt_txt_cmap_t));
    if (!f) return NULL;
    for (uint32_t i = 0; i < h.cmap_num; i++) {
        nft_cmap_t c;
        memcpy(&c, b + h.cmap_off + i * sizeof c, sizeof c);
        if (c.list_off + c.list_length * 2u > len) { free(f); return NULL; }
        f->cmaps[i].range_start = c.range_start;
        f->cmaps[i].range_length = c.range_length;
        f->cmaps[i].glyph_id_start = c.glyph_id_start;
        f->cmaps[i].unicode_list = (const uint16_t *)(b + c.list_off);
        f->cmaps[i].glyph_id_ofs_list = NULL;
        f->cmaps[i].list_length = c.list_length;
        f->cmaps[i].type = LV_FONT_FMT_TXT_CMAP_SPARSE_TINY;
    }
    f->dsc.glyph_bitmap = b + h.bitmap_off;
    f->dsc.glyph_dsc = (const lv_font_fmt_txt_glyph_dsc_t *)(b + h.dsc_off);
    f->dsc.cmaps = f->cmaps;
    f->dsc.cmap_num = h.cmap_num;
    f->dsc.bpp = 4;
    f->dsc.bitmap_format = LV_FONT_FMT_TXT_PLAIN;

    f->font.get_glyph_dsc = lv_font_get_glyph_dsc_fmt_txt;
    f->font.get_glyph_bitmap = lv_font_get_bitmap_fmt_txt;
    f->font.line_height = h.line_height;
    f->font.base_line = h.base_line;
    f->font.subpx = LV_FONT_SUBPX_NONE;
    f->font.underline_position = h.ul_pos;
    f->font.underline_thickness = h.ul_thick;
    f->font.static_bitmap = 1;
    f->font.dsc = &f->dsc;
    f->font.fallback = fallback;
    return &f->font;
}

void nn_font_free(lv_font_t *font) { free(font); }
