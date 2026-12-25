#!/usr/bin/env python3
"""Draws the ornate icon, the launcher's optional one: Moon River's ornate dial in Scarborough's colours.

    python3 tools/logo/ornate.py

Needs Pillow and rsvg-convert. Writes docs/images/scarborough-icon-ornate.svg and launcher/ui/img/icon-ornate*.png.
"""
import math

from icon import DARK, DEFS, GLOW, RADIUS, crescent
from shapes import DOCS, UI, gradient, points, render, side, sparkle, svg

BORDER = 16                     # its width
DX, DY, DR = -30, -12, 162      # the dial, off centre, so that a crescent of scrollwork shows beside it
CREAM, LIT = "#ffe9c2", "#fff6d6"


def cos(t):
    return math.cos(math.radians(t))


def sin(t):
    return math.sin(math.radians(t))


def ray(x, y, r, t):
    """From 0,0 at angle t to the circle (x, y, r), which holds 0,0."""
    b = x * cos(t) + y * sin(t)
    return b + math.sqrt(b * b - (x * x + y * y - r * r))


def ribbon(line):
    return "M" + points(side(line, 1) + side(line, -1)[::-1]) + "Z"


def scrolls(band, w, flip=1):
    """A running scroll: circles that touch, along a band of (x, y, half width), each a spiral turning the other way."""
    row = [band[0]]
    for m in band:
        if math.dist(row[-1][:2], m[:2]) >= row[-1][2] + m[2]:
            row.append(m)
    curls = dots = ""
    for k, (x, y, r) in enumerate(row):
        px, py = row[k - 1][:2] if k else (2 * x - row[1][0], 2 * y - row[1][1])
        start, turn = math.atan2(py - y, px - x), flip * (1 if k % 2 else -1)
        spiral = []
        for i in range(61):
            u = i / 60
            q, a = r * (1 - u) ** .8 * .9 + r * .1, start + turn * 1.55 * 2 * math.pi * u
            spiral.append((x + q * math.cos(a), y + q * math.sin(a), max(w * r * (1 - .62 * u), .7)))
        curls += ribbon(spiral)
        ex, ey, d = *spiral[-1][:2], w * r * .62
        dots += f"M{ex-d:.1f} {ey:.1f}a{d:.1f} {d:.1f} 0 1 1 {2*d:.1f} 0a{d:.1f} {d:.1f} 0 1 1 {-2*d:.1f} 0Z"
        if k + 1 == len(row):
            break
        # a leaf either side of where this circle meets the next
        nx, ny, nr = row[k + 1]
        ahead, share, size = math.atan2(ny - y, nx - x), r / (r + nr), min(r, nr) * .95
        mx, my = x + (nx - x) * share, y + (ny - y) * share
        for q in (1, -1):
            out, leaf = ahead + q * math.pi / 2, []
            for i in range(9):
                u = i / 8
                bend = math.sin(u * math.pi) * size * .1 * turn
                leaf.append((mx + size * math.cos(out) * u + bend * math.cos(ahead),
                             my + size * math.sin(out) * u + bend * math.sin(ahead),
                             max(.5, w * r * 1.15 * math.sin(math.pi * (u * .9 + .1) ** .8))))
            curls += ribbon(leaf)
    return f'<path d="{curls}"/><path d="{dots}"/>'     # apart: where they overlap, their windings would cancel


def border_band():
    """Between the dial and the border."""
    band = []
    for i in range(2400):
        t = -150 + i * .13
        inner, outer = ray(DX, DY, DR + 5, t), RADIUS - BORDER - 5
        h = (outer - inner) / 2
        if h >= 4.6:
            band.append(((inner + h) * cos(t), (inner + h) * sin(t), h))
    return band


def moon_band(x, y, r, bx, by, br):
    """Down the middle of the crescent."""
    band = []
    for i in range(721):
        t = 52 + i * .3
        b = (x - bx) * cos(t) + (y - by) * sin(t)
        d = b * b - ((x - bx) ** 2 + (y - by) ** 2 - br * br)
        inner = max(-b + math.sqrt(d), 0) if d > 0 else 0
        h = (r - inner) / 2 - 4
        if h > 4.2:
            band.append((x + (inner + 4 + h) * cos(t), y + (inner + 4 + h) * sin(t), h))
    return band


# rune staves in a box 1 high, y down, and their widths
RUNES = {
    "S": (.45, [[(.45, 0), (0, .25), (.45, .5), (0, .75), (.45, 1)]]),
    "C": (.42, [[(.42, .1), (0, .5), (.42, .9)]]),
    "A": (.5, [[(0, 1), (0, 0), (.5, .3)], [(0, .32), (.5, .62)]]),
    "R": (.6, [[(0, 1), (0, 0), (.55, .25), (0, .5), (.6, 1)]]),
    "B": (.55, [[(0, .5), (.55, .75), (0, 1), (0, 0), (.55, .25), (0, .5)]]),
    "O": (.74, [[(0, 1), (.74, .4), (.37, 0), (0, .4), (.74, 1)]]),
    "U": (.6, [[(0, 1), (0, 0), (.6, .4), (.6, 1)]]),
    "G": (.7, [[(0, 0), (.7, 1)], [(.7, 0), (0, 1)]]),
    "H": (.65, [[(0, 0), (0, 1)], [(.65, 0), (.65, 1)], [(0, .32), (.65, .62)]]),
}


def runes(r, h, word="SCARBOROUGH"):
    """The name once in each quarter, between the moon phases."""
    unit, d = math.degrees(h / r) * .9, ""
    gap = (71 - sum(RUNES[c][0] for c in word) * unit) / (len(word) - 1)
    for quarter in range(4):
        a = -80.5 + 90 * quarter
        for c in word:
            width, staves = RUNES[c]
            for stave in staves:
                d += "M" + points([(DX + (r - y * h) * cos(a + x * unit), DY + (r - y * h) * sin(a + x * unit))
                                   for x, y in stave])
            a += width * unit + gap
    return d


def ticks(angles, r0, r1):
    return "".join(f"M{DX+r0*cos(t):.1f} {DY+r0*sin(t):.1f}L{DX+r1*cos(t):.1f} {DY+r1*sin(t):.1f}" for t in angles)


def phase(quarter):
    """Full moon at the top, then the half moons and the new moon."""
    x, y, r = round(DX + 147 * cos(90 * quarter - 90), 1), round(DY + 147 * sin(90 * quarter - 90), 1), 8.5
    lit, dark = LIT, "#330615"
    s = (f'<circle cx="{x}" cy="{y}" r="{r + 3.2}" fill="{dark}"/>'
         f'<circle cx="{x}" cy="{y}" r="{r}" fill="{dark if quarter else lit}" stroke="{lit}" stroke-width="1.8"/>')
    if quarter % 2:
        s += f'<path d="M{x} {y-r}A{r} {r} 0 0 {int(quarter == 1)} {x} {y+r}Z" fill="{lit}"/>'
    return s


def ornate():
    ring = lambda r, w, c=CREAM, o=1: (f'<circle cx="{DX}" cy="{DY}" r="{r}" fill="none" stroke="{c}" '
                                       f'stroke-width="{w}" opacity="{o}"/>')
    shape = DX - 7, DY + 3, 96, DX + 17, DY - 17, 77
    moon, minutes = crescent(*shape), [6 * k for k in range(60)]
    return svg((-256, -256, 512, 512),
               DEFS + GLOW[0] + gradient("rose", 60, -200, 200, 150, "#ffb08a", "#f03a56", "#a3142f")
               + f'<clipPath id="crescent">{moon}</clipPath>',
               GLOW[1] + f'<circle r="212" fill="{DARK}"/><g fill="url(#rose)">{scrolls(border_band(), .2)}</g>'
               f'<circle cx="{DX}" cy="{DY}" r="{DR}" fill="url(#orb)"/>'
               + ring(DR, 4, "url(#gold)") + ring(DR - 5.5, 1.2, o=.8) + ring(134, 2, o=.9) + ring(118, 1.2, o=.55)
               + f'<path d="{runes(154.5, 14.5)}" fill="none" stroke="{CREAM}" stroke-width="2.1" '
                 'stroke-linecap="round" stroke-linejoin="round" opacity=".92"/>'
               f'<path d="{ticks([t for t in minutes if t % 30], 131, 126)}" stroke="{CREAM}" stroke-width="1.3" opacity=".7"/>'
               f'<path d="{ticks(minutes[::5], 131, 121)}" stroke="{CREAM}" stroke-width="2.6"/>'
               + "".join(map(phase, range(4)))
               + f'{moon}<g fill="#8d0f2c" opacity=".7" clip-path="url(#crescent)">{scrolls(moon_band(*shape), .17, -1)}</g>'
               + moon.replace('fill="url(#gold)"', f'fill="none" stroke="{LIT}" stroke-width="1.6"')
               + sparkle(DX + 74, DY - 64, 19) + sparkle(DX + 97, DY - 14, 9)
               + f'<circle r="{RADIUS - BORDER / 2}" fill="none" stroke="url(#gold)" stroke-width="{BORDER}"/>')


def small():
    """For the launcher's screens, 58 px: the border, the hours, the moon and one star."""
    hours = "".join(f"M{168*cos(t):.1f} {168*sin(t):.1f}L{146*cos(t):.1f} {146*sin(t):.1f}" for t in range(0, 360, 30))
    return svg((-256, -256, 512, 512), DEFS + GLOW[0],
               GLOW[1] + f'<circle r="212" fill="url(#orb)"/><path d="{hours}" stroke="{CREAM}" stroke-width="11" '
               f'opacity=".75"/>{crescent(-10, 4, 124, 24, -24, 98)}{sparkle(50, -44, 44)}'
               f'<circle r="{RADIUS - 13}" fill="none" stroke="url(#gold)" stroke-width="26"/>')


def main():
    (DOCS / "scarborough-icon-ornate.svg").write_text(ornate())
    render(ornate(), 512).save(UI / "icon-ornate.png")
    render(small(), 128).save(UI / "icon-ornate-128.png")


if __name__ == "__main__":
    main()
