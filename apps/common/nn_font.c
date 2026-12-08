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

#define SCRATCH 1024   /* one glyph's 4 bpp bitmap (16 px: ~130 bytes) */

typedef struct {
    lv_font_t font;
    lv_font_fmt_txt_dsc_t dsc;
    /* parts mode */
    const uint8_t *const *parts;
    uint32_t part_size, bitmap_off, bitmap_size, glyph_cnt;
    uint8_t scratch[SCRATCH];
    lv_font_fmt_txt_cmap_t cmaps[];
} nn_font_t;

static bool check_hdr(const nft_hdr_t *h, uint32_t len, uint32_t meta_end)
{
    return !memcmp(h->magic, "NFT1", 4) && h->bpp == 4 && h->cmap_num && h->cmap_num <= 64 && h->glyph_cnt &&
           (uint64_t)h->bitmap_off + h->bitmap_size <= len &&
           h->dsc_off + (uint64_t)(h->glyph_cnt + 1) * sizeof(lv_font_fmt_txt_glyph_dsc_t) <= meta_end &&
           h->cmap_off + (uint64_t)h->cmap_num * sizeof(nft_cmap_t) <= meta_end;
}

static nn_font_t *make_font(const uint8_t *b, const nft_hdr_t *h, uint32_t meta_end, const lv_font_t *fallback)
{
    nn_font_t *f = calloc(1, sizeof *f + h->cmap_num * sizeof(lv_font_fmt_txt_cmap_t));
    if (!f) return NULL;
    for (uint32_t i = 0; i < h->cmap_num; i++) {
        nft_cmap_t c;
        memcpy(&c, b + h->cmap_off + i * sizeof c, sizeof c);
        if (c.list_off + c.list_length * 2u > meta_end) { free(f); return NULL; }
        f->cmaps[i].range_start = c.range_start;
        f->cmaps[i].range_length = c.range_length;
        f->cmaps[i].glyph_id_start = c.glyph_id_start;
        f->cmaps[i].unicode_list = (const uint16_t *)(b + c.list_off);
        f->cmaps[i].glyph_id_ofs_list = NULL;
        f->cmaps[i].list_length = c.list_length;
        f->cmaps[i].type = LV_FONT_FMT_TXT_CMAP_SPARSE_TINY;
    }
    f->dsc.glyph_dsc = (const lv_font_fmt_txt_glyph_dsc_t *)(b + h->dsc_off);
    f->dsc.cmaps = f->cmaps;
    f->dsc.cmap_num = h->cmap_num;
    f->dsc.bpp = 4;
    f->dsc.bitmap_format = LV_FONT_FMT_TXT_PLAIN;
    f->font.get_glyph_dsc = lv_font_get_glyph_dsc_fmt_txt;
    f->font.get_glyph_bitmap = lv_font_get_bitmap_fmt_txt;
    f->font.line_height = h->line_height;
    f->font.base_line = h->base_line;
    f->font.subpx = LV_FONT_SUBPX_NONE;
    f->font.underline_position = h->ul_pos;
    f->font.underline_thickness = h->ul_thick;
    f->font.static_bitmap = 1;
    f->font.dsc = &f->dsc;
    f->font.fallback = fallback;
    return f;
}

lv_font_t *nn_font_from_blob(const void *data, uint32_t len, const lv_font_t *fallback)
{
    const uint8_t *b = data;
    nft_hdr_t h;
    if (!b || len < sizeof h) return NULL;
    memcpy(&h, b, sizeof h);
    if (!check_hdr(&h, len, len)) return NULL;
    nn_font_t *f = make_font(b, &h, len, fallback);
    if (!f) return NULL;
    f->dsc.glyph_bitmap = b + h.bitmap_off;
    return &f->font;
}

/* LVGL reads glyph_bitmap[bitmap_index]: copy the glyph (which may straddle
   two parts) to the scratch buffer and point glyph_bitmap so that lands on it.
   Only the UI task draws, so one scratch buffer is enough. */
static const void *parts_bitmap(lv_font_glyph_dsc_t *g, lv_draw_buf_t *buf)
{
    nn_font_t *f = (nn_font_t *)g->resolved_font;
    uint32_t gid = g->gid.index;
    if (!gid || gid >= f->glyph_cnt) return NULL;
    const lv_font_fmt_txt_glyph_dsc_t *gd = &f->dsc.glyph_dsc[gid];
    uint32_t need = g->stride ? (uint32_t)g->stride * gd->box_h : ((uint32_t)gd->box_w * gd->box_h * 4 + 7) / 8;
    if (need > SCRATCH) return NULL;
    if (gd->bitmap_index >= f->bitmap_size) return NULL;
    if (need > f->bitmap_size - gd->bitmap_index) need = f->bitmap_size - gd->bitmap_index;
    uint32_t off = f->bitmap_off + gd->bitmap_index, done = 0;
    while (done < need) {
        uint32_t p = (off + done) / f->part_size, o = (off + done) % f->part_size;
        uint32_t k = need - done;
        if (k > f->part_size - o) k = f->part_size - o;
        memcpy(f->scratch + done, f->parts[p] + o, k);
        done += k;
    }
    f->dsc.glyph_bitmap = f->scratch - gd->bitmap_index;
    return lv_font_get_bitmap_fmt_txt(g, buf);
}

lv_font_t *nn_font_from_parts(const void *const *parts, uint32_t part_size, uint32_t len, const lv_font_t *fallback)
{
    if (!parts || !parts[0] || part_size < sizeof(nft_hdr_t)) return NULL;
    const uint8_t *b = parts[0];
    nft_hdr_t h;
    memcpy(&h, b, sizeof h);
    uint32_t meta_end = len < part_size ? len : part_size;    /* the tables must be in part 0 */
    if (h.bitmap_off > meta_end || !check_hdr(&h, len, h.bitmap_off)) return NULL;
    nn_font_t *f = make_font(b, &h, h.bitmap_off, fallback);
    if (!f) return NULL;
    f->parts = (const uint8_t *const *)parts;
    f->part_size = part_size;
    f->bitmap_off = h.bitmap_off;
    f->bitmap_size = h.bitmap_size;
    f->glyph_cnt = h.glyph_cnt;
    f->dsc.glyph_bitmap = f->scratch;
    f->font.get_glyph_bitmap = parts_bitmap;
    f->font.static_bitmap = 0;     /* the bitmap pointer is a scratch copy */
    return &f->font;
}

void nn_font_free(lv_font_t *font) { free(font); }
