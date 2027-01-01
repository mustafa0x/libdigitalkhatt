"""Append short joining curves to a static Old Madinah CFF2 font (fontTools).

Run python short_joins.py in.otf out.otf after the other font passes.
DKsj v1 is big-endian: version and count (u16), then source and new GID
(u16), left and right cuts (u8). Sort by source, then increasing total cut.
"""

import struct
import sys
from collections import defaultdict
from copy import deepcopy
from math import dist

from fontTools import subset
from fontTools.pens.recordingPen import RecordingPen
from fontTools.pens.t2CharStringPen import T2CharStringPen
from fontTools.ttLib import TTFont, newTable


def body_glyphs(path):
    font = TTFont(path)
    s = subset.Subsetter()
    s.options.layout_features = ["calt", "ccmp", "fina", "init", "medi", "rclt", "rlig"]
    s.populate(unicodes=font.getBestCmap())
    font["GSUB"].prune_pre_subset(font, s.options)
    s._closure_glyphs(font)
    return s.glyphs_gsubed


def contours(cs):
    pen = RecordingPen()
    cs.draw(pen)
    for op, points in pen.value:
        if op == "moveTo":
            (p,) = points
            curves = []
        elif op == "curveTo":
            curves.append((p, *points))
            p = points[-1]
        elif op == "lineTo":
            (q,) = points
            curves.append((p, p, q, q))
            p = q
        elif op == "closePath":
            if curves and dist(curves[0][0], p) > 0.002:
                curves.append((p, p, curves[0][0], curves[0][0]))
            yield curves
        else:
            raise ValueError(op)


def at(c, t):
    u = 1 - t
    return tuple(u**3 * a + 3 * u * u * t * b + 3 * u * t * t * d + t**3 * e for a, b, d, e in zip(*c))


def cap(curves, width, side):
    # The two little cubic arcs closing a connector are oriented oppositely.
    for i, c in enumerate(curves):
        x, y = c[0]
        if abs(x - (width + 16 if side < 0 else 0)) > 0.5:
            continue
        d = curves[(i + 1) % len(curves)]
        if dist(c[3], (x + side * 3, y + side * 44)) < 0.5 and dist(d[3], (x + side * 16, y + side * 88)) < 0.5:
            return i


def shoulder(curves, i, side, width):
    # Stop at the first steep turn, before a tooth, counter, or descending tail.
    span = 240
    edges = {}
    for start, step in [(i - 1, -1), (i + 2, 1)]:
        y0 = curves[start % len(curves)][0 if step == 1 else 3][1]
        for j in range(4):
            k = (start + j * step) % len(curves)
            c = curves[k][::step]
            edges[k] = (step, 1)
            x, y = c[0]
            for s in range(1, 33):
                u, v = at(c, s / 32)
                if (
                    (u - x) * side < 1.6 * abs(v - y)
                    or abs(v - y0) > 38
                    or side * (u - curves[i][0][0]) > min(260, width - 34)
                ):
                    if s == 1:
                        del edges[k]
                    else:
                        edges[k] = (step, (s - 1) / 32)
                    break
                x, y = u, v
            else:
                if j < 3:
                    continue
            span = min(span, side * (x - curves[(i + 1) % len(curves)][3][0]))
            break
    return edges, int(span) - 10


def translate(c, offset):
    return tuple((x + offset, y) for x, y in c)


def shoulder_patch(row, edges, side, start, amount, left):
    from fontTools.misc.bezierTools import splitCubicAtT

    patch = {k: [] for k in edges}
    for step in (-1, 1):
        keys = [k for k, (direction, t) in edges.items() if direction == step]
        before, after = [], []
        end = None
        for k in keys:
            c = row[k][::step]
            t = edges[k][1]
            if t < 1:
                c, rest = splitCubicAtT(*c, t)
                after.append(translate(rest, -left))
            if side * (c[3][0] - start) <= 0:
                before.append(translate(c, side * amount - left))
                continue
            if side * (c[0][0] - start) < 0:
                lo, hi = 0.0, 1.0
                for _ in range(28):
                    t = (lo + hi) / 2
                    if side * (at(c, t)[0] - start) > 0:
                        hi = t
                    else:
                        lo = t
                initial, c = splitCubicAtT(*c, t)
                before.append(translate(initial, side * amount - left))
            end = translate(c, -left)
        # Keep the seam and the turn into the head intact. Draw one cubic
        # directly between their tangents, without pinching the middle.
        if not before or end is None:
            raise ValueError("No usable connector shoulder")
        a, h = before[-1][3], before[-1][2]
        d, e = end[2], end[3]

        def handle(p, q, other, sign):
            x, y = p
            dx, dy = x - q[0], y - q[1]
            length = min(
                abs(other[0] - x) * 0.36, 0.64 * max(3, abs(other[1] - y)) * abs(dx) / max(0.001, abs(dy))
            )
            ratio = length / max(0.001, abs(dx))
            return x + sign * dx * ratio, y + sign * dy * ratio

        bridge = a, handle(a, h, e, 1), handle(e, d, a, -1), e
        result = before + [bridge] + after
        patch[keys[0]] = [c[::step] for c in result[::step]]
    return patch


def variants(cs, width):
    rows = list(contours(cs))
    sides = {}
    for r, row in enumerate(rows):
        for side in [1, -1]:
            i = cap(row, width, side)
            if i is None:
                continue
            edges, span = shoulder(row, i, side, width)
            if span < 17:
                continue
            limit = min(140, span * 0.59)
            # A returning bowl or a different contour can already occupy the seam.
            y0 = row[i][0][1] - (88 if side < 0 else 0)
            for q, other in enumerate(rows):
                for k, c in enumerate(other):
                    if r == q and (k in edges or k in (i, (i + 1) % len(row))):
                        continue
                    if min(y for x, y in c) > y0 + 125 or max(y for x, y in c) < y0 - 38:
                        continue
                    reach = min(side * (x - (width if side < 0 else 0)) for x, y in c)
                    limit = min(limit, reach - (10 if side < 0 else 26))
            amount = int(limit) // 10 * 10
            if amount > 0:
                sides[side] = (r, i, edges, span, amount)
    if not sides:
        return
    if len(sides) == 2:
        (r, i, a, _, _), (q, j, b, _, _) = sides.values()
        if r == q and a.keys() & b.keys():
            return
    steps = max(v[-1] for v in sides.values()) // 10
    for level in range(1, steps + 1):
        cuts = {d: 10 * round(data[-1] * level / (10 * steps)) for d, data in sides.items()}
        left, right = cuts.get(1, 0), cuts.get(-1, 0)
        if width - left - right < 40:
            continue
        pen = T2CharStringPen(None, None, roundTolerance=0, CFF2=True)
        for r, row in enumerate(rows):
            result = []
            patch = {}
            for side, (q, i, edges, span, _) in sides.items():
                if r != q or not cuts[side]:
                    continue
                start = row[(i + 1) % len(row)][3][0] + side * 7
                patch.update(shoulder_patch(row, edges, side, start, cuts[side], left))
            for j, c in enumerate(row):
                if j in patch:
                    result.extend(patch[j])
                    continue
                shift = -left
                for side, (q, i, edges, span, _) in sides.items():
                    if r != q or not cuts[side]:
                        continue
                    if j in (i, (i + 1) % len(row)):
                        shift += side * cuts[side]
                result.append(translate(c, shift))
            if not result:
                continue
            if any(dist(a[3], b[0]) > 0.002 for a, b in zip(result, result[1:] + result[:1])):
                raise ValueError(
                    "Discontinuous contour",
                    width,
                    sides,
                    [(a[3], b[0]) for a, b in zip(result, result[1:] + result[:1]) if dist(a[3], b[0]) > 0.002],
                )
            pen.moveTo(result[0][0])
            for a, b, c, d in result:
                pen.curveTo(b, c, d)
            pen.closePath()
        yield left, right, pen.getCharString(cs.private, optimize=False)


def anchors(font, added):
    for lookup in font["GPOS"].table.LookupList.Lookup:
        for ext in lookup.SubTable:
            sub = getattr(ext, "ExtSubTable", ext)
            if sub.LookupType == 3:
                coverage, records = sub.Coverage, sub.EntryExitRecord
            elif sub.LookupType == 4:
                coverage, records = sub.BaseCoverage, sub.BaseArray.BaseRecord
            else:
                continue
            extra = []
            for name, rec in zip(coverage.glyphs, records, strict=True):
                for new, left, right in added.get(name, ()):
                    v = deepcopy(rec)
                    if sub.LookupType == 3:
                        for a in (v.EntryAnchor, v.ExitAnchor):
                            if a and a.XCoordinate:
                                a.XCoordinate -= left + (right if a.XCoordinate == font["hmtx"][name][0] else 0)
                    else:
                        for a in v.BaseAnchor:
                            if a:
                                a.XCoordinate -= left
                    extra.append((new, v))
            for new, v in extra:
                coverage.glyphs.append(new)
                records.append(v)
            if sub.LookupType == 3:
                sub.EntryExitCount = len(records)
            else:
                sub.BaseArray.BaseCount = len(records)


def main(source, output):
    font = TTFont(source, recalcTimestamp=False, recalcBBoxes=False)
    if "DKsj" in font or "fvar" in font:
        raise ValueError("Expected unpatched static CFF2")
    top = font["CFF2"].cff.topDictIndex[0]
    cs = top.CharStrings
    classes = font["GDEF"].table.GlyphClassDef.classDefs
    added = defaultdict(list)
    records = []
    body = body_glyphs(source)
    for gid, name in enumerate(list(font.getGlyphOrder())):
        width, bearing = font["hmtx"][name]
        if not width or name not in body:
            continue
        for left, right, charstring in variants(cs[name], width):
            new = f"{name}.short{left}_{right}"
            idx = len(top.charset)
            if idx >= 65535:
                raise ValueError("Too many glyphs")
            cs.charStrings[new] = idx
            cs.charStringsIndex.append(charstring)
            top.charset.append(new)
            font["hmtx"][new] = width - left - right, bearing
            classes[new] = classes.get(name, 1)
            added[name].append((new, left, right))
            records.append(struct.pack(">HHBB", gid, idx, left, right))
    font.setGlyphOrder(top.charset)
    font["maxp"].numGlyphs = len(top.charset)
    anchors(font, added)
    font["DKsj"] = newTable("DKsj")
    font["DKsj"].data = struct.pack(">HH", 1, len(records)) + b"".join(records)
    font.save(output)
    print(len(added), "sources", len(records), "variants")


if __name__ == "__main__":
    main(*sys.argv[1:])
