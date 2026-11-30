"""macOS-style stem darkening baked into TrueType outlines.

Every outline edge moves outward by xem (horizontal) and yem (vertical) em per side.
Advances stay the same, like macOS. TrueType hinting is dropped: it was written for
the old outlines (see hinting.py). The point shifting is FreeType's
FT_Outline_EmboldenXY algorithm. macOS 10.13 factors (reverse-engineered by Pathfinder):
0.0121 em horizontal, 0.0121 * 1.25 em vertical, exact below ~25 px.

hint_darkening() is the size-aware alternative: it keeps the outlines and the bytecode,
and appends a ppem taper to the font's `prep` instead. See its docstring.
"""

import math

from fontTools.ttLib.tables.ttProgram import Program

from hinting import drop_hinting


def signed_area(pts):
    return sum(pts[i][0] * pts[i - 1][1] - pts[i - 1][0] * pts[i][1] for i in range(len(pts))) / 2


def embolden_contour(pts, outer_cw, xs, ys):
    n = len(pts)
    out = []
    lmin = min(xs, ys)
    for i in range(n):
        p = pts[i]
        j = (i - 1) % n
        while pts[j] == p and j != i:
            j = (j - 1) % n
        k = (i + 1) % n
        while pts[k] == p and k != i:
            k = (k + 1) % n
        if j == i or k == i:
            out.append(p)
            continue
        ix, iy = p[0] - pts[j][0], p[1] - pts[j][1]
        length = math.hypot(ix, iy)
        ix, iy = ix / length, iy / length
        ox, oy = pts[k][0] - p[0], pts[k][1] - p[1]
        length = math.hypot(ox, oy)
        ox, oy = ox / length, oy / length
        d = ix * ox + iy * oy
        if d <= -0.9375:          # near-reversal: FreeType leaves the point alone
            out.append(p)
            continue
        d += 1
        sx, sy = iy + oy, -ix - ox
        q = ox * iy - oy * ix
        if not outer_cw:          # TrueType outer contours run clockwise
            sx, sy, q = -sx, -sy, -q
        sx = sx * xs / d if xs * q <= lmin * d else sx * lmin / q
        sy = sy * ys / d if ys * q <= lmin * d else sy * lmin / q
        out.append((p[0] + sx, p[1] + sy))
    return out


def darken(font, xem, yem):
    """Embolden a TTFont in place. Variable fonts are left as they are."""
    if "fvar" in font:
        return font
    upem = font["head"].unitsPerEm
    xs, ys = xem * upem, yem * upem
    glyf, hmtx = font["glyf"], font["hmtx"]
    for name in font.getGlyphOrder():
        g = glyf[name]
        if g.numberOfContours <= 0:
            continue
        coords = g.coordinates
        pts = [tuple(c) for c in coords]
        contours, start = [], 0
        for end in g.endPtsOfContours:
            contours.append(pts[start:end + 1])
            start = end + 1
        outer_cw = sum(signed_area(c) for c in contours) < 0
        moved = [pt for c in contours for pt in embolden_contour(c, outer_cw, xs, ys)]
        for i, (x, y) in enumerate(moved):
            coords[i] = (round(x), round(y))
        g.recalcBounds(glyf)
        hmtx[name] = (hmtx[name][0], g.xMin)
    for name in font.getGlyphOrder():   # composites follow their changed components
        g = glyf[name]
        if g.isComposite():
            g.recalcBounds(glyf)
            hmtx[name] = (hmtx[name][0], g.xMin)
    drop_hinting(font)
    return font


def hint_darkening(font, slope, max_ppem=20, lo=40, hi=300, limit=300):
    """Widen the hinted small-size stems by a ppem-dependent amount, in the font's `prep`.

    ttfautohint stores the y-axis (horizontal stroke) widths in the `cvt` table and scales
    them to pixels in `prep`; its glyph programs read those entries. We add
    `max(0, (max_ppem - ppem)) * slope` 1/64 px to every positive entry that looks like a
    width (40..300 font units), so the extra weight fades linearly to zero at `max_ppem`
    and leaves blue zones alone. This happens before hinting, so horizontal edges stay on
    the pixel grid. x-axis stems are hinted from their outline points, not from the CVT,
    so this does not change them.

    Chromium's `slight` hinting forces Skrifa's autohinter, which ignores bytecode; the
    private Chromium fontconfig rule in chromium.py uses `medium` below `max_ppem` so this
    code actually runs there.
    """
    if slope <= 0 or "prep" not in font or "cvt " not in font:
        return font
    indices = [i for i, v in enumerate(font["cvt "].values) if lo <= v <= hi]
    if not indices:
        return font

    def pushw(v):
        return ["PUSHW[ ]\t/* 1 value pushed */", str(int(v))]

    asm = font["prep"].program.getAssembly()
    for i in indices:
        asm += [
            *pushw(i), "RCVT[ ]",
            "DUP[ ]", *pushw(0), "GT[ ]", "IF[ ]",
            "DUP[ ]", *pushw(limit), "LT[ ]", "IF[ ]",
            *pushw(max_ppem), "MPPEM[ ]", "SUB[ ]",
            *pushw(0), "MAX[ ]", *pushw(slope * 64), "MUL[ ]",
            "ADD[ ]", "EIF[ ]", "EIF[ ]",
            *pushw(i), "SWAP[ ]", "WCVTP[ ]",
        ]
    program = Program()
    program.fromAssembly(asm)
    font["prep"].program = program
    return font

