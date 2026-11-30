"""macOS-style stem darkening baked into TrueType outlines.

Every outline edge moves outward by xem (horizontal) and yem (vertical) em per side.
Advances stay the same, like macOS. TrueType hinting is dropped: it was written for
the old outlines (see hinting.py). The point shifting is FreeType's
FT_Outline_EmboldenXY algorithm. macOS 10.13 factors (reverse-engineered by Pathfinder):
0.0121 em horizontal, 0.0121 * 1.25 em vertical, exact below ~25 px.

hint_darkening() is the size-aware alternative: it keeps the outlines and the bytecode,
and adds a ppem taper to `prep` (y-axis widths) and to each simple glyph's program
(x-axis shifts with the native ClearType waiver). See its docstring.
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


def _pushw(v):
    return ["PUSHW[ ]\t/* 1 value pushed */", str(int(v))]


def _prep_taper(font, slope, max_ppem, lo, hi, limit):
    """The y-axis (horizontal stroke) half: add to the CVT width entries in `prep`."""
    if "prep" not in font or "cvt " not in font:
        return
    indices = [i for i, v in enumerate(font["cvt "].values) if lo <= v <= hi]
    if not indices:
        return
    asm = font["prep"].program.getAssembly()
    for i in indices:
        asm += [
            *_pushw(i), "RCVT[ ]",
            "DUP[ ]", *_pushw(0), "GT[ ]", "IF[ ]",
            "DUP[ ]", *_pushw(limit), "LT[ ]", "IF[ ]",
            *_pushw(max_ppem), "MPPEM[ ]", "SUB[ ]",
            *_pushw(0), "MAX[ ]", *_pushw(slope * 64), "MUL[ ]",
            "ADD[ ]", "EIF[ ]", "EIF[ ]",
            *_pushw(i), "SWAP[ ]", "WCVTP[ ]",
        ]
    program = Program()
    program.fromAssembly(asm)
    font["prep"].program = program


def _x_taper(font, slope, max_ppem, threshold):
    """The x-axis (vertical stem) half: shift hinted point edges outward after the hints.

    ttfautohint's own hints move only y; `SHPIX` on y-touched points is ignored while the
    interpreter is in backward-compatibility mode. A glyph program can opt out with
    `INSTCTRL` selector 3 (`L=4`), which is the native ClearType waiver; after that
    `SHPIX` moves x points too. We append that waiver and a ppem-tapered shift to each
    simple glyph's existing program, so horizontal edges keep the y grid fit. Each point
    moves by `max(0, (max_ppem - ppem)) * slope` 1/64 px times the x component of its
    embolden normal, so straight stems get the full amount while curve tops and diagonals
    move less and keep an even stroke. Through 13ppem the shift is capped at 8/64 px per
    side so `strong` does not crowd tight UI text.
    """
    glyf = font["glyf"]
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
        items, offset = [], 0
        for c in contours:
            # Use the x component of the normal, not its sign: curve tops and diagonals
            # get a smaller shift, so S/s/a keep an even stroke instead of a thin spine.
            moved = embolden_contour(c, outer_cw, 1.0, 1.0)
            for i, (old, new) in enumerate(zip(c, moved)):
                dx = new[0] - old[0]
                if abs(dx) > threshold:
                    weight = max(-64, min(64, round(dx * 64)))
                    items.append((offset + i, weight))
            offset += len(c)
        if not items:
            continue
        asm = g.program.getAssembly() if hasattr(g, "program") else []
        asm += [
            *_pushw(max_ppem), "MPPEM[ ]", "SUB[ ]",
            *_pushw(0), "MAX[ ]", *_pushw(slope * 64), "MUL[ ]",
            # Cap x at 0.125 px per side through 13ppem. Strong's x=2 otherwise adds
            # 0.5 px total at 12px, which crowds tight browser UI text.
            "MPPEM[ ]", *_pushw(13), "LTEQ[ ]", "IF[ ]",
            "DUP[ ]", *_pushw(8), "MIN[ ]", "SWAP[ ]", "POP[ ]",
            "EIF[ ]",
            "DUP[ ]", *_pushw(0), "GT[ ]", "IF[ ]",
            "PUSHB[ ]\t/* 1 value pushed */", "1", "SZP2[ ]",
            # Native ClearType waiver: turn off the x-suppressing compatibility hacks.
            "PUSHB[ ]\t/* 2 values pushed */", "4", "3", "INSTCTRL[ ]",
            "SVTCA[1]",
        ]
        # The ppem amount stays at the bottom; each point scales it by its normal's x
        # component (weight/64), then SHPIX takes point then amount.
        for point, weight in items:
            asm += ["DUP[ ]", *_pushw(weight), "MUL[ ]", *_pushw(point), "SWAP[ ]", "SHPIX[ ]"]
        asm += ["EIF[ ]", "POP[ ]"]
        program = Program()
        program.fromAssembly(asm)
        g.program = program
        # Bounds stay unhinted for positioning; the advance is unchanged on purpose.
        g.recalcBounds(glyf)
    maxp = font["maxp"]
    size = max((len(g.program.getBytecode()) for g in glyf.glyphs.values()
                if getattr(g, "numberOfContours", 0) > 0 and hasattr(g, "program")), default=0)
    maxp.maxSizeOfInstructions = max(maxp.maxSizeOfInstructions, size)


def hint_darkening(font, slope, x_slope=0, max_ppem=20, lo=40, hi=300, limit=300):
    """Size-aware stem darkening for both axes, in the font, keeping its hints.

    `slope` widens horizontal strokes and curves by changing the CVT width entries that
    `prep` scales. `x_slope` widens vertical stems by shifting their hinted outline points
    in x after the glyph program, scaled by the x component of each point's normal. Both
    fade linearly to zero at `max_ppem`. Chromium's `slight` hinting forces Skrifa's
    autohinter and ignores bytecode, so chromium.py also switches Inter to `medium` below
    `max_ppem`.
    """
    if slope > 0:
        _prep_taper(font, slope, max_ppem, lo, hi, limit)
    if x_slope > 0:
        _x_taper(font, x_slope, max_ppem, 0.05)
    return font

