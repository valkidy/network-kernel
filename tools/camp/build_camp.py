"""Builds the initial camp: its collision, and the meshes Unity draws it with.

    Blender --factory-startup -b -P tools/camp/build_camp.py -- [--look DIR]

(Blender for its numpy and its mesh reduction; nothing else of it is used.)
Both come from the same shapes, so that what a player sees is what they stand
on:

  game_server/gameplay_catalog/mesh_assets/raw/initial_camp_collision.obj
      ground, tree and the vine road up to the platform, in the kernel's axes.
  DIR/camp_{ground,trunk,vines,road}.obj and DIR/camp_tree.json
      for Assets/Resources/Props/camp_tree of the Unity project. Mirrored in x,
      as its importer mirrors them back.

It also prints the scene's player_barriers and the way up, which the scene
files and camp_tree_walk_test repeat.

The camp: a disc of ground 18 m in radius with a giant tree on it. A road goes
clockwise up a bank along the rim from the east, then up a vine round the
trunk, 1.75 turns in all, to a platform 16.74 m up in the north-west. The tent
stands in a hollow of the trunk that opens north-east. x is east, z is north.
"""
import json
import math
import os
import sys

import bpy
import numpy as np

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
COLLISION = os.path.join(ROOT, 'game_server/gameplay_catalog/mesh_assets/raw/initial_camp_collision.obj')

# Everything below is laid out with the ground at 0.5 and written 0.5 lower.
GROUND = 0.5
RADIUS = 18.0
TRUNK = (2.0, -6.6)
TRUNK_A, TRUNK_B = 7.4, 6.2
TURNS, DECK, BANK_RISE = 1.75, GROUND + 16.74, 4.0
ROAD_RADIUS, ROAD_HALF, VINE_HALF, PLATFORM = 14.9, 2.0, 1.6, 3.0
START = math.atan2(2.3, 14.4)
JOIN = math.atan2(-7.616, -13.05)
TENT, HOLLOW = (3.84, -3.03), math.radians(75.7)
TRUNK_TOP = 66.0
# Taller than anyone gets from the platform.
WALLS, WALL_BOTTOM, WALL_TOP, WALL_INNER = 36, -1.0, 30.0, 17.05


# ---------- the way up

def about_trunk(x, z):
    return math.atan2(z - TRUNK[1], x - TRUNK[0]), math.hypot(x - TRUNK[0], z - TRUNK[1])


def road_inside(t):
    """From the trunk's axis along t to the road's inner edge."""
    b = TRUNK[0] * math.cos(t) + TRUNK[1] * math.sin(t)
    return -b + math.sqrt(b * b - (TRUNK[0] ** 2 + TRUNK[1] ** 2) + (ROAD_RADIUS - ROAD_HALF) ** 2)


def trunk_radius(t):
    a = TRUNK_A * TRUNK_B / math.hypot(TRUNK_B * math.cos(t), TRUNK_A * math.sin(t))
    b = road_inside(t)
    u = max(0, min(1, .5 + .5 * (b - a) / .6))
    return b * (1 - u) + a * u - .6 * u * (1 - u)


def smooth(u):
    u = max(0, min(1, u))
    return u * u * (3 - 2 * u)


def lengths(path):
    out = [0]
    for a, b in zip(path, path[1:]):
        out.append(out[-1] + math.dist(a, b))
    return out


BANK = [(ROAD_RADIUS * math.cos(START + (JOIN - START) * i / 160),
         ROAD_RADIUS * math.sin(START + (JOIN - START) * i / 160)) for i in range(161)]
bank_l = lengths(BANK)
BANK_H = [GROUND + BANK_RISE * (l / bank_l[-1] + 0.028 * math.sin(6 * math.pi * l / bank_l[-1])) for l in bank_l]
bank_top = BANK_H[-1]

end = BANK[-1]
_d = math.dist(end, BANK[-2])
ahead = ((end[0] - BANK[-2][0]) / _d, (end[1] - BANK[-2][1]) / _d)
start_angle = about_trunk(*BANK[0])[0]


def vine_line():
    a0, r0 = about_trunk(*end)
    while a0 > start_angle:
        a0 -= 2 * math.pi
    last = start_angle - TURNS * 2 * math.pi
    line = []
    for i in range(401):
        a = a0 + (last - a0) * i / 400
        r = r0 + (trunk_radius(a) + 0.15 + VINE_HALF - r0) * smooth((a0 - a) / math.radians(85))
        r += (trunk_radius(last) + 2.7 - r) * smooth(1 - (a - last) / math.radians(35))
        line.append((TRUNK[0] + r * math.cos(a), TRUNK[1] + r * math.sin(a)))
    # Off the bank along its own line, then onto the vine's.
    k = next(i for i, p in enumerate(line) if math.dist(p, end) > 5.0)
    a, b = end, line[k]
    tx, tz = line[k + 1][0] - line[k - 1][0], line[k + 1][1] - line[k - 1][1]
    tl = math.hypot(tx, tz)

    def ease(u, i):
        t = (tx / tl, tz / tl)[i]
        return (a[i] * (2 * u ** 3 - 3 * u * u + 1) + ahead[i] * 4.5 * (u ** 3 - 2 * u * u + u) +
                b[i] * (3 * u * u - 2 * u ** 3) + t * 4.5 * (u ** 3 - u * u))
    line = ([(end[0] + ahead[0] * t, end[1] + ahead[1] * t) for t in (-1.8, -1.2, -.6, 0)] +
            [(ease(i / 24, 0), ease(i / 24, 1)) for i in range(1, 24)] + line[k:])
    c, p = line[-1], line[-2]
    d = math.dist(c, p)
    return line + [(c[0] + (c[0] - p[0]) / d * .15 * i, c[1] + (c[1] - p[1]) / d * .15 * i) for i in range(1, 21)], c


VINE, MIDDLE = vine_line()
vine_l = lengths(VINE)
vine_end = vine_l[-1] - 6.2
VINE_H = [bank_top + .03 + (DECK - bank_top - .03) * min(1, max(0, (l - 2.6) / (vine_end - 2.6))) for l in vine_l]


def vine_half(p, l):
    disc = math.sqrt(max(0, PLATFORM ** 2 - math.dist(p, MIDDLE) ** 2))
    return disc if l >= vine_l[-1] - 3 else max(VINE_HALF, disc if l > vine_l[-1] - 8 else 0)


VINE_W = [vine_half(p, l) for p, l in zip(VINE, vine_l)]
VINE_W[-1] = 0.05


def unwound(t):
    """Angle about the trunk, clockwise from the start of the road."""
    return (start_angle - t) % (2 * math.pi)


BANK_A = [unwound(about_trunk(*p)[0]) for p in BANK]
BANK_A[0] = 0


# ---------- noise and fields

def noise(x, z, scale, seed):
    g = np.random.default_rng(seed).random((64, 64))
    u, v = x / scale, z / scale
    i, j = np.floor(u).astype(int), np.floor(v).astype(int)
    fu, fv = u - i, v - j
    fu, fv = fu * fu * (3 - 2 * fu), fv * fv * (3 - 2 * fv)

    def at(a, b):
        return g[a % 64, b % 64]
    return ((at(i, j) * (1 - fu) + at(i + 1, j) * fu) * (1 - fv) +
            (at(i, j + 1) * (1 - fu) + at(i + 1, j + 1) * fu) * fv - .5)


def nearest(x, z, path, values):
    best, out = np.full(x.shape, 1e9), np.zeros(x.shape)
    for (px, pz), value in zip(path, values):
        d = np.hypot(x - px, z - pz)
        near = d < best
        best[near], out[near] = d[near], value
    return best, out


def ground_height(x, z):
    ground = GROUND + 0.06 * noise(x, z, 2.1, 2)
    path = BANK + [(end[0] + ahead[0] * t, end[1] + ahead[1] * t) for t in (.6, 1.2)]
    d, h = nearest(x, z, path, BANK_H + [4.5, 4.5])
    bank = h - np.maximum(0, d - ROAD_HALF - .05 + .5 * noise(x, z, 1.7, 7)) * 1.5 + .05 * noise(x, z, 1.3, 8)
    # Filled in from the road to the trunk, and sloped off past its end.
    a = (start_angle - np.arctan2(z - TRUNK[1], x - TRUNK[0])) % (2 * math.pi)
    past = np.where(a > BANK_A[-1], (a - BANK_A[-1]) * np.hypot(x - TRUNK[0], z - TRUNK[1]), 0)
    fill = (np.interp(a, BANK_A, BANK_H) - np.maximum(0, past - 1 + .7 * noise(x, z, 1.9, 7)) * 1.5 +
            .05 * noise(x, z, 1.3, 8))
    fill = np.where((np.hypot(x, z) < ROAD_RADIUS) & (a < BANK_A[-1] + 1.2), fill, -99)
    return np.maximum(np.maximum(ground, np.where(d < 9, bank, -99)), fill)


def smin(a, b, k):
    t = np.clip(.5 + .5 * (b - a) / k, 0, 1)
    return b * (1 - t) + a * t - k * t * (1 - t)


# ---------- meshes: (V, F), cross(b - a, c - a) points out

def face_normals(V, F):
    return np.cross(V[F[:, 1]] - V[F[:, 0]], V[F[:, 2]] - V[F[:, 0]])


def smooth_normals(V, F):
    n, f = np.zeros_like(V), face_normals(V, F)
    for k in range(3):
        np.add.at(n, F[:, k], f)
    return n / (np.linalg.norm(n, axis=1, keepdims=True) + 1e-12)


def ground_mesh(cell):
    """A square grid, and a strip from its stepped outline to the round rim."""
    n = int(RADIUS / cell) + 1
    ids, points = {}, []

    def vertex(i, j):
        if (i, j) not in ids:
            ids[i, j] = len(points)
            points.append((i * cell, j * cell))
        return ids[i, j]
    F, open_edges = [], {}
    for i in range(-n, n):
        for j in range(-n, n):
            corners = [(i, j), (i, j + 1), (i + 1, j + 1), (i + 1, j)]
            if max(math.hypot(a, b) for a, b in corners) * cell > RADIUS - .5:
                continue
            q = [vertex(*c) for c in corners]
            F += [(q[0], q[1], q[2]), (q[0], q[2], q[3])]
            for a, b in zip(q, q[1:] + q[:1]):
                if open_edges.pop((b, a), None) is None:
                    open_edges[a, b] = True
    rim = {}
    for a, _ in open_edges:
        x, z = points[a]
        t = math.atan2(z, x)
        r = RADIUS - .16 * (1 + math.sin(t * 7 + 1)) - .09 * (1 + math.sin(t * 17 + 2))
        rim[a] = len(points)
        points.append((r * math.cos(t), r * math.sin(t)))
    for a, b in open_edges:
        F += [(a, rim[a], rim[b]), (a, rim[b], b)]
    x, z = np.array(points).T
    V = np.stack([x, ground_height(x, z), z], 1)
    F = np.array(F)
    n = face_normals(V, F)
    F = np.where(n[:, 1:2] < 0, F[:, [0, 2, 1]], F)
    return V, F


def road_mesh(step):
    """The vine road and the platform, with a rounded-in underside."""
    n = len(VINE)
    rows = [i for i in range(n - 1) if i % step == 0 or (i > n - 22 and i % 2 == 0)] + [n - 1]
    V, F = [], []
    for i in rows:
        a, b = VINE[max(0, i - 1)], VINE[min(n - 1, i + 1)]
        d = math.dist(a, b)
        nx, nz = (b[1] - a[1]) / d, -(b[0] - a[0]) / d
        (x, z), h, w = VINE[i], VINE_H[i], VINE_W[i]
        V += [(x + nx * w, h, z + nz * w), (x - nx * w, h, z - nz * w),
              (x - nx * w * .8, h - .8, z - nz * w * .8), (x + nx * w * .8, h - .8, z + nz * w * .8)]

    def quad(a, b, c, d):
        F.extend([(a, b, c), (a, c, d)])
    for j in range(len(rows) - 1):
        for s in range(4):
            a, b = 4 * j + s, 4 * j + (s + 1) % 4
            quad(a, b, b + 4, a + 4)
    quad(3, 2, 1, 0)
    a = 4 * (len(rows) - 1)
    quad(a, a + 1, a + 2, a + 3)
    V, F = np.array(V), np.array(F)
    o = V.mean(0)
    volume = np.einsum('ij,ij->i', V[F[:, 0]] - o, np.cross(V[F[:, 1]] - o, V[F[:, 2]] - o)).sum()
    return V, (F if volume > 0 else F[:, [0, 2, 1]])


def tube(points, radii, sides):
    """Its uv.x is metres round it; the first side's corners are there twice."""
    points = np.array(points, float)
    V, N, F, U = [], [], [], []
    for i, p in enumerate(points):
        t = points[min(i + 1, len(points) - 1)] - points[max(i - 1, 0)]
        u = np.cross(t / np.linalg.norm(t), [0, 1, .01])
        u /= np.linalg.norm(u)
        w = np.cross(u, t / np.linalg.norm(t))
        for k in range(sides + 1):
            a = 2 * math.pi * k / sides
            N.append(u * math.cos(a) + w * math.sin(a))
            V.append(p + N[-1] * radii[i])
            U.append((a * radii[i], 0))
    row = sides + 1
    for i in range(len(points) - 1):
        for a in range(i * row, i * row + sides):
            F += [(a, a + row, a + row + 1), (a, a + row + 1, a + 1)]
    V, N, F = np.array(V), np.array(N), np.array(F)
    if face_normals(V, F[:1])[0] @ N[F[0, 0]] < 0:
        F = F[:, [0, 2, 1]]
    return V, F, N, np.array(U)


def bezier(a, b, c, d, n=16):
    t = np.linspace(0, 1, n)[:, None]
    a, b, c, d = map(np.array, (a, b, c, d))
    return a * (1 - t) ** 3 + 3 * b * t * (1 - t) ** 2 + 3 * c * t * t * (1 - t) + d * t ** 3


def join(meshes):
    F, o = [], 0
    for mesh in meshes:
        F.append(mesh[1] + o)
        o += len(mesh[0])
    return [np.concatenate(F) if i == 1 else np.concatenate([mesh[i] for mesh in meshes]) for i in range(len(meshes[0]))]


def on_vine(l):
    i = int(np.searchsorted(vine_l, min(l, vine_l[-1] - .1)))
    p = VINE[i]
    return p, VINE_H[i], math.atan2(p[1] - TRUNK[1], p[0] - TRUNK[0])


def vines():
    """Roots under the bridge, struts under the coil and two long vines.

    Also the roots' spines, for the trunk to swell round where they leave it."""
    out, spines = [], []
    cx, cz = TRUNK

    def at(r, t, y):
        return cx + r * math.cos(t), y, cz + r * math.sin(t)

    def root(points, radii):
        out.append(tube(points, radii, 9))
        spines.append([(*points[i], radii[i] * 1.12 * (1.25 - .45 * i / 10)) for i in range(0, 11, 2)])
    for l, rad in ((3.5, .75), (8.5, .65), (13.5, .6), (18, .5)):
        p, h, t = on_vine(l)
        h, r, inside = h - .75, math.dist(p, TRUNK), trunk_radius(t) - 1.6
        a = at(inside, t + .25, 2.6 + l * .13)
        m = at((inside + r) * .45, t + .15, 0)
        root(bezier(a, (m[0], a[1] + 1.5, m[2]), (p[0] * .8 + m[0] * .2, h - 1, p[1] * .8 + m[2] * .2), (p[0], h, p[1])),
             np.linspace(rad * 1.25, rad * .7, 16))
    for l in np.arange(24, vine_end, 5.5):
        p, h, t = on_vine(l)
        h, r = h - .7, trunk_radius(t) - .2
        root(bezier(at(r - 1.3, t + .12, h - 3.4), at(r + .5, t + .1, h - 2.2), (p[0], h - 1.3, p[1]),
                    (p[0] + .5 * math.cos(t), h, p[1] + .5 * math.sin(t))), np.linspace(.42, .22, 16))
    for off, rad, dy in ((0, .5, -1.15), (.5, .32, -1.7)):
        points, radii = [], []
        for l in np.arange(16, vine_end + 1, .8):
            _, h, t = on_vine(l)
            r = trunk_radius(t) * (1 - .0036 * max(0, h - 7)) + .02 + .12 * math.sin(l * .7 + off * 9)
            points.append(at(r, t, h + dy + .35 * math.sin(l * .45 + off * 7)))
            radii.append(rad * (.8 + .2 * math.sin(l * .9)))
        out.append(tube(points, radii, 8))
    return out, spines


def flutes(a):
    return .16 * np.sin(a * 9 + 1) + .09 * np.sin(a * 21 + 2) + .05 * np.sin(a * 37)


def trunk_field(spines, h=.16):
    """Signed distance, about, to the trunk with its roots and hollow."""
    rng = np.random.default_rng(5)
    lo = np.array([TRUNK[0] - 15.5, -1.2, TRUNK[1] - 11])
    dim = ((np.array([TRUNK[0] + 14, 25, TRUNK[1] + 15]) - lo) / h).astype(int)
    gx, gy, gz = (lo[i] + h * np.arange(dim[i]) for i in range(3))
    x2, z2 = np.meshgrid(gx, gz, indexing='ij')
    a, r = np.arctan2(z2 - TRUNK[1], x2 - TRUNK[0]), np.hypot(x2 - TRUNK[0], z2 - TRUNK[1])
    turn = np.linspace(-math.pi, math.pi, 1441)
    base = np.interp(a, turn, [trunk_radius(t) for t in turn])
    round_ = (start_angle - a) % (2 * math.pi)
    rise = np.where(round_ < BANK_A[-1], np.interp(round_, BANK_A, BANK_H) - GROUND, 0)
    f = np.empty(tuple(dim), np.float32)
    for j, y in enumerate(gy):
        k = np.clip(1 - (y - .5 - rise) / 4.5, 0, 1)
        f[:, j, :] = (r - (base * (1 + .22 * k * k) + flutes(a) * (1 + 1.6 * k) - .012 * max(0, y - 6) * base * .3)) * .9

    roots = []
    for deg, ln, rad in ((118, 5.5, 1.0), (134, 7.5, 1.1), (154, 8.0, 1.2), (174, 6.5, 1.05), (200, 5.5, 1.0),
                         (226, 3.5, .9), (262, 2.0, .8), (300, 2.0, .8), (332, 3.2, .9), (4, 4.0, 1.0), (30, 4.0, .95)):
        t = math.radians(deg)
        r0, w, line = trunk_radius(t) - 1, rng.uniform(-1, 1), []
        for u in np.linspace(0, 1, 15):
            d, aa = r0 + (ln + 1) * u, t + .12 * w * math.sin(u * 5 + w * 3) + .10 * w * u
            px, pz = TRUNK[0] + d * math.cos(aa), TRUNK[1] + d * math.sin(aa)
            q = unwound(math.atan2(pz - TRUNK[1], px - TRUNK[0]))
            up = float(np.interp(q, BANK_A, BANK_H)) - GROUND if q < BANK_A[-1] else 0
            line.append((px, .35 + 3.6 * (1 - u) ** 2.6 + .5 * math.sin(u * 9 + w) * u * (1 - u) + up, pz,
                         rad * (1 - u) ** .75 + .16))
        roots.append(line)
        if ln > 5:
            p, t2 = line[8], t + .45 * (1 if w > 0 else -1)
            roots.append([(p[0] + u * 3 * math.cos(t2), p[1] - .1 * u, p[2] + u * 3 * math.sin(t2),
                           p[3] * .8 * (1 - u) + .12) for u in np.linspace(0, 1, 8)])
    grid = np.meshgrid(gx, gy, gz, indexing='ij')
    near = np.full(tuple(dim), 9.0, np.float32)
    for line in roots + spines:
        for p, q in zip(line, line[1:]):
            box = tuple(slice(max(0, int((min(p[i], q[i]) - p[3] - 1.6 - lo[i]) / h)),
                              max(1, int((max(p[i], q[i]) + p[3] + 1.6 - lo[i]) / h))) for i in range(3))
            x, y, z = (g[box] for g in grid)
            d = np.array(q[:3]) - p[:3]
            t = np.clip(((x - p[0]) * d[0] + (y - p[1]) * d[1] + (z - p[2]) * d[2]) / (d @ d), 0, 1)
            dist = np.sqrt((x - p[0] - d[0] * t) ** 2 + (y - p[1] - d[1] * t) ** 2 + (z - p[2] - d[2] * t) ** 2)
            near[box] = np.minimum(near[box], dist - (p[3] + (q[3] - p[3]) * t))
    f = smin(f, near, 1.1)

    # The hollow: u goes out of it, v across.
    c, s = math.cos(HOLLOW), math.sin(HOLLOW)
    u = (grid[0] - TENT[0]) * c + (grid[2] - TENT[1]) * s
    v = -(grid[0] - TENT[0]) * s + (grid[2] - TENT[1]) * c
    y = grid[1]
    wobble = .12 * np.sin(y * 2.3 + v) + .08 * np.sin(v * 3.1 + 1)
    arch = (np.where(y > 2.55, np.hypot(v, (y - 2.55) * 1.22), np.abs(v)) - 2.8 - .15 * np.clip(u - 1.5, 0, 3) + wobble)
    room = np.hypot(np.hypot(u, v), np.maximum(0, y - 2.3) * 1.15) - 2.85 + wobble
    hollow = smin(np.maximum(arch, -(u + .2)), room, .5)
    lip = np.hypot(arch - .18, np.maximum(0, np.abs(f) - .15)) - .33
    f = np.maximum(smin(f, np.where(u > 0, lip, 9), .35), -hollow)

    # Nothing in the way of whoever walks up.
    def clear(path, heights, half, up):
        d, at = nearest(x2, z2, path, heights)
        at = at[:, None, :]
        block = np.maximum(d[:, None, :] - half, np.maximum(at + .02 - gy[None, :, None], gy[None, :, None] - at - up))
        np.maximum(f, -block, out=f)
    clear(BANK[::2], BANK_H[::2], 1.95, 3.6)
    half = int(np.searchsorted(vine_l, 30))
    for part in (slice(0, half, 4), slice(half, None, 4)):
        clear(VINE[part], VINE_H[part], 1.75, 3.4)
    return f, lo, h


def surface(f, lo, h):
    """Surface nets."""
    dim = np.array(f.shape)
    cells = tuple(dim - 1)
    total, count = np.zeros(cells + (3,), np.float32), np.zeros(cells, np.float32)

    def corner(o):
        return tuple(slice(1, None) if k else slice(0, -1) for k in o)
    for a in ((i, j, k) for i in (0, 1) for j in (0, 1) for k in (0, 1)):
        for axis in range(3):
            if a[axis]:
                continue
            b = tuple(1 if i == axis else a[i] for i in range(3))
            fa, fb = f[corner(a)], f[corner(b)]
            cut = (fa < 0) != (fb < 0)
            t = np.where(cut, fa / np.where(cut, fa - fb, 1), 0)
            for i in range(3):
                total[..., i] += np.where(cut, a[i] + (t if i == axis else 0), 0)
            count += cut
    used = count > 0
    ids = np.full(cells, -1)
    ids[used] = np.arange(used.sum())
    V = lo + h * (np.argwhere(used) + total[used] / count[used][:, None])
    faces = []
    for axis in range(3):
        o1, o2 = [i for i in range(3) if i != axis]
        a = f[tuple(slice(0, -1) if i == axis else slice(1, -1) for i in range(3))]
        b = f[tuple(slice(1, None) if i == axis else slice(1, -1) for i in range(3))]
        for sign, cut in enumerate(((a < 0) & (b >= 0), (a >= 0) & (b < 0))):
            e = np.argwhere(cut)
            e[:, o1] += 1
            e[:, o2] += 1

            def at(d1, d2):
                q = e.copy()
                q[:, o1] -= d1
                q[:, o2] -= d2
                return ids[q[:, 0], q[:, 1], q[:, 2]]
            q = [at(1, 1), at(0, 1), at(0, 0), at(1, 0)]
            if (sign == 1) != (axis == 1):
                q = q[::-1]
            faces += [np.stack(q[:3], 1), np.stack([q[0], q[2], q[3]], 1)]
    F = np.concatenate(faces)
    return V, F[(F >= 0).all(1)]


def trunk_above():
    """The trunk past the field's top, by the same formula."""
    sides, ys = 111, np.linspace(24.3, TRUNK_TOP, 12)
    a = np.linspace(-math.pi, math.pi, sides + 1)[:-1]
    r = np.array([trunk_radius(t) for t in a])
    V = np.concatenate([np.stack([TRUNK[0] + (r * (1 - .0036 * (y - 6)) + flutes(a)) * np.cos(a), np.full(sides, y),
                                  TRUNK[1] + (r * (1 - .0036 * (y - 6)) + flutes(a)) * np.sin(a)], 1) for y in ys])
    F = []
    for i in range(len(ys) - 1):
        for k in range(sides):
            p, q = i * sides + k, i * sides + (k + 1) % sides
            F += [(p, p + sides, q + sides), (p, q + sides, q)]
    return V, np.array(F)


def reduced(V, F, triangles):
    mesh = bpy.data.meshes.new('m')
    mesh.from_pydata(V.tolist(), [], F.tolist())
    thing = bpy.data.objects.new('m', mesh)
    bpy.context.scene.collection.objects.link(thing)
    modifier = thing.modifiers.new('d', 'DECIMATE')
    modifier.ratio = min(1, triangles / len(F))
    done = thing.evaluated_get(bpy.context.evaluated_depsgraph_get()).to_mesh()
    done.calc_loop_triangles()
    V = np.array([v.co for v in done.vertices])
    F = np.array([t.vertices for t in done.loop_triangles])
    bpy.data.objects.remove(thing)
    return V, F


def field_normals(V, f, lo, h):
    at = (V - lo) / h
    i = np.clip(np.floor(at).astype(int), 1, np.array(f.shape) - 3)
    t = np.clip(at - i, 0, 1)
    out = np.zeros_like(V)
    for corner in ((a, b, c) for a in (0, 1) for b in (0, 1) for c in (0, 1)):
        w = np.prod(np.where(np.array(corner), t, 1 - t), axis=1)
        q = i + np.array(corner)
        for axis in range(3):
            step = np.eye(3, dtype=int)[axis]
            out[:, axis] += w * (f[tuple((q + step).T)] - f[tuple((q - step).T)])
    return out / (np.linalg.norm(out, axis=1, keepdims=True) + 1e-9)


def write(path, note, V, F, N=None, UV=None, mirror=False):
    sx = -1 if mirror else 1
    with open(path, 'w') as out:
        out.write('# Written by tools/camp/build_camp.py of the kernel repository.\n' + note + 'o ' +
                  os.path.basename(path)[:-4] + '\n')
        for v in V:
            out.write('v %.3f %.3f %.3f\n' % (v[0] * sx, v[1] - GROUND, v[2]))
        for u in UV if UV is not None else ():
            out.write('vt %.3f %.3f\n' % tuple(u))
        for n in N if N is not None else ():
            out.write('vn %.2f %.2f %.2f\n' % (n[0] * sx, n[1], n[2]))
        for a, b, c in F + 1:
            face = (a, c, b) if mirror else (a, b, c)
            out.write('f ' + ' '.join(str(i) if N is None else '%d/%s/%d' % (i, i if UV is not None else '', i)
                                      for i in face) + '\n')
    print('%-28s %6d vertices %6d triangles' % (os.path.basename(path), len(V), len(F)))


def worn(V):
    """How trodden the ground is: the road, the yard and the paths to what stands there."""
    x, z = V[:, 0], V[:, 2]

    def segment(a, b):
        ax, az, dx, dz = a[0], a[1], b[0] - a[0], b[1] - a[1]
        t = np.clip(((x - ax) * dx + (z - az) * dz) / (dx * dx + dz * dz), 0, 1)
        return np.hypot(x - ax - dx * t, z - az - dz * t)
    road = nearest(x, z, BANK, BANK_H)[0]
    yard = np.hypot(x - 5, z - 2.2) / 2.6
    for p in (segment((5, 3), (2.35, 14)), segment((5, 3), (13.5, 7)), segment((4, 4), (-11.5, 8.6)),
              np.hypot(x - TENT[0], z - TENT[1]) / 2.75):
        yard = np.minimum(yard, p)
    return np.clip(1.25 - np.minimum(road / 1.7, yard), 0, 1)


def lamps(meshes):
    """Warm lanterns in the camp and small ones up the road, each on a stem."""
    warm, cool, out = (1.0, .49, .16), (.17, 1.0, .83), []

    def stem(foot, p, bend, r):
        foot, p = np.array(foot, float), np.array(p, float)
        top = p + [0, .12, 0]
        meshes.append(tube(bezier(foot, foot + [0, (top[1] - foot[1]) * .7, 0], top + np.array(bend) + [0, .35, 0], top, 9),
                           np.linspace(r, r * .5, 9), 6))

    def lamp(p, colour, power, reach):
        out.append(dict(x=round(p[0], 3), y=round(p[1] - GROUND, 3), z=round(p[2], 3), r=colour[0], g=colour[1],
                        b=colour[2], power=power, reach=reach))
    for p, foot in (((.9, 2.7, 1.2), (.3, 1.4)), ((7.9, 2.7, .1), (8.5, .3)), ((-12.2, 2.7, 7.9), (-12.7, 7.6)),
                    ((-12.6, 2.7, 1.3), (-13.1, 1.6))):
        stem((foot[0], .4, foot[1]), p, ((foot[0] - p[0]) * .3, 0, (foot[1] - p[2]) * .3), .07)
        lamp(p, warm, 2.4, 7.0)
    lamp((4.6, 4.45, .2), warm, 4.5, 9.0)
    meshes.append(tube([(4.4, 5.9, -.6), (4.5, 5.2, -.1), (4.6, 4.55, .2)], [.05, .04, .03], 5))
    # Every 13 m, on the outer edge.
    path = [(p, h, ROAD_HALF * .9) for p, h in zip(BANK, BANK_H)] + [(p, h, VINE_HALF * .92) for p, h in zip(VINE, VINE_H)]
    done, due = 0, 6
    for (a, _, _), (b, h, half) in zip(path, path[1:]):
        step = math.dist(a, b)
        done += step
        if done < due or step < 1e-6:
            continue
        due += 13
        nx, nz = -(b[1] - a[1]) / step, (b[0] - a[0]) / step
        x, z = b[0] + nx * half, b[1] + nz * half
        stem((x, h - .1, z), (x - nx * .1, h + .75, z - nz * .1), (nx * .1, 0, nz * .1), .05)
        lamp((x - nx * .1, h + .75, z - nz * .1), cool, 1.3, 6.0)
    return out


def main():
    look = None
    args = sys.argv[sys.argv.index('--') + 1:] if '--' in sys.argv else []
    if args[:1] == ['--look']:
        look = args[1]
    tubes, spines = vines()
    f, lo, h = trunk_field(spines)
    V, F = surface(f, lo, h)
    outward = np.einsum('ij,ij->i', face_normals(V, F), field_normals(V, f, lo, h)[F[:, 0]])
    print('trunk faces outward: %.4f' % (outward > 0).mean())
    # What lies under the ground is never met.
    under = ground_height(V[:, 0], V[:, 2]) - .35
    inside = np.hypot(V[:, 0], V[:, 2]) < RADIUS
    buried = np.where(inside, V[:, 1] < under, V[:, 1] < GROUND - 1)
    F = F[~buried[F].all(1) & (V[F][:, :, 1].max(1) < 24.6)]
    ids = np.unique(F)
    F, V = np.searchsorted(ids, F), V[ids]

    ground, road, above = ground_mesh(.4), road_mesh(3), trunk_above()
    block = reduced(V, F, 7000)
    cap = len(above[0]) // 12
    lid = np.concatenate([above[0][:cap], [[TRUNK[0], 24.3, TRUNK[1]]]])
    lid_faces = np.array([(k, cap, (k + 1) % cap) for k in range(cap)])
    if face_normals(lid, lid_faces[:1])[0, 1] < 0:
        lid_faces = lid_faces[:, [0, 2, 1]]
    V_all, F_all, o = [], [], 0
    for v, t in (ground_mesh(.5), road_mesh(4), block, (lid, lid_faces)):
        V_all.append(v)
        F_all.append(t + o)
        o += len(v)
    solid = np.concatenate(V_all), np.concatenate(F_all)
    write(COLLISION, "# The initial camp's collision, in the kernel's axes; cross(b - a, c - a) points out.\n", *solid)

    if look:
        shown = reduced(V, F, 26000)
        body = join([(*shown, field_normals(shown[0], f, lo, h)), (*above, smooth_normals(*above))])
        write(look + '/camp_ground.obj', '# uv.x: how trodden it is.\n', *ground, smooth_normals(*ground),
              np.stack([worn(ground[0]), np.zeros(len(ground[0]))], 1), mirror=True)
        write(look + '/camp_trunk.obj', '', *body, mirror=True)
        lights = lamps(tubes)
        write(look + '/camp_vines.obj', '# uv.x: metres round a vine.\n', *join(tubes), mirror=True)
        write(look + '/camp_road.obj', '', *road, smooth_normals(*road), mirror=True)
        with open(look + '/camp_tree.json', 'w') as out:
            json.dump(dict(collisionTriangles=len(solid[1]), trunkX=TRUNK[0], trunkZ=TRUNK[1],
                           platformX=round(MIDDLE[0], 3), platformY=DECK - GROUND, platformZ=round(MIDDLE[1], 3),
                           lamps=lights), out, indent=1)
            out.write('\n')

    print('vine %.1f m, %.1f%%; its outer edge at most %.2f m out' % (
        vine_end, 100 * (DECK - bank_top) / (vine_end - 2.6), max(math.hypot(*p) + w for p, w in zip(VINE, VINE_W))))
    print('player_barriers:')
    middle, half = WALL_INNER + .5, math.tan(math.pi / WALLS) * (WALL_INNER + 1) + .05
    for k in range(WALLS):
        t = 2 * math.pi * k / WALLS
        yaw = -(90 + math.degrees(t))
        print('  - {center: {x: %g, y: %g, z: %g}, half_extents: {x: %g, y: %g, z: 0.5}, yaw_degrees: %g}' % (
            round(middle * math.cos(t), 3), (WALL_TOP + WALL_BOTTOM) / 2, round(middle * math.sin(t), 3),
            round(half, 3), (WALL_TOP - WALL_BOTTOM) / 2, yaw + 360 if yaw < -180 else yaw))
    print('way up:')
    done, due = 0, 0
    way = [(p, y) for p, y in zip(BANK, BANK_H)] + [(p, y) for p, y in zip(VINE[4:], VINE_H[4:])]
    stop = way.index((MIDDLE, VINE_H[VINE.index(MIDDLE)]))
    for i in range(stop + 1):
        if i:
            done += math.dist(way[i - 1][0], way[i][0])
        if done >= due or i == stop:
            print('    {%.2ff, %.2ff, %.2ff},' % (way[i][0][0], way[i][1] - GROUND, way[i][0][1]))
            due = done + 3


main()
