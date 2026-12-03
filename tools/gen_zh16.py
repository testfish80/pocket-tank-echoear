#!/usr/bin/env python3
"""Generate common/font_zh16.h: Chinese bitmap glyphs from Noto Sans CJK SC (OFL).

Usage: python3 tools/gen_zh16.py [chars] [out]
  chars defaults to the verification set; out defaults to common/font_zh16.h.
Renders each character at SZ px with PIL, thresholds at 110, writes one
SZ-row table per character keyed by Unicode code point. Regenerate to add
characters - do not hand-edit the bitmaps in font_zh16.h.

SZ (2026-12-03, rework): 16. The 8x8 compact font turned out too blurry
on the glass, so the menu-only font goes back to 16x16 - the size the
2026-12-02 verification proved readable. Each row is a uint16_t with the
ink left-aligned (bit 15 = the leftmost pixel), so render.c's 0x8000u
mask works. Per glyph: 4 B code point + SZ * 2 B rows = 36 B at SZ=16.
Only menu labels are Chinese now, so the set is small (~365 glyphs,
~13 KB) and 16x16 fits.
"""
import sys
from PIL import Image, ImageDraw, ImageFont

SZ = 16
CHARS = sys.argv[1] if len(sys.argv) > 1 else "欢迎来到我的鱼缸喂食你好"
OUT = sys.argv[2] if len(sys.argv) > 2 else "common/font_zh16.h"
FONT = "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc"

font = ImageFont.truetype(FONT, SZ, index=0)
glyphs = []
for ch in CHARS:
    img = Image.new("L", (SZ, SZ), 0)
    # anchor="lt": the em top sits at y=0. The default "la" anchor puts the
    # ascender at y=0 instead, which shifts CJK ink down and clips the
    # bottom rows off the cell (seen on the glass 2026-12-02 at 16 px:
    # 欢迎 came out with its bottom strokes cut away). "lt" keeps the
    # whole glyph.
    ImageDraw.Draw(img).text((0, 0), ch, font=font, fill=255, anchor="lt")
    rows = []
    for y in range(SZ):
        v = 0
        for x in range(SZ):
            if img.getpixel((x, y)) > 110:
                v |= 1 << (15 - x)
        rows.append(v)
    glyphs.append((ch, rows))

with open(OUT, "w", encoding="utf-8") as f:
    f.write("/* font_zh16.h - %dx%d Chinese bitmap glyphs, generated from Noto Sans CJK SC\n" % (SZ, SZ))
    f.write(" * (OFL) with tools/gen_zh16.py. Menu-only font (2026-12-03 rework): only\n")
    f.write(" * menu labels are Chinese now, so the set is small; back to 16x16 (36 B\n")
    f.write(" * per glyph: 4 B code point + 16 rows of 16 bits, ink left-aligned,\n")
    f.write(" * bit 15 = the leftmost pixel). A glyph's Unicode code point is the key;\n")
    f.write(" * render.c's draw_text decodes UTF-8 and looks it up here, using\n")
    f.write(" * FONT_ZH16_SZ for the cell size. To add a character, regenerate this\n")
    f.write(" * file - do not hand-edit the bitmaps. */\n")
    f.write("#ifndef PT_FONT_ZH16_H\n#define PT_FONT_ZH16_H\n#include <stdint.h>\n\n")
    f.write("#define FONT_ZH16_SZ %d\n\n" % SZ)
    f.write("typedef struct { uint32_t cp; uint16_t rows[FONT_ZH16_SZ]; } zh16_glyph_t;\n\n")
    f.write("static const zh16_glyph_t FONT_ZH16[] = {\n")
    for ch, rows in glyphs:
        f.write("    { 0x%04X, { %s } }, /* %s */\n" % (ord(ch), ", ".join("0x%04X" % b for b in rows), ch))
    f.write("};\n\n")
    f.write("#define FONT_ZH16_N (sizeof(FONT_ZH16) / sizeof(FONT_ZH16[0]))\n\n")
    f.write("static const uint16_t *zh16_glyph(uint32_t cp) {\n")
    f.write("    for (unsigned i = 0; i < FONT_ZH16_N; i++)\n")
    f.write("        if (FONT_ZH16[i].cp == cp) return FONT_ZH16[i].rows;\n")
    f.write("    return NULL;\n}\n\n#endif\n")
print("wrote %d glyphs (%dx%d) to %s" % (len(glyphs), SZ, SZ, OUT))
