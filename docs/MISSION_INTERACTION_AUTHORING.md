# Mission interactions: altars, holds, and where they stand

How a level's objective buildings are put together. The forest boss level
(`scene_templates/14_scene_level_forest_boss.yaml`) is the worked example. The
second half lists what adding a new kind of interaction takes. Its optional
altars are not written out one by one: `game_rule.altars` draws them from the
map's seed (see "Altars drawn from the seed").

## The pieces

```
stamp site option (tag) ──► level_sites ──┐
canopy platform / ground (x, z) ──────────┴─► spawn_group.at ─► spawn position
                                                    │
entity template (prop, interaction, on_activated) ◄─┘ spawned by the game_rule node
        │ action_open_ui ui_id
        ▼
GameServer::handle_event (UiOpened, code) ─► note_prop_activated ─► group_activated
        │
        ▼
hold (hold_ticks, hold_radius, hold_offset) + assault ─► hold_reward + hold_drops ─► next nodes
```

1. **The building** is an entity template, a prop with
   `interaction.capabilities: [interactable]` and a `triggers.on_activated`
   binding. The altar (`238_prop_mission_altar.yaml`) runs `action_open_ui` with
   `ui_id: 6` (`GAME_SERVER_UI_MISSION_ALTAR`). Nothing opens on the client. The
   kernel reports the activation as a `UiOpened` event with that code.
2. **The game server** turns the event into game state. In
   `GameServer::handle_event` (`game_server.cc`), the altar's code calls
   `note_prop_activated(net_id)` on every agent runtime manager. The game rule
   director marks the group holding that prop as activated.
3. **The game rule node** that spawned the prop waits on
   `condition: {type: group_activated, group: <its group>}`. The condition can
   add a hold:
   - `hold_ticks`, `hold_radius`: the countdown runs only while a living
     player is within `hold_radius` horizontally of the hold centre. A node
     the map puts on a canopy platform (`at:` a canopy site or `canopy:`) also
     wants the player within 4 m of the centre's height, so one knocked off
     the deck is out; on the ground height does not count.
   - `hold_reward: <weapon item>` (optional): what the hold leaves (step 5).
   - `hold_offset: {x, y, z}` (optional): the hold centre is the spawn
     position plus this offset. Use it when the building's middle is not where
     it stands, for example an altar at the edge of its platform.
4. **The assault** (node `assault:`) sends waves at the players while the hold
   or countdown runs. Write it out in full, name one from `graph.assaults`
   (`assault: altar_squad`), or name one and override some keys
   (`assault: {use: altar_squad, seed: 103}`).
   A node may also say `patrol_stage: last`: from the moment it opens, patrol
   templates with `stages:` are in their last stage whatever the level time
   (`patrol_templates/8_patrol_gingerbread_demo_squad.yaml` documents them).
5. **The reward.** When a hold completes, the node's own weapon item
   (`condition.hold_reward`, each altar its own staff) is put down beside the
   spawn position, and `graph.hold_drops: {item, count}` puts that many of the
   item, one each, round it for the players to pick up. Then the node's `next`
   nodes open.
   An altar may instead say `unlock:` (hold, guards or instant) and `reward:`
   (items by the party's size, or reveal), in any mix; `hold_ticks`,
   `hold_reward` and `hold_drops` are the older way, and scenes 14 and 16 no
   longer use them for their optional altars: potions come from healing altars.
6. **The HUD** reads every group node in `scene_flow.cc`, mission objectives:
   altar or kill, open, holding or paused, net id and position.

## Where it stands: `spawn_group.at`

A level with generated terrain should not hard-code coordinates: a new seed,
biome or stamp moves the ground. `at:` replaces `position:` (the two are
mutually exclusive). It takes one place or a list of places, tried in order;
the first one this map has wins. If none matches, the level fails to load.

| Form | Resolves to |
| --- | --- |
| `{site: <tag>, index: <n>}` | The n-th place (default 0) that a stamp site option tagged `<tag>` put on this map, in stamp placement order. Grounded unless the option says `grounded: false`. |
| `{canopy: {layer: 1\|2, near: {x, z}}}` | The canopy platform of that layer nearest (x, z), at its walking surface. |
| `{ground: {x, z}}` | The terrain height at (x, z). |

All positions are in the map's own frame; the scene slot offset is added
later, as for everything else. `place_level_content` (`scene_table.cc`)
resolves them after the stamps are placed and logs each one as
`game_rule <name> node <n>: spawn at (...)`. A scene without generated terrain
that uses `at:` is refused.

### Tagging a place in a stamp

A stamp's site option takes `tag:`. With an `entity_template` the option places
that prop and also records its place. Without one it is a bare named place:

```yaml
sites:
  - name: altar
    position: {x: 0.0, y: 0.0, z: 0.0}
    options:
      - {tag: altar_ground}        # the game rule puts the altar here
  - name: dressing
    options:
      - {entity_template: rock_pile, position: {x: 4.0, y: 0.0, z: 2.0}}
```

`hold_radius: <metres>` beside a tag sizes the hold that stands on that place,
instead of the game rule's `hold_radius`, so the circle is authored with the
ground it covers. The fallback places keep the game rule's.

Two templates are never props in a stamp: `level_gate_exit` is where the level's
players arrive, and `level_gate_entrance` is the gate back to the camp
(`level_gate.entrance`; beside the arrival when no stamp has one, or when it is
off the reachable ground). See `level_arrival.h`.

The site draw is unchanged: an option is drawn by weight, so a site whose only
option is the tag always records it. `per_map_limits` counts entity templates,
not tags (`BOSS_DEMO_STAMP_SPEC.md` has the boss demo's stamps). The scene says how many of the tagged
stamps every map holds, and how far apart, with `terrain.stamps.require`:

```yaml
stamps:
  require:
    - {id: 6, apart: 60.0}            # king arena
    - {id: 5, count: 7, apart: 70.0,  # altars, none to two of them on the canopy
       avoid: [{id: 6, distance: 30.0}],
       canopy: {min: 0, max: 2, tag: altar_ground, min_radius: 4.5, apart: 50.0}}
```

`apart` is metres between centres to every other required stamp; of two, the
larger counts. Required stamps are placed first, and a layout without room for
all of them is drawn again, never played short. `count` or `density` may stand
beside `require` and draw more stamps from the `pool`. In a `tagged_only` biome
a required stamp must name that biome. Run `//game_server:level_route_report`
to see how often a rule fits and how long the mission's walk is. Scene 14 is
built this way, with no coordinates: the king's altar stands at `king_arena` 0
and the drawn altars at every `altar_ground`.

`canopy` puts `min` to `max` of the `count` on canopy platforms instead of
stamps. The seed draws how many, evenly; a layout without platforms for them is
drawn again with the same number. A platform must be `min_radius` metres wide
and `apart` metres (in plan) from the others of this stamp; the nearest by the
walk up from the ground comes first. Each is recorded under `tag` after the
stamps' own places, so the game rule need not know which are up there; it has
no prop or hold radius of its own (the node's is used). `layer` is 1 by
default. Set `max` below `count` to keep one on the ground, and look at the
biome's `canopy.disc_gap`: at 110 m only a third of `forest_demo`'s maps had
two big platforms.

### Altars drawn from the seed

`game_rule.altars` says how many altars a map has (`total`), how many of each
function (`functions`: staff, healing, reveal), which rewards are guaranteed,
and what may unlock them (`unlocks`, by weight). `roll_altars`
(`altar_layout.cc`) draws from it before the map is made and each altar becomes
an ordinary node, so the same seed gives the same altars. The `count` of their
stamp in `require` must be the most `total` allows. Scenes 14, 16 and the test
map 105 have the same block; change all three together.

## Adding a new kind of interaction

For a building whose activation means something other than "this group is
activated" (a lever, a terminal, a door):

1. **The prop.** Add an entity template with `interaction` and
   `triggers.on_activated: action_open_ui` and a new `ui_id`.
2. **The code.** Add `GAME_SERVER_UI_<NAME>` next to the other UI codes and
   handle it in `GameServer::handle_event`. If the activation should complete a
   game rule node, call `note_prop_activated` like the altar does. Then the
   node needs nothing new: `group_activated`, the hold and the assault work
   for any prop.
3. **A new condition** (only if the existing ones cannot express it): add a
   `GameRuleConditionType`, parse it next to `group_activated` in
   `gameplay_config.cc` (game_rule graph), evaluate it in
   `game_rule_director.cc`, add it to the catalog hash
   (`hash_game_rule_hold` and the node loop), and decide how `scene_flow.cc`
   reports it on the HUD.
4. **The client.** The client does not open the UI id; the Unity HUD shows
   the objective from the mission objectives packet. A new objective kind
   (`GAME_SERVER_MISSION_OBJECTIVE_*`) needs the C# side too, in a separate
   `claude/*-csharp` branch.
5. **Catalog keys.** New YAML keys change the catalog bundle. The client and
   server must run the same build, so the Unity package needs a rebuild.
6. **Tests.** `scene_flow_startup_test.cc` plays the forest boss flow end to
   end (altars, holds, rewards, king, extraction). Extend it, or copy its
   shape for a new level.
