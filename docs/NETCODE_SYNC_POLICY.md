# Netcode Sync Policy

This document summarizes the runtime sync model used by the network kernel.
It follows the client-server architecture described by Gabriel Gambetta's
Fast-Paced Multiplayer series: the server owns the world, clients send inputs,
and clients hide latency with prediction and interpolation.

## Core Flow

The game runs as an authoritative client-server simulation:

```text
Clients send inputs to the server.
Server processes inputs and updates world state.
Server sends regular world snapshots to clients.
Clients predict local actions immediately.
Clients reconcile local prediction with server snapshots.
Clients interpolate known past snapshots for remote entities.
```

The server is the only authority for gameplay results:

```text
damage
hit result
death
score
authoritative entity state
```

Clients may predict presentation and local responsiveness, but they do not
decide gameplay consequences.

## Two Timelines

Clients render two timelines at the same time:

```text
Local timeline:
    the local player and local-owned predicted projectiles
    are shown near the present.

World timeline:
    remote entities are shown slightly in the past,
    using snapshot interpolation.
```

From the player's point of view:

```text
The player sees himself in the present.
The player sees other entities in the past.
```

This is intentional. It keeps local controls responsive while keeping remote
movement smooth despite network delay.

## Local Player

Local player movement uses prediction and reconciliation.

When the local player sends input:

```text
1. Client sends KernelPlayerInput to the server.
2. Client immediately simulates the input locally.
3. Server processes the input authoritatively.
4. Server snapshots include the last processed input sequence.
5. Client drops acknowledged inputs.
6. Client replays unacknowledged inputs from the authoritative state.
```

Server state is used as a correction source, not as direct local render state.

## Remote Entities

Remote entities are not predicted by this client.

They use snapshot interpolation:

```text
1. Client stores received world snapshots.
2. Client chooses a render time slightly behind the server timeline.
3. Client interpolates between known snapshots.
4. Client renders that past world state.
```

This applies to remote players, enemies, and remote projectiles that are
replicated through snapshot sections. Snapshot sections are byte-budgeted by
encoded size, not by entity count:

```text
Actor:
    player, enemy, and future AI bot render state
    entity_type identifies the actor kind
    hp/max_hp is optional and omitted actors decode as HpUnknown

ProjectileCompact:
    net_id + position + velocity + state + flags
    used for server_snapshot_only projectile render interpolation

ProjectileHybridCorrection:
    compact projectile fields + owner_peer + spawn_tick + client_action_id
    used when snapshot data corrects a predicted deterministic projectile
```

Remote deterministic projectiles may also be event-spawned and rendered by
deterministic local presentation simulation from spawn metadata. In that mode,
the reliable spawn/despawn stream owns lifecycle while compact low-frequency
projectile snapshots remain optional correction data.

### Starved actors

A snapshot is a send set, not the world. Past the budget most actors are left
out of most snapshots (measured at 80 acting agents: half of every agent's
snapshot intervals, even within 10 m), so interpolating between the two
buffered snapshots around the render time has nothing to say about them.

Remote actors are therefore drawn from their own samples:

```text
1. Find the actor's own previous and next sample anywhere in the buffer.
2. Both known:
       interpolate position, rotation and velocity across the gap;
       keep flags, hp and the action timeline from the older sample
       until the last snapshot interval before the newer one.
3. Only the previous sample known:
       carry it along its last horizontal velocity for at most 0.25 s,
       then hold. Never extrapolate vertically or while dead.
4. Only a newer sample known:
       the actor just became relevant; draw it at that sample.
```

Props and projectiles keep the pairwise result: a prop's moves are pickups and
placements, which interpolating across a gap would draw as a slide.

### Knockback anchors

While an `ImpulseLockout` stands, the authority ignores the actor's controller:
horizontal velocity carries and gravity pulls until the actor lands or the
lockout expires. The state at the end of the tick it was struck is therefore
the whole flight, and it is the tick the send set is least likely to cover.

```text
Server, the tick an impulse arms a lockout:
    ActorImpulseBatch on the reliable-event channel, relevance-filtered,
    never sent to the actor's own owner:
        position, velocity, gravity, height it was struck from,
        lockout ticks remaining.

Client:
    replay the flight with knockback_flight_position_at
        (the solver's per-tick sum, exact on every tick);
    end it with knockback_flight_ticks
        (first landing, or the lockout ceiling for a flat slide);
    re-base on any later in-flight snapshot sample and bend toward it,
        so a collision the replay cannot know is absorbed, not snapped;
    after the flight, hold where it came down until a later sample arrives.
```

An agent's own leap (`Kernel_ServerEnqueueEntityLeap`, packet schema 33) rides
the same record with `kActorImpulseFlagLeap`. The authority solved it to land on
one spot on one tick, so the record says that tick outright (`lockout_ticks` is
the ticks to the landing) and `floor_y` is the ground it lands on. The client
ends the flight there instead of searching for it, and floors it only on the way
down, since a leap up onto a ledge starts below that ground. Nothing else
differs: same channel, same replay, same re-basing.

A leap can have its fall timed apart from its rise (an sp attack's `fall_share`;
`kActorImpulseFlagTimedFall`, packet schema 37). Each part then has a gravity of
its own, and the record carries the second one and how many of its last ticks it
acts on. Both ends step it with `turned_flight_position_at`, which is
`knockback_flight_position_at` twice; a sample re-bases it on either side of the
turn.

An agent's charge (`Kernel_ServerEnqueueEntityCharge`) sends no record. It is a
straight run on the ground at one speed, which snapshot extrapolation already
carries; the only thing a record would add is its end, and the end is decided by
what the run hits, which no record sent at its start could know. Remote clients
see it in snapshots, with `KERNEL_VISUAL_FLAG_CHARGING` while it lasts. No packet
or snapshot schema change.

The owner predicts its own knockback from the lockout block in its own
snapshot record instead.

A player's own jump (`InputButton_MoveJump`, `simulation/public/move_jump.h`) is
an `ImpulseLockout` too, marked `jump`, but sends no record: its player steers
it, so no record sent at take-off could know where it goes. Remote clients see
it in snapshots, with `KERNEL_VISUAL_FLAG_JUMPING` while it lasts. The owner
takes off on its own press: its snapshot record (snapshot schema 38) carries the
jump weapon's magazine, reserve and refill tick, and whether the lockout is a
jump, and each replay after a snapshot presses, spends and refills again from
those. The prediction keeps its own copies and never writes a `WeaponState`,
which on a listen host is the authority's.

### Endings on the world timeline

Reliable records arrive about one interpolation delay before the world
timeline reaches the tick they describe. A record that ends or starts
something drawn on that timeline takes effect when the render instant reaches
its tick, not when it arrives:

```text
Thrown prop, flight ended (landed, caught, placed):
    the new state is applied, but the flight keeps being drawn from its
    anchor, and reported InFlight, until the render instant reaches the tick.

Thrown prop or server-only projectile, destroyed or expired:
    the whole despawn -- removal, EntityDestroyed, the lifecycle event the
    view is removed on -- is held until the render instant reaches the tick.
    Leaving relevance is not an ending and is applied at once.

Server-only projectile spawned (a bottle's blast, a remote melee hit):
    not drawn until the render instant reaches its spawn tick.
    The local player's own are drawn at once.

Exception -- a prop this client threw (W6):
    drawn on the prediction timeline, the one the local player is drawn on,
    from the request until the world timeline has reached the end of its
    flight. Its landing, its despawn and its blast end there too: what this
    client predicts ends on this client's timeline. The blast counts as the
    thrower's own because the server gives a thrown prop's collision the
    thrower's peer.
```

A thrown prop the client can anchor is also left out of the snapshot send set
while it is in flight: the render pass never uses those samples, and the slot
goes to an actor.

## Local-Owned Deterministic Projectiles

Rocket and grenade projectiles are deterministic projectiles.

When the local player fires one:

```text
1. Client immediately creates a predicted projectile.
2. Client sends KernelPlayerInput with InputButton_Fire and client_action_id.
3. Server validates the fire action.
4. Server creates the authoritative projectile.
5. Server snapshots include projectile net_id, owner_peer, velocity,
   spawn_tick, and client_action_id.
6. Owner client binds the predicted projectile to the server projectile by
   owner_peer + client_action_id.
```

The owner client must not permanently render the raw snapshot position as the
current projectile position.

Instead:

```text
1. Treat the snapshot position as authoritative past state.
2. Fast-forward that state to the local prediction timeline.
3. Use the fast-forwarded state as the correction target.
4. Smooth small visual error with a render correction offset.
5. Snap only when the error is too large.
```

Remote clients do not do fire prediction for that projectile. They either:

```text
Option A:
    receive the reliable projectile spawn event,
    simulate deterministic render motion from spawn metadata,
    end presentation from lifetime/despawn.

Option B:
    receive compact or hybrid-correction projectile snapshots,
    render from the delayed interpolation timeline.
```

The chosen remote path is independent from lifecycle truth. Missing an
unreliable projectile snapshot is not a despawn signal.

## Server Projectile Authority

The server owns projectile gameplay state and damage.

For deterministic projectile state:

```text
1. Convert the client action time onto the server timeline.
2. Clamp it to the accepted compensation window.
3. Use that compensated time as the projectile spawn time.
4. Evaluate the deterministic projectile path directly at server now.
```

The server must not replay missed projectile movement frames to produce the
current transform. It fast-forwards the projectile state from spawn time to the
current server tick.

Projectile hit validation may use rewind:

```text
historical hitbox snapshots
+ deterministic projectile path segment
+ server-authoritative damage resolution
```

Rewind is for hit queries and damage validation only. It is not a visual-state
or transform replay mechanism.

## Hitscan

Hitscan weapons do not create synchronized projectile entities.

The client may play immediate local feedback:

```text
muzzle flash
recoil
tracer
sound
```

The server performs authoritative hit detection, including lag compensation
when available, and sends the resulting gameplay events.

## Render Clock and AI Movement Intent

Status (2026-12-11): the render clock is done; AI movement intent was measured
as not needed and is not planned. The history and measurements are in
`docs/REMOTE_PRESENTATION_NEXT_IMPLEMENTATION_PLAN.md` (W1, G1, W7).

### Two kinds of waiting for snapshots

```text
One entity missing from snapshots, the stream still arriving:
    the send set had no slot for it. Starved actors are drawn from their own
    samples, knockback flights and thrown props from their anchors.

The whole stream late by more than the interpolation delay:
    network jitter, loss, a biased clock-offset estimate, a server hitch.
    Absorbed by the render clock below, up to its overrun cap.
```

### The render clock

Every world-timeline consumer reads one render instant: interpolation,
knockback flights, thrown-prop anchors, predicted projectiles, and the endings
held back for it. With clock sync that instant is a clock of its own
(05215bf0, a2121e34):

```text
- It runs at real time and bends toward its target -- an interpolation delay
  behind the server's present -- at 0.9x-1.1x, never stepping backwards.
- It may run up to 0.25 s (the actor extrapolation limit) past the newest
  snapshot, so a late stream keeps anchored motion moving instead of freezing
  everything and jumping when the next snapshot lands.
- It jumps only when more than 1 s off its target.
- Once a render call names its time, the host's time drives the clock; render
  calls without a time read it without moving it (a9c8e027).
- A listen server's client half reads the server's present off the tick loop
  rather than estimating it.
```

It has to be the one clock. Advancing a single consumer on its own breaks
ordering: a thrown bottle given its own unclamped time flies past the point
where its destroy -- still waiting on the clock -- removes it.

Measured (`render_clock_bench`, 100 +- 50 ms, 1% loss): the old clamped clock
froze 39% of frames and jumped 289 times a minute; the render clock, never.

### The interpolation delay

The target sits `interpolation_delay_us` behind the clock-sync estimate
(7143007f). The estimate is learnt one way -- a ping's server send time against
the client's receive time, smoothed -- so it already runs the mean one-way
latency behind the server: latency never eats the slack, jitter does.

```text
delay = 2 snapshot intervals                 room for the next sample and for
                                             one send set an entity sat out
      + p95 lateness of the last 2 s         each snapshot packet's arrival
        of snapshot packets                  against the estimate
```

- Lateness up to 35 ms is ignored (a frame on a 30 fps host plus packets
  queued behind the first of their interval), so a steady link pays nothing.
- The extra is at most 200 ms; a packet later than that is an outage, which
  the overrun cap carries, and is not counted.
- It moves only on a change over 10 ms, and reaches the drawn instant through
  the render clock's 0.9x-1.1x bend. A listen server, or a client without an
  estimate, keeps the two intervals.

Measured (`remote_actor_error_bench`, network sweep, clock learnt the kernel's
way, 200 agents fighting, far band jumps a minute): unchanged on steady links
(16.4 at 20 +- 5 ms, 16.3 at 100 +- 10 ms); 15.2 -> 13.5 at 50 +- 25 (+5 ms);
13.6 -> 5.3 at 100 +- 50 (+39 ms); 13.8 -> 3.8 at 150 +- 75 (+63 ms); the mid
band's 0.2-0.5 goes to 0. With 80 agents there are no jumps either way.

The cost is that remote things are drawn that much later on a jittery link,
and hitscan rewinds to the server's present at the fire instant (at most
`kMaxCompensationWindowUs`, 100 ms), not to the drawn instant, so the gap
between where a target is drawn and where it is judged widens with the delay.

### AI movement intent: not needed

Replicating what an agent is doing (route, destination, speed) instead of
where it is was gated on measurement. `remote_actor_error_bench` (G1, 40 / 80 /
200 agents) found interpolation was not the problem; the error was
extrapolation snapping back after an agent missed a send set. Splitting a
crowded snapshot into up to four independent packets (ca429152) with compact
records made the near and mid bands as clean as an unlimited budget at 200
fighting agents, about 580 kbit/s downstream. A fifth packet (2026-12-11)
takes the far band from 13-16 jumps a minute to under 1.3, at 729 kbit/s; it
is only sent when a crowd that size is in view. Past ~300 agents in view the
far band jumps again (14-15 a minute) whatever the packet count.

Intent would need a new C API (ABI bump), `game_server` controller changes and
a packet schema bump, so it stays off unless the target crowd grows past what
the packet split covers.

## Homing Projectiles (Not Used)

Status (2026-12-11): no catalog projectile uses `type: homing` any more, and
no weapon fires one. The server-side steering (`projectile_system.cc`) and the
loader's `homing:` block are still in place. The lock-on weapons (Magic
Missile and friends) are standard bolts whose flight the kernel lists through
the lock missile view, so they do not need any of this.

If a homing projectile comes back, its current behavior jitters under crowd
load:

```text
Server:
    boost straight for boost_ticks, then lock the nearest valid target in the
    lock cone, turn at most max_turn_degrees_per_tick toward it, accelerate to
    max_speed, and fly straight once the target is lost.

Client:
    projectile_position_at has no homing branch, so a remote homing projectile
    is drawn as a straight line from its spawn record and pulled onto the real
    path only by hybrid snapshot corrections (straight-line extrapolation,
    capped at 0.2 s). Projectiles carry 1/8 of an actor's send weight, so in a
    crowd a correction can be up to a second apart: straight, then a snap.
```

Plan for that case, following the knockback anchor pattern:

```text
1. Server sends a reliable guidance record only when the guidance phase
   changes (lock-on, target lost, retarget): projectile, tick, phase,
   target net_id, position, velocity. Two or three per missile.
2. Client steers between records with the server's own turn-rate and
   acceleration rules, shared as a simulation function like
   knockback_flight_position_at, toward the target's position.
3. Hybrid snapshot corrections and the existing correction offset absorb
   the remaining error.
4. Packet schema bump; server and client rebuilt together.
```

Known limit to design around: the replay cannot be exact. A remote homing
projectile is fast-forwarded to the present while a remote target is drawn
about one interpolation delay in the past, so steering toward the drawn target
aims at the wrong instant. A local-player target is predicted in the present
and lines up, which is also the case players notice most.

## Physics Projectiles

Non-deterministic physics projectiles are future work.

Until a physics module exists, they should not use client rollback physics.
The intended future policy is:

```text
authoritative snapshots
+ render-side soft correction
```

## Practical Rule

Use this decision order:

```text
Local-owned and predictable:
    predict now, reconcile later.

Remote or not locally owned:
    interpolate past snapshots.

Gameplay consequence:
    trust only the server.

Pure cosmetic feedback:
    play locally.
```

The goal is simple:

```text
local actions feel immediate,
remote entities look smooth,
server remains authoritative.
```
