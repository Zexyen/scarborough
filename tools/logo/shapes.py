"""Drawing helpers shared by icon.py and logo.py. y runs down; a ribbon point is (x, y, width)."""
import math
import re
import subprocess
from io import BytesIO
from pathlib import Path

from PIL import Image

REPO = Path(__file__).resolve().parents[2]
DOCS = REPO / "docs/images"
UI = REPO / "launcher/ui/img"

LOOP = 9.0  # seconds, for the animated SVGs


# ---- geometry
def points(p):
    return " ".join(f"{q[0]:.1f} {q[1]:.1f}" for q in p)


def polar(deg, r):
    return r * math.cos(math.radians(deg)), r * math.sin(math.radians(deg))


def smooth(e):
    e = min(max(e, 0), 1)
    return e * e * (3 - 2 * e)


def ease(e):
    return .5 - .5 * math.cos(math.pi * min(max(e, 0), 1))


def spline(p, n=40):
    """Centripetal Catmull-Rom through (x, y, width) points: no kinks where their spacing changes."""
    beyond = lambda a, b: tuple(2 * u - v for u, v in zip(a, b))
    mix = lambda a, b, ta, tb, t: tuple((u * (tb - t) + v * (t - ta)) / (tb - ta) for u, v in zip(a, b))
    q, out = [beyond(p[0], p[1])] + p + [beyond(p[-1], p[-2])], []
    for i in range(1, len(q) - 2):
        knots = [0]
        for j in range(3):
            knots.append(knots[-1] + math.dist(q[i - 1 + j][:2], q[i + j][:2]) ** .5)
        for k in range(n):
            t = knots[1] + (knots[2] - knots[1]) * k / n
            a = [mix(q[i - 1 + j], q[i + j], knots[j], knots[j + 1], t) for j in range(3)]
            b = [mix(a[j], a[j + 1], knots[j], knots[j + 2], t) for j in range(2)]
            x, y, w = mix(b[0], b[1], knots[1], knots[2], t)
            out.append((x, y, max(.5, w)))
    return out + [p[-1]]


def side(c, k):
    """The curve's edge on one side: k is 1 or -1."""
    out = []
    for i, (x, y, w) in enumerate(c):
        a, b = c[max(i - 1, 0)], c[min(i + 1, len(c) - 1)]
        dx, dy = b[0] - a[0], b[1] - a[1]
        n = math.hypot(dx, dy) or 1
        out.append((x - dy / n * w * k / 2, y + dx / n * w * k / 2))
    return out


# ---- SVG
def fill(d, colour, extra=""):
    return f'<path d="{d}" fill="{colour}"{" " + extra if extra else ""}/>'


def place(inner, x, y, scale=1, turn=0):
    return f'<g transform="translate({x} {y}) rotate({turn}) scale({scale})">{inner}</g>'


def gradient(name, x1, y1, x2, y2, *colours):
    stops = "".join(f'<stop offset="{i / (len(colours) - 1):.2f}" stop-color="{c}"/>' for i, c in enumerate(colours))
    return (f'<linearGradient id="{name}" gradientUnits="userSpaceOnUse" x1="{x1}" y1="{y1}" x2="{x2}" y2="{y2}">'
            f'{stops}</linearGradient>')


def sparkle(x, y, r, colour="#fff0c9"):
    q = r * .16
    return fill(f"M{x} {y - r}Q{x + q} {y - q} {x + r} {y}Q{x + q} {y + q} {x} {y + r}"
                f"Q{x - q} {y + q} {x - r} {y}Q{x - q} {y - q} {x} {y - r}Z", colour)


def svg(view, defs, body, css=""):
    style = f"<style>{css}</style>" if css else ""
    defs = f"<defs>{defs}</defs>" if defs else ""
    s = (f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="{" ".join(map(str, view))}" role="img" '
         f'aria-label="Scarborough"><title>Scarborough</title>{style}{defs}{body}</svg>\n')
    return re.sub(r'-?\d+\.\d{2,}(?=[ "LCQVHMZ])', lambda m: f"{float(m[0]):.1f}", s)


def render(text, width):
    """An SVG as an RGBA image."""
    png = subprocess.run(["rsvg-convert", "-w", str(width)], input=text.encode(), capture_output=True, check=True)
    return Image.open(BytesIO(png.stdout)).convert("RGBA")


# ---- CSS animation: one LOOP for everything, so nothing drifts apart. Without animation the finished drawing shows
def keyframes(name, frames, timing="linear"):
    """frames: (seconds, declarations)."""
    steps = "".join(f"{t / LOOP * 100:.2f}%{{{css}}}" for t, css in frames)
    return f"@keyframes {name}{{{steps}}}.{name}{{animation:{name} {LOOP:g}s infinite {timing}}}"


def pop(name, t, length=.5, over=1.12):
    """Grows from nothing at t, a little too far, then settles."""
    at = lambda s, k: (s, f"transform:scale({k})")
    return keyframes(name, [at(0, 0), at(t, 0), at(t + length * .65, over), at(t + length, 1), at(LOOP, 1)], "ease-out")


def draw_line(name, start, length, steps):
    """For a mask's path with pathLength=1: draws it from one end to the other."""
    at = lambda s, left: (s, f"stroke-dasharray:1 2;stroke-dashoffset:{left}")
    return keyframes(name, [at(0, 1.02), at(start, 1.02)]
                     + [at(start + length * i / steps, f"{1 - ease(i / steps):.3f}") for i in range(1, steps + 1)]
                     + [at(LOOP, 0)])


ENDING = (keyframes("all", [(0, "opacity:1"), (8.3, "opacity:1"), (8.8, "opacity:0"), (LOOP, "opacity:0")])
          + "@media(prefers-reduced-motion:reduce){*{animation:none!important}}")
