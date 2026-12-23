#!/usr/bin/env python3
"""Draws the Scarborough icon and every file made from it. Needs Pillow and rsvg-convert.

    python3 tools/logo/icon.py

Writes assets/icon*.svg, assets/icon/, launcher/ui/img/icon*.png, launcher/win32/scarborough.ico and
docs/images/scarborough-icon-animated.svg. With nothing edited, git should show no change afterwards
(other Pillow or librsvg versions may round pixels differently).
"""
import math
import shutil
import struct
import subprocess

from shapes import (DOCS, ENDING, LOOP, REPO, UI, draw_line, fill, gradient, keyframes, place, points, polar, pop,
                    smooth, sparkle, svg)

RADIUS = 217
DARK = "#1d030b"
FORE_ROOT, HIND_ROOT = (-172, 122), (-150, 126)  # where the wings' cells meet
EYE = (44, -56)

DEFS = (gradient("gold", -150, -160, 130, 140, "#fff6d6", "#ffc95a", "#c67a1e")
        + gradient("fore", -170, 120, 190, -150, "#ff9a6a", "#f03a56", "#8d0f2c")
        + gradient("hind", -150, 120, 120, 220, "#ffd06a", "#e8502f", "#8d1228")
        + '<radialGradient id="orb" cx="50%" cy="40%" r="62%"><stop offset="0" stop-color="#7a1530"/>'
          '<stop offset=".65" stop-color="#330615"/><stop offset="1" stop-color="#160208"/></radialGradient>'
        + f'<clipPath id="disc"><circle r="{RADIUS}"/></clipPath>')
GLOW = ('<filter id="glow" x="-20%" y="-20%" width="140%" height="140%"><feGaussianBlur stdDeviation="8"/></filter>',
        f'<circle r="{RADIUS}" fill="#ff2f52" opacity=".7" filter="url(#glow)"/>')
NIGHT = '<circle r="214" fill="url(#orb)"/>'


def cells(root, angles, colour, bend, small):
    """The wing's cells, as a list: from the root to the rim between each two angles."""
    rim, out = 176, []
    bow = lambda p: ((root[0] + p[0]) / 2 + bend * (p[1] - root[1]), (root[1] + p[1]) / 2 - bend * (p[0] - root[0]))
    for a, b in zip(angles, angles[1:]):
        p, q = polar(a, rim), polar(b, rim)
        edge = f"A{rim} {rim} 0 0 1 {points([q])}" if small else f"Q{points([polar((a + b) / 2, rim + 26)])} {points([q])}"
        out.append(fill(f"M{points([root])}Q{points([bow(p)])} {points([p])}{edge}Q{points([bow(q)])} {points([root])}Z",
                        colour, f'stroke="{DARK}" stroke-width="{12 if small else 8}" stroke-linejoin="round"'))
    return out


def wings(small):
    fore = [-140, -72, 26] if small else [-140, -108, -80, -48, -18, 6, 27]
    hind = [40, 112] if small else [38, 60, 82, 106]
    return cells(FORE_ROOT, fore, "url(#fore)", .10, small), cells(HIND_ROOT, hind, "url(#hind)", .06, small)


def ring(small):
    """The ring, hairline at 40 degrees and widest at the lower left, and the wing's edge it runs into: one outline."""
    thin, thick = (20, 58) if small else (12, 56)
    width = lambda t: thin * .15 + (thick - thin * .15) * smooth((40 - t) / 258 * 1.05)
    inner = [polar(t, RADIUS - width(t)) for t in range(-200, 41)]
    x, y = inner[0]
    low = 6 if small else 0
    return fill(f"M{points([polar(40, RADIUS)])}A{RADIUS} {RADIUS} 0 1 0 {points([polar(-218, RADIUS)])}"
                f"C-122 {150 + low} -20 {130 + low} 122 92C20 {106 - low} -52 {119 - low} -98 {117 - low}"
                f"C-128 {115 - low} {x + 11:.1f} {y + 32:.1f} {points(inner)}Z", "url(#gold)")


def crescent(x, y, r, x1, y1, r1):
    """A gold disc with another disc taken out of it."""
    d, t = math.hypot(x1 - x, y1 - y), math.atan2(y1 - y, x1 - x)
    a = math.acos((d * d + r * r - r1 * r1) / (2 * d * r))
    b = math.acos((r * r - r1 * r1 - d * d) / (2 * d * r1))
    tip = lambda s: f"{x + r * math.cos(t + s * a):.1f} {y + r * math.sin(t + s * a):.1f}"
    return fill(f"M{tip(1)}A{r} {r} 0 {int(a < math.pi / 2)} 1 {tip(-1)}"
                f"A{r1} {r1} 0 {int(b < math.pi / 2)} 0 {tip(1)}Z", "url(#gold)")


SPOTS = [polar(t, 199) for t in (-18, 6, 27, 49, 60, 82, 106)]
spot = lambda x, y, extra="": f'<circle {extra}cx="{x:.0f}" cy="{y:.0f}" r="6.5" fill="#fff0c9"/>'


def icon(small):
    if small:
        eye = f'<circle r="90" fill="{DARK}"/>' + crescent(-6, 2, 72, 26, -22, 60)
    else:
        eye = (f'<circle r="82" fill="{DARK}"/><circle r="73" fill="url(#orb)"/>'
               + crescent(-6, 4, 56, 18, -14, 47) + sparkle(30, -22, 17))
    fore, hind = wings(small)
    body = (f'{NIGHT}<g clip-path="url(#disc)"><circle r="216" fill="{DARK}"/>{"".join(fore + hind)}{place(eye, *EYE)}'
            + ("" if small else "".join(spot(*p) for p in SPOTS)) + ring(small) + "</g>")
    if small:
        return svg((-222, -222, 444, 444), DEFS, body)
    return svg((-256, -256, 512, 512), DEFS + GLOW[0], GLOW[1] + body)


def animated():
    """The ring draws itself into the wing's edge, the wing fans open and the moon is eclipsed to a crescent."""
    css = draw_line("ring", .3, 2.2, 20)
    line = [polar(t, 187) for t in range(41, -215, -4)] + [(-150, 126), (-120, 128), (-60, 125), (30, 110), (128, 90)]
    masks = ('<mask id="drawn" maskUnits="userSpaceOnUse" x="-256" y="-256" width="512" height="512"><path class="ring" '
             f'pathLength="1" d="M{points(line)}" fill="none" stroke="#fff" stroke-width="64" stroke-linejoin="round"/></mask>'
             '<mask id="eclipse" maskUnits="userSpaceOnUse" x="-90" y="-90" width="180" height="180">'
             '<rect x="-90" y="-90" width="180" height="180" fill="#fff"/>'
             '<circle class="shadow" cx="18" cy="-14" r="47" fill="#000"/></mask>')

    def unfold(name, cell, turn, start, root):
        at = lambda s, deg, seen=1: (s, f"transform:rotate({deg:.1f}deg);opacity:{seen}")
        nonlocal css
        css += keyframes(name, [at(0, turn, 0), at(start, turn, 0), at(start + .25, turn * .93), at(start + 1.15, -turn * .04),
                                at(start + 1.5, 0), at(LOOP, 0)], "ease-in-out")
        css += f".{name}{{transform-origin:{root[0]}px {root[1]}px}}"
        return cell.replace("<path ", f'<path class="{name}" ', 1)

    fore, hind = wings(False)
    fore = [unfold(f"f{i}", c, (len(fore) - 1 - i) * 13 + 10, 2.0, FORE_ROOT) for i, c in enumerate(fore)]
    hind = [unfold(f"h{i}", c, -i * 13 - 9, 2.6, HIND_ROOT) for i, c in enumerate(hind)]
    css += pop("eye", 3.2, .6, 1.08) + pop("star", 5.0, .6, 1.4)
    css += keyframes("shadow", [(0, "transform:translate(118px,-62px)"), (3.8, "transform:translate(118px,-62px)"),
                                (5.1, "transform:none"), (LOOP, "transform:none")], "ease-in-out")
    eye = (f'<g class="eye"><circle r="82" fill="{DARK}"/><circle r="73" fill="url(#orb)"/>'
           '<circle cx="-6" cy="4" r="56" fill="url(#gold)" mask="url(#eclipse)"/>'
           + place(f'<g class="star">{sparkle(0, 0, 17)}</g>', 30, -22) + "</g>")
    dots = ""
    for i, (x, y) in enumerate(SPOTS):
        css += pop(f"d{i}", 3.5 + i * .09, .4, 1.35)
        dots += place(spot(0, 0, f'class="d{i}" '), round(x), round(y))
    # the lower wing opens from behind the upper one
    body = (f'{GLOW[1]}{NIGHT}<g clip-path="url(#disc)"><circle r="216" fill="{DARK}"/><g class="all">'
            f'{"".join(hind[::-1] + fore)}{place(eye, *EYE)}{dots}<g mask="url(#drawn)">{ring(False)}</g></g></g>')
    return svg((-256, -256, 512, 512), DEFS + GLOW[0] + masks, body, css + ENDING)


def main():
    assets = REPO / "assets"
    (assets / "icon.svg").write_text(icon(False))
    (assets / "icon-small.svg").write_text(icon(True))
    (DOCS / "scarborough-icon-animated.svg").write_text(animated())
    png = lambda size: assets / f"icon/icon-{size}.png"
    for size in (16, 24, 32, 48, 64, 128, 256, 512, 1024):
        source = assets / ("icon-small.svg" if size <= 48 else "icon.svg")
        subprocess.run(["rsvg-convert", "-w", str(size), source, "-o", png(size)], check=True)
    shutil.copyfile(png(512), UI / "icon.png")
    shutil.copyfile(png(128), UI / "icon-128.png")

    sizes = (16, 24, 32, 48, 64, 128, 256)
    images = [png(s).read_bytes() for s in sizes]
    head, at = struct.pack("<3H", 0, 1, len(sizes)), 6 + 16 * len(sizes)
    for s, data in zip(sizes, images):
        head += struct.pack("<4B2H2I", s % 256, s % 256, 0, 0, 1, 32, len(data), at)  # 0 means 256
        at += len(data)
    (REPO / "launcher/win32/scarborough.ico").write_bytes(head + b"".join(images))


if __name__ == "__main__":
    main()
