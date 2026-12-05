#!/usr/bin/env python3
"""Render a TTF into an "NFT1" file: LVGL lv_font_fmt_txt data (4 bpp) with
pointers replaced by file offsets. apps/common/nn_font.c fixes them up at load.

  mkfont.py FONT.ttf SIZE OUT.bin [--charset gb2312,big5l1,kana,latin]

Layout (little endian, offsets from file start):
  header  'NFT1' u16 px, u16 line_height, i16 base_line, u8 bpp, u8 pad,
          u32 glyph_cnt, u32 cmap_num, u32 dsc_off, u32 cmap_off,
          u32 list_off, u32 bitmap_off, u32 bitmap_size, i8 ul_pos, u8 ul_thick, u16 pad
  dsc     (glyph_cnt + 1) x lv_font_fmt_txt_glyph_dsc_t, LV_FONT_FMT_TXT_LARGE
          layout (16 bytes, id 0 unused)
  cmaps   cmap_num x {u32 range_start, u16 range_length, u16 glyph_id_start,
                      u32 list_off, u16 list_length, u8 type(=3 sparse tiny), u8 pad}
  lists   u16 offsets (cp - range_start)
  bitmap  4 bpp, high nibble first, rows packed without padding
"""
import struct
import sys
from PIL import Image, ImageDraw, ImageFont


def charset(names):
    cps = set()
    for n in names:
        if n == 'ascii':
            cps.update(range(0x20, 0x7f))
        elif n == 'latin':
            cps.update(range(0x20, 0x7f))
            cps.update(range(0xa0, 0x180))
        elif n == 'punct':
            cps.update(range(0x2000, 0x2070))
            cps.update(range(0x2190, 0x2200))
            cps.update(range(0x2460, 0x24ff))
            cps.update(range(0x25a0, 0x2700))
            cps.update(range(0x3000, 0x3040))
            cps.update(range(0xff00, 0xfff0))
        elif n == 'kana':
            cps.update(range(0x3040, 0x3100))
        elif n == 'gb2312':
            for hi in range(0xa1, 0xf8):
                for lo in range(0xa1, 0xff):
                    try:
                        cps.add(ord(bytes([hi, lo]).decode('gb2312')))
                    except UnicodeDecodeError:
                        pass
        elif n == 'big5l1':
            for hi in range(0xa4, 0xc7):
                for lo in list(range(0x40, 0x7f)) + list(range(0xa1, 0xff)):
                    try:
                        cps.add(ord(bytes([hi, lo]).decode('big5')))
                    except UnicodeDecodeError:
                        pass
        elif n == 'hangul':      # KS X 1001 syllables (2350)
            for hi in range(0xb0, 0xc9):
                for lo in range(0xa1, 0xff):
                    try:
                        c = bytes([hi, lo]).decode('euc_kr')
                        if 0xac00 <= ord(c) <= 0xd7a3:
                            cps.add(ord(c))
                    except UnicodeDecodeError:
                        pass
        else:
            raise SystemExit('unknown charset ' + n)
    return sorted(cps)


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    sets = 'latin,punct,kana,gb2312,big5l1'
    if '--charset' in sys.argv:
        sets = sys.argv[sys.argv.index('--charset') + 1]
        args.remove(sets)
    ttf, px, out = args[0], int(args[1]), args[2]
    font = ImageFont.truetype(ttf, px)
    ascent, descent = font.getmetrics()
    line_height = ascent + descent
    base_line = descent

    glyphs = []            # (cp, dsc fields, bitmap bytes)
    bitmap = bytearray()
    for cp in charset(sets.split(',')):
        ch = chr(cp)
        # skip codepoints the font does not have (renders .notdef / empty box)
        try:
            if font.getmask(ch).getbbox() is None and not ch.isspace():
                continue
        except Exception:
            continue
        adv = font.getlength(ch)
        x0, y0, x1, y1 = font.getbbox(ch, anchor='ls')
        w, h = max(0, x1 - x0), max(0, y1 - y0)
        data = b''
        if w and h:
            img = Image.new('L', (w, h), 0)
            ImageDraw.Draw(img).text((-x0, -y0), ch, font=font, fill=255, anchor='ls')
            px4 = [(v * 15 + 127) // 255 for v in img.tobytes()]
            if len(px4) % 2:
                px4.append(0)
            data = bytes((px4[i] << 4) | px4[i + 1] for i in range(0, len(px4), 2))
        idx = len(bitmap)
        bitmap += data
        adv16 = int(round(adv * 16))
        glyphs.append((cp, idx, adv16, w, h, x0, -y1))


    # cmaps: split the sorted codepoint list into runs spanning < 65535
    cmaps = []
    lists = bytearray()
    i = 0
    while i < len(glyphs):
        start = glyphs[i][0]
        j = i
        while j < len(glyphs) and glyphs[j][0] - start < 65535:
            j += 1
        offs = [g[0] - start for g in glyphs[i:j]]
        cmaps.append((start, offs[-1] + 1, i + 1, len(lists), len(offs)))
        lists += struct.pack(f'<{len(offs)}H', *offs)
        i = j

    hdr_size = 44
    # LV_FONT_FMT_TXT_LARGE layout: u32 bitmap_index, u32 adv_w, u16 box_w, u16 box_h,
    # i16 ofs_x, i16 ofs_y (16 bytes); glyph id 0 unused
    dsc = bytearray(16)
    for cp, idx, adv16, w, h, ox, oy in glyphs:
        dsc += struct.pack('<IIHHhh', idx, adv16, w, h, ox, oy)
    cmap_bytes = bytearray()
    dsc_off = hdr_size
    cmap_off = dsc_off + len(dsc)
    list_off = cmap_off + 16 * len(cmaps)
    bitmap_off = (list_off + len(lists) + 3) & ~3
    for start, length, gid, loff, llen in cmaps:
        cmap_bytes += struct.pack('<IHHIHBB', start, length, gid, list_off + loff, llen, 3, 0)
    hdr = struct.pack('<4sHHhBBIIIIIIIbBH', b'NFT1', px, line_height, base_line, 4, 0,
                      len(glyphs), len(cmaps), dsc_off, cmap_off, list_off, bitmap_off,
                      len(bitmap), -max(1, px // 8), max(1, px // 16), 0)
    assert len(hdr) == hdr_size, len(hdr)
    blob = hdr + dsc + cmap_bytes + lists
    blob += bytes(bitmap_off - len(blob)) + bitmap
    open(out, 'wb').write(blob)
    print(f'{out}: {len(glyphs)} glyphs, {len(cmaps)} cmaps, bitmap {len(bitmap)} B, '
          f'file {len(blob)} B, line {line_height}, base {base_line}')


if __name__ == '__main__':
    main()
