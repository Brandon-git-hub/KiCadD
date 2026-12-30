"""mcp/plot_font.inc: the outlines of the characters a chart uses, from Liberation Sans
(regular and bold; SIL Open Font License 1.1, resources/licenses/plot-font-OFL.txt).

usage: python3 ci/gen_plot_font.py LiberationSans-Regular.ttf LiberationSans-Bold.ttf > mcp/plot_font.inc
needs fontTools (pip install fonttools); only to change the font or add characters
"""

import sys

from fontTools.pens.recordingPen import DecomposingRecordingPen
from fontTools.ttLib import TTFont

EXTRA = "°±²³µ·×–—…ΔΩμπ−√∞≈≤≥"


def glyphs(path):
    font = TTFont(path)
    cmap, gs, k = font.getBestCmap(), font.getGlyphSet(), 1000 / font["head"].unitsPerEm
    n = lambda p: "%d %d" % (round(p[0] * k), round(p[1] * k))
    for c in [chr(i) for i in range(0x20, 0x7F)] + list(EXTRA):
        if ord(c) not in cmap:
            print("not in the font: " + c, file=sys.stderr)
            continue
        g = gs[cmap[ord(c)]]
        pen = DecomposingRecordingPen(gs)
        g.draw(pen)
        out = ""
        for op, pts in pen.value:
            if op == "moveTo":
                out += "M" + n(pts[0])
            elif op == "lineTo":
                out += "L" + n(pts[0])
            elif op == "qCurveTo":
                assert pts[-1] is not None
                off = pts[:-1]
                for i, q in enumerate(off):   # TrueType: the on-curve points between are implied
                    end = pts[-1] if i == len(off) - 1 else ((q[0] + off[i + 1][0]) / 2, (q[1] + off[i + 1][1]) / 2)
                    out += "Q" + n(q) + " " + n(end)
        yield ord(c), round(g.width * k), out


def main():
    sys.stdout.reconfigure(encoding="utf-8", newline="\n")
    print("""/*
 * The charts' lettering: outlines derived from Liberation Sans 2 by ci/gen_plot_font.py.
 * Digitized data copyright (c) 2010 Google Corporation; Copyright (c) 2012 Red Hat, Inc.
 * SIL Open Font License 1.1: resources/licenses/plot-font-OFL.txt.
 * Each glyph: code point, advance, outline (M move, L line, Q quadratic; 1000 to the em, Y up).
 */
struct FONT_DEF
{
    char32_t    cp;
    int         advance;
    const char* path;
};
""")
    for name, path in (("PLOT_FONT", sys.argv[1]), ("PLOT_FONT_BOLD", sys.argv[2])):
        print("static const FONT_DEF %s[] = {" % name)
        for cp, adv, out in glyphs(path):
            print('    { 0x%x, %d, "%s" },' % (cp, adv, out))
        print("};\n")


main()
