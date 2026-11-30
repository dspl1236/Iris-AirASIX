"""Generate the Iris-AirASIX logo SVGs.

The mark is a camera-iris aperture (six blades in a rainbow sweep, for Iris the
rainbow messenger) whose open pupil holds a Wi-Fi symbol.

    python assets/gen_logo.py      -> assets/*.svg
"""
import math
from pathlib import Path

HERE = Path(__file__).resolve().parent

# One hue per blade, cool to warm: teal, sky, indigo, violet, magenta, amber.
BLADES = ["#14b8a6", "#0ea5e9", "#6366f1", "#8b5cf6", "#d946ef", "#f59e0b"]
INK_DARK = "#0f172a"     # pupil and wordmark on light backgrounds
INK_LIGHT = "#f1f5f9"    # wordmark on dark backgrounds
MUTED_DARK = "#64748b"
MUTED_LIGHT = "#94a3b8"


def _pt(cx, cy, r, a):
    return cx + r * math.cos(a), cy + r * math.sin(a)


def _ray_circle(p, d, cx, cy, R):
    """Point where the ray p + t*d (t > 0) leaves the circle (cx, cy, R)."""
    px, py = p[0] - cx, p[1] - cy
    b = px * d[0] + py * d[1]
    c = px * px + py * py - R * R
    t = -b + math.sqrt(b * b - c)
    return p[0] + t * d[0], p[1] + t * d[1]


def mark(cx=128, cy=128, R=112, r_open=46, rot=-90, gap=5, pupil=INK_DARK, wifi="#ffffff"):
    """SVG elements for the aperture mark centred on (cx, cy)."""
    n = len(BLADES)
    a0 = math.radians(rot)
    hexv = [_pt(cx, cy, r_open, a0 + 2 * math.pi * i / n) for i in range(n)]
    out = []
    # Blade i: from hex vertex i along edge i out to the rim, around the rim
    # back to where edge i-1's extension meets it, then back in.
    rims = []
    for i in range(n):
        p, q = hexv[i], hexv[(i + 1) % n]
        d = (q[0] - p[0], q[1] - p[1])
        L = math.hypot(*d)
        rims.append(_ray_circle(q, (d[0] / L, d[1] / L), cx, cy, R))
    for i in range(n):
        p = hexv[i]
        a, b = rims[i], rims[i - 1]
        path = (f"M{p[0]:.2f},{p[1]:.2f} L{a[0]:.2f},{a[1]:.2f} "
                f"A{R},{R} 0 0 0 {b[0]:.2f},{b[1]:.2f} Z")
        out.append(f'<path d="{path}" fill="{BLADES[i]}"/>')
    # Blade seams: thin lines along each edge extension, in the pupil colour
    # so the blades read as separate leaves.
    for i in range(n):
        p, a = hexv[i], rims[i]
        out.append(f'<line x1="{p[0]:.2f}" y1="{p[1]:.2f}" x2="{a[0]:.2f}" y2="{a[1]:.2f}" '
                   f'stroke="{pupil}" stroke-opacity="0.35" stroke-width="{gap * 0.5:.1f}" stroke-linecap="round"/>')
    pts = " ".join(f"{x:.2f},{y:.2f}" for x, y in hexv)
    out.append(f'<polygon points="{pts}" fill="{pupil}"/>')
    # Wi-Fi glyph in the pupil: a dot and two arcs opening upwards.
    s = r_open / 46
    dy = cy + 14 * s
    out.append(f'<circle cx="{cx}" cy="{dy:.2f}" r="{5 * s:.2f}" fill="{wifi}"/>')
    for rr in (14, 25):
        rr *= s
        ang = math.radians(45)
        x1, y1 = cx - rr * math.sin(ang), dy - rr * math.cos(ang)
        x2, y2 = cx + rr * math.sin(ang), y1
        out.append(f'<path d="M{x1:.2f},{y1:.2f} A{rr:.2f},{rr:.2f} 0 0 1 {x2:.2f},{y2:.2f}" '
                   f'fill="none" stroke="{wifi}" stroke-width="{5.5 * s:.2f}" stroke-linecap="round"/>')
    # Thin outer rim to finish the edge.
    out.append(f'<circle cx="{cx}" cy="{cy}" r="{R}" fill="none" stroke="{pupil}" '
               f'stroke-opacity="0.15" stroke-width="2"/>')
    return "\n  ".join(out)


def svg(w, h, body, title):
    return (f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {w} {h}" width="{w}" height="{h}" '
            f'role="img" aria-label="{title}">\n  <title>{title}</title>\n  {body}\n</svg>\n')


FONT = "font-family=\"'Segoe UI', 'Inter', 'Helvetica Neue', Arial, sans-serif\""


def wordmark(x, y, ink, muted):
    return (f'<text x="{x}" y="{y}" {FONT} font-size="92" font-weight="700" letter-spacing="-2" '
            f'fill="{ink}">Iris</text>\n  '
            f'<text x="{x + 4}" y="{y + 50}" {FONT} font-size="38" font-weight="400" letter-spacing="6" '
            f'fill="{muted}">AIR·ASIX</text>')


def main():
    files = {
        # Square mark, transparent background.
        "iris-mark.svg": svg(256, 256, mark(), "Iris-AirASIX"),
        # App icon: mark on a dark rounded square (also the source for .ico/.png).
        "iris-icon.svg": svg(256, 256,
                             '<rect width="256" height="256" rx="56" fill="#0b1220"/>\n  '
                             + mark(R=100, r_open=41, pupil="#0b1220"), "Iris-AirASIX"),
        # Horizontal lockups for README headers.
        "iris-logo-light.svg": svg(560, 200, mark(cx=100, cy=100, R=88, r_open=36)
                                   + "\n  " + wordmark(220, 104, INK_DARK, MUTED_DARK), "Iris-AirASIX"),
        # Theme-neutral lockup (Forgejo/Gitea ignore <picture> theme switching).
        "iris-logo.svg": svg(560, 200,
                             '<defs><linearGradient id="wm" x1="0" x2="1" y1="0" y2="0">'
                             '<stop offset="0" stop-color="#6d74f5"/><stop offset="1" stop-color="#b65cf0"/>'
                             '</linearGradient></defs>\n  '
                             + mark(cx=100, cy=100, R=88, r_open=36)
                             + "\n  " + wordmark(220, 104, "url(#wm)", "#7c8aa0"), "Iris-AirASIX"),
        "iris-logo-dark.svg": svg(560, 200, mark(cx=100, cy=100, R=88, r_open=36, pupil="#0b1220")
                                  + "\n  " + wordmark(220, 104, INK_LIGHT, MUTED_LIGHT), "Iris-AirASIX"),
    }
    for name, text in files.items():
        (HERE / name).write_text(text, encoding="utf-8", newline="\n")
        print("wrote", name)


if __name__ == "__main__":
    main()
