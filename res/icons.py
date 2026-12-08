"""Weather condition icons in the look of the stock NBT Evo ConnectedDrive weather tile: a glowing orange sun, soft
volumetric white clouds, all on a transparent background. Pure stdlib (signed distance fields + "over" compositing).

    render(kind, width, height) -> list of rows of (r, g, b, a) floats 0..1
    KINDS: sun, moon, partly, partly-night, cloud, fog, drizzle, rain, snow, storm, unknown
"""
import math

KINDS = ("sun", "moon", "partly", "partly-night", "cloud", "fog", "drizzle", "rain", "snow", "storm", "unknown")


def clamp(v, lo=0.0, hi=1.0):
    return lo if v < lo else hi if v > hi else v


def mix(a, b, t):
    return tuple(x + (y - x) * t for x, y in zip(a, b))


def ramp(stops, t):
    """Piecewise-linear colour ramp: stops = [(t, (r, g, b)), ...] sorted by t."""
    if t <= stops[0][0]:
        return stops[0][1]
    for (t0, c0), (t1, c1) in zip(stops, stops[1:]):
        if t <= t1:
            return mix(c0, c1, (t - t0) / (t1 - t0))
    return stops[-1][1]


def coverage(sdf, feather=0.8):
    """Anti-aliased coverage of a signed distance (negative inside)."""
    return clamp(0.5 - sdf / (2 * feather))


def over(dst, src):
    """Porter-Duff "over" on straight-alpha colours."""
    sr, sg, sb, sa = src
    dr, dg, db, da = dst
    oa = sa + da * (1 - sa)
    if oa <= 0:
        return (0.0, 0.0, 0.0, 0.0)
    k = da * (1 - sa)
    return ((sr * sa + dr * k) / oa, (sg * sa + dg * k) / oa, (sb * sa + db * k) / oa, oa)


def seg_dist(px, py, ax, ay, bx, by):
    dx, dy = bx - ax, by - ay
    if not dx and not dy:
        return math.hypot(px - ax, py - ay)
    t = clamp(((px - ax) * dx + (py - ay) * dy) / (dx * dx + dy * dy))
    return math.hypot(px - ax - t * dx, py - ay - t * dy)


def in_polygon(px, py, pts):
    inside = False
    for (x0, y0), (x1, y1) in zip(pts, pts[1:] + pts[:1]):
        if (y0 > py) != (y1 > py) and px < x0 + (py - y0) * (x1 - x0) / (y1 - y0):
            inside = not inside
    return inside


def poly_sdf(px, py, pts):
    d = min(seg_dist(px, py, *a, *b) for a, b in zip(pts, pts[1:] + pts[:1]))
    return -d if in_polygon(px, py, pts) else d


class Sun:
    def __init__(self, cx, cy, r):
        self.cx, self.cy, self.r = cx, cy, r

    def layers(self, x, y):
        d = math.hypot(x - self.cx, y - self.cy)
        r = self.r
        glow = 0.6 * math.exp(-max(d - r, 0) / (0.32 * r)) if d > r * 0.9 else 0.0
        yield (1.0, 0.55, 0.15, glow)
        t = d / r
        core = ramp([(0.0, (1.0, 0.97, 0.80)), (0.35, (1.0, 0.80, 0.30)), (0.75, (1.0, 0.52, 0.12)),
                     (1.0, (0.86, 0.28, 0.06))], t)
        yield core + (coverage(d - r),)


class Moon:
    def __init__(self, cx, cy, r):
        self.cx, self.cy, self.r = cx, cy, r

    def layers(self, x, y):
        r = self.r
        d = math.hypot(x - self.cx, y - self.cy)
        cut = math.hypot(x - (self.cx + 0.45 * r), y - (self.cy - 0.25 * r)) - 0.85 * r
        sdf = max(d - r, -cut)
        if sdf > 0:
            yield (0.70, 0.80, 1.0, 0.35 * math.exp(-sdf / (0.30 * r)))
        col = mix((0.97, 0.98, 1.0), (0.72, 0.78, 0.90), clamp((x - self.cx + r) / (2 * r)))
        yield col + (coverage(sdf),)


class Cloud:
    """Union of puffs over a flat base; lit from above, darker underside; tone < 1 darkens (rain / storm)."""

    def __init__(self, cx, cy, s, tone=1.0):
        self.cy, self.s, self.tone = cy, s, tone
        self.puffs = [(cx + dx * s, cy + dy * s, r * s) for dx, dy, r in
                      ((-0.62, 0.10, 0.34), (-0.25, -0.18, 0.46), (0.22, -0.30, 0.54), (0.62, 0.02, 0.38),
                       (0.05, 0.12, 0.42))]
        self.base = (cx - 0.95 * s, cy + 0.05 * s, cx + 0.98 * s, cy + 0.40 * s)
        self.top = min(py - r for _, py, r in self.puffs)

    def sdf(self, x, y):
        x0, y0, x1, y1 = self.base
        rr = 0.18 * self.s                      # rounded base box
        qx = max(x0 + rr - x, 0, x - (x1 - rr))
        qy = max(y0 + rr - y, 0, y - (y1 - rr))
        box = math.hypot(qx, qy) - rr
        return min([box] + [math.hypot(x - px, y - py) - r for px, py, r in self.puffs])

    def layers(self, x, y):
        d = self.sdf(x, y)
        s = self.s
        if d > 0:
            yield (1.0, 1.0, 1.0, 0.30 * self.tone * math.exp(-d / (0.12 * s)))
        if d > 2:
            return
        v = clamp((y - self.top) / (self.base[3] - self.top))          # 0 top .. 1 bottom
        lit = ramp([(0.0, (1.0, 1.0, 1.0)), (0.55, (0.96, 0.97, 1.0)), (1.0, (0.76, 0.81, 0.90))], v)
        rim = clamp(1 + d / (0.12 * s))                       # brighter fringe just inside the edge
        col = mix(lit, (1.0, 1.0, 1.0), 0.35 * rim * (1 - v))
        col = tuple(c * self.tone for c in col)
        yield col + (coverage(d, 1.5),)


class Streaks:
    """Slanted capsules below a cloud: rain (blue), drizzle (short), snow (white dots)."""

    def __init__(self, items, width, colour, glow=0.0):
        self.items, self.width, self.colour, self.glow = items, width, colour, glow

    def layers(self, x, y):
        d = min(seg_dist(x, y, *a, *b) for a, b in self.items) - self.width
        if self.glow and d > 0:
            yield self.colour + (self.glow * math.exp(-d / (2 * self.width)),)
        yield self.colour + (coverage(d),)


class Bolt:
    def __init__(self, pts):
        self.pts = pts

    def layers(self, x, y):
        d = poly_sdf(x, y, self.pts)
        if d > 0:
            yield (1.0, 0.75, 0.2, 0.5 * math.exp(-d / 5.0))
        yield ramp([(0.0, (1.0, 0.95, 0.55)), (1.0, (1.0, 0.70, 0.15))], clamp(-d / 6)) + (coverage(d),)


class Bars:
    def __init__(self, bars, h):
        self.bars, self.h = bars, h

    def layers(self, x, y):
        d = min(seg_dist(x, y, x0, yy, x1, yy) for x0, x1, yy in self.bars) - self.h
        if d > 0:
            yield (0.9, 0.92, 0.96, 0.25 * math.exp(-d / (self.h * 1.5)))
        yield (0.88, 0.90, 0.94) + (coverage(d, 1.2),)


def scene(kind, w, h):
    u = min(w / 1.5, h)                       # layout unit: the icon is designed on a 1.5 x 1 canvas
    cx, cy = w / 2, h / 2
    cloud_c = (cx + 0.08 * u, cy + 0.10 * u)
    if kind == "sun":
        return [Sun(cx, cy, 0.30 * u)]
    if kind == "moon":
        return [Moon(cx, cy, 0.30 * u)]
    if kind in ("partly", "partly-night"):
        body = Sun if kind == "partly" else Moon
        return [body(cx - 0.18 * u, cy - 0.14 * u, 0.24 * u), Cloud(cloud_c[0] + 0.06 * u, cloud_c[1] + 0.06 * u, 0.36 * u)]
    if kind == "cloud":
        return [Cloud(cx + 0.18 * u, cy - 0.12 * u, 0.24 * u, 0.82), Cloud(cloud_c[0] - 0.04 * u, cloud_c[1] + 0.04 * u, 0.38 * u)]
    if kind == "unknown":
        return [Cloud(cx, cy, 0.38 * u, 0.6)]
    if kind == "fog":
        bars = [(cx - 0.50 * u, cx + 0.42 * u, cy + 0.06 * u), (cx - 0.38 * u, cx + 0.52 * u, cy + 0.20 * u),
                (cx - 0.46 * u, cx + 0.30 * u, cy + 0.34 * u)]
        return [Cloud(cx, cy - 0.14 * u, 0.34 * u, 0.85), Bars(bars, 0.035 * u)]
    tone = {"storm": 0.62, "rain": 0.88}.get(kind, 0.97)
    top = [Cloud(cx, cy - 0.12 * u, 0.38 * u, tone)]
    y0, y1 = cy + 0.22 * u, cy + 0.44 * u
    xs = [cx - 0.30 * u, cx - 0.10 * u, cx + 0.10 * u, cx + 0.30 * u]
    if kind == "rain":
        segs = [((x + 0.04 * u, y0), (x - 0.04 * u, y1)) for x in xs]
        return [Streaks(segs, 0.020 * u, (0.35, 0.62, 1.0), 0.35)] + top
    if kind == "drizzle":
        segs = [((x + 0.02 * u, y0 + (0.05 * u if i % 2 else 0)), (x - 0.01 * u, y0 + (0.05 * u if i % 2 else 0) + 0.08 * u))
                for i, x in enumerate(xs)]
        return [Streaks(segs, 0.016 * u, (0.45, 0.70, 1.0), 0.3)] + top
    if kind == "snow":
        dots = []
        for i, x in enumerate(xs):
            yy = y0 + (0.10 * u if i % 2 else 0.03 * u)
            dots.append(((x, yy), (x, yy)))
        return [Streaks(dots, 0.035 * u, (1.0, 1.0, 1.0), 0.5)] + top
    if kind == "storm":
        bx, by = cx - 0.02 * u, cy + 0.12 * u
        bolt = [(bx + 0.06 * u, by), (bx - 0.10 * u, by + 0.22 * u), (bx + 0.00 * u, by + 0.22 * u),
                (bx - 0.07 * u, by + 0.42 * u), (bx + 0.14 * u, by + 0.15 * u), (bx + 0.03 * u, by + 0.15 * u),
                (bx + 0.12 * u, by)]
        return [Bolt(bolt)] + top
    raise ValueError("unknown icon kind %s" % kind)


def edge_fade(x, y, w, h, margin):
    """1 inside, falling smoothly to 0 at the canvas border so glows never end in a hard edge."""
    t = clamp(min(x, y, w - x, h - y) / margin)
    return t * t * (3 - 2 * t)


def render(kind, width, height):
    layers = scene(kind, width, height)
    margin = 0.08 * min(width, height)
    rows = []
    for y in range(height):
        row = []
        for x in range(width):
            fade = edge_fade(x + 0.5, y + 0.5, width, height, margin)
            px = (0.0, 0.0, 0.0, 0.0)
            for obj in layers:
                for src in obj.layers(x + 0.5, y + 0.5):
                    if src[3] > 0.002:
                        px = over(px, src)
            row.append(px[:3] + (px[3] * fade,))
        rows.append(row)
    return rows
