#!/usr/bin/env python3
"""Generate common/font_zh16.h: 16x16 bitmap glyphs from Noto Sans CJK SC (OFL).

Usage: python3 tools/gen_zh16.py [chars] [out]
  chars defaults to the verification set; out defaults to common/font_zh16.h.
Renders each character at 16 px with PIL, thresholds at 110, writes one
16-row table per character keyed by Unicode code point. Regenerate to add
characters - do not hand-edit the bitmaps in font_zh16.h.
"""
import sys
from PIL import Image, ImageDraw, ImageFont

CHARS = sys.argv[1] if len(sys.argv) > 1 else "欢迎来到我的鱼缸喂食你好"
OUT = sys.argv[2] if len(sys.argv) > 2 else "common/font_zh16.h"
FONT = "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc"

font = ImageFont.truetype(FONT, 16, index=0)
glyphs = []
for ch in CHARS:
    img = Image.new("L", (16, 16), 0)
    # anchor="lt": the em top sits at y=0. The default "la" anchor puts the
    # ascender at y=0 instead, which shifts CJK ink ~5 px down and clips the
    # bottom rows off the 16 px cell (seen on the glass 2026-12-02: 欢迎 came
    # out with its bottom strokes cut away). "lt" keeps the whole glyph.
    ImageDraw.Draw(img).text((0, 0), ch, font=font, fill=255, anchor="lt")
    rows = []
    for y in range(16):
        v = 0
        for x in range(16):
            if img.getpixel((x, y)) > 110:
                v |= 1 << (15 - x)
        rows.append(v)
    glyphs.append((ch, rows))

with open(OUT, "w", encoding="utf-8") as f:
    f.write("/* font_zh16.h - 16x16 Chinese bitmap glyphs, generated from Noto Sans CJK SC\n")
    f.write(" * (OFL) with tools/gen_zh16.py. Verification set only (2026-12-02): the welcome\n")
    f.write(" * title and a few words. Each glyph is 16 rows of 16 bits, high bit left.\n")
    f.write(" * A glyph's Unicode code point is the key; render.c's draw_text decodes UTF-8\n")
    f.write(" * and looks it up here. App partition has ~61 KB free: 12 glyphs cost 384 B.\n")
    f.write(" * To add a character, regenerate this file - do not hand-edit the bitmaps. */\n")
    f.write("#ifndef PT_FONT_ZH16_H\n#define PT_FONT_ZH16_H\n#include <stdint.h>\n\n")
    f.write("typedef struct { uint32_t cp; uint16_t rows[16]; } zh16_glyph_t;\n\n")
    f.write("static const zh16_glyph_t FONT_ZH16[] = {\n")
    for ch, rows in glyphs:
        f.write("    { 0x%04X, { %s } }, /* %s */\n" % (ord(ch), ", ".join("0x%04X" % b for b in rows), ch))
    f.write("};\n\n")
    f.write("#define FONT_ZH16_N (sizeof(FONT_ZH16) / sizeof(FONT_ZH16[0]))\n\n")
    f.write("static const uint16_t *zh16_glyph(uint32_t cp) {\n")
    f.write("    for (unsigned i = 0; i < FONT_ZH16_N; i++)\n")
    f.write("        if (FONT_ZH16[i].cp == cp) return FONT_ZH16[i].rows;\n")
    f.write("    return NULL;\n}\n\n#endif\n")
print("wrote %d glyphs to %s" % (len(glyphs), OUT))
