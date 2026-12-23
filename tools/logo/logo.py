#!/usr/bin/env python3
"""Draws the Scarborough logo and every file made from it. Needs Pillow, numpy and rsvg-convert.

    python3 tools/logo/logo.py

Writes docs/images/scarborough-logo* and launcher/ui/img/logo.png with its logo-intro.png, and prints the FLIGHT table
of launcher/src/main.cpp. With nothing edited, git should show no change afterwards (other Pillow or librsvg
versions may round pixels differently).
"""
import math
import re

import numpy as np
from PIL import Image

import letters
from shapes import (DOCS, ENDING, LOOP, UI, draw_line, ease, fill, gradient, keyframes, place, points, pop, render, side,
                    smooth, spline, svg)

W = letters.WIDTH
VIEW = (-16, -282, round(W + 188), 454)
PNG_WIDTH = 1600

PARSLEY, SAGE, ROSEMARY, THYME = "#8fc98a", "#d3e6a6", "#5fb58e", "#efd67a"
PARSLEY_VEIN, SAGE_VEIN = "#4f8a55", "#7d9a58"
ON_WHITE = {PARSLEY: "#5f9f5b", SAGE: "#9dbb5c", ROSEMARY: "#2f8f6a", THYME: "#c99a2a",
            PARSLEY_VEIN: "#2f6636", SAGE_VEIN: "#5f7d35"}  # deeper herbs for light backgrounds


# ---- herbs, each growing from (0, 0) to the right
def leaf(l, w, colour):
    return fill(f"M0 0C{l * .25} {-w} {l * .75} {-w} {l} 0C{l * .75} {w} {l * .25} {w} 0 0Z", colour)


def stroke(d, colour, width):
    return f'<path d="{d}" stroke="{colour}" stroke-width="{width:.1f}" stroke-linecap="round"/>'


def parsley(l):
    def lobe(k):
        frills = ((.2, 0, .13), (.3, -.13, .105), (.3, .13, .105), (.43, -.12, .09), (.43, .12, .09), (.53, 0, .1), (.38, 0, .12))
        return ("".join(f'<circle cx="{x * k:.1f}" cy="{y * k:.1f}" r="{r * k:.1f}"/>' for x, y, r in frills)
                + stroke(f"M0 0H{k * .42:.1f}", PARSLEY_VEIN, l * .03))
    lobes = "".join(place(lobe(k), round(l * x), 0, 1, a) for x, a, k in ((.3, -68, l * .72), (.3, 68, l * .72), (.4, 0, l * .98)))
    return f'<g fill="{PARSLEY}"><path d="M0 0H{l * .5}" stroke="{PARSLEY}" stroke-width="{max(4, l * .05):.1f}"/>{lobes}</g>'


def sage(l, w):
    return leaf(l, w, SAGE) + stroke(f"M{l * .08} 0H{l * .84}", SAGE_VEIN, l * .045)


def thyme(l, pairs, rx, ry):
    oval = lambda k: f'<ellipse rx="{rx * k:.1f}" ry="{ry * k:.1f}" fill="{THYME}"/>'
    out = f'<path d="M0 0H{l * .9}" stroke="{THYME}" stroke-width="4"/>'
    for i in range(pairs):
        k = 1 - .3 * i / pairs
        out += "".join(place(oval(k), round(l * (.22 + .7 * i / pairs)), round(q * ry * 1.35 * k, 1), 1, q * 35) for q in (-1, 1))
    return out + place(f'<ellipse rx="{rx * .7}" ry="{ry * .7}" fill="{THYME}"/>', l * .95, 0)


# ---- the stem, as (x, y, width) from its thin start to the curl under the butterfly
STEM = spline([(6, 58, 2), (60, 82, 6), (150, 97, 9), (330, 86, 11), (560, 72, 11), (760, 86, 11), (960, 96, 10), (1130, 88, 9),
               (W - 20, 62, 8), (W + 44, 0, 7), (W + 58, -62, 5.5), (W + 34, -100, 4.5), (W + 8, -92, 3.5), (W + 8, -70, 2)])


def on_stem(at, below, herb, angle):
    """A herb at this fraction of the word's width: above (-1) or below (1) the stem."""
    x = at * W
    i = next(j for j in range(1, len(STEM)) if STEM[j][0] >= x)
    p, n, a, b = STEM[i - 1], STEM[i], STEM[i - 6], STEM[i + 6]
    y = p[1] + (n[1] - p[1]) * (x - p[0]) / (n[0] - p[0])
    turn = math.degrees(math.atan2(b[1] - a[1], b[0] - a[0])) + below * angle
    return x, y, place(herb, round(x, 1), round(y, 1), 1, round(turn, 1))


def grow_herbs():
    out = []
    for k in (.05, .12, .19):
        out += [on_stem(k, 1, parsley(74), 58), on_stem(k + .03, -1, parsley(50), 50)]
    for k in (.265, .33, .395):
        out += [on_stem(k, 1, sage(88, 23), 40), on_stem(k + .03, -1, sage(58, 16), 38)]
    for i in range(12):
        k = .468 + i * .0148
        out += [on_stem(k, 1, leaf(56, 6.5, ROSEMARY), 52), on_stem(k, -1, leaf(40, 5.5, ROSEMARY), 48)]
    out += [on_stem(k, 1, thyme(70, 3, 11, 8), 46) for k in (.665, .72, .775, .83, .885)]
    out += [on_stem(k, -1, thyme(44, 2, 9, 7), 44) for k in (.69, .745)]
    return out


HERBS = grow_herbs()
HERB_SHAPES = "".join(g for _, _, g in HERBS)
STEM_SHAPE = fill("M" + points(side(STEM, 1)[::2]) + " " + points(side(STEM, -1)[::-2]) + "Z", "url(#stem)")
WORD = fill(letters.PATH, "url(#word)")

# ---- the butterfly, round (0, 0)
UPPER = "M3 -4C16 -66 74 -112 134 -100C142 -58 112 -10 58 2C34 7 14 6 3 -4Z"
LOWER = "M3 4C38 4 92 12 96 50C99 88 62 112 42 94C22 76 8 40 3 4Z"
UPPER_CELL = "M30 -22C48 -56 82 -80 114 -80C112 -56 88 -28 56 -18C44 -14 34 -16 30 -22Z"
LOWER_CELL = "M30 22C52 24 74 34 75 54C74 74 58 82 48 72C40 62 34 42 30 22Z"
PERCH = (W + 62, -186, 14, .62)  # x, y, turn, scale


def butterfly(wing="url(#wing)", body="#ffc95a", cut_out=False):
    """Its wings and its body. cut_out leaves the wings' cells open, for the one-colour versions."""
    if cut_out:
        half = fill(f"{UPPER} {UPPER_CELL} {LOWER} {LOWER_CELL}", wing, 'fill-rule="evenodd"')
    else:
        half = fill(UPPER, wing) + fill(LOWER, wing) + "".join(fill(c, "#2b0612", 'opacity=".32"') for c in (UPPER_CELL, LOWER_CELL))
    return (half + f'<g transform="scale(-1 1)">{half}</g>',
            fill("M0 -30Q9 -4 5 30Q3 54 0 66Q-3 54 -5 30Q-9 -4 0 -30Z", body)
            + f'<path d="M0 -26Q6 -60 30 -76M0 -26Q-6 -60 -30 -76" fill="none" stroke="{body}" stroke-width="4" stroke-linecap="round"/>')


def perched(parts):
    x, y, turn, scale = PERCH
    return place("".join(parts), round(x, 1), y, scale, turn)


# ---- the versions
def colours(on_white):
    word = ("#a01c40", "#5a0c22", "#33060f") if on_white else ("#fffdf6", "#ffe9d2", "#ffb9a0")
    gold = ("#e0a03a", "#c67a1e", "#8f4c0e") if on_white else ("#fff6d6", "#ffc95a", "#d08a2a")
    return (gradient("word", 0, -210, 0, 10, *word) + gradient("wing", -120, 80, 120, -120, "#ff9a6a", "#f03a56", "#c01c3c")
            + gradient("stem", 0, 0, W, 60, *gold))


def for_white(text):
    for dark, light in ON_WHITE.items():
        text = text.replace(f'"{dark}"', f'"{light}"')
    return text


def logo(on_white=False):
    text = svg(VIEW, colours(on_white), HERB_SHAPES + STEM_SHAPE + WORD + perched(butterfly()))
    return for_white(text) if on_white else text


def one_colour(colour):
    herbs = re.sub(rf'<path [^>]*stroke="(?:{PARSLEY_VEIN}|{SAGE_VEIN})"[^>]*/>', "", HERB_SHAPES)
    body = herbs + STEM_SHAPE + WORD + perched(butterfly(cut_out=True))
    return svg(VIEW, "", re.sub(r'(fill|stroke)="(?!none|evenodd)[^"]*"', rf'\1="{colour}"', body))


# ---- the animation: the butterfly leads the stem along, the herbs sprout behind it, and it flies up to its perch
START, LENGTH = .4, 4.0      # of the stem, in seconds
LANDING = START + LENGTH + .35
LINE = [p[:2] for p in STEM[::3]] + [STEM[-1][:2]]
ALONG = np.cumsum([0] + [math.dist(p, q) for p, q in zip(LINE, LINE[1:])])
ALONG /= ALONG[-1]
LINE_TIMES = START + LENGTH * np.arccos(1 - 2 * ALONG) / math.pi  # when the stem reaches each point of LINE


def reached(x):
    """When the stem passes under this x."""
    run = np.array(LINE)[:len(LINE) * 4 // 5, 0]  # without the curl at its end, which comes back over itself
    return LINE_TIMES[np.argmin(np.abs(run - x))]


def flight():
    """The butterfly's (time, x, y, turn, scale)."""
    out = []
    for i in range(29):
        e = i / 28
        t = START + (LANDING - START) * e
        x, y = LINE[np.argmin(np.abs(ALONG - ease((t - START) / LENGTH)))]
        x, y = x + 34, y - 14
        up = smooth((e - .74) / .26)
        y += 9 * math.sin(e * 26) * (1 - up)
        out.append((t, x + (PERCH[0] - x) * up, y + (PERCH[1] - y) * up,
                    58 - 44 * up + 7 * math.sin(e * 17) * (1 - up), .42 + .2 * smooth((e - .72) / .28)))
    return out


def animated(on_white=False):
    css, herbs = draw_line("line", START, LENGTH, 24), ""
    for i, (x, _, g) in enumerate(HERBS):
        css += pop(f"h{i}", reached(x) + .05, .6)
        cut = g.index(">") + 1
        herbs += f'{g[:cut]}<g class="h{i}">{g[cut:-4]}</g></g>'
    mask = (f'<mask id="drawn" maskUnits="userSpaceOnUse" x="{VIEW[0]}" y="{VIEW[1]}" width="{VIEW[2]}" height="{VIEW[3]}">'
            f'<path class="line" pathLength="1" d="M{points(LINE)}" fill="none" stroke="#fff" stroke-width="26"/></mask>')

    at = lambda t, x, y, turn, k: (t, f"transform:translate({x:.1f}px,{y:.1f}px) rotate({turn:.1f}deg) scale({k:.3f})")
    way = [at(*key) for key in flight()]
    css += keyframes("fly", [(0, way[0][1])] + way + [at(LOOP, *PERCH)])
    css += keyframes("arrive", [(0, "opacity:0"), (.2, "opacity:0"), (.5, "opacity:1"), (LOOP, "opacity:1")])
    open_, shut = "transform:scaleX(1)", "transform:scaleX({})".format
    beats = [(0, open_)]
    for i in range(1, round(LANDING / .2)):  # quick in the air
        beats += [(i * .2, open_), (i * .2 + .1, shut(.42))]
    for t, half, k in ((4.9, .25, .55), (5.6, .4, .45), (7.0, .45, .5)):  # slow at rest
        beats += [(t, open_), (t + half, shut(k)), (t + 2 * half, open_)]
    css += keyframes("beat", beats + [(LOOP, open_)])

    wings, body = butterfly()
    guest = perched((f'<g class="beat">{wings}</g>', body)).replace("<g ", '<g class="fly" ', 1)
    text = svg(VIEW, colours(on_white) + mask, f'{WORD}<g class="all">{herbs}<g mask="url(#drawn)">{STEM_SHAPE}</g>'
               f'<g class="arrive">{guest}</g></g>', css + ENDING)
    return for_white(text) if on_white else text


# ---- the launcher draws the same thing from logo-intro.png: see draw_logo_intro() in launcher/src/main.cpp
INTRO_MAP_S = 5.0


def part(body, view=VIEW, width=PNG_WIDTH):
    return render(svg(view, colours(False), body), width)


def intro():
    """Top to bottom: the letters, the sprig, when it reaches each pixel, and the butterfly's wings and body."""
    word, sprig = part(WORD), part(HERB_SHAPES + STEM_SHAPE)
    w, h = word.size
    per_px = VIEW[2] / w
    yy, xx = np.mgrid[0:h, 0:w]
    xx, yy = xx * per_px + VIEW[0], yy * per_px + VIEW[1]
    when = np.zeros((h, w))
    for x, y, g in HERBS:
        here = np.array(part(g))[..., 3] > 0
        x, y = round(x, 1), round(y, 1)
        far = np.hypot(xx[here] - x, yy[here] - y)
        when[here] = reached(x) + .05 + .45 * far / far.max()
    alpha = np.array(part(STEM_SHAPE))[..., 3]
    here = (alpha > 110) | ((alpha > 0) & (when == 0))
    pixels = np.stack([xx[here], yy[here]], 1)
    when[here] = LINE_TIMES[np.argmin(((pixels[:, None] - np.array(LINE)[None]) ** 2).sum(-1), 1)]
    grey = np.clip(np.round(when / INTRO_MAP_S * 250), 0, 250).astype("uint8")
    times = Image.fromarray(np.dstack([grey, grey, grey, np.full_like(grey, 255)]))

    half = 100 * per_px / PERCH[3]
    wings, body = (part(p, (-half, -half, 2 * half, 2 * half), 200) for p in butterfly())
    sheet = Image.new("RGBA", (w, h * 3 + 200))
    for image, x, y in ((word, 0, 0), (sprig, 0, h), (times, 0, h * 2), (wings, 0, h * 3), (body, 200, h * 3)):
        sheet.paste(image, (x, y))
    sheet.save(UI / "logo-intro.png", optimize=True)

    keys = [f"{{{t:.2f}f, {(x - VIEW[0]) / per_px:.0f}, {(y - VIEW[1]) / per_px:.0f}, {turn:.0f}, {k / PERCH[3]:.2f}f}}"
            for t, x, y, turn, k in flight()]
    print("FLIGHT[] in launcher/src/main.cpp:")
    print(",\n".join("    " + ", ".join(keys[i:i + 4]) for i in range(0, len(keys), 4)))


def main():
    for name, text in {"logo": logo(), "logo-light": logo(True), "logo-white": one_colour("#fff"),
                       "logo-black": one_colour("#000"), "logo-animated": animated(),
                       "logo-animated-light": animated(True)}.items():
        (DOCS / f"scarborough-{name}.svg").write_text(text)
    png = render(logo(), PNG_WIDTH)
    png.save(DOCS / "scarborough-logo.png", optimize=True)
    png.save(UI / "logo.png", optimize=True)
    intro()


if __name__ == "__main__":
    main()
