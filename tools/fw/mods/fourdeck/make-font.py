#!/usr/bin/env python3
"""Write font.h: the few glyphs view.c needs (bold deck numbers, small labels, times), 4-bit grey.

rbp's own font has one thin 24 px size. From DejaVu Sans Condensed (free licence, see
https://dejavu-fonts.github.io/License.html). Needs Pillow:
  tools/fw/mods/fourdeck/make-font.py DejaVuSansCondensed.ttf DejaVuSansCondensed-Bold.ttf > font.h
"""
import sys
from PIL import Image, ImageDraw, ImageFont

regular, bold = sys.argv[1:3]
FACES = [("NUM_BIG", bold, 46, "1234"), ("NUM_SMALL", bold, 26, "1234"),
         ("LABEL", bold, 15, "DECK 1234"), ("TINY", bold, 11, "ABCDEFGHIJKLMNOPQRSTUVWXYZ 0123456789."),
         ("TIME", regular, 18, "0123456789:-. ")]
data, glyphs, faces = [], [], []
for name, path, size, chars in FACES:
    f = ImageFont.truetype(path, size)
    top = min(f.getbbox(c)[1] for c in chars if c != " ")
    height = max(f.getbbox(c)[3] for c in chars if c != " ") - top
    faces.append((name, len(glyphs), len(chars), height))
    for c in chars:
        x0, y0, x1, y1 = f.getbbox(c) if c != " " else (0, 0, 0, 0)
        w, h = x1 - x0, y1 - y0
        im = Image.new("L", (max(w, 1), max(h, 1)))
        ImageDraw.Draw(im).text((-x0, -y0), c, font=f, fill=255)
        px = [p >> 4 for p in im.tobytes()] if w else []
        px += [0] * (len(px) & 1)
        glyphs.append((c, w, h, x0, max(y0 - top, 0), round(f.getlength(c)), len(data)))
        data += [px[i] | px[i + 1] << 4 for i in range(0, len(px), 2)]
out = ["/* Made by make-font.py from DejaVu Sans Condensed (c) Bitstream, Inc. and DejaVu contributors. */",
       "#include <stdint.h>", "", "enum { %s };" % ", ".join(n for n, *_ in faces),
       "static const struct { uint8_t first, count, height; } FACE[] = { %s };"
       % ", ".join("{ %d, %d, %d }" % f[1:] for f in faces),
       "static const struct { char c; uint8_t w, h; int8_t x, y; uint8_t next; uint16_t at; } GLYPH[] = {"]
for g in glyphs:
    out.append("    { '%s', %d, %d, %d, %d, %d, %d }," % g)
out += ["};", "static const uint8_t GREY[] = {        /* 2 pixels per byte, low half first */"]
for i in range(0, len(data), 20):
    out.append("    " + " ".join("%d," % b for b in data[i:i + 20]))
print("\n".join(out + ["};"]))
