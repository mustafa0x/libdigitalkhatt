"""Share whole drawing instructions in the static Old Madinah CFF2 font.

Run after short_joins.py: python compact_joins.py final.otf compact.otf
"""

import sys
from collections import Counter
from pathlib import Path

from fontTools.misc.psCharStrings import T2CharString, calcSubrBias, encodeIntT2
from fontTools.ttLib import TTFont


def instructions(cs):
    start = i = 0
    while i < len(cs.bytecode):
        token, operator, i = cs.getToken(i)
        if operator:
            if token != "callsubr" and not token.endswith(("moveto", "lineto", "curveto", "rcurveline", "rlinecurve")):
                raise ValueError(f"Unexpected CFF2 operator {token}")
            yield cs.bytecode[start:i]
            start = i
    if start != i:
        raise ValueError("Incomplete CFF2 drawing instruction")


def compact(source, output):
    if Path(source).resolve() == Path(output).resolve():
        raise ValueError("Use a separate output file")
    font = TTFont(source, recalcBBoxes=False, recalcTimestamp=False)
    cff = font["CFF2"].cff
    if "DKsj" not in font or "fvar" in font or cff.GlobalSubrs:
        raise ValueError("Expected a static short-join font without global subroutines")

    strings = cff.topDictIndex[0].CharStrings
    programs = [(strings[g], list(instructions(strings[g]))) for g in font.getGlyphOrder()]
    counts = Counter(op for _, program in programs for op in program)
    # Budget four bytes per call and four for the subroutine's INDEX offset.
    shared = [op for op, n in counts.most_common() if (len(op) - 4) * n > len(op) + 4]
    if len(shared) > 65535:
        raise ValueError("Too many CFF2 global subroutines")
    bias = calcSubrBias(shared)
    slots = sorted(range(len(shared)), key=lambda i: abs(i - bias))
    calls = {op: encodeIntT2(i - bias) + b"\x1d" for op, i in zip(shared, slots)}
    for _, op in sorted(zip(slots, shared)):
        cff.GlobalSubrs.append(T2CharString(bytecode=op))
    for cs, program in programs:
        cs.bytecode = b"".join(calls.get(op, op) for op in program)
    font.save(output)
    print(f"{len(programs)} glyphs, {len(shared)} global subroutines, {Path(output).stat().st_size} bytes")


if __name__ == "__main__":
    compact(*sys.argv[1:])
