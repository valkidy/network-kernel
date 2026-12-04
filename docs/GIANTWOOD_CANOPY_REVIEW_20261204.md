# Giantwood canopy review, 2026-12-04

User review after playing level_forest_648 (issue_20261204_085516). Four items;
item 2 is implemented (branch claude/forest-solo-216), the others are findings
and proposals awaiting the user.

## 1. Patrol walks off the canopy after turning

**Seen** (agent_timeline.csv, 08:55:05-14): one squad of 18 (templates 28 / 29
/ 31). 12 walk layer 1 (y ~45), 6 walk the ground straight below them (y ~17)
at the same velocity (-0.6, -0.67), i.e. the same formation split over two
layers. At 08:55:10.1 the 12 on the canopy turn to 2-5 m/s, mostly -x; 10 drop
28 m to the ground, 2 stay up. The 6 on the ground stop.

**Cause (code read; no AI trace exists for this run, so the state at the turn
is not confirmed):** the squad's movement knows nothing of the navmesh.

- `PatrolGroupRuntime` (patrol_group_runtime.cc ~195): a member's slot =
  cursor + its offset rotated into the heading, y = cursor's y. The agent
  steers to the slot in a straight horizontal line (`patrol_move`). A slot
  that lands past a road edge (an 8 m road under a formation wider than that)
  is walked to off the edge; a member that is already down follows its slot
  along the ground below (the 6 at y ~17).
- When the route runs out, the heading falls back to (1, 0)
  (`heading_x = 1.0f` when no waypoint is left): the whole formation turns at
  once and every slot moves. That matches "turned, then fell".
- Other straight-line moves that ignore the navmesh: kAlert with the target in
  sight (`chase_move`, up to alert_ticks = 90, 3 s at 5 m/s = 15 m),
  kSearch to the attention point, `LeashedBehavior::on_return` to the leash
  anchor, and an unreachable chase walking home to the leash anchor.
- Only kChasing checks: `walkable_line` and then `find_route`
  (agent_chaser_controller.cc `update_chase_route`).

**Can they detour along the walkable area? Yes.** The shared navmesh already
has the canopy (K5) and the chase path already has the machinery. Proposal:

1. Slots on the walkable surface: raycast on the navmesh from the cursor
   toward each slot (same tight vertical snap as `walkable_line`) and pull the
   slot back to the hit point minus the body radius. On a narrow road, the
   formation squeezes into a column; on the ground, nothing changes.
2. Members steer to their slot by route when the straight line is not
   walkable (reuse `update_chase_route` / `chase_route_move` with the slot as
   the goal).
3. At the route's end, keep the last leg's heading instead of (1, 0).
4. Alert, Search, and leash return go through the same check as Chasing.

Cost: one raycast per member per tick (or only when the slot moves), plus a
route query when blocked. These are the same queries Chasing already makes.

## 3. Root flare ring

The flare is a straight Jolt cylinder of 1.35 r around each non-entrance
trunk, from 3 m below the ground to 6 m above it
(terrain_canopy_geometry.cc:429). Navmesh: cylinder triangles are never
walkable, and the ground under the flare is blocked. The visible ring is the
Unity tree module's drawing of `flare_radius` / `flare_top_y`.

**Can it be rounded into a slope? Yes.** Jolt 5.6 (our version) has
`TaperedCylinderShape`. A frustum from 1.35 r at the ground to r at height h:

- walkable (slope <= 50 deg, every unit's max): h <= 0.35 r x tan 50 = 0.42 r
  (r 4 m: 1.7 m; r 10 m: 4.2 m);
- or steeper than 50 deg: a bevel that looks like roots but still is not
  walked on, and that units slide off instead of being stopped by a step.

Touch points: `StaticCylinder` gains a bottom radius (int mm, so the geometry
golden and static_extras_hash change), physics builds a tapered shape, the
navmesh rasterizes the frustum (walkable if under the slope cap), and the
blocked mask shrinks to the trunk when the flare becomes walkable. The canopy
trunk API struct (`flare_radius` / `flare_top_y`) and the Unity tree module
must draw the same shape: a client/server pair (ABI or struct change, the
user's package). Open question for the user: walkable or steep bevel, and
whether only the look or also the collision should change.

## 4. Spiral length vs. play time (recorded, rough estimate)

Targets (user): longest level 40-50 min; missions make the player go up and
down 3-5 round trips.

Facts from the current defaults: spiral grade 13%, trunk 10 m + 6 m ring band
(walk radius ~13 m, ~82 m per turn, 10.6 m rise per turn); layers 24 / 38 m;
player 5 m/s.

- A spiral's walk length = rise / grade, **independent of its radius**.
  Ground -> layer 1 (24 m): 185 m, ~37 s (2.3 turns; 2.6-3 with the local
  ground). Layer 1 -> 2 (14 m): 108 m, ~22 s. Ground -> layer 2: ~60 s one
  way, ~2 min there and back.
- 3-5 round trips: 6-10 min on spirals alone (layer 2 each time) or 4-6 min
  (layer 1 only). That is 10-25% of a 45 min level, before the walk on roads to
  reach a way-up.
- If vertical travel should be ~10% of play (an assumption to pick, not a
  measurement): <= ~1 min per round trip -> <= ~30 s per climb -> <= ~150 m of
  spiral -> at 13% only ~19 m of rise. Layer 1 must stay >= ~24 m (road
  underside >= 21 m over the giant), so the levers are:
  - steeper spirals: 20% gives 24 m in 120 m (24 s); turns fall to ~1.5;
  - layer 2 only where a mission needs it, not one spiral layer per trip;
  - "too many turns" (dizziness) is the radius, "too long" is the grade: a
    bigger ring radius cuts turns without changing time.
- Upper road density: one trip of 8-15 min with ~1/3 walking is ~3-5 min of
  walking (0.9-1.5 km). Mission points up top should sit ~150-400 m of road
  from a way-up; a canopy network that reaches every corner of the forest is
  more road than 3-5 trips use. Fewer, longer roads with dead-end destinations
  fit better than a dense mesh.

Next step when this is picked up: decide the vertical-time share, then the
spiral grade (and whether layer 2 stays a standard layer), and the target
road length per layer for a 648 m forest.
