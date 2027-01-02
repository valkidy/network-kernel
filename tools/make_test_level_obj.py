#!/usr/bin/env python3
"""Generates the test level's ground and walls (scene 18, level_test).

A flat 108 x 108 m floor at y 0, centred on the origin: six by six copies of the
client's 18 m calibration floor. A solid wall stands round it, outside the floor,
and a few obstacles on its east side, all of which stop players, enemies and
projectiles alike (map_edge_barrier and player_barriers stop players only).

The ground is left out under every box, so the navmesh has no walkable floor
inside one. Nothing is thick enough to keep a walkable top: Recast takes 0.6 m
(agent_radius) off every edge.

Regenerate with:
  python3 tools/make_test_level_obj.py \
      game_server/gameplay_catalog/mesh_assets/raw/test_level_collision.obj
"""

import sys

HALF = 54.0
WALL = 1.0
WALL_HEIGHT = 4.0
CELL = 6.0

# (x0, z0, x1, z1, height)
BOXES = [
    # The wall, a ring just outside the floor.
    (-HALF - WALL, -HALF - WALL, HALF + WALL, -HALF, WALL_HEIGHT),
    (-HALF - WALL, HALF, HALF + WALL, HALF + WALL, WALL_HEIGHT),
    (-HALF - WALL, -HALF, -HALF, HALF, WALL_HEIGHT),
    (HALF, -HALF, HALF + WALL, HALF, WALL_HEIGHT),
]
# Pillars, 1.2 m square.
for px, pz in ((34.0, 2.0), (42.0, 10.0), (34.0, 18.0), (42.0, 26.0)):
    BOXES.append((px - 0.6, pz - 0.6, px + 0.6, pz + 0.6, 4.0))
# A chest-high wall to shoot over and hide behind, and a tall one to lose sight
# behind.
BOXES.append((30.0, -16.5, 42.0, -15.5, 1.2))
BOXES.append((36.0, 38.0, 46.0, 39.0, 4.0))


def main(path):
    vertices = {}
    faces = []

    def vertex(x, y, z):
        return vertices.setdefault((round(x, 3), round(y, 3), round(z, 3)), len(vertices) + 1)

    def quad(a, b, c, d):
        ids = [vertex(*p) for p in (a, b, c, d)]
        faces.append((ids[0], ids[1], ids[2]))
        faces.append((ids[0], ids[2], ids[3]))

    cuts = [set(), set()]
    steps = int(2 * HALF / CELL)
    for axis in (0, 1):
        cuts[axis].update(-HALF + CELL * i for i in range(steps + 1))
        for box in BOXES:
            cuts[axis].update(v for v in (box[axis], box[axis + 2]) if -HALF < v < HALF)
    xs, zs = (sorted(c) for c in cuts)
    for x0, x1 in zip(xs, xs[1:]):
        for z0, z1 in zip(zs, zs[1:]):
            mx, mz = (x0 + x1) / 2, (z0 + z1) / 2
            if any(b[0] < mx < b[2] and b[1] < mz < b[3] for b in BOXES):
                continue
            quad((x0, 0, z0), (x0, 0, z1), (x1, 0, z1), (x1, 0, z0))

    for x0, z0, x1, z1, h in BOXES:
        quad((x0, h, z0), (x0, h, z1), (x1, h, z1), (x1, h, z0))
        quad((x0, 0, z0), (x0, h, z0), (x1, h, z0), (x1, 0, z0))
        quad((x1, 0, z1), (x1, h, z1), (x0, h, z1), (x0, 0, z1))
        quad((x0, 0, z1), (x0, h, z1), (x0, h, z0), (x0, 0, z0))
        quad((x1, 0, z0), (x1, h, z0), (x1, h, z1), (x1, 0, z1))

    with open(path, "w", encoding="ascii") as out:
        out.write("# Written by tools/make_test_level_obj.py.\n")
        out.write("# The test level's floor and walls; cross(b - a, c - a) points out.\n")
        out.write("o test_level_collision\n")
        for x, y, z in vertices:
            out.write(f"v {x:.3f} {y:.3f} {z:.3f}\n")
        for a, b, c in faces:
            out.write(f"f {a} {b} {c}\n")
    print(f"{len(vertices)} vertices, {len(faces)} triangles")


if __name__ == "__main__":
    main(sys.argv[1])
