#ifndef KERNEL_PUBLIC_KERNEL_TYPES_H_
#define KERNEL_PUBLIC_KERNEL_TYPES_H_

#include <stdbool.h>
#include <stdint.h>

/*
 * 119: projectiles that hop (docs/WORK_ITEMS_20270102.md section 4, C).
 *     KernelProjectileHitResponse_Bounce is accepted, with what it does in
 *     KernelProjectileMechanicsDefinition::bounce, appended. The struct is
 *     embedded in KernelProjectileTemplateDefinition, so every managed mirror
 *     must add the same field. Nothing on the wire changes.
 *     KernelWeaponMechanicsDefinition gained muzzle_height, appended.
 * 118: riding (docs/MOUNTED_WARRIOR_PLAN_20261228.md M4).
 *     KernelEntityTemplateDefinition gained has_seat and seat_offset: where on
 *     an actor another actor sits, once Kernel_ServerMountEntity puts it there.
 *     carrier_entity_id, which named a carried prop's carrier, now names a
 *     rider's mount on an actor. Appended; no snapshot or packet layout change.
 * 117: mounts (docs/MOUNTED_WARRIOR_PLAN_20261228.md M1).
 *     KernelEntityTemplateDefinition gained immune_effects (which kinds of
 *     effect never land on the actor, however strong) and body_boxes: boxes
 *     fixed to the body of an actor without a rig, which are its hit volumes
 *     and what a movement mask with KERNEL_MOVEMENT_LAYER_LIMB is stopped by,
 *     as a rig's bones are. Both appended; no snapshot or packet change.
 * 116: a slip falls, then slides, then is down (BOSS playtest 2026-12-18
 *     item 16). KernelActionDefinition appends slip_fall_ticks,
 *     slip_slide_ticks, slip_immune_ticks and reserved_slip0 after
 *     slip_recover_ticks: apply_slip speeds up for slip_fall_ticks, then
 *     slides along the way it was moving for slip_slide_ticks, slowing
 *     linearly to a stop, slip_slide_distance_meters in all, and after getting up cannot slip again for
 *     slip_immune_ticks (limit KERNEL_MAX_SLIP_SLIDE_METERS_PER_TICK on the
 *     slide's start speed). KERNEL_VISUAL_FLAG_SLIP_FALLING (0x40000) and
 *     _SLIP_DOWN (0x80000) say which part, with SLIPPING. Snapshot schema
 *     37 appends the slide's start tick and length, the immunity and the
 *     phase to the owner's slip state.
 * 115: KERNEL_MAX_WEAPON_SLOTS 4 -> 8, so a boss can carry its single and
 *     advanced spells at once (gingerbread king, BOSS playtest 2026-12-14
 *     W5b). The weapon arrays of KernelServerEntityState and
 *     KernelCombatStateDefinition double; every managed mirror must follow.
 *     A player's weapon container stayed at 4 slots until 2026-12-26, when
 *     it became KERNEL_MAX_WEAPON_SLOTS too (no layout, export or wire
 *     change, so no new ABI version).
 *     Snapshot schema 36: the wire is unchanged, but a decoder now accepts
 *     an active weapon slot up to 7.
 * 114: the aimed pickup is seen by everyone. KernelGameplayRequest's
 *     reserved0 is now flags; KERNEL_GAMEPLAY_REQUEST_FLAG_AIMED_PICKUP marks
 *     a pickup sent from aim (the client's aim + T), which removes the prop
 *     with the new KernelDespawnReason_AimedPickup rather than _Destroyed.
 *     KernelEntityLifecycleEvent gains instigator_net_id (appended): for that
 *     reason, the actor who picked it up; 0 otherwise. Packet schema 36
 *     carries it in the despawn and accepts the flag in the request.
 * 113: teleport (the Teleport staff). Naming: "teleport" is the staff's
 *     move, "portal" is a portal's. KernelEntityTriggerActionType_Teleport
 *     (15, a portal's) is renamed _Portal, same value; _Teleport is now 20:
 *     its target -- an actor on the character controller -- moves at
 *     once up to pull_distance metres (0 < d <= KERNEL_MAX_TELEPORT_DISTANCE)
 *     along the level part of direction_source, stopping short of the first
 *     wall its movement capsule meets a metre up; it then drops onto the
 *     ground within reach below, or, with none (off a deck), is left in the
 *     air to fall. Velocity is cleared. No new fields: it reads
 *     target_source, direction_source and pull_distance. The move is sent as
 *     KernelEventType_ActorTeleported with code (the portal template) zero,
 *     which packet schema 35 now accepts (a portal sends
 *     its template id), so interpolation cuts across it.
 * 112: slip (docs/SLIP_SPRINT_STAMINA_PLAN.md P2).
 *     KernelEntityTriggerActionType gained _ApplySlip, a status on_apply
 *     action: while the instance stands, its subject slips once it has run
 *     slip_run_distance_meters on its own, or the moment it sprints or
 *     charges -- it slides on at the speed it had for
 *     slip_slide_distance_meters, takes no input and starts no action, then
 *     is down for slip_recover_ticks. Nothing counts for the instance's first
 *     slip_grace_ticks. A slide that leaves the ground falls as a knockback
 *     does, keeping its horizontal speed. KernelActionDefinition gained
 *     slip_run_distance_meters, slip_slide_distance_meters, slip_grace_ticks
 *     and slip_recover_ticks, appended after hover_vertical_speed (limits
 *     KERNEL_MAX_SLIP_DISTANCE and KERNEL_MAX_SLIP_TICKS).
 *     KERNEL_VISUAL_FLAG_SLIPPING (0x20000): sliding or down from one.
 *     Snapshot schema 35 sends the owner its slip state, and lets the compact
 *     agent record carry flags 16-31 (SPRINTING, SLIPPING) when one is set.
 *     KernelActionDefinition is embedded in every trigger definition, so
 *     every managed mirror of those shifts.
 * 111: run / sprint and stamina (docs/SLIP_SPRINT_STAMINA_PLAN.md P1).
 *     KernelCombatStateDefinition gained sprint_speed_meters_per_second,
 *     stamina_sprint_ticks and stamina_recover_ticks, appended after
 *     reserve_magazines; move_speed_meters_per_second is the run speed. An
 *     actor with a sprint speed sprints while InputButton_Sprint is held, it
 *     is moving, and it has the stamina. KERNEL_VISUAL_FLAG_SPRINTING
 *     (0x10000) says so; snapshot schema 34 sends the owner its stamina.
 *     KernelCombatStateDefinition is embedded in the entity template, so
 *     every managed mirror of those shifts.
 * 110: action possibility (docs/PLAYER_WEAPON_REVAMP_PLAN.md I1).
 *     KernelActionDefinition's reserved1 byte, after modifier_operation, is
 *     now possibility_percent: 1-99 runs the action that many times in 100,
 *     rolled from a seed of the instigator, the action instance, the launch
 *     salt, the action's index, the event's target, the status instance and
 *     the server tick; 0 (what every older catalog wrote) and 100 always run
 *     it. Same size and layout, but a managed mirror must rename the field.
 *     KernelWeaponFireMode gained _TargetedStrikeSurface (7, I3): a targeted
 *     strike that lands on the first wall or floor along the aim, or on the
 *     ground under the end of its reach, carrying that face's normal.
 *     KernelWeaponFireMode gained _TargetedStrikeActor (8, I2): a targeted
 *     strike that locks the nearest actor in its cone and carries it as its
 *     projectile's on_expired event.target. A lock_strike may now run in a
 *     projectile's triggers; with target_source _EventTarget it strikes that
 *     actor alone, every repeat, with no search, and stops once it is no
 *     longer there; with repeat_count_max non-zero (and lock_repeat_count 0
 *     or 1) its count is picked, seeded, in [repeat_count_min,
 *     repeat_count_max], at most KERNEL_MAX_LOCK_STRIKE_REPEAT.
 *     KernelEntityTriggerActionType gained _ApplyBlockMovement (18, I4): a
 *     status on_apply action that, while its instance stands, keeps the
 *     actor from moving itself; KERNEL_VISUAL_FLAG_DOWNED (0x8000) says so.
 * 109: player hover (docs/PLAYER_HOVER_PLAN.md).
 *     KernelEntityTriggerActionType gained _ApplyHoverMovement, a status
 *     on_apply action: while the instance stands a character-controller
 *     subject holds hover_height_meters of clearance above whatever is under
 *     it, climbing and sinking toward it at no more than
 *     hover_vertical_speed, and is never grounded; when the instance ends it
 *     is an ordinary character again and falls. KernelActionDefinition
 *     gained hover_height_meters and hover_vertical_speed, appended after
 *     lock_origin_lift (limits KERNEL_MAX_HOVER_HEIGHT and
 *     KERNEL_MAX_SUSPEND_SPEED). KERNEL_VISUAL_FLAG_HOVERING (0x4000): the
 *     actor is in such a hover, set instead of FALLING (it is airborne the
 *     whole time without falling). Snapshot schema 32 sends the owner its own
 *     hover (clearance, speed and end tick) for its prediction.
 *     KernelActionDefinition is embedded in every trigger definition, so
 *     every managed mirror of those shifts.
 * 108: water jet (docs/WATER_JET_PLAN.md). KernelEventVec3Source gained
 *     _SurfaceNormal: the face a projectile struck when it struck terrain or
 *     a static obstacle, zero when it struck an actor. Accepted only as a
 *     spawn_projectile's direction on a standard projectile's impact
 *     trigger; a spawn whose normal comes out zero is dropped rather than
 *     launched along a fallback axis. Layout unchanged.
 * 107: lock_strike, an action graph's lock (docs/LOCK_STRIKE_ACTION_PLAN.md).
 *     KernelEntityTriggerActionType gained _LockStrike: up to max_hit_count
 *     actors in a volume -- a damage collider template that is a cone aimed
 *     along the action's direction, or a sphere -- are locked nearest first,
 *     any a static wall hides skipped, the same rule a lock-on weapon locks
 *     by, and each is struck by the shot spawn_projectile_template_id names:
 *     at once (KernelLockStrikeMode_Instant) or by a certain missile that
 *     lands on its arrival (_Missile, one per locked actor). Entity triggers
 *     only. KernelActionDefinition gained lock_collider_template_id,
 *     lock_mode, lock_repeat_count, lock_repeat_interval_ticks and
 *     lock_origin_lift, appended after status_strength (limits
 *     KERNEL_MAX_LOCK_ORIGIN_LIFT, KERNEL_MAX_LOCK_STRIKE_REPEAT and
 *     KERNEL_MAX_LOCK_STRIKE_SPAN_TICKS); a repeated strike is taken again
 *     every lock_repeat_interval_ticks, locking afresh. Clients draw them
 *     through the lock-on exports: KernelLockStrikeEvent's reserved u16
 *     became flags (KERNEL_LOCK_STRIKE_FLAG_GRAPH), and KernelLockMissileView's
 *     became flags (KERNEL_LOCK_MISSILE_FLAG_FROM_ORIGIN) with origin and
 *     projectile_template_id appended -- its size grows from 24 to 40 bytes;
 *     a graph's strike event carries its shot's projectile_template_id in
 *     action_instance_id. Snapshot schema 31
 *     carries them. KernelActionDefinition is embedded in
 *     every trigger definition, so every managed mirror of those shifts.
 * 106: two-layer hits on rigged actors. KernelColliderPurpose gained _Bounds:
 *     an actor whose skeleton colliders are hit volumes names a bounds box as
 *     its collider_template, and that box is never hit itself -- it only says
 *     which actors' bones a rewound shot goes on to test, and it is never a
 *     physics body. Its bones are what gets hit, with their own hit_zone, and
 *     any gameplay mask that reaches an actor now reaches those bones: they are
 *     that actor's body, no longer an opt-in (KERNEL_COLLISION_LAYER_LIMB is
 *     still accepted and reaches nothing more). An area effect no longer
 *     scales by hit_zone.
 *     Weapon provenance: KernelProjectileTemplateDefinition's weapon_id became
 *     reserved_weapon_id and must be zero. A projectile's weapon -- for damage
 *     source codes, kill attribution, impact graphs and interaction rules --
 *     is the weapon whose event spawned it, carried down from the shot, not a
 *     number stamped on the template by whichever weapon named it last; a
 *     template may now be shared by several weapons. A projectile spawned by
 *     an interaction rule carries the rule's left-hand projectile's weapon. A
 *     client's projectile debug record reports weapon_id 255 (unknown): the
 *     spawn record does not carry it. Layout unchanged.
 * 105: action graph refactor. KernelEntityTemplateDefinition's
 *     impulse_resistance is renamed force_resistance, at the same offset:
 *     apply_impulse, apply_pull and apply_status's status_strength all weigh
 *     their strength against it, so the name no longer says impulse. Every
 *     managed mirror renames the field; the layout does not move.
 *     KernelActionDefinition's and KernelActionTriggerDefinition's
 *     impulse_collision_mask become retired_impulse_collision_mask, at the
 *     same offset, and are ignored: an action graph no longer filters who it
 *     is tested against (the projectile's collision_mask does), and
 *     apply_impulse moves any actor, or any prop in the world and not being
 *     carried, whose force_resistance its strength exceeds.
 *     A hit's damage is always its projectile's: an impact graph adds effects
 *     and no longer replaces the damage of an area effect or a melee swing,
 *     which now go through the damage pipeline (falloff included) like a
 *     direct hit always has. KernelProjectileMechanicsDefinition gained
 *     stagger_authored and stagger, appended after launch: the stagger every
 *     hit of that projectile adds, which a graph's apply_damage used to carry.
 *     An area effect may author damage 0 (with damage_shape none) and deal
 *     none.
 * 104: lock-on weapons, first part. KernelWeaponFireMode gained _LockInstant:
 *     on every commit, up to max_hit_count actors inside a cone are damaged at
 *     once -- the nearest first, any a static wall hides skipped -- and the
 *     commit spends its ammunition whether or not anything was locked. Its
 *     cone is the collider template named by melee_collider_template_id, which
 *     now serves both cone modes. KernelGameplayCatalogDefinition gained
 *     weapon_definitions and weapon_definition_count, appended: the catalog's
 *     weapons, installed in every mode as a read-only table, so a pure client
 *     knows a weapon's cone without a per-entity setting it never receives.
 *     Kernel_GetCatalogWeaponDefinition reads it back. KernelWeaponFireMode
 *     gained _LockMissile: the same lock, then one certain hit per commit,
 *     scheduled for the arrival of a missile that is only ever drawn.
 *     Client presentation of both, all new exports and structs:
 *     Kernel_ClientQueryLockTargets (what a lock weapon would lock from a
 *     given aim -- a reticle, or the shooter's own arcs drawn at once),
 *     Kernel_PollLockStrikeEvents (a remote shooter's lock_instant commits,
 *     resolved on this client's view as they are drawn) and
 *     Kernel_GetLockMissiles (missiles in flight, from the server's records),
 *     with KernelLockSelection, KernelLockStrikeEvent, KernelLockMissileView
 *     and KERNEL_MAX_LOCK_ARCS.
 * 103: trigger volumes (the portal, first part). KernelEntityTemplateDefinition
 *     gained trigger_collider_template_id, enter_trigger, overlap_trigger,
 *     exit_trigger, overlap_trigger_mask and overlap_trigger_instigators,
 *     appended after shelter_hides_occupants; props only. The collider named
 *     by trigger_collider_template_id must have the trigger purpose and a box
 *     shape. It is never a physics body: nothing moves against it, sweeps
 *     through it or is placed around it. Each server tick the kernel finds the
 *     actors whose movement capsule overlaps it -- of a camp in
 *     overlap_trigger_mask, players only if overlap_trigger_instigators is
 *     KernelOverlapInstigators_Players, and never one sheltered or dead -- and
 *     runs enter_trigger for each that was not there the tick before,
 *     overlap_trigger for each that was, and exit_trigger for each that left
 *     or stopped qualifying. An actor or trigger that is destroyed runs
 *     nothing. The three graphs read the actor as event.instigator and
 *     event.target. KernelEntityTemplateDefinition is a public catalog
 *     struct, so every managed mirror of it shifts.
 *     Portals: KernelEntityTemplateDefinition also gained portal (a
 *     KernelPortalDefinition), appended after overlap_trigger_instigators,
 *     and KernelEntityTriggerActionType gained _Portal (named _Teleport
 *     until 113). A portal's exit
 *     prop is created and destroyed with it, for the same despawn reason.
 *     KernelEventType gained _ActorTeleported, the client's word that a
 *     portal moved an actor; packet schema 32 carries it
 *     (ActorTeleportBatch), and remote interpolation no longer blends across
 *     the jump. Kernel_GetPortalDefinition reads a loaded template's portal
 *     block, for the template id the event carries.
 * 102: status-bound crowd control (the water bubble). KernelEntityTriggerActionType
 *     gained _ApplyBlockActions: a status on_apply action that, for as long as
 *     that status instance stands, refuses its target new actions and ends the
 *     one under way. It has no fields of its own -- its lifetime is the
 *     status's. KernelLocalActionResultReason gained _StatusBlocked, the
 *     reason both the refusal and the interrupt report.
 *     KernelEntityTriggerActionType gained _ApplySuspendMovement, another
 *     status on_apply action: while the instance stands its subject rises at
 *     suspend_rise_speed and drifts at suspend_drift_speed along the
 *     horizontal of the direction the status was applied with, and when it
 *     ends the subject drops straight down, out of its own control, until it
 *     lands. KernelActionDefinition gained status_direction_authored,
 *     suspend_rise_speed and suspend_drift_speed, appended after
 *     reserve_refill_percent: apply_status may now carry a direction
 *     (direction_source, when status_direction_authored is non-zero) that its
 *     on_apply graph reads as event.direction. KernelActionDefinition is
 *     embedded in every trigger definition, so every managed mirror of those
 *     shifts.
 *     KernelEntityTriggerActionType gained _ApplyUntargetable, the third: while
 *     the instance stands nothing can strike its subject -- its hit volumes
 *     leave every hit query, rewound shots included, area effects pass it by,
 *     agents do not see it, and damage that still arrives is discarded whole.
 *     KernelActionDefinition gained status_strength, appended after
 *     suspend_drift_speed: an apply_status that authors one (> 0) puts its
 *     status only on a target whose impulse_resistance it strictly exceeds,
 *     as apply_impulse and apply_pull weigh theirs. Zero, the default, applies
 *     it to anyone, as before.
 *     KERNEL_VISUAL_FLAG_SUSPENDED (0x400): the actor is held in a status
 *     suspension -- the bubble a client draws. Snapshot schema 29 sends the
 *     owner its own suspension (velocity and end tick) so its prediction
 *     rises with the authority.
 * 101: items and wands, first part. KernelPropDefinition gained importance
 *     (with three reserved bytes), appended after population_group_id: when
 *     a population group is over max_alive, the member just spawned is never
 *     the one evicted; of the rest, the lowest importance goes first and the
 *     oldest within it. Zero, the default, ties every member, so eviction
 *     stays oldest-first as before -- except that a newcomer no longer evicts
 *     itself. KernelPropDefinition is embedded in KernelEntityTemplateDefinition,
 *     so every managed mirror of that shifts.
 *     KernelEntityTriggerActionType gained _RefillWeaponReserve, and
 *     KernelActionDefinition gained reserve_refill_count and
 *     reserve_refill_percent, appended after pull_strength, read only by it:
 *     an item's on_item_used refills the user's active weapon's reserve
 *     magazines. A use that would refill nothing -- no active weapon, or its
 *     reserve already full -- is rejected (GraphRejected) and costs no item.
 *     KernelActionDefinition is embedded in every trigger definition, so
 *     every managed mirror of those shifts.
 *     Game messages: Kernel_SendGameMessage / Kernel_PollGameMessages on a
 *     client (or a listen host's own player) and Kernel_ServerSendGameMessage
 *     / Kernel_ServerPollGameMessages on a server carry an opaque, typed body
 *     of at most KERNEL_MAX_GAME_MESSAGE_BYTES between a client and
 *     game_server, either way, reliably and in order. The kernel never reads
 *     the body. Behind KERNEL_CAPABILITY_GAME_MESSAGES; KernelAbiInfo gained
 *     game_message_size, appended. Packet schema 27 adds the GameMessage
 *     packet.
 *     Weapon items: KernelItemTemplateDefinition gained is_weapon, weapon_id,
 *     weapon_category and a reserved byte, appended after item_used_trigger.
 *     KernelItemTemplateDefinition is embedded in nothing, but its size
 *     changes, so a mirror sized to 100 is refused.
 *     Weapon containers: Kernel_ServerCreateWeaponContainer, and
 *     KernelInventoryContainerView's reserved0 became container_kind
 *     (KernelInventoryContainerKind; 0 is the item container every
 *     container was). An owner with a weapon container is armed with exactly
 *     what it holds; Pickup puts a weapon item there and swaps one of the
 *     same category to the picker's feet, and only players pick weapons up.
 *     RenderEntityState's reserved_shelter0 became held_weapon_id and the low
 *     byte of reserved_shelter1 became has_held_weapon (the struct's size and
 *     every other offset are unchanged): what each player holds, so every
 *     client can draw it (design D27). Snapshot schema 28 sends it, one byte
 *     per player record; KernelLocalWeaponState reports it as weapon_id on a
 *     client. Packet schema 28 adds the container kind to an inventory
 *     snapshot page.
 *     Drop tags: KernelItemInstanceView gained drop_tag (and three reserved
 *     bytes), appended; KernelItemTemplateDefinition's reserved_weapon became
 *     default_drop_tag; KernelInventoryChange gained _DropTag, now part of
 *     _All. Kernel_ServerSetItemDropTag, Kernel_ServerClearUntaggedItems and
 *     Kernel_ServerDropInventoryItem were added (and later
 *     Kernel_ServerDropTaggedItems, which a disconnect also runs). Packet schema 29 carries the
 *     tag in inventory records.
 *     Camps (K9): KernelInventoryContainerKind_Stock and
 *     Kernel_ServerCreateStockContainer; KernelDomainAction_Transfer takes
 *     from the stock of the building the instigator is inside. A stock goes
 *     to whoever is inside its owner; packet schema 30 adds
 *     InventoryContainerClosed for a container a client no longer sees.
 *     KernelActionTriggerMode_Charge (K7): hold to charge, release to cast.
 *     The weapon in hand now follows the input's selected_weapon whenever no
 *     action is under way (it used to move only on a commit), and a weapon
 *     put away reloads itself if it stays away for its reload time (K8).
 *     KernelLocalActionResultReason_ItemAction: a Throw, Consume, Place or
 *     Carry request ends the weapon action under way.
 * 100: pull strength. KernelActionDefinition gained pull_strength, appended
 *     after spawn_placement and read only by apply_pull: a fixed number
 *     weighed against the target's impulse_resistance, as apply_impulse's
 *     strength is, so which units a pull moves no longer depends on where
 *     they stand. The launch velocity is still worked out per target and is
 *     not scaled by it. KernelActionDefinition is embedded in every trigger
 *     definition, so every managed mirror of those shifts.
 * 99: hover. KernelMovementControllerType gained _Hover, and
 *     KernelMovementDefinition gained hover_height_meters and
 *     hover_vertical_speed_meters_per_second, appended after
 *     movement_collision_mask and read only by the hover controller.
 *     KernelMovementDefinition is embedded in KernelEntityTemplateDefinition,
 *     so every managed mirror of that shifts.
 * 98: tornadoes. KernelAreaEffectMechanicsDefinition gained shape, motion,
 *     two reserved bytes, half_height, hover_height, max_slope_degrees,
 *     step_up and probe_depth, appended after motion_collision_mask. Zero
 *     shape and motion are the standing behaviour -- a sphere that flies its
 *     straight line -- so every existing template means what it meant.
 *     KERNEL_AREA_EFFECT_MOTION_GROUND_FOLLOW rides the terrain instead, and
 *     KERNEL_AREA_EFFECT_SHAPE_CYLINDER bounds the overlap by half_height.
 * 97: seats. RenderEntityState gained shelter_net_id and shelter_seat (with
 *     two reserved bytes after it), appended after beam_end: the building an
 *     actor is inside and the seat the authority gave it there, 0 and 0
 *     outside. Snapshot schema 27 sends both for every actor a session sees,
 *     where 26 sent the building to its own player only.
 * 96: buildings. KernelEntityTriggerActionType gained _OpenUi, and
 *     KernelActionDefinition gained ui_id, appended, read only by open_ui;
 *     zero on every other action. KernelActionDefinition is embedded in every
 *     trigger definition, so every managed mirror of those shifts.
 *     KernelEvent gained related_net_id, appended into what was tail padding,
 *     so sizeof(KernelEvent) is unchanged but a mirror must still name it.
 *     KernelEntityTemplateDefinition gained shelter_capacity and
 *     shelter_hides_occupants, appended after knockdown_recovery_ticks.
 *     KernelActionDefinition also gained spawn_placement (a
 *     KERNEL_SPAWN_PLACEMENT_*), appended after ui_id, read only by
 *     spawn_entity.
 *     KernelEventType gained _UiOpened and _ShelterChanged,
 *     KernelGameplayRequestRejection gained _InstigatorSheltered and
 *     KernelLocalActionResultReason gained _Sheltered. The shelter command,
 *     Kernel_ServerEnqueueEntityShelter, is game_server's internal bridge
 *     (kernel_api_internal.h), not a managed export.
 *     KernelPropPopulationRuleDefinition gained cleanup_runs_on_destroy,
 *     appended; its struct_size grows, so a mirror sized to 95 is refused.
 *     Kernel_GetLocalShelterState and KernelLocalShelterState were added
 *     behind KERNEL_CAPABILITY_LOCAL_SHELTER_STATE, and KernelAbiInfo gained
 *     local_shelter_state_size, appended. Snapshot schema 26 carries an own
 *     player's shelter, which the client's prediction needs.
 * 95: apply_pull. KernelEntityTriggerActionType gained _ApplyPull and
 *     KernelEventVec3Source gained _SubjectPosition, where the event's subject
 *     was when it happened (an area effect's centre, a projectile's impact
 *     point, a melee swing's attacker). KernelActionDefinition gained
 *     pull_mode, pull_distance, pull_airtime_ticks and pull_max_speed,
 *     appended, read only by apply_pull; zero on every other action. Unlike
 *     apply_impulse, which adds a velocity, apply_pull replaces the target's
 *     velocity with the one that lands it at a destination after
 *     pull_airtime_ticks. KernelActionDefinition is embedded in every trigger
 *     definition, so every managed mirror of those shifts.
 * 94: targeted strikes. KernelProjectileMechanicsDefinition gained `launch`,
 *     appended: a rule that derives where a projectile starts and how fast
 *     it goes from the point it is spawned at. A zero struct_size, the
 *     default, is no rule, so every catalog authored before this behaves as
 *     it did. The descent rule reads the spawn point as a landing target and
 *     starts the projectile above it. A standard projectile may now author
 *     speed 0 as a marker (collision mask none, linear, no gravity): it holds
 *     its place and fires on_expired there. Every managed mirror must add the
 *     block, or the nested layout of KernelProjectileTemplateDefinition shifts.
 *     KernelWeaponFireMode gained _TargetedStrike, whose max_range is the
 *     farthest point it may be aimed at. KernelActionDefinition gained
 *     spawn_lifetime_ticks and the repeat_* fields, appended: a spawn_projectile
 *     action may override the spawned lifetime and repeat itself up to
 *     KERNEL_MAX_ACTION_REPEAT times, scattered and staggered. All zero, the
 *     default, is the single spawn it always was. KernelActionDefinition is
 *     embedded in every trigger definition, so every managed mirror of those
 *     shifts. KernelProjectileMechanicsDefinition's reserved0 became
 *     `replication` (KernelProjectileReplication); zero is replicated, as
 *     every projectile was.
 * 93: KernelEntityTemplateDefinition gained knockdown_recovery_ticks, appended:
 *     how long a knockback that lands keeps the actor down -- rooted, and
 *     refusing new actions as the knockback did -- before it may move again.
 *     Zero, the default, releases on landing as before. Snapshot schema 23
 *     carries whether an own player's impulse lockout is that recovery, which
 *     the client's prediction needs to hold still through it.
 * 90: hit stagger. KernelEventType_Staggered, KERNEL_VISUAL_FLAG_STAGGERED
 *     and the Staggered / KnockedBack local action result reasons were added.
 *     KernelActionDefinition and KernelActionTriggerDefinition gained
 *     damage_stagger_authored and damage_stagger, read by apply_damage: zero
 *     authored (the default) derives the hit's stagger from its damage through
 *     the target's stagger_per_damage, so every catalog authored before this
 *     behaves as it did. KernelEntityTemplateDefinition gained the stagger_*
 *     profile; a zero stagger_threshold, the default, means the actor cannot
 *     be staggered. All appended, but every managed mirror must add the same
 *     fields or the nested layout of the trigger definitions inside
 *     KernelEntityTemplateDefinition shifts.
 * 88: Kernel_GetLocalWeaponState and KernelLocalWeaponState were added, and
 *     KernelAbiInfo gained local_weapon_state_size, appended. A client answers
 *     from snapshot schema 21's own-player weapon block less its unacknowledged
 *     predicted commits; a server answers from its world. Nothing existing
 *     changed layout, but KernelAbiInfo grew, so a mirror sized to 87 is short.
 * 85: KernelWeaponFireMode gained _Melee, and KernelWeaponMechanicsDefinition
 *     gained melee_collider_template_id, appended. Zero for every other fire
 *     mode, so catalogs authored before this are bit-identical. A melee weapon
 *     resolves its hit from that collider template's shape the way a hitscan
 *     resolves one from its segment; a cone's range and fov live there, which
 *     is why max_range takes no part in validating a melee weapon.
 * 84: KernelAreaEffectMechanicsDefinition gained motion_collision_mask,
 *     appended. Zero, the default, is the standing behaviour: a travelling
 *     area effect is never swept against the world and so passes through it.
 *     Naming terrain or static obstacle bits is what buys the sweep, and with
 *     it the per-tick cost, so nothing that does not ask for it pays.
 * 83: KernelEventVec3Source gained SubjectDirection, the direction the entity
 *     the event happened to is travelling. It is frozen into the event the way
 *     every other event vec3 is, rather than read off a live entity, so a
 *     replayed batch resolves it to the same value. Appended, and only a graph
 *     that names it behaves differently.
 * 82: apply_impulse gained impulse_strength_mode and
 *     impulse_strength_vertical, appended to both KernelActionDefinition and
 *     KernelActionTriggerDefinition. RADIAL (zero) is the standing meaning of
 *     impulse_strength -- normalize(direction) * strength -- so every catalog
 *     authored before this is bit-identical. SPLIT reads the two numbers as
 *     metres per second directly: horizontal scales the direction's X and Z,
 *     and vertical is an absolute signed Y increment rather than a scale on
 *     the direction's Y. It has to be absolute, because an area effect's
 *     direction is radial from the blast and a level blast leaves Y at
 *     roughly zero -- scaling it could never lift anything.
 * 81: apply_impulse gained impulse_lockout_ticks, appended to both
 *     KernelActionDefinition and KernelActionTriggerDefinition. It is the
 *     number of ticks the impulse holds the target's movement input off its
 *     own velocity, so a horizontal knockback survives the next input tick
 *     instead of being overwritten by it. Zero keeps the old behaviour, so a
 *     catalog that authors nothing is unchanged. KernelActionDefinition is
 *     embedded as KernelActionTriggerDefinition::actions[], so growing it
 *     shifts every trigger field after that array -- every managed mirror
 *     must add the same field to BOTH structs or the layout skews.
 * 80: KernelAreaEffectMechanicsDefinition gained hit_instigator, appended.
 *     Zero keeps the standing rule that an area effect never reaches whoever
 *     fired it; one lets it through, which is what a self-knockback needs. The
 *     struct is nested inside KernelProjectileMechanicsDefinition, so every
 *     managed mirror must add the same field or the parent's layout shifts.
 * 79: KernelWeaponMechanicsDefinition gained collision_mask, appended. Zero
 *     means the engine default, so a weapon that authors nothing keeps the
 *     shot it had.
 * 78: KernelSkeletonColliderDefinition::hit_zone changed meaning. It is a
 *     damage multiplier in hundredths, where KERNEL_HIT_ZONE_UNSCALED (100)
 *     leaves damage alone; it was previously an unused body-part id whose only
 *     value was zero. Layout and width are unchanged, so this is a semantic
 *     break rather than a structural one -- a catalog built against 77 would
 *     describe every volume as harmless.
 * 77: gameplay collision masks gained KERNEL_COLLISION_LAYER_LIMB, so a
 *     projectile, beam or prop trigger can name a rig's per-bone colliders as
 *     a target. Absent from every MASK_ aggregate, so nothing that does not
 *     name it changes.
 * 76: movement collision masks gained KERNEL_MOVEMENT_LAYER_LIMB, and the set
 *     of authorable bits moved to KERNEL_MOVEMENT_MASK_SUPPORTED.
 *     KERNEL_MOVEMENT_MASK_DEFAULT still means what zero selects and is
 *     unchanged, so an actor that authors no mask keeps its current blockers.
 * 75: (unchanged struct layout)
 * 74: KernelSkeletonBindingDefinition gained collider_count and
 *     colliders. Appended, but every managed mirror must add the same
 *     fields or the nested layout of KernelEntityTemplateDefinition shifts.
 * 73: status effects gained stack/refresh policies, stack state, and
 *     status-updated presentation events. All ABI fields are appended.
 * 72: status effects gained authoritative state queries and status-removed
 *     presentation events. All ABI fields are appended.
 * 71: remote action presentation events gained status-applied presentation
 *     metadata. All fields are appended to the public ABI.
 * 70: action graphs gained status actions and gameplay catalogs gained
 *     status effect definitions. All fields are appended to the public ABI.
 * 69: action graphs gained optional literal impulse directions. The direction
 *     vector is appended to the public gameplay ABI.
 * 68: action graphs gained apply_impulse and entity templates gained
 *     impulse_resistance. Both are appended to the public gameplay ABI.
 * 67: KernelMovementDefinition gained movement_collision_mask and
 *     KernelSkeletonBindingDefinition gained stance_crouch_meters. Both are
 *     appended, but every managed mirror of these structs must add the same
 *     field or the nested layout of KernelEntityTemplateDefinition shifts.
 */
#define KERNEL_ABI_VERSION 119u

#ifndef KERNEL_RPC
#define KERNEL_RPC(metadata)
#define KERNEL_RPC_INTERNAL(metadata)
#define KERNEL_RPC_STRUCT(metadata)
#endif

#define KERNEL_BUILD_INFO_TEXT_SIZE 128u
#define KERNEL_LAN_DISCOVERY_TEXT_SIZE 128u
#define KERNEL_LOG_MESSAGE_TEXT_SIZE 512u
#define KERNEL_LAN_DISCOVERY_DEFAULT_PORT 47777u
#define KERNEL_GAMEPLAY_CATALOG_ENTRY_PATH_SIZE 128u
#define KERNEL_GAMEPLAY_CATALOG_CONTENT_NAMESPACE_SIZE 64u
#define KERNEL_GAMEPLAY_CATALOG_SHA256_SIZE 32u
#define KERNEL_GAMEPLAY_CATALOG_SYNC_MAX_BUNDLE_SIZE UINT32_C(2097152)
#define KERNEL_GAMEPLAY_CATALOG_SYNC_DEFAULT_MAX_BUNDLE_SIZE \
    KERNEL_GAMEPLAY_CATALOG_SYNC_MAX_BUNDLE_SIZE
#define KERNEL_GAMEPLAY_CATALOG_SYNC_DEFAULT_TIMEOUT_MS UINT32_C(30000)
/* 256 MiB: a generated terrain's heightfield scene is ~1.64 bytes per 0.3 m
 * sample, ~36 MiB for a 1440 m map and ~145 MB for 2880 m, so maps past
 * 1440 m fit (docs/KERNEL_TERRAIN_GENERATION_PLAN.md T5; was 64 MiB until
 * 2026-11-30). The artifact is built in-process on each end, never sent.
 * Not a layout change: the managed package mirrors the value
 * (KernelConstants.StaticCollisionSceneMaxBytes) and checks it first. */
#define KERNEL_STATIC_COLLISION_SCENE_MAX_BYTES UINT32_C(268435456)
#define KERNEL_STATIC_COLLISION_LAYER_TERRAIN UINT32_C(1)

#define KERNEL_MAX_WEAPON_SLOTS 8u
#define KERNEL_MAX_SKELETON_LEGS 8u
#define KERNEL_MAX_FOOTHOLD_CANDIDATES 8u
/*
 * Per-bone colliders on one rig. The three base rigs carry 12 (biped), 9
 * (quadruped) and 7 (tripod), so this leaves room without letting a rig register
 * an unbounded number of physics bodies: every one of these becomes a Jolt body
 * per actor, refreshed twice per tick by sync_entity_colliders_from_world.
 */
#define KERNEL_MAX_SKELETON_COLLIDERS 16u
/* Boxes fixed to one actor's body (KernelEntityTemplateDefinition::body_boxes);
 * each is a physics body, as a bone's collider is. */
#define KERNEL_MAX_BODY_BOXES 4u

/* KernelEntityTemplateDefinition::immune_effects. By kind, where
 * force_resistance is one number every effect is weighed against. */
/* apply_impulse. */
#define KERNEL_IMMUNE_EFFECT_IMPULSE UINT32_C(0x00000001)
/* apply_pull. */
#define KERNEL_IMMUNE_EFFECT_PULL UINT32_C(0x00000002)
/* A status whose on_apply runs apply_suspend_movement (the water bubble). */
#define KERNEL_IMMUNE_EFFECT_SUSPEND UINT32_C(0x00000004)
/* A status whose on_apply runs apply_block_movement (paralysis). */
#define KERNEL_IMMUNE_EFFECT_PARALYSIS UINT32_C(0x00000008)
/* A prop's trigger volume: on_enter, on_overlap and on_exit never run for it.
 * A portal still takes it. */
#define KERNEL_IMMUNE_EFFECT_TRIGGER_VOLUME UINT32_C(0x00000010)
#define KERNEL_IMMUNE_EFFECT_ALL UINT32_C(0x0000001F)

#define KERNEL_GAMEPLAY_CATALOG_LOAD_STATUS_FAILED UINT32_C(0)
#define KERNEL_GAMEPLAY_CATALOG_LOAD_STATUS_SUCCESS UINT32_C(1)

#define KERNEL_GAMEPLAY_CATALOG_LOAD_ERROR_NONE UINT32_C(0)
#define KERNEL_GAMEPLAY_CATALOG_LOAD_ERROR_INVALID_ARGUMENT UINT32_C(1)
#define KERNEL_GAMEPLAY_CATALOG_LOAD_ERROR_INVALID_YAML UINT32_C(2)
#define KERNEL_GAMEPLAY_CATALOG_LOAD_ERROR_UNSUPPORTED_CATALOG_VERSION UINT32_C(3)
#define KERNEL_GAMEPLAY_CATALOG_LOAD_ERROR_UNKNOWN_FIELD UINT32_C(4)
#define KERNEL_GAMEPLAY_CATALOG_LOAD_ERROR_MISSING_REQUIRED_FIELD UINT32_C(5)
#define KERNEL_GAMEPLAY_CATALOG_LOAD_ERROR_INVALID_FIELD_TYPE UINT32_C(6)
#define KERNEL_GAMEPLAY_CATALOG_LOAD_ERROR_INVALID_ENUM_VALUE UINT32_C(7)
#define KERNEL_GAMEPLAY_CATALOG_LOAD_ERROR_DUPLICATE_TEMPLATE_ID UINT32_C(8)
#define KERNEL_GAMEPLAY_CATALOG_LOAD_ERROR_DUPLICATE_TEMPLATE_NAME UINT32_C(9)
#define KERNEL_GAMEPLAY_CATALOG_LOAD_ERROR_MISSING_TEMPLATE_REFERENCE UINT32_C(10)
#define KERNEL_GAMEPLAY_CATALOG_LOAD_ERROR_INVALID_NUMERIC_RANGE UINT32_C(11)
#define KERNEL_GAMEPLAY_CATALOG_LOAD_ERROR_INVALID_ARCHIVE_PATH UINT32_C(12)
#define KERNEL_GAMEPLAY_CATALOG_LOAD_ERROR_DUPLICATE_ARCHIVE_ENTRY UINT32_C(13)
#define KERNEL_GAMEPLAY_CATALOG_LOAD_ERROR_MISSING_BUNDLE_ENTRY UINT32_C(14)
#define KERNEL_GAMEPLAY_CATALOG_LOAD_ERROR_KERNEL_REJECTED_CATALOG UINT32_C(15)
#define KERNEL_GAMEPLAY_CATALOG_LOAD_ERROR_UNKNOWN UINT32_C(255)

#define KERNEL_GAMEPLAY_CATALOG_LOAD_SOURCE_UNKNOWN UINT32_C(0)
#define KERNEL_GAMEPLAY_CATALOG_LOAD_SOURCE_FILESYSTEM UINT32_C(1)
#define KERNEL_GAMEPLAY_CATALOG_LOAD_SOURCE_BUNDLE UINT32_C(2)

#define KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_UNKNOWN UINT32_C(0)
#define KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_CATALOG UINT32_C(1)
#define KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_WEAPON UINT32_C(2)
#define KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_PROJECTILE UINT32_C(3)
#define KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTOR UINT32_C(4)
#define KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_COLLIDER UINT32_C(5)
#define KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ACTION UINT32_C(6)
#define KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_ITEM UINT32_C(7)
#define KERNEL_GAMEPLAY_CATALOG_TEMPLATE_KIND_GAME_RULE UINT32_C(8)

#define KERNEL_CAPABILITY_CLIENT_MODE UINT64_C(0x0000000000000001)
#define KERNEL_CAPABILITY_LISTEN_SERVER_MODE UINT64_C(0x0000000000000002)
#define KERNEL_CAPABILITY_DEDICATED_SERVER_MODE UINT64_C(0x0000000000000004)
#define KERNEL_CAPABILITY_INPUT_SUBMISSION UINT64_C(0x0000000000000008)
#define KERNEL_CAPABILITY_RENDER_STATES UINT64_C(0x0000000000000010)
#define KERNEL_CAPABILITY_EVENT_POLLING UINT64_C(0x0000000000000020)
#define KERNEL_CAPABILITY_CLIENT_PREDICTION UINT64_C(0x0000000000000040)
#define KERNEL_CAPABILITY_SNAPSHOT_INTERPOLATION UINT64_C(0x0000000000000080)
#define KERNEL_CAPABILITY_LAG_COMPENSATED_HITSCAN UINT64_C(0x0000000000000100)
#define KERNEL_CAPABILITY_LOCAL_PLAYER_INFO UINT64_C(0x0000000000000200)
#define KERNEL_CAPABILITY_SERVER_ENTITY_CREATE UINT64_C(0x0000000000000400)
#define KERNEL_CAPABILITY_SERVER_ENTITY_DESTROY UINT64_C(0x0000000000000800)
#define KERNEL_CAPABILITY_SERVER_ENTITY_TRANSFORM_WRITE UINT64_C(0x0000000000001000)
#define KERNEL_CAPABILITY_SERVER_ENTITY_VELOCITY_WRITE UINT64_C(0x0000000000002000)
#define KERNEL_CAPABILITY_SERVER_ENTITY_STATE_WRITE UINT64_C(0x0000000000004000)
#define KERNEL_CAPABILITY_SERVER_ENTITY_QUERY UINT64_C(0x0000000000008000)
#define KERNEL_CAPABILITY_SERVER_RELEVANCE_FILTER UINT64_C(0x0000000000010000)
#define KERNEL_CAPABILITY_LAG_COMPENSATED_PROJECTILE UINT64_C(0x0000000000020000)
#define KERNEL_CAPABILITY_EVENT_PRESENTATION_TIME UINT64_C(0x0000000000040000)
#define KERNEL_CAPABILITY_RENDER_STATES_AT_TIME UINT64_C(0x0000000000080000)
#define KERNEL_CAPABILITY_SERVER_MECHANICS_CONFIG UINT64_C(0x0000000000100000)
#define KERNEL_CAPABILITY_WEAPON_METADATA_QUERY UINT64_C(0x0000000000200000)
#define KERNEL_CAPABILITY_PROJECTILE_RESPONSE_MASKS UINT64_C(0x0000000000800000)
#define KERNEL_CAPABILITY_HOMING_PROJECTILES UINT64_C(0x0000000002000000)
#define KERNEL_CAPABILITY_LAN_DISCOVERY UINT64_C(0x0000000004000000)
#define KERNEL_CAPABILITY_GAMEPLAY_CATALOG UINT64_C(0x0000000008000000)
#define KERNEL_CAPABILITY_PROJECTILE_SPAWN_BATCH UINT64_C(0x0000000010000000)
#define KERNEL_CAPABILITY_DEBUG_RECORDS UINT64_C(0x0000000020000000)
#define KERNEL_CAPABILITY_COLLIDER_SHAPE_QUERY UINT64_C(0x0000000040000000)
#define KERNEL_CAPABILITY_BENCHMARK_STATS UINT64_C(0x0000000080000000)
#define KERNEL_CAPABILITY_NETWORK_STATS UINT64_C(0x0000000100000000)
#define KERNEL_CAPABILITY_ENTITY_LIFECYCLE_EVENTS UINT64_C(0x0000000200000000)
#define KERNEL_CAPABILITY_VISION_STATE_QUERY UINT64_C(0x0000000400000000)
#define KERNEL_CAPABILITY_GAMEPLAY_CATALOG_SYNC UINT64_C(0x0000000800000000)
#define KERNEL_CAPABILITY_CONTROL_PLANE_RPC UINT64_C(0x0000001000000000)
#define KERNEL_CAPABILITY_ACTION_TIMELINE UINT64_C(0x0000002000000000)
#define KERNEL_CAPABILITY_LOCAL_ACTION_RESULTS UINT64_C(0x0000004000000000)
#define KERNEL_CAPABILITY_REMOTE_ACTION_PRESENTATION UINT64_C(0x0000008000000000)
#define KERNEL_CAPABILITY_ACTION_INTENTS UINT64_C(0x0000010000000000)
#define KERNEL_CAPABILITY_ITEM_PROP_SYSTEM UINT64_C(0x0000020000000000)
#define KERNEL_CAPABILITY_SKELETON_RENDER_STATES UINT64_C(0x0000040000000000)
#define KERNEL_CAPABILITY_SKELETON_BIND_POSE UINT64_C(0x0000080000000000)
#define KERNEL_CAPABILITY_LOCAL_WEAPON_STATE UINT64_C(0x0000100000000000)
#define KERNEL_CAPABILITY_SERVER_ENTITY_MOVEMENT_MASK_WRITE UINT64_C(0x0000200000000000)
#define KERNEL_CAPABILITY_SERVER_ENTITY_REVIVE UINT64_C(0x0000400000000000)
#define KERNEL_CAPABILITY_SERVER_INVENTORY_CLEAR UINT64_C(0x0000800000000000)
#define KERNEL_CAPABILITY_LOCAL_SHELTER_STATE UINT64_C(0x0002000000000000)
/* Kernel_SendGameMessage, Kernel_PollGameMessages,
 * Kernel_ServerSendGameMessage and Kernel_ServerPollGameMessages (ABI 101). */
#define KERNEL_CAPABILITY_GAME_MESSAGES UINT64_C(0x0004000000000000)
/* Kernel_PollLogMessages. Additive within ABI 93: check this flag, not the
 * version, before calling it. */
#define KERNEL_CAPABILITY_LOG_CAPTURE UINT64_C(0x0001000000000000)
/* Kernel_ServerSetFallDeathHeight. Additive within ABI 108: check this flag,
 * not the version, before calling it. */
#define KERNEL_CAPABILITY_SERVER_FALL_DEATH_HEIGHT UINT64_C(0x0008000000000000)
/* Kernel_ServerQueryDamageRecords. Additive within ABI 109: check this flag,
 * not the version, before calling it. */
#define KERNEL_CAPABILITY_SERVER_DAMAGE_RECORDS UINT64_C(0x0010000000000000)
/* Kernel_SubmitAgentCommand, Kernel_PollAgentCommandOutcomes,
 * Kernel_ServerPollAgentCommands and Kernel_ServerSendAgentCommandOutcome.
 * Additive within ABI 109: check this flag, not the version, before calling
 * them. */
#define KERNEL_CAPABILITY_AGENT_COMMANDS UINT64_C(0x0020000000000000)
/* Kernel_AddStaticSceneSlot and Kernel_RemoveStaticSceneSlot (the scene
 * table, docs/SCENE_TABLE_PLAN.md). Additive within ABI 109: check this flag,
 * not the version, before calling them. */
#define KERNEL_CAPABILITY_STATIC_SCENE_SLOTS UINT64_C(0x0040000000000000)
/* Kernel_SetStaticScenePlayerBarriers and KERNEL_MOVEMENT_LAYER_PLAYER_BARRIER
 * (docs/LEVEL_AUTHORING_TOOLS_PLAN.md). Additive within ABI 109: check this
 * flag, not the version, before calling it or authoring the layer. */
#define KERNEL_CAPABILITY_PLAYER_BARRIERS UINT64_C(0x0080000000000000)
/* Kernel_ServerCreatePortal and Kernel_ServerSetEntityPortalBlocked: a portal
 * whose destination the server picks at run time, and actors a portal will not
 * take. Additive within ABI 109: check this flag, not the version, before
 * calling them. */
#define KERNEL_CAPABILITY_SERVER_PORTALS UINT64_C(0x0100000000000000)
/* Kernel_ServerCreatePortalWithExitRotation: a server-placed portal whose exit
 * prop stands turned as the server says (roll and pitch included: a hatch lying
 * flat, or hanging face down over a drop) instead of turned to its arrivals'
 * heading. Additive within ABI 110: check this flag, not the version. */
#define KERNEL_CAPABILITY_SERVER_PORTAL_EXIT_ROTATION UINT64_C(0x0200000000000000)
/* Kernel_ServerApplyStatusEffect: a status put on an entity by the server
 * itself, for as long as the catalog says or as long as the server says.
 * Additive within ABI 110: check this flag, not the version. */
#define KERNEL_CAPABILITY_SERVER_APPLY_STATUS_EFFECT UINT64_C(0x0400000000000000)
/* Kernel_ServerRemoveStatusEffect: ends a status on an entity when the server
 * says, however long it had left. Additive within ABI 114: check this flag,
 * not the version. */
#define KERNEL_CAPABILITY_SERVER_REMOVE_STATUS_EFFECT UINT64_C(0x0800000000000000)
/* KernelEntityTriggerActionType_ApplyDamageTaken: a status that multiplies
 * the damage its subject takes and keeps its health above a floor. Additive
 * within ABI 114: check this flag, not the version. */
#define KERNEL_CAPABILITY_DAMAGE_TAKEN_STATUS UINT64_C(0x1000000000000000)

#define KERNEL_SKELETON_RENDER_STATUS_SUCCESS UINT32_C(0)
#define KERNEL_SKELETON_RENDER_STATUS_INSUFFICIENT_CAPACITY UINT32_C(1)
#define KERNEL_SKELETON_RENDER_STATUS_INVALID_ARGUMENT UINT32_C(2)

#define KERNEL_SKELETON_POSE_FLAG_BIND_POSE UINT32_C(0x00000001)
#define KERNEL_SKELETON_POSE_FLAG_PROCEDURAL UINT32_C(0x00000002)

typedef enum KernelFootholdQueryType {
    KernelFootholdQueryType_None = 0,
    KernelFootholdQueryType_Raycast = 1,
} KernelFootholdQueryType;
#define KERNEL_SKELETON_RENDER_RESULT_FLAG_AT_TIME UINT32_C(0x00000001)

#define KERNEL_COLLISION_LAYER_PLAYER_SIDE UINT32_C(0x00000001)
#define KERNEL_COLLISION_LAYER_HOSTILE_SIDE UINT32_C(0x00000002)
#define KERNEL_COLLISION_LAYER_PROJECTILE UINT32_C(0x00000004)
/*
 * A rig's per-bone colliders, as a gameplay target rather than as something to
 * walk into. Distinct from KERNEL_MOVEMENT_LAYER_LIMB below, which happens to
 * carry a different value in a different bit space -- these two are never
 * interchangeable and the value matching anything there is a coincidence.
 *
 * Since ABI 106 every limb belongs to an actor that is hit on its bones (a
 * bounds actor), and any mask that reaches that actor reaches them, so naming
 * this adds nothing. It is still accepted, and still absent from every MASK_
 * aggregate, for a limb without bounds should one ever exist.
 */
#define KERNEL_COLLISION_LAYER_LIMB UINT32_C(0x00000008)

/*
 * hit_zone is a damage multiplier in hundredths, not a body-part id: 100 is
 * unscaled, 50 halves the damage a hit on that volume does, 0 makes it harmless.
 * The name is the common one for "where you were hit"; what this field carries
 * is what being hit there costs.
 *
 * Hundredths rather than a float so the field keeps its width and the ABI its
 * layout. Authoring is decimal -- 0.5 in YAML becomes 50 here -- and the step is
 * therefore 0.01.
 *
 * Unspecified must read as KERNEL_HIT_ZONE_UNSCALED and never as zero, or a
 * volume nobody authored would be immune.
 */
#define KERNEL_HIT_ZONE_UNSCALED UINT16_C(100)
#define KERNEL_COLLISION_LAYER_AGENT_VISION UINT32_C(0x00000010)
#define KERNEL_COLLISION_LAYER_NEUTRAL UINT32_C(0x00000020)
#define KERNEL_COLLISION_LAYER_TERRAIN UINT32_C(0x00000040)
#define KERNEL_COLLISION_LAYER_STATIC_OBSTACLE UINT32_C(0x00000080)
#define KERNEL_COLLISION_LAYER_PROP UINT32_C(0x00000100)
#define KERNEL_COLLISION_MASK_NONE UINT32_C(0x00000000)
#define KERNEL_COLLISION_MASK_DAMAGEABLE \
    (KERNEL_COLLISION_LAYER_PLAYER_SIDE | KERNEL_COLLISION_LAYER_HOSTILE_SIDE | \
     KERNEL_COLLISION_LAYER_NEUTRAL)
#define KERNEL_COLLISION_MASK_ACTOR KERNEL_COLLISION_MASK_DAMAGEABLE
#define KERNEL_COLLISION_MASK_PROP KERNEL_COLLISION_LAYER_PROP
#define KERNEL_COLLISION_MASK_STATIC_WORLD \
    (KERNEL_COLLISION_LAYER_TERRAIN | \
     KERNEL_COLLISION_LAYER_STATIC_OBSTACLE)

/*
 * Movement layers, for KernelMovementDefinition::movement_collision_mask.
 *
 * Deliberately a separate bit space from KERNEL_COLLISION_LAYER_* above. Those
 * are gameplay categories -- which side something is on, and what may damage it
 * -- and they are matched against a hit's gameplay_category. These say what kind
 * of geometry blocks a body, and are matched against the physics layer a shape
 * lives in. The two are filtered on different axes and their bits do not
 * correspond; keeping them apart is what stops "hostile_side" from being written
 * where "terrain" was meant and silently passing.
 */
#define KERNEL_MOVEMENT_LAYER_TERRAIN UINT32_C(0x00000001)
#define KERNEL_MOVEMENT_LAYER_STATIC_OBSTACLE UINT32_C(0x00000002)
#define KERNEL_MOVEMENT_LAYER_ACTOR UINT32_C(0x00000008)
/*
 * A rig's per-bone colliders. Deliberately absent from
 * KERNEL_MOVEMENT_MASK_DEFAULT: a legged actor contributes a dozen boxes where
 * every other actor contributes one capsule, so limbs stay opt-in and only a
 * template that names them pays for them.
 */
#define KERNEL_MOVEMENT_LAYER_LIMB UINT32_C(0x00000010)
/*
 * Player barriers (KernelPlayerBarrierBox): invisible walls a scene puts at
 * its edges. Absent from KERNEL_MOVEMENT_MASK_DEFAULT, so only a template that
 * names this layer -- the player's -- is stopped by them; every other actor
 * walks through. Additive within ABI 109, with
 * KERNEL_CAPABILITY_PLAYER_BARRIERS.
 */
#define KERNEL_MOVEMENT_LAYER_PLAYER_BARRIER UINT32_C(0x00000020)
/*
 * What zero means: the mask an actor gets when its template authors none.
 */
#define KERNEL_MOVEMENT_MASK_DEFAULT \
    (KERNEL_MOVEMENT_LAYER_TERRAIN | \
     KERNEL_MOVEMENT_LAYER_STATIC_OBSTACLE | \
     KERNEL_MOVEMENT_LAYER_ACTOR)
/*
 * What may be authored, which is a superset of the default. Kept apart from it
 * so that adding an opt-in layer cannot silently widen what an actor with no
 * authored mask collides with.
 */
#define KERNEL_MOVEMENT_MASK_SUPPORTED \
    (KERNEL_MOVEMENT_MASK_DEFAULT | KERNEL_MOVEMENT_LAYER_LIMB | \
     KERNEL_MOVEMENT_LAYER_PLAYER_BARRIER)

/*
 * Visual flags are composable presentation hints, never gameplay authority.
 * Zero means that no flags are active, not that presentation state is unknown.
 * Published bits retain their meaning for the lifetime of the ABI.
 * Bits 0-7 are kernel core state/validity; bits 8-15 are action presentation.
 *
 * Animation state       Kernel API condition
 * --------------------  ----------------------------------------------------
 * Moving                visual_flags & KERNEL_VISUAL_FLAG_MOVING
 * Reloading             visual_flags & KERNEL_VISUAL_FLAG_RELOADING
 * Dead                  visual_flags & KERNEL_VISUAL_FLAG_DEAD
 * Staggered             visual_flags & KERNEL_VISUAL_FLAG_STAGGERED
 * Aiming                visual_flags & KERNEL_VISUAL_FLAG_AIMING
 * Suspended             visual_flags & KERNEL_VISUAL_FLAG_SUSPENDED (a status
 *                       holds it in the air: the water bubble; ABI 102)
 * Hovering              visual_flags & KERNEL_VISUAL_FLAG_HOVERING (a status
 *                       hover holds it above the ground; never together with
 *                       FALLING or GROUNDED; ABI 109)
 * Downed                visual_flags & KERNEL_VISUAL_FLAG_DOWNED (a status
 *                       holds it where it lies: paralysis; ABI 110)
 * Sprinting             visual_flags & KERNEL_VISUAL_FLAG_SPRINTING (moving
 *                       at its sprint speed; ABI 111)
 * Slipping              visual_flags & KERNEL_VISUAL_FLAG_SLIPPING (a slip
 *                       slide, or down after one; ABI 112). Its fall and its
 *                       down add KERNEL_VISUAL_FLAG_SLIP_FALLING and
 *                       _SLIP_DOWN (ABI 116)
 * Firing                visual_flags & KERNEL_VISUAL_FLAG_FIRING, or
 *                       action.phase == KernelActionPhase_Active
 * Windup                action.phase == KernelActionPhase_Windup
 * Recovery              action.phase == KernelActionPhase_Recovery
 * Idle                  No Moving, Reloading, Dead, or Firing flag, and
 *                       action.phase == KernelActionPhase_None
 *
 * animation_state remains available for ABI compatibility, but should not be
 * used to derive Idle, Moving, or Firing presentation.
 */
#define KERNEL_VISUAL_FLAG_MOVING UINT32_C(0x00000001)
#define KERNEL_VISUAL_FLAG_RELOADING UINT32_C(0x00000002)
#define KERNEL_VISUAL_FLAG_DEAD UINT32_C(0x00000004)
#define KERNEL_VISUAL_FLAG_HP_UNKNOWN UINT32_C(0x00000008)
#define KERNEL_VISUAL_FLAG_GROUNDED UINT32_C(0x00000010)
#define KERNEL_VISUAL_FLAG_FALLING UINT32_C(0x00000020)
#define KERNEL_VISUAL_FLAG_LANDED UINT32_C(0x00000040)
#define KERNEL_VISUAL_FLAG_STAGGERED UINT32_C(0x00000080)
#define KERNEL_VISUAL_FLAG_AIMING UINT32_C(0x00000100)
#define KERNEL_VISUAL_FLAG_FIRING UINT32_C(0x00000200)
/* Core state, but bits 0-7 are full. */
#define KERNEL_VISUAL_FLAG_SUSPENDED UINT32_C(0x00000400)
/* Impulse flight. Predicted locally when the client resolves its own impulse;
 * ordinary movement, suspension drops and knockdown recovery do not set it. */
#define KERNEL_VISUAL_FLAG_KNOCKED_BACK UINT32_C(0x00000800)
/* A leap the actor's own AI started: a flight to a solved landing spot and
 * tick, under the authority's control until it lands. Never set together
 * with KNOCKED_BACK -- a knockback ends the leap. */
#define KERNEL_VISUAL_FLAG_LEAPING UINT32_C(0x00001000)
/* A charge the actor's own AI started: a run in a straight line at a fixed
 * speed, under the authority's control, that hits whoever it runs into. Ends
 * on the first hit, on a wall (the charger staggers), on a stagger, or on its
 * tick count. */
#define KERNEL_VISUAL_FLAG_CHARGING UINT32_C(0x00002000)
/* A status hover (apply_hover_movement): held at a clearance above the
 * ground, off it the whole time. */
#define KERNEL_VISUAL_FLAG_HOVERING UINT32_C(0x00004000)
/* A status holds the actor where it is (apply_block_movement, ABI 110): it
 * does not move itself, though a push still carries it. The last bit the
 * snapshot's 16-bit flags carry. */
#define KERNEL_VISUAL_FLAG_DOWNED UINT32_C(0x00008000)
/* Moving at its sprint speed this tick (ABI 111). */
#define KERNEL_VISUAL_FLAG_SPRINTING UINT32_C(0x00010000)
/* A slip (apply_slip, ABI 112): sliding out of the actor's control, or down
 * after the slide. Not set for a slide that left the ground: that is a
 * knockback's fall. */
#define KERNEL_VISUAL_FLAG_SLIPPING UINT32_C(0x00020000)
/* Which part of a slip (ABI 116), only with SLIPPING: its feet spinning before
 * the slide, or down after it. SLIPPING with neither is the slide. */
#define KERNEL_VISUAL_FLAG_SLIP_FALLING UINT32_C(0x00040000)
#define KERNEL_VISUAL_FLAG_SLIP_DOWN UINT32_C(0x00080000)
/* The player's own jump (InputButton_MoveJump, additive within ABI 118): in
 * the air under its own steering, free to fire and to charge. Never set
 * together with KNOCKED_BACK -- a knockback ends the jump. */
#define KERNEL_VISUAL_FLAG_JUMPING UINT32_C(0x00100000)

#define KERNEL_MAX_VISIBLE_HOSTILES 16u
#define KERNEL_MAX_VISIBLE_ALLIES 16u
#define KERNEL_MAX_VISIBLE_NEUTRALS 16u

#define KERNEL_ENTITY_COMPONENT_TRANSFORM UINT32_C(0x00000001)
#define KERNEL_ENTITY_COMPONENT_VELOCITY UINT32_C(0x00000002)
#define KERNEL_ENTITY_COMPONENT_HEALTH UINT32_C(0x00000004)
#define KERNEL_ENTITY_COMPONENT_WEAPON_STATE UINT32_C(0x00000008)
#define KERNEL_ENTITY_COMPONENT_HITBOX UINT32_C(0x00000010)
#define KERNEL_ENTITY_COMPONENT_AGENT_RUNTIME UINT32_C(0x00000020)
#define KERNEL_ENTITY_COMPONENT_SENTRY_RUNTIME UINT32_C(0x00000040)
#define KERNEL_ENTITY_COMPONENT_SERVER_ONLY UINT32_C(0x00000100)
#define KERNEL_ENTITY_COMPONENT_SKELETON UINT32_C(0x00000200)

#ifdef __cplusplus
extern "C" {
#endif

typedef struct KernelAbiInfo {
    uint32_t struct_size;
    uint32_t abi_version;
    uint32_t kernel_config_size;
    uint32_t player_input_size;
    uint32_t render_entity_state_size;
    uint32_t kernel_event_size;
    uint32_t local_player_info_size;
    uint32_t server_entity_create_info_size;
    uint32_t server_entity_state_size;
    uint32_t weapon_mechanics_definition_size;
    uint32_t projectile_mechanics_definition_size;
    uint32_t area_effect_mechanics_definition_size;
    uint32_t beam_mechanics_definition_size;
    uint32_t combat_state_definition_size;
    uint32_t homing_mechanics_definition_size;
    uint32_t homing_state_size;
    uint32_t lan_discovery_server_config_size;
    uint32_t lan_discovery_query_config_size;
    uint32_t lan_discovery_result_size;
    uint64_t capability_flags;
    uint32_t gameplay_catalog_definition_size;
    uint32_t prop_population_rule_definition_size;
    uint32_t gameplay_catalog_load_result_size;
    uint32_t gameplay_catalog_load_options_size;
    uint32_t actor_template_definition_size;
    uint32_t projectile_template_definition_size;
    uint32_t collider_template_definition_size;
    uint32_t collider_binding_definition_size;
    uint32_t benchmark_stats_size;
    uint32_t network_stats_config_size;
    uint32_t network_stats_size;
    uint32_t debug_record_filter_size;
    uint32_t debug_info_size;
    uint32_t collider_shape_query_size;
    uint32_t collider_shape_view_size;
    uint32_t agent_vision_config_size;
    uint32_t vision_state_query_size;
    uint32_t vision_state_view_size;
    uint32_t gameplay_catalog_manifest_size;
    uint32_t gameplay_catalog_sync_status_size;
    uint32_t entity_template_definition_size;
    uint32_t entity_ai_definition_size;
    uint32_t action_template_definition_size;
    uint32_t action_runtime_view_size;
    uint32_t local_action_result_size;
    uint32_t remote_action_presentation_event_size;
    uint32_t action_intent_size;
    uint32_t action_input_size;
    uint32_t item_template_definition_size;
    uint32_t gameplay_request_size;
    uint32_t gameplay_request_outcome_size;
    uint32_t item_instance_view_size;
    uint32_t inventory_container_view_size;
    uint32_t inventory_delta_size;
    uint32_t bone_local_transform_size;
    uint32_t skeleton_render_state_size;
    uint32_t skeleton_render_state_result_size;
    uint32_t skeleton_asset_definition_size;
    uint32_t skeleton_binding_definition_size;
    uint32_t skeleton_leg_definition_size;
    uint32_t status_effect_view_size;
    uint32_t local_weapon_state_size;
    uint32_t local_shelter_state_size;
    uint32_t game_message_size;
} KernelAbiInfo;

typedef struct KernelBuildInfo {
    uint32_t struct_size;
    char module_name[KERNEL_BUILD_INFO_TEXT_SIZE];
    char module_file_name[KERNEL_BUILD_INFO_TEXT_SIZE];
    char module_version[KERNEL_BUILD_INFO_TEXT_SIZE];
    uint32_t protocol_version;
    uint32_t snapshot_schema_version;
    uint32_t packet_schema_version;
    char git_commit[KERNEL_BUILD_INFO_TEXT_SIZE];
    char build_timestamp[KERNEL_BUILD_INFO_TEXT_SIZE];
    char build_platform[KERNEL_BUILD_INFO_TEXT_SIZE];
    char build_config[KERNEL_BUILD_INFO_TEXT_SIZE];
    char compiler_info[KERNEL_BUILD_INFO_TEXT_SIZE];
} KernelBuildInfo;

typedef struct KernelLocalPlayerInfo {
    uint32_t peer_id;
    uint32_t player_net_id;
    uint32_t has_welcome;
    uint32_t connected;
} KernelLocalPlayerInfo;

/* KernelLocalWeaponState::flags. */
#define KERNEL_LOCAL_WEAPON_STATE_FLAG_RELOADING UINT8_C(0x01)
/* weapon_id names a weapon. Clear when a client has a slot from the server but
 * no combat state of its own to look the slot up in; weapon id 0 is a real
 * weapon, so the id alone cannot say so. */
#define KERNEL_LOCAL_WEAPON_STATE_FLAG_WEAPON_ID_VALID UINT8_C(0x02)

/*
 * The local player's active weapon, for a HUD.
 *
 * On a dedicated or listen server this is read straight from the authoritative
 * world, and ammo == authoritative_ammo.
 *
 * On a client, active_weapon_slot, the reloading flag and authoritative_ammo
 * come from the newest owner snapshot carrying the weapon block, and
 * authoritative_tick is that snapshot's server tick. ammo is authoritative_ammo
 * less the primary-fire commits this client has predicted on inputs the server
 * has not yet acknowledged through last_processed_input_seq, clamped at zero.
 * A commit the server rejects stops being charged when its local action result
 * arrives, or when the action times out.
 */
typedef struct KernelLocalWeaponState {
    uint32_t struct_size;
    uint32_t authoritative_tick;
    uint32_t weapon_id;
    uint8_t active_weapon_slot;
    uint8_t flags;
    uint16_t ammo;
    uint16_t authoritative_ammo;
    uint16_t reserved0;
} KernelLocalWeaponState;

/*
 * The building the local player is inside, for the interface a building opens.
 * shelter_net_id is 0 when the player is outside every building.
 *
 * On a listen server this is read straight from the authoritative world. On a
 * client it is what the last owner snapshot said (authoritative_tick is that
 * snapshot's tick): the server moves a player in and out a tick after it
 * activates the building, so this changes when the snapshot carrying it lands,
 * not when the activation is sent.
 *
 * ui_id is the open_ui id the building's on_activated graph names -- which
 * interface to show -- looked up from the client's own catalog by the
 * building's template. 0 when outside, or when the building names none.
 */
typedef struct KernelLocalShelterState {
    uint32_t struct_size;
    uint32_t shelter_net_id;
    uint32_t ui_id;
    uint32_t authoritative_tick;
} KernelLocalShelterState;

typedef struct KernelLANDiscoveryServerConfig {
    uint32_t struct_size;
    uint16_t discovery_port;
    uint16_t server_endpoint_port;
    char server_name[KERNEL_LAN_DISCOVERY_TEXT_SIZE];
} KernelLANDiscoveryServerConfig;

typedef struct KernelLANDiscoveryQueryConfig {
    uint32_t struct_size;
    uint16_t discovery_port;
    uint32_t timeout_ms;
} KernelLANDiscoveryQueryConfig;

typedef struct KernelLANDiscoveryResult {
    uint32_t struct_size;
    char server_name[KERNEL_LAN_DISCOVERY_TEXT_SIZE];
    char server_endpoint_ip[KERNEL_LAN_DISCOVERY_TEXT_SIZE];
    uint16_t server_endpoint_port;
    char module_version[KERNEL_BUILD_INFO_TEXT_SIZE];
    uint32_t protocol_version;
    uint32_t snapshot_schema_version;
    uint32_t packet_schema_version;
    char git_commit[KERNEL_BUILD_INFO_TEXT_SIZE];
    uint32_t compatible;
} KernelLANDiscoveryResult;

typedef enum KernelMode {
    KernelMode_Client = 0,
    KernelMode_ListenServer = 1,
    KernelMode_DedicatedServer = 2,
} KernelMode;

typedef enum KernelEventType {
    KernelEventType_Connected = 0,
    KernelEventType_Disconnected = 1,
    KernelEventType_PlayerJoined = 2,
    KernelEventType_PlayerLeft = 3,
    KernelEventType_EntitySpawned = 4,
    KernelEventType_EntityDestroyed = 5,
    KernelEventType_FireConfirmed = 6,
    KernelEventType_HitConfirmed = 7,
    KernelEventType_DamageApplied = 8,
    KernelEventType_Explosion = 9,
    KernelEventType_MissionStateChanged = 10,
    KernelEventType_Error = 11,
    KernelEventType_ActorLanded = 12,
    KernelEventType_HealthChanged = 13,
    /* An actor's stagger meter crossed its threshold: any in-flight action is
     * interrupted and new actions are refused until the stagger ends. `code`
     * carries the stagger duration in ticks. */
    KernelEventType_Staggered = 14,
    /* Damage took an entity's health to zero this tick. Emitted for every such
     * entity before its death policy runs, so it fires whether the entity is
     * then destroyed or left dormant. `peer_id` is the damage's source peer and
     * `code` the instigating entity's net id (0 when unknown). Server-local:
     * never replicated. Setting health to zero directly does not emit it. */
    KernelEventType_EntityDied = 15,
    /* An open_ui action ran: a building's on_activated graph asked for its
     * interface. `net_id` is the building, `related_net_id` the actor that
     * activated it, `peer_id` that actor's owner peer and `code` the ui_id the
     * graph named. What the interface does, and whether the actor goes inside,
     * is the server's to decide. Server-local: never replicated. */
    KernelEventType_UiOpened = 16,
    /* An actor went into a building or came out of one. `net_id` is the actor,
     * `peer_id` its owner peer, `code` the building it is now inside, or 0
     * when it left, and `related_net_id` the building it left, or 0 when it
     * entered. Not emitted when the actor itself is removed (a disconnect).
     * Server-local: never replicated. */
    KernelEventType_ShelterChanged = 17,
    /* A portal moved an actor (ABI 103), on every client that sees it,
     * including its own. `net_id` is the actor, `code` the portal's entity
     * template id -- whose KernelPortalDefinition says where it went and
     * which way it faces -- and `related_net_id` the portal, which the
     * client may no longer see. `tick` is the server tick whose snapshot
     * first has it there. A client's own player is drawn there already;
     * this is what tells it to turn the camera and end any transition.
     * `code` zero is a blink, the Teleport staff's move (ABI 113), and
     * KERNEL_ACTOR_TELEPORT_CODE_PLACED a move the server made through
     * Kernel_ServerSetEntityTransform -- a respawn, a return to camp --
     * (additive within ABI 114); neither has a portal. */
    KernelEventType_ActorTeleported = 18,
} KernelEventType;

/* KernelEventType_ActorTeleported's `code` for a server placement: no portal
 * template is this, and it is not zero, so a client that plays the Teleport
 * staff's shot on zero does not play it for a respawn. */
#define KERNEL_ACTOR_TELEPORT_CODE_PLACED UINT32_C(0xFFFFFFFF)

typedef enum KernelDespawnReason {
    KernelDespawnReason_Destroyed = 0,
    KernelDespawnReason_OutOfRange = 1,
    KernelDespawnReason_Disconnected = 2,
    KernelDespawnReason_Expired = 3,
    KernelDespawnReason_CapacityEvicted = 4,
    /* The server removed a live entity because it was done with it -- a patrol
     * squad that finished its route, say. Not a kill: clients must not play
     * death presentation for it. */
    KernelDespawnReason_Retired = 5,
    /* Picked up from a distance -- a pickup request flagged
     * KERNEL_GAMEPLAY_REQUEST_FLAG_AIMED_PICKUP (ABI 114). The lifecycle
     * event's instigator_net_id is who took it, so every client can fly the
     * prop to their hand. Not a kill: no death presentation. A pickup at the
     * feet still goes out as _Destroyed. */
    KernelDespawnReason_AimedPickup = 6,
} KernelDespawnReason;

/* The default kill floor; Kernel_ServerSetFallDeathHeight moves it. An actor
 * or prop whose position drops below it has left the map: a living actor dies the ordinary death (a player stays dormant
 * and respawns, an agent is destroyed), anything without health to lose is
 * removed, and a prop is cleaned up like an expired one (despawn reason
 * Expired, no on_destroy graph). Projectiles are left to their own lifetime. */
#define KERNEL_FALL_DEATH_HEIGHT_METERS (-10.0f)

typedef enum RenderEntityStatus {
    RenderEntityStatus_Active = 0,
    RenderEntityStatus_Predicted = 1,
    RenderEntityStatus_Stale = 2,
} RenderEntityStatus;

typedef enum KernelActorType {
    KernelActorType_Unknown = 0,
    KernelActorType_Player = 1,
    KernelActorType_Agent = 2,
} KernelActorType;

typedef enum KernelEntityType {
    KernelEntityType_Unknown = 0,
    KernelEntityType_Actor = 1,
    KernelEntityType_Prop = 2,
    KernelEntityType_Projectile = 3,
    KernelEntityType_Director = 5,
} KernelEntityType;

typedef uint64_t KernelItemInstanceId;
typedef uint64_t KernelInventoryContainerId;

typedef enum KernelItemMode {
    KernelItemMode_Fungible = 0,
    KernelItemMode_Stateful = 1,
} KernelItemMode;

typedef enum KernelItemCapabilityFlag {
    KernelItemCapability_Pickupable = 1u << 0,
    KernelItemCapability_Deployable = 1u << 1,
    KernelItemCapability_Carryable = 1u << 2,
    KernelItemCapability_Consumable = 1u << 3,
    KernelItemCapability_Throwable = 1u << 4,
    KernelItemCapability_Interactable = 1u << 5,
} KernelItemCapabilityFlag;

typedef enum KernelDomainAction {
    KernelDomainAction_None = 0,
    KernelDomainAction_Consume = 1,
    KernelDomainAction_Pickup = 2,
    KernelDomainAction_Throw = 3,
    KernelDomainAction_Place = 4,
    KernelDomainAction_Carry = 5,
    KernelDomainAction_Activate = 6,
    /* Takes requested_quantity (0 = all) of selected_item_instance_id out of
     * a camp's stock -- a container owned by the building the instigator is
     * inside -- into the instigator's own inventory, or its weapon container
     * for a weapon, whose same-category weapon goes to where it entered (ABI
     * 101). Take-only: nothing goes the other way. */
    KernelDomainAction_Transfer = 7,
} KernelDomainAction;

typedef enum KernelItemResidencyKind {
    KernelItemResidency_None = 0,
    KernelItemResidency_Inventory = 1,
    KernelItemResidency_World = 2,
    KernelItemResidency_Terminal = 3,
} KernelItemResidencyKind;

typedef enum KernelWorldItemMode {
    KernelWorldItemMode_Placed = 0,
    KernelWorldItemMode_Carrying = 1,
    KernelWorldItemMode_InFlight = 2,
} KernelWorldItemMode;

typedef enum KernelItemThrowMode {
    KernelItemThrowMode_None = 0,
    KernelItemThrowMode_IdentityPreserving = 1,
    KernelItemThrowMode_ConsumeAndSpawn = 2,
} KernelItemThrowMode;

typedef enum KernelPortableStateType {
    KernelPortableStateType_Uint32 = 0,
    KernelPortableStateType_Float = 1,
    KernelPortableStateType_Bool = 2,
} KernelPortableStateType;

typedef enum KernelPortableStateProjection {
    KernelPortableStateProjection_None = 0,
    KernelPortableStateProjection_HealthCurrent = 1,
} KernelPortableStateProjection;

typedef enum KernelGameplayRequestStatus {
    KernelGameplayRequestStatus_NoAction = 0,
    KernelGameplayRequestStatus_Rejected = 1,
    KernelGameplayRequestStatus_Committed = 2,
} KernelGameplayRequestStatus;

typedef enum KernelGameplayGraphOutcome {
    KernelGameplayGraphOutcome_NotSubmitted = 0,
    KernelGameplayGraphOutcome_Succeeded = 1,
    KernelGameplayGraphOutcome_FailedAfterCommit = 2,
} KernelGameplayGraphOutcome;

typedef enum KernelGameplayRequestRejectionReason {
    KernelGameplayRequestRejection_None = 0,
    KernelGameplayRequestRejection_InvalidRequest = 1,
    KernelGameplayRequestRejection_UnknownInstigator = 2,
    KernelGameplayRequestRejection_UnknownTarget = 3,
    KernelGameplayRequestRejection_UnknownItem = 4,
    KernelGameplayRequestRejection_StaleReference = 5,
    KernelGameplayRequestRejection_InvalidContext = 6,
    KernelGameplayRequestRejection_MissingCapability = 7,
    KernelGameplayRequestRejection_NotAuthorized = 8,
    KernelGameplayRequestRejection_OutOfRange = 9,
    KernelGameplayRequestRejection_LineOfSight = 10,
    KernelGameplayRequestRejection_InventoryFull = 11,
    KernelGameplayRequestRejection_InvalidQuantity = 12,
    KernelGameplayRequestRejection_InvalidPlacement = 13,
    KernelGameplayRequestRejection_Claimed = 14,
    KernelGameplayRequestRejection_Cooldown = 15,
    KernelGameplayRequestRejection_GraphRejected = 16,
    /* The instigator's health is zero: the dead do not use, throw or pick up. */
    KernelGameplayRequestRejection_InstigatorDead = 17,
    /* The instigator is inside a building. The only requests it may make
     * are to activate that same building, which is how it asks to leave, and
     * to Transfer from that building's stock. */
    KernelGameplayRequestRejection_InstigatorSheltered = 18,
} KernelGameplayRequestRejectionReason;

typedef enum KernelEntityTriggerActionType {
    KernelEntityTriggerActionType_None = 0,
    KernelEntityTriggerActionType_ApplyDamage = 1,
    KernelEntityTriggerActionType_SpawnEntity = 2,
    KernelEntityTriggerActionType_SpawnProjectile = 3,
    KernelEntityTriggerActionType_ApplyHealthChange = 4,
    KernelEntityTriggerActionType_ApplyImpulse = 5,
    KernelEntityTriggerActionType_ApplyStatus = 6,
    KernelEntityTriggerActionType_RemoveStatus = 7,
    KernelEntityTriggerActionType_ApplySpeedModifier = 8,
    KernelEntityTriggerActionType_ApplyPull = 9,
    /* A building's on_activated graph asking for its interface; see
     * KernelEventType_UiOpened. Entity on_activated triggers only. */
    KernelEntityTriggerActionType_OpenUi = 10,
    /* Refills the target's active weapon's reserve_magazines (its MP
     * refills), up to the weapon template's own reserve_magazines. Item
     * on_item_used graphs only. */
    KernelEntityTriggerActionType_RefillWeaponReserve = 11,
    /* While the status instance whose on_apply ran it stands, its target may
     * not start an action and the one under way is ended. Status on_apply
     * graphs only, targeting the status's own subject (ABI 102). */
    KernelEntityTriggerActionType_ApplyBlockActions = 12,
    /* While the status instance whose on_apply ran it stands, its target
     * rises and drifts and nothing else moves it; when the instance ends it
     * falls straight down out of its own control until it lands. Status
     * on_apply graphs only, onto the status's own subject (ABI 102). */
    KernelEntityTriggerActionType_ApplySuspendMovement = 13,
    /* While the status instance whose on_apply ran it stands, nothing can
     * strike its target: shots and blasts pass through, agents do not see it,
     * and damage is discarded. Status on_apply graphs only, onto the status's
     * own subject (ABI 102). */
    KernelEntityTriggerActionType_ApplyUntargetable = 14,
    /* Moves its target to the destination of the portal whose graph ran (ABI
     * 103): what it carries is dropped where it stood, its velocity, knockback
     * and stagger are cleared, it faces the portal's forward when that is
     * level, and for the portal's arrival_grace_ticks no portal takes it and
     * for its arrival_immunity_ticks nothing hurts it. A portal's on_enter
     * and on_overlap graphs only; target_source is the only field read. */
    KernelEntityTriggerActionType_Portal = 15,
    /* A lock taken from position (lifted by lock_origin_lift) and struck at
     * once or by missiles (ABI 107); see KernelActionDefinition's lock_*
     * fields. Entity triggers only. Reads spawn_projectile_template_id,
     * position_source and, for a cone, direction_source. */
    KernelEntityTriggerActionType_LockStrike = 16,
    /* While the status instance whose on_apply ran it stands, its target --
     * an actor on the character controller -- holds hover_height_meters
     * above whatever is under it and is never grounded; when the instance
     * ends it falls as any character does. Status on_apply graphs only, onto
     * the status's own subject (ABI 109). */
    KernelEntityTriggerActionType_ApplyHoverMovement = 17,
    /* While the status instance whose on_apply ran it stands, its target --
     * an actor -- does not move itself: no walking, steering, leap or charge,
     * from input or from its AI, and KERNEL_VISUAL_FLAG_DOWNED is set. A push
     * still carries it, and gravity still acts. Status on_apply graphs only,
     * onto the status's own subject, on the terms of _ApplyBlockActions
     * (ABI 110). */
    KernelEntityTriggerActionType_ApplyBlockMovement = 18,
    /* While the status instance whose on_apply ran it stands, its target --
     * an actor -- slips once it has moved itself slip_run_distance_meters, or
     * at once when it sprints or charges (KERNEL_VISUAL_FLAG_SLIPPING).
     * Status on_apply graphs only, onto the status's own subject (ABI 112). */
    KernelEntityTriggerActionType_ApplySlip = 19,
    /* The Teleport staff's move: its target, an actor, moves at once up to
     * pull_distance metres along the level part of direction_source, short
     * of the first wall; see the ABI 113 note. Not a portal (_Portal), and
     * not a status lifecycle action (ABI 113). */
    KernelEntityTriggerActionType_Teleport = 20,
    /* While the status instance whose on_apply ran it stands, damage its
     * target -- an actor -- takes is changed: multiplied by modifier_value
     * (finite, 0 .. KERNEL_MAX_DAMAGE_TAKEN_MULTIPLIER; 0 is no damage at
     * all), and kept from taking its health below reserve_refill_percent
     * percent of its max (0-100; 0 is no floor). Several standing at once
     * multiply their multipliers and keep the highest floor. It changes
     * every hit that settles as damage -- apply_damage, a negative
     * apply_health_change, damage over time, shots and blasts -- but not
     * the kill floor (falling off the map) or the server setting health.
     * A hit held at the floor still lands (its events, its stagger), it
     * just takes nothing below it. At least one of the two must change
     * something. Status on_apply graphs only, onto the status's own
     * subject. Additive within ABI 114: check
     * KERNEL_CAPABILITY_DAMAGE_TAKEN_STATUS before authoring it. */
    KernelEntityTriggerActionType_ApplyDamageTaken = 21,
} KernelEntityTriggerActionType;

/* Ceiling on apply_damage_taken's multiplier. */
#define KERNEL_MAX_DAMAGE_TAKEN_MULTIPLIER 10.0f

/* The farthest one teleport moves its target, in metres. */
#define KERNEL_MAX_TELEPORT_DISTANCE 32.0f

/* How a lock_strike strikes what it locks (ABI 107). */
typedef enum KernelLockStrikeMode {
    /* Every locked actor is damaged on the tick the lock is taken. */
    KernelLockStrikeMode_Instant = 0,
    /* A missile per locked actor, its hit decided now and landing on its
     * arrival: the shot's lifetime_ticks is the flight across the volume's
     * full reach, a nearer target proportionally sooner. */
    KernelLockStrikeMode_Missile = 1,
} KernelLockStrikeMode;

/* The highest a lock_strike may lift its origin above position, in metres. */
#define KERNEL_MAX_LOCK_ORIGIN_LIFT 5.0f
/* The most times one lock_strike is taken, and the most ticks from its first
 * to its last: lock_repeat_count <= KERNEL_MAX_LOCK_STRIKE_REPEAT and
 * lock_repeat_interval_ticks * (lock_repeat_count - 1) <=
 * KERNEL_MAX_LOCK_STRIKE_SPAN_TICKS. */
#define KERNEL_MAX_LOCK_STRIKE_REPEAT 16u
#define KERNEL_MAX_LOCK_STRIKE_SPAN_TICKS 255u

typedef enum KernelStatModifierOperation {
    KernelStatModifierOperation_Additive = 0,
    KernelStatModifierOperation_Multiplier = 1,
} KernelStatModifierOperation;

typedef enum KernelStatusEffectReplacementPolicy {
    KernelStatusEffectReplacementPolicy_Replace = 0,
    KernelStatusEffectReplacementPolicy_Refresh = 1,
    KernelStatusEffectReplacementPolicy_Stack = 2,
} KernelStatusEffectReplacementPolicy;

typedef enum KernelEntityRefSource {
    KernelEntityRefSource_Self = 0,
    KernelEntityRefSource_EventSubject = 1,
    KernelEntityRefSource_EventTarget = 2,
    KernelEntityRefSource_EventInstigator = 3,
} KernelEntityRefSource;

typedef enum KernelEventVec3Source {
    KernelEventVec3Source_Position = 0,
    KernelEventVec3Source_Direction = 1,
    KernelEventVec3Source_Literal = 2,
    /* Where the event's subject was heading, not where the event pointed. An
     * area effect's Direction is radial and so differs per target; this is the
     * one value every target of the same event shares. */
    KernelEventVec3Source_SubjectDirection = 3,
    /* Where the event's subject was when it happened. For an area effect this
     * is its centre, the one point every target of a blast shares; Position is
     * where each target was hit. */
    KernelEventVec3Source_SubjectPosition = 4,
    /* The face a projectile struck, when it struck terrain or a static
     * obstacle; zero when it struck an actor. Only a standard projectile's
     * impact trigger may ask for it, as a spawn_projectile's direction. */
    KernelEventVec3Source_SurfaceNormal = 5,
} KernelEventVec3Source;

KERNEL_RPC_STRUCT(R"json({"type":"KernelVec3"})json")
typedef struct KernelVec3 {
    float x;
    float y;
    float z;
} KernelVec3;

typedef enum KernelActionConditionType {
    KernelActionConditionType_Always = 0,
    KernelActionConditionType_EventHasTarget = 1,
} KernelActionConditionType;

#define KERNEL_MAX_ACTION_GRAPH_ACTIONS 8

/* How many projectiles one repeated spawn_projectile action may spawn. No
 * packet or snapshot field is sized by it (the count is a u8, and derived
 * children are re-run on the client, never sent), but the catalog loader and
 * the kernel both refuse a count above it: a catalog that uses more than an
 * older kernel allowed needs the newer kernel on server and client. Raised
 * from 16 within ABI 110. Not KERNEL_MAX_LOCK_STRIKE_REPEAT, which caps
 * lock_strike on its own. */
#define KERNEL_MAX_ACTION_REPEAT 32u
/* KernelActionDefinition::repeat_layout. */
#define KERNEL_ACTION_REPEAT_LAYOUT_DISC 0u
#define KERNEL_ACTION_REPEAT_LAYOUT_LINE 1u
#define KERNEL_ACTION_REPEAT_LAYOUT_CYLINDER 2u

/* Ceiling on apply_impulse's impulse_lockout_ticks. Ten seconds at the 30 Hz
 * server tick -- far past any knockback, but low enough that a typo cannot
 * hand an actor's movement away indefinitely. The catalog loader and the
 * kernel validators both check against this one constant; they used to keep
 * separate tables and drifted. */
#define KERNEL_MAX_IMPULSE_LOCKOUT_TICKS 300u

/* Ceiling on apply_suspend_movement's suspend_rise_speed and
 * suspend_drift_speed, metres per second. */
#define KERNEL_MAX_SUSPEND_SPEED 20.0f

/* Ceiling on apply_hover_movement's hover_height_meters, metres. Its
 * hover_vertical_speed shares KERNEL_MAX_SUSPEND_SPEED. */
#define KERNEL_MAX_HOVER_HEIGHT 20.0f

/* Ceilings on apply_slip: its distances, metres, and its grace and recovery,
 * ticks. */
#define KERNEL_MAX_SLIP_DISTANCE 20.0f
#define KERNEL_MAX_SLIP_TICKS 300u
/* The fastest a slide may start (ABI 116), metres a tick: 30 m/s at 30 Hz. */
#define KERNEL_MAX_SLIP_SLIDE_METERS_PER_TICK 1.0f

/* Ceiling on an actor's stagger duration_ticks and immunity_ticks, for the
 * same reason and checked by the same two parties as the lockout above. */
#define KERNEL_MAX_STAGGER_TICKS 300u

/* Ceiling on an actor's knockdown recovery_ticks, checked by the same two
 * parties. */
#define KERNEL_MAX_KNOCKDOWN_RECOVERY_TICKS 300u

/* Players in a squad. Nothing caps a session's players by this yet; it is the
 * one number a per-squad limit should read, so a later player cap and the
 * shelter capacity below cannot drift apart. */
#define KERNEL_SQUAD_SIZE 4u

/* How many actors one building holds at once. */
#define KERNEL_SHELTER_CAPACITY KERNEL_SQUAD_SIZE

/* Ceiling on an authored shelter_capacity. */
#define KERNEL_MAX_SHELTER_CAPACITY 64u

/* How apply_impulse reads impulse_strength / impulse_strength_vertical.
 * RADIAL: the historical single-scalar form, delta = normalize(dir) * strength.
 * SPLIT:  delta = {dir.x * horizontal, vertical, dir.z * horizontal}, both
 *         numbers in metres per second. The two forms mean deliberately
 *         different things; see the authoring guide. */
#define KERNEL_IMPULSE_STRENGTH_MODE_RADIAL 0u
#define KERNEL_IMPULSE_STRENGTH_MODE_SPLIT 1u

/* KernelActionDefinition::impulse_flags.
 * CANCEL_FALL: a target on its way down stops falling before the impulse is
 *              added, so a jump in a fall goes as high as one from the ground.
 *              One going up is added to as ever, and so is its level speed. */
#define KERNEL_IMPULSE_FLAG_CANCEL_FALL 0x1u
#define KERNEL_IMPULSE_FLAGS_ALL KERNEL_IMPULSE_FLAG_CANCEL_FALL

/* Where apply_pull lands its target, horizontally.
 * TO_POINT: pull_distance metres from the point position_source names, on the
 *           side the target is on. Zero gathers everything onto the point.
 * ALONG:    pull_distance metres (signed) from where the target stands, along
 *           the horizontal of the vector direction_source names. */
/* Where spawn_entity puts what it spawns.
 * EXACT: at the position the action names, whatever is there.
 * CLEAR: on the ground near it, its box hit volume clear of terrain and
 *        static obstacles, backing off against the action's direction until
 *        it fits (find_clear_spawn_spot). Best effort: when nothing nearby
 *        fits it stays where EXACT would have put it. */
#define KERNEL_SPAWN_PLACEMENT_EXACT 0u
#define KERNEL_SPAWN_PLACEMENT_CLEAR 1u

#define KERNEL_PULL_MODE_TO_POINT 0u
#define KERNEL_PULL_MODE_ALONG 1u

typedef struct KernelActionDefinition {
    uint8_t action_type;
    uint8_t target_source;
    uint16_t damage_amount;
    uint32_t spawn_entity_template_id;
    uint32_t spawn_projectile_template_id;
    uint8_t position_source;
    uint8_t direction_source;
    uint8_t owner_source;
    uint8_t reserved;
    uint32_t spawn_item_template_id;
    uint32_t spawn_item_quantity;
    int32_t health_change_amount;
    uint32_t condition_type;
    float impulse_strength;
    /* impulse_collision_mask before ABI 105, kept for its slot. Ignored;
     * write zero. Who an impulse can move is the target's kind and
     * force_resistance. */
    uint32_t retired_impulse_collision_mask;
    KernelVec3 impulse_direction;
    uint32_t status_effect_id;
    uint8_t modifier_operation;
    /* Any action (ABI 110): 1-99 runs it that many times in 100, seeded
     * deterministically (see the ABI 110 note); 0 and 100 always run it. A
     * spawn_projectile or lock_strike refuses one: a client reproducing a
     * derived chain does not roll. */
    uint8_t possibility_percent;
    /* apply_impulse only; zero on every other action. KERNEL_IMPULSE_FLAG_*
     * (additive within ABI 118: it was reserved2, and zero is every impulse
     * before it). */
    uint16_t impulse_flags;
    float modifier_value;
    uint32_t impulse_lockout_ticks;
    uint32_t impulse_strength_mode;
    float impulse_strength_vertical;
    /* apply_damage only. Non-zero authored means damage_stagger is the meter
     * this hit adds, including an explicit 0.0 that never staggers. */
    uint32_t damage_stagger_authored;
    float damage_stagger;
    /*
     * spawn_projectile only; zero on every other action -- except
     * spawn_lifetime_ticks, which a spawn_entity may set too (additive within
     * ABI 109, docs/SUMMON_FOLLOW_PLAN.md E3).
     *
     * spawn_lifetime_ticks replaces the spawned template's lifetime; zero
     * keeps it. What a spawn_entity spawns expires at the end of it: an actor
     * despawns as KernelDespawnReason_Destroyed, a prop as
     * KernelDespawnReason_Expired. repeat_count_max zero is a single spawn. Otherwise the action
     * spawns a count picked in [repeat_count_min, repeat_count_max], at most
     * KERNEL_MAX_ACTION_REPEAT: each lands within repeat_scatter_radius of the
     * event position, uniformly over the disc, and each lives an extra
     * repeat_stagger_lifetime_ticks spread evenly across the count, so their
     * expiries arrive in order over that window. The picks are seeded from
     * the instigator, the action instance and the iteration, so the same
     * event always produces the same spread.
     *
     * repeat_layout is a KERNEL_ACTION_REPEAT_LAYOUT_* (additive within ABI
     * 116: it was reserved, and zero is the disc above). LINE sets the spawns
     * out along the level part of the action's direction instead:
     * repeat_scatter_radius, then > 0, is both how far the first is from the
     * event position and how far each is from the one before; and the extra
     * lifetimes are exact equal steps, not seeded. Each is put on the ground,
     * looked for from 5 m above to 8 m below the ground of the one before it
     * (the first: the ground under the event); one that finds none is not
     * spawned, and the rest carry on from the last ground found.
     *
     * CYLINDER (additive within ABI 116 too) is the disc with a height: each
     * is also put up to repeat_scatter_radius, then > 0, above the event
     * position, uniformly.
     */
    uint32_t spawn_lifetime_ticks;
    uint8_t repeat_count_min;
    uint8_t repeat_count_max;
    uint16_t repeat_layout;
    float repeat_scatter_radius;
    uint32_t repeat_stagger_lifetime_ticks;
    /*
     * apply_pull only; zero on every other action.
     *
     * pull_mode is a KERNEL_PULL_MODE_*. The target's velocity is replaced
     * with the one that lands it at the destination pull_airtime_ticks later
     * (1 .. KERNEL_MAX_IMPULSE_LOCKOUT_TICKS): the vertical part from the
     * airtime and the target's own gravity, the horizontal part from the
     * distance to cover, capped at pull_max_speed (> 0) m/s. TO_POINT takes a
     * non-negative pull_distance; ALONG a signed, non-zero one. Actors only.
     */
    uint32_t pull_mode;
    float pull_distance;
    uint32_t pull_airtime_ticks;
    float pull_max_speed;
    /* open_ui only; zero on every other action. Which interface the building
     * offers. Non-zero; what each value means is the game's, not the
     * kernel's. */
    uint32_t ui_id;
    /* spawn_entity only; zero on every other action. A KERNEL_SPAWN_PLACEMENT_*:
     * where the spawned entity is put relative to the position it was given. */
    uint32_t spawn_placement;
    /* apply_pull only; zero on every other action. Finite and > 0. The pull
     * moves a target only when this exceeds its force_resistance -- the
     * same strictly-greater test apply_impulse uses. It decides who is moved,
     * never how fast: the launch velocity comes from pull_* above. */
    float pull_strength;
    /* refill_weapon_reserve only; zero on every other action. Exactly one is
     * non-zero: a fixed number of reserve magazines, or a percentage
     * (1-100) of the weapon template's reserve_magazines, rounded half up and
     * at least 1. Either is capped at that template value. */
    uint16_t reserve_refill_count;
    uint16_t reserve_refill_percent;
    /* apply_status only; zero on every other action. Non-zero: the status is
     * applied with the direction direction_source names (impulse_direction
     * for a literal), and its on_apply graph sees it as event.direction.
     * Zero: it sees a zero direction, as before ABI 102. */
    uint32_t status_direction_authored;
    /* apply_suspend_movement only; zero on every other action. Metres per
     * second, finite and in 0 .. KERNEL_MAX_SUSPEND_SPEED: how fast the
     * subject rises, and how fast it drifts along the horizontal of the
     * status's direction. */
    float suspend_rise_speed;
    float suspend_drift_speed;
    /* apply_status only; zero on every other action. Finite and >= 0. When
     * non-zero the status is applied only to a target whose
     * force_resistance is strictly below it; zero applies it to anyone. */
    float status_strength;
    /* lock_strike only (ABI 107); zero on every other action. The lock's
     * volume: a collider template with the damage purpose, a cone or a
     * sphere. A cone needs direction_source; a sphere ignores it. */
    uint32_t lock_collider_template_id;
    /* KernelLockStrikeMode. */
    uint8_t lock_mode;
    uint8_t lock_reserved0;
    /* How many times the lock is taken: 0 or 1 is once, at most
     * KERNEL_MAX_LOCK_STRIKE_REPEAT. The first is taken when the graph runs,
     * each other lock_repeat_interval_ticks after the one before, from the
     * same position and direction, each locking afresh; it goes on after the
     * entity whose graph ran is gone. */
    uint16_t lock_repeat_count;
    /* Ticks between repeats, 1..255; zero with no repeat. The whole run is at
     * most KERNEL_MAX_LOCK_STRIKE_SPAN_TICKS long. */
    uint32_t lock_repeat_interval_ticks;
    /* Metres above position the lock is taken from, finite and in
     * 0 .. KERNEL_MAX_LOCK_ORIGIN_LIFT, so a bottle that broke on the ground
     * does not have every line of sight cut by a bump in it. Stops short of a
     * ceiling. */
    float lock_origin_lift;
    /* apply_hover_movement only (ABI 109); zero on every other action. The
     * clearance held above the ground, measured from the capsule's bottom:
     * finite and in (0, KERNEL_MAX_HOVER_HEIGHT]. And the most it climbs or
     * sinks toward it, metres per second: finite and in
     * (0, KERNEL_MAX_SUSPEND_SPEED]. */
    float hover_height_meters;
    float hover_vertical_speed;
    /* apply_slip only (ABI 112); zero on every other action. How far the
     * subject may run on its own before it slips, and how far it goes on
     * from there, the fall and the slide together:
     * both finite and in (0, KERNEL_MAX_SLIP_DISTANCE]. The ticks from the
     * status starting in which nothing counts, and that it stays down after
     * the slide: both at most KERNEL_MAX_SLIP_TICKS. */
    float slip_run_distance_meters;
    float slip_slide_distance_meters;
    uint16_t slip_grace_ticks;
    uint16_t slip_recover_ticks;
    /* apply_slip only (ABI 116). The ticks its feet spin before the
     * slide, at most KERNEL_MAX_SLIP_TICKS. The slide's length, ticks: at
     * least 1 and at most KERNEL_MAX_SLIP_TICKS; the fall speeds up linearly
     * from the speed it slipped at and the slide slows linearly to a stop.
     * Twice slip_slide_distance_meters / slip_slide_ticks, the slide's start
     * speed when nothing falls first, may be at most KERNEL_MAX_SLIP_SLIDE_METERS_PER_TICK. The ticks after getting
     * up in which it cannot slip again, at most KERNEL_MAX_SLIP_TICKS. */
    uint16_t slip_fall_ticks;
    uint16_t slip_slide_ticks;
    uint16_t slip_immune_ticks;
    uint16_t reserved_slip0;
} KernelActionDefinition;

typedef struct KernelActionTriggerDefinition {
    uint32_t struct_size;
    /* Legacy first-action mirror. action_count/actions are authoritative when
     * action_count is non-zero. */
    uint8_t action_type;
    uint8_t target_source;
    uint16_t damage_amount;
    uint32_t spawn_entity_template_id;
    uint32_t spawn_projectile_template_id;
    uint8_t position_source;
    uint8_t direction_source;
    uint8_t owner_source;
    uint8_t reserved;
    uint32_t spawn_item_template_id;
    uint32_t spawn_item_quantity;
    uint32_t action_count;
    KernelActionDefinition actions[KERNEL_MAX_ACTION_GRAPH_ACTIONS];
    int32_t health_change_amount;
    uint32_t condition_type;
    float impulse_strength;
    /* impulse_collision_mask before ABI 105, kept for its slot. Ignored;
     * write zero. Who an impulse can move is the target's kind and
     * force_resistance. */
    uint32_t retired_impulse_collision_mask;
    KernelVec3 impulse_direction;
    uint32_t status_effect_id;
    uint8_t modifier_operation;
    uint8_t reserved1;
    uint16_t impulse_flags;
    float modifier_value;
    uint32_t impulse_lockout_ticks;
    uint32_t impulse_strength_mode;
    float impulse_strength_vertical;
    uint32_t damage_stagger_authored;
    float damage_stagger;
} KernelActionTriggerDefinition;

typedef struct KernelStatusEffectDefinition {
    uint32_t struct_size;
    uint32_t status_effect_id;
    uint32_t channel_id;
    uint32_t duration_ticks;
    uint32_t interval_ticks;
    uint8_t replacement_policy;
    uint8_t reserved0;
    uint16_t reserved1;
    KernelActionTriggerDefinition on_apply_trigger;
    KernelActionTriggerDefinition on_tick_trigger;
    KernelActionTriggerDefinition on_expire_trigger;
    uint16_t max_stacks;
    uint8_t refresh_on_stack;
    uint8_t reserved2;
} KernelStatusEffectDefinition;

#define KERNEL_MAX_PORTABLE_STATE_FIELDS 8

/* Weapon items (ABI 101). How many weapon groups there are: a weapon item's
 * weapon_category is below this. A group is a number, so the same rule serves
 * wands and guns alike, and only sorts weapons for display: it is neither a
 * slot nor a carry limit. A weapon container has KERNEL_MAX_WEAPON_SLOTS slots
 * (it had one per category until 2026-12-26). */
#define KERNEL_WEAPON_CATEGORY_COUNT 4u
/* An item instance's drop tag (ABI 101): why it exists, which decides what
 * survives a loadout being reapplied and, later, what a death drops. Set when
 * the instance is made and carried with it -- through pickup, drop, split --
 * and fungible stacks merge only on an equal tag. */
#define KERNEL_DROP_TAG_NONE 0u
#define KERNEL_DROP_TAG_QUEST 1u
#define KERNEL_DROP_TAG_MAP_WEAPON 2u

/* RenderEntityState::held_weapon_id of an unarmed player. No weapon may use
 * this id. */
#define KERNEL_HELD_WEAPON_NONE 255u
/* Portable state field ids every weapon item carries: the FNV-1a hash of
 * "weapon_ammo" and "weapon_reserve", the same name hash every authored
 * portable state field id is. */
#define KERNEL_PORTABLE_FIELD_WEAPON_AMMO UINT32_C(0x8cf0d7ec)
#define KERNEL_PORTABLE_FIELD_WEAPON_RESERVE UINT32_C(0xd9861da6)

typedef struct KernelPortableStateFieldDefinition {
    uint32_t field_id;
    uint8_t type;
    uint8_t world_projection;
    uint16_t reserved0;
    uint32_t uint32_default;
    float float_default;
    uint32_t bool_default;
} KernelPortableStateFieldDefinition;

typedef struct KernelItemThrowDefinition {
    uint32_t struct_size;
    uint8_t mode;
    uint8_t reserved0;
    uint16_t reserved1;
    uint32_t trajectory_projectile_template_id;
} KernelItemThrowDefinition;

typedef struct KernelItemUseDefinition {
    uint32_t struct_size;
    uint32_t quantity_cost;
    uint32_t charge_field_id;
    uint32_t cooldown_ticks;
    uint32_t destroy_when_empty;
} KernelItemUseDefinition;

typedef struct KernelItemTemplateDefinition {
    uint32_t struct_size;
    uint32_t item_template_id;
    uint8_t item_mode;
    uint8_t reserved0;
    uint16_t max_stack;
    uint32_t capability_flags;
    uint32_t entity_template_id;
    float interaction_range;
    uint32_t line_of_sight_required;
    uint32_t line_of_sight_blocking_mask;
    KernelItemThrowDefinition throw_policy;
    KernelItemUseDefinition use_policy;
    uint32_t portable_state_field_count;
    KernelPortableStateFieldDefinition
        portable_state_fields[KERNEL_MAX_PORTABLE_STATE_FIELDS];
    KernelActionTriggerDefinition item_used_trigger;
    /* A weapon item (ABI 101) when is_weapon is 1: an item that is a weapon.
     * It lives in its owner's weapon container at slot weapon_category (one
     * weapon per category), and while it is there weapon_id is in the
     * owner's loadout. It must be stateful, and carries its magazine and
     * reserve in the portable state fields KERNEL_PORTABLE_FIELD_WEAPON_AMMO
     * and _RESERVE (uint32), whose defaults are a fresh weapon's. With
     * use_policy.destroy_when_empty set (2026-12-26) the item is destroyed
     * once both are zero and its last action is over, and
     * refill_weapon_reserve does nothing to it. */
    uint8_t is_weapon;
    uint8_t weapon_id;
    uint8_t weapon_category;
    /* The KERNEL_DROP_TAG_* a new instance of this item starts with (ABI 101,
     * was reserved_weapon): KERNEL_DROP_TAG_QUEST for a quest item. */
    uint8_t default_drop_tag;
} KernelItemTemplateDefinition;

typedef struct KernelPropInteractionDefinition {
    uint32_t struct_size;
    uint32_t capability_flags;
    uint8_t line_of_sight_required;
    uint8_t reserved0;
    uint16_t reserved1;
    float interaction_range;
    uint32_t line_of_sight_blocking_mask;
} KernelPropInteractionDefinition;

typedef struct KernelPropPopulationRuleDefinition {
    uint32_t struct_size;
    uint32_t population_group_id;
    uint32_t max_alive;
    /* 0 or 1. Whether this group's members run their on_destroy_entity graph
     * when cleanup removes them -- lifetime expiry and eviction past max_alive
     * -- as they do when destroyed. 0, the default, skips it, which is what
     * every group did before. A group that sets it may not have a member whose
     * on_destroy_entity spawns a member of any population group, or one
     * eviction could spawn the next without end. */
    uint32_t cleanup_runs_on_destroy;
} KernelPropPopulationRuleDefinition;

typedef struct KernelPropDefinition {
    uint32_t struct_size;
    KernelPropInteractionDefinition interaction;
    float carry_offset_x;
    float carry_offset_y;
    float carry_offset_z;
    uint32_t throw_trajectory_projectile_template_id;
    uint32_t lifetime_ticks;
    uint32_t population_group_id;
    /* Which member of a full population group goes first: the lowest
     * importance, oldest first within it. Never the member just spawned.
     * Needs a population group. */
    uint8_t importance;
    uint8_t reserved0;
    uint16_t reserved1;
} KernelPropDefinition;

typedef enum KernelAiControllerType {
    KernelAiControllerType_None = 0,
    KernelAiControllerType_Sentry = 1,
    KernelAiControllerType_Chaser = 3,
} KernelAiControllerType;

typedef enum KernelEntityLifecycleEventType {
    KernelEntityLifecycleEventType_OutOfRange = 0,
    KernelEntityLifecycleEventType_Despawned = 1,
    KernelEntityLifecycleEventType_Destroyed = 2,
} KernelEntityLifecycleEventType;

typedef enum InputButton {
    /* Jumps with the first carried weapon that authors move_jump, without
     * taking it in hand. One press, one jump; held, it does nothing more. */
    InputButton_MoveJump = 1u << 0,
    InputButton_Fire = 1u << 1,
    InputButton_Sprint = 1u << 3,
    InputButton_Dodge = 1u << 6,
    InputButton_Parry = 1u << 7,
    InputButton_Aim = 1u << 8,
} InputButton;

typedef enum KernelActionBinding {
    KernelActionBinding_PrimaryFire = 0,
    KernelActionBinding_Reload = 1,
} KernelActionBinding;

/* Charge (ABI 101, design D21): hold to charge, release to cast. The cast
 * happens on the tick the release arrives, if the press has been held for
 * commit_offset_ticks; a release before that cancels it, and nothing is
 * spent. Held input must keep arriving within hold_input_timeout_ticks, as
 * for Hold. One cast per press: max_commit_count is 1. */
typedef enum KernelActionTriggerMode {
    KernelActionTriggerMode_Press = 0,
    KernelActionTriggerMode_Hold = 1,
    KernelActionTriggerMode_Charge = 2,
} KernelActionTriggerMode;

typedef enum KernelActionPhase {
    KernelActionPhase_None = 0,
    KernelActionPhase_Windup = 1,
    KernelActionPhase_Active = 2,
    KernelActionPhase_Recovery = 3,
} KernelActionPhase;

typedef enum KernelLocalActionResultType {
    KernelLocalActionResultType_Accepted = 0,
    KernelLocalActionResultType_Corrected = 1,
    KernelLocalActionResultType_Rejected = 2,
} KernelLocalActionResultType;

typedef enum KernelLocalActionResultReason {
    KernelLocalActionResultReason_None = 0,
    KernelLocalActionResultReason_InvalidActionId = 1,
    KernelLocalActionResultReason_MissingActor = 2,
    KernelLocalActionResultReason_MissingTemplate = 3,
    KernelLocalActionResultReason_Busy = 4,
    KernelLocalActionResultReason_Reloading = 5,
    KernelLocalActionResultReason_NoAmmo = 6,
    KernelLocalActionResultReason_Cancelled = 7,
    KernelLocalActionResultReason_TimedOut = 8,
    KernelLocalActionResultReason_Dead = 9,
    KernelLocalActionResultReason_WeaponChanged = 10,
    KernelLocalActionResultReason_EffectFailed = 11,
    KernelLocalActionResultReason_Cooldown = 12,
    KernelLocalActionResultReason_Staggered = 13,
    KernelLocalActionResultReason_KnockedBack = 14,
    /* Inside a building: no actions until it comes out. */
    KernelLocalActionResultReason_Sheltered = 15,
    /* The hands went to an item (ABI 101): a Throw, Consume, Place or Carry
     * request committed while a weapon action -- a charge, a beam -- was
     * under way, and ended it. A charge not yet cast costs nothing. */
    KernelLocalActionResultReason_ItemAction = 16,
    /* A status effect holds the actor (apply_block_actions, ABI 102): no new
     * action while it stands, and the one under way was ended without its
     * recovery. */
    KernelLocalActionResultReason_StatusBlocked = 17,
} KernelLocalActionResultReason;

typedef enum KernelRemoteActionPresentationEventType {
    KernelRemoteActionPresentationEventType_FireCommit = 0,
    KernelRemoteActionPresentationEventType_CastingCommit = 1,
    KernelRemoteActionPresentationEventType_ReloadCommit = 2,
    KernelRemoteActionPresentationEventType_HitReaction = 3,
    KernelRemoteActionPresentationEventType_DeathTrigger = 4,
    KernelRemoteActionPresentationEventType_StatusApplied = 5,
    KernelRemoteActionPresentationEventType_StatusRemoved = 6,
    KernelRemoteActionPresentationEventType_StatusUpdated = 7,
} KernelRemoteActionPresentationEventType;

typedef enum KernelActionTemplateFlag {
    KernelActionTemplateFlag_CancelOnRelease = 1u << 0,
    KernelActionTemplateFlag_CancelOnDeath = 1u << 1,
    KernelActionTemplateFlag_CancelOnWeaponChange = 1u << 2,
    KernelActionTemplateFlag_CancelBeforeFirstCommit = 1u << 3,
} KernelActionTemplateFlag;

typedef enum KernelWeaponFireMode {
    KernelWeaponFireMode_Hitscan = 0,
    KernelWeaponFireMode_Shotgun = 1,
    KernelWeaponFireMode_Projectile = 2,
    /*
     * Instant like a hitscan, but resolved as an overlap against a shaped
     * volume instead of a ray. Spawns nothing: the swing is an ephemeral
     * collider and a damage submission, so a crowd of melee units costs no
     * entities, no spawn packets, and no snapshot records.
     */
    KernelWeaponFireMode_Melee = 3,
    /*
     * Lands its projectile template on a point instead of launching it from
     * the muzzle. The point is resolved on the server from the aim: the first
     * actor, terrain or static obstacle within max_range, then the ground
     * under it. If either step finds nothing, the shot is refused and costs
     * no ammunition. Never predicted by the client.
     */
    KernelWeaponFireMode_TargetedStrike = 4,
    /*
     * Locks onto up to the shot template's max_hit_count actors inside the
     * cone of melee_collider_template_id -- nearest first, any hidden behind
     * terrain or a static obstacle skipped -- and damages each at once.
     * Spawns nothing. Every commit spends its ammunition even when nothing
     * was locked, so a magazine always empties in the same time.
     */
    KernelWeaponFireMode_LockInstant = 5,
    /*
     * Locks onto actors the way _LockInstant does, then fires one missile per
     * commit at the (commit index modulo locked count)-th nearest. The hit is
     * certain and scheduled for the missile's arrival: the farthest the cone
     * reaches is the shot template's lifetime_ticks away, nearer targets
     * proportionally sooner. Nothing is simulated in flight; clients are told
     * the target and the arrival tick and draw the rest. A commit that locks
     * nothing spends no ammunition.
     */
    KernelWeaponFireMode_LockMissile = 6,
    /*
     * A targeted strike (ABI 110) that lands on a surface rather than under
     * the reticle: one ray along the aim, up to max_range, through actors,
     * against terrain and static obstacles. The first face it meets -- a wall
     * or a floor -- is the target. Meeting none, the point at max_range is
     * dropped straight down onto the ground below it. Finding neither is a
     * refusal, spending nothing. The projectile is spawned on the point with
     * the face's normal as its direction (up for the dropped point), so what
     * it becomes can push off that face.
     */
    KernelWeaponFireMode_TargetedStrikeSurface = 7,
    /*
     * A targeted strike (ABI 110) on an actor: the nearest the cone of
     * melee_collider_template_id locks along the aim -- what _LockMissile
     * locks, by the projectile template's collision_mask -- or, locking
     * nobody, a refusal that spends nothing. The projectile is spawned at the
     * shooter's launch point, along the aim, carrying that actor: its
     * on_expired reports it as event.target, for a lock_strike that strikes
     * it alone (target: event.target). max_range is not used for the lock.
     */
    KernelWeaponFireMode_TargetedStrikeActor = 8,
} KernelWeaponFireMode;

typedef enum KernelProjectileMotionModel {
    KernelProjectileMotionModel_Linear = 0,
    KernelProjectileMotionModel_Parabolic = 1,
    KernelProjectileMotionModel_Homing = 2,
} KernelProjectileMotionModel;

typedef enum KernelProjectileSyncMode {
    KernelProjectileSyncMode_LocalPredictedDeterministic = 0,
    KernelProjectileSyncMode_HybridDeterministicThenSnapshot = 1,
    KernelProjectileSyncMode_ServerSnapshotOnly = 2,
} KernelProjectileSyncMode;

typedef enum KernelMissileGuidancePhase {
    KernelMissileGuidancePhase_Boost = 0,
    KernelMissileGuidancePhase_Guided = 1,
    KernelMissileGuidancePhase_LostTarget = 2,
    KernelMissileGuidancePhase_Expired = 3,
} KernelMissileGuidancePhase;

typedef enum KernelHomingMode {
    KernelHomingMode_FireAndForget = 0,
} KernelHomingMode;

typedef enum KernelProjectileHitResponse {
    KernelProjectileHitResponse_Destroy = 0,
    KernelProjectileHitResponse_Continue = 1,
    KernelProjectileHitResponse_Bounce = 2,
    KernelProjectileHitResponse_Attach = 3,
} KernelProjectileHitResponse;

typedef enum KernelProjectileDamageShape {
    KernelProjectileDamageShape_DirectHit = 0,
    KernelProjectileDamageShape_None = 1,
    KernelProjectileDamageShape_PiercingSegment = 2,
} KernelProjectileDamageShape;

typedef enum KernelProjectileType {
    KernelProjectileType_Standard = 0,
    KernelProjectileType_AreaEffect = 1,
    KernelProjectileType_Beam = 2,
} KernelProjectileType;

typedef enum KernelProjectileDamageFalloff {
    KernelProjectileDamageFalloff_None = 0,
    KernelProjectileDamageFalloff_Linear = 1,
} KernelProjectileDamageFalloff;

typedef enum KernelProjectileCollisionQueryMode {
    /* Select overlap, sweep, or ray from collider geometry and projectile motion. */
    KernelProjectileCollisionQueryMode_Auto = 0,
    /* Test the projectile volume only at its current transform. */
    KernelProjectileCollisionQueryMode_Overlap = 1,
    /* Test the projectile volume swept from its previous to current transform. */
    KernelProjectileCollisionQueryMode_Sweep = 2,
    /* Test a thin segment/ray and ignore projectile volume extents. */
    KernelProjectileCollisionQueryMode_Ray = 3,
} KernelProjectileCollisionQueryMode;

typedef enum KernelAgentCamp {
    KernelAgentCamp_Unknown = 0,
    KernelAgentCamp_PlayerSide = 1,
    KernelAgentCamp_EnemySide = 2,
    KernelAgentCamp_Neutral = 3,
} KernelAgentCamp;

typedef enum KernelAgentRelation {
    KernelAgentRelation_Self = 0,
    KernelAgentRelation_Ally = 1,
    KernelAgentRelation_Hostile = 2,
    KernelAgentRelation_Neutral = 3,
    KernelAgentRelation_Unknown = 4,
} KernelAgentRelation;

typedef struct KernelVec2 {
    float x;
    float y;
} KernelVec2;

typedef struct KernelVec4 {
    float x;
    float y;
    float z;
    float w;
} KernelVec4;

KERNEL_RPC_STRUCT(R"json({"type":"KernelQuat"})json")
typedef struct KernelQuat {
    float x;
    float y;
    float z;
    float w;
} KernelQuat;

typedef struct TickConfig {
    uint32_t server_tick_rate;
    uint32_t snapshot_rate;
    uint32_t history_ms;
    uint32_t max_ticks_per_update;
} TickConfig;

typedef enum KernelNetworkStatsMode {
    KernelNetworkStatsMode_Default = 0,
    KernelNetworkStatsMode_Off = 1,
    KernelNetworkStatsMode_Basic = 2,
    KernelNetworkStatsMode_Detailed = 3,
} KernelNetworkStatsMode;

typedef struct KernelNetworkStatsConfig {
    uint8_t mode;
    uint8_t reserved0;
    uint16_t reserved1;
    uint32_t action_packet_budget_bytes;
    uint32_t remote_presentation_expiry_ms;
    uint32_t remote_presentation_client_budget_bytes_per_second;
    uint32_t remote_presentation_server_budget_bytes_per_second;
} KernelNetworkStatsConfig;

typedef struct KernelConfig {
    KernelMode mode;
    TickConfig tick;
    uint32_t max_render_states;
    uint32_t max_events;
    KernelNetworkStatsConfig network_stats;
} KernelConfig;

typedef struct KernelPhysicsConfig {
    uint32_t struct_size;
    uint32_t physics_simulation;
    uint32_t physics_workers;
} KernelPhysicsConfig;

typedef enum KernelActorBlockingMode {
    KernelActorBlockingMode_Disabled = 0,
    KernelActorBlockingMode_Predicted = 1,
} KernelActorBlockingMode;

typedef struct KernelSessionRulesConfig {
    uint32_t struct_size;
    uint32_t actor_blocking_mode;
    // Remote connections a dedicated server accepts at once; the next one is
    // refused at connect time. 0 = unlimited. Appended after the first
    // release: a caller whose struct_size stops before it gets 0. Listen
    // servers ignore it.
    uint32_t max_connected_peers;
} KernelSessionRulesConfig;

typedef struct KernelStaticCollisionSceneConfig {
    uint32_t struct_size;
    const uint8_t* artifact_bytes;
    uint32_t artifact_size;
    uint32_t scene_id;
    uint32_t collider_id;
    uint32_t collision_layer;
} KernelStaticCollisionSceneConfig;

/* The static scene table (docs/SCENE_TABLE_PLAN.md), behind
 * KERNEL_CAPABILITY_STATIC_SCENE_SLOTS. Slot 0 is the scene
 * Kernel_SetStaticCollisionScene registers -- the camp, at the origin; slots
 * 1 to KERNEL_STATIC_SCENE_SLOT_COUNT - 1 are added and removed at runtime,
 * each at its own `offset` (where the artifact's origin lands; no rotation).
 * The artifact, ids and layer follow KernelStaticCollisionSceneConfig's
 * rules; collider_id must also differ from every other slot's and from
 * anything already in the physics world it goes into. */
#define KERNEL_STATIC_SCENE_SLOT_COUNT 8u

typedef struct KernelStaticSceneSlotConfig {
    uint32_t struct_size;
    uint32_t slot;
    const uint8_t* artifact_bytes;
    uint32_t artifact_size;
    uint32_t scene_id;
    uint32_t collider_id;
    uint32_t collision_layer;
    KernelVec3 offset;
} KernelStaticSceneSlotConfig;

/* Player barriers: invisible walls that stop only movement
 * (docs/LEVEL_AUTHORING_TOOLS_PLAN.md K4), behind
 * KERNEL_CAPABILITY_PLAYER_BARRIERS. Each is an upright box in the slot's own
 * coordinates -- the slot's offset is added, as for its artifact -- turned
 * yaw_radians about +y. A box lives on KERNEL_MOVEMENT_LAYER_PLAYER_BARRIER
 * and nothing else sees it: no projectile, hitscan, vision ray or navmesh,
 * and no actor whose movement mask leaves that layer out. */
#define KERNEL_MAX_PLAYER_BARRIERS_PER_SLOT 256u
#define KERNEL_MAX_PLAYER_BARRIER_HALF_EXTENT 4096.0f

typedef struct KernelPlayerBarrierBox {
    KernelVec3 center;
    /* Each finite and in (0, KERNEL_MAX_PLAYER_BARRIER_HALF_EXTENT]. */
    KernelVec3 half_extents;
    float yaw_radians;
} KernelPlayerBarrierBox;

/* Kernel_SetStaticScenePlayerBarriers replaces every barrier `slot` has with
 * `boxes` (box_count of them; zero clears the slot's barriers). */
typedef struct KernelStaticScenePlayerBarriersConfig {
    uint32_t struct_size;
    uint32_t slot;
    const KernelPlayerBarrierBox* boxes;
    uint32_t box_count;
} KernelStaticScenePlayerBarriersConfig;

typedef struct KernelGameplayCatalogLoadOptions {
    uint32_t struct_size;
    const KernelStaticCollisionSceneConfig* static_collision_scene;
    uint32_t* out_static_scene_rejected;
} KernelGameplayCatalogLoadOptions;

typedef struct KernelActionIntent {
    uint32_t action_instance_id;
    uint16_t binding_id;
    uint8_t flags;
    uint8_t reserved;
} KernelActionIntent;

typedef struct KernelActionInput {
    uint32_t action_instance_id;
    uint8_t held;
    uint8_t flags;
    uint16_t reserved;
} KernelActionInput;

typedef struct KernelPlayerInput {
    uint32_t input_seq;
    uint64_t client_action_time_us;
    KernelVec2 move;
    KernelVec2 look_delta;
    KernelVec3 aim_dir;
    uint32_t buttons;
    uint8_t selected_weapon;
    KernelActionIntent action_intent;
    KernelActionInput action_input;
} KernelPlayerInput;

typedef struct KernelLocalActionResult {
    uint32_t action_instance_id;
    uint16_t confirmed_commit_count;
    uint8_t result;
    uint8_t reason;
    uint32_t authoritative_tick;
} KernelLocalActionResult;

typedef struct KernelRemoteActionPresentationEvent {
    uint32_t actor_net_id;
    uint32_t action_template_id;
    uint32_t action_instance_id;
    uint16_t first_commit_index;
    uint16_t commit_count;
    uint8_t event_type;
    uint8_t flags;
    uint16_t server_tick_delta;
    uint32_t status_effect_id;
    uint32_t status_instance_id;
    /* Derived from the client gameplay catalog for status events. */
    uint32_t status_channel_id;
    uint32_t duration_ticks;
    uint16_t stack_count;
    uint16_t reserved0;
} KernelRemoteActionPresentationEvent;

typedef struct KernelStatusEffectView {
    uint32_t struct_size;
    uint32_t status_effect_id;
    uint32_t status_instance_id;
    uint32_t status_channel_id;
    uint32_t instigator_net_id;
    uint32_t applied_tick;
    uint32_t expire_tick;
    uint16_t stack_count;
    uint16_t max_stacks;
} KernelStatusEffectView;

typedef struct KernelActionRuntimeView {
    uint32_t struct_size;
    uint32_t action_template_id;
    uint32_t action_instance_id;
    uint8_t phase;
    uint8_t reserved0;
    uint16_t reserved1;
    uint32_t start_tick;
    uint32_t commit_count;
} KernelActionRuntimeView;

typedef struct RenderEntityState {
    uint64_t entity_id;
    uint32_t net_id;
    uint16_t entity_type;
    uint16_t actor_type;
    uint32_t owner_peer;
    KernelVec3 position;
    KernelQuat rotation;
    KernelVec3 velocity;
    uint16_t hp;
    uint16_t max_hp;
    uint16_t animation_state;
    uint32_t visual_flags;
    uint32_t spawn_tick;
    uint32_t action_instance_id;
    uint32_t status;
    uint32_t template_id;
    uint32_t collider_template_id;
    KernelActionRuntimeView action;
    KernelVec3 aim_direction;
    KernelItemInstanceId item_instance_id;
    uint8_t world_item_mode;
    uint8_t reserved_item0;
    uint16_t reserved_item1;
    uint32_t carrier_entity_id;
    /*
     * Beams only: the far end of the beam in world space, already cut short at
     * whatever stopped it. `position` is the near end, so the pair gives both
     * the direction to orient a beam by and the length to scale it to. Zero for
     * every other entity -- a beam is the only projectile that has an extent
     * rather than a point, and the only one whose rotation cannot be recovered
     * from its velocity, because it has none.
     */
    KernelVec3 beam_end;
    /*
     * Actors only: the building this actor is inside, or 0, and its seat
     * there, 0 to the building's capacity - 1. The authority assigns seats, so
     * every client sees the same occupant in the same seat.
     */
    uint32_t shelter_net_id;
    uint8_t shelter_seat;
    /* ABI 101, in what were reserved bytes: the weapon a player is holding,
     * for drawing it in their hands. has_held_weapon is 1 for a player whose
     * snapshot said, and held_weapon_id is then the weapon id, or
     * KERNEL_HELD_WEAPON_NONE when the player is unarmed. 0 and 0 for
     * anything else. */
    uint8_t held_weapon_id;
    uint8_t has_held_weapon;
    /* Snapshot schema 33, in what was reserved_shelter1 (layout unchanged):
     * players only, which player this is on the server, 1 to the number of
     * players. The server hands each session the lowest number no other
     * session holds when it joins and frees it when it leaves, so a player
     * who drops and comes back while nobody else joins gets its number back.
     * Every client sees the same number for the same player. 0 for anything
     * that is not a player, and for a player whose number has not arrived. */
    uint8_t player_number;
} RenderEntityState;

typedef struct KernelBoneLocalTransform {
    KernelVec3 local_position;
    KernelQuat local_rotation;
    KernelVec3 local_scale;
} KernelBoneLocalTransform;

typedef struct KernelSkeletonRenderState {
    uint32_t entity_net_id;
    uint32_t skeleton_asset_id;
    uint64_t skeleton_content_hash;
    uint32_t first_bone_transform;
    uint32_t bone_count;
    uint32_t pose_tick;
    uint32_t pose_flags;
    uint64_t pose_time_us;
} KernelSkeletonRenderState;

typedef struct KernelSkeletonRenderStateResult {
    uint32_t struct_size;
    uint32_t status;
    uint32_t required_state_count;
    uint32_t required_bone_transform_count;
    uint32_t written_state_count;
    uint32_t written_bone_transform_count;
    uint32_t source_tick;
    uint32_t flags;
    uint64_t requested_render_time_us;
    uint64_t evaluated_render_time_us;
} KernelSkeletonRenderStateResult;

KERNEL_RPC_STRUCT(R"json({"type":"KernelServerEntityCreateInfo"})json")
typedef struct KernelServerEntityCreateInfo {
    uint32_t struct_size;
    uint16_t entity_type;
    uint16_t actor_type;
    uint32_t owner_peer;
    KernelVec3 position;
    KernelQuat rotation;
    uint16_t animation_state;
    uint32_t visual_flags;
    uint32_t actor_template_id;
    uint32_t entity_template_id;
} KernelServerEntityCreateInfo;

/*
 * Kernel_ServerCreatePortal's arguments (KERNEL_CAPABILITY_SERVER_PORTALS).
 * entity_template_id names a portal prop template (one with a
 * KernelPortalDefinition); position, rotation and owner_peer are as in
 * KernelServerEntityCreateInfo. destination and forward stand in for the
 * template's: forward must be non-zero and level or downward (y <= 0), and is
 * normalized. The template's exit template, arrival grace and arrival immunity
 * still apply. 64 bytes.
 */
typedef struct KernelServerPortalCreateInfo {
    uint32_t struct_size;
    uint32_t owner_peer;
    uint32_t entity_template_id;
    KernelVec3 position;
    KernelQuat rotation;
    KernelVec3 destination;
    KernelVec3 forward;
} KernelServerPortalCreateInfo;

/*
 * Kernel_ServerReviveEntity's arguments. Only a dead entity (health zero out of
 * a non-zero maximum) can be revived. It comes back at full health where its
 * body lies, lifted by as much of lift_meters as its movement capsule has
 * headroom for, and discards all confirmed damage for invulnerable_ticks.
 */
typedef struct KernelServerReviveInfo {
    uint32_t struct_size;
    uint32_t net_id;
    float lift_meters;
    uint32_t invulnerable_ticks;
} KernelServerReviveInfo;

KERNEL_RPC_STRUCT(R"json({"type":"KernelServerEntityActivateInfo"})json")
typedef struct KernelServerEntityActivateInfo {
    uint32_t struct_size;
    uint32_t subject_net_id;
    uint32_t instigator_net_id;
    uint32_t target_net_id;
    uint32_t action_instance_id;
    uint64_t request_id;
} KernelServerEntityActivateInfo;

/* KernelGameplayRequest.flags (ABI 114). Any other bit is refused. */
#define KERNEL_GAMEPLAY_REQUEST_FLAG_AIMED_PICKUP 0x01u

typedef struct KernelGameplayRequest {
    uint32_t struct_size;
    uint32_t requester_peer;
    uint64_t request_id;
    uint32_t instigator_net_id;
    uint8_t domain_action;
    /* KERNEL_GAMEPLAY_REQUEST_FLAG_*; reserved0 until ABI 114. */
    uint8_t flags;
    uint16_t reserved1;
    KernelItemInstanceId selected_item_instance_id;
    uint32_t target_net_id;
    uint32_t requested_quantity;
    KernelVec3 placement_position;
    KernelVec3 throw_direction;
} KernelGameplayRequest;

typedef struct KernelGameplayRequestOutcome {
    uint32_t struct_size;
    uint32_t requester_peer;
    uint64_t request_id;
    uint8_t status;
    uint8_t graph_outcome;
    uint8_t domain_action;
    uint8_t rejection_reason;
    KernelItemInstanceId item_instance_id;
    uint32_t prop_entity_id;
    uint32_t committed_quantity;
} KernelGameplayRequestOutcome;

typedef struct KernelItemInstanceView {
    uint32_t struct_size;
    KernelItemInstanceId item_instance_id;
    uint32_t item_template_id;
    uint32_t quantity;
    uint8_t residency;
    uint8_t world_mode;
    uint16_t slot;
    KernelInventoryContainerId inventory_container_id;
    uint32_t prop_entity_id;
    uint32_t carrier_entity_id;
    uint32_t terminal;
    uint32_t next_use_tick;
    uint32_t portable_state_field_count;
    KernelPortableStateFieldDefinition
        portable_state_fields[KERNEL_MAX_PORTABLE_STATE_FIELDS];
    /* KERNEL_DROP_TAG_* (ABI 101, appended). */
    uint8_t drop_tag;
    uint8_t reserved_drop0;
    uint16_t reserved_drop1;
} KernelItemInstanceView;

typedef struct KernelInventoryContainerView {
    uint32_t struct_size;
    KernelInventoryContainerId inventory_container_id;
    uint32_t owner_entity_id;
    uint32_t slot_capacity;
    uint32_t occupied_slot_count;
    uint64_t revision;
    uint8_t sync_state;
    /* KernelInventoryContainerKind (ABI 101; was reserved, always 0). */
    uint8_t container_kind;
    uint16_t reserved1;
} KernelInventoryContainerView;

/* What a container holds. A weapon container (ABI 101) has
 * KERNEL_MAX_WEAPON_SLOTS slots, holds only weapon items, in any slot and one
 * of each weapon id, and is its owner's loadout: what is in it is what the
 * owner can fire. A stock container (ABI 101) is a camp's: it holds
 * weapons and items alike, in any slot, and goes to whoever is inside the
 * building that owns it; they take from it with KernelDomainAction_Transfer. */
typedef enum KernelInventoryContainerKind {
    KernelInventoryContainerKind_Items = 0,
    KernelInventoryContainerKind_Weapons = 1,
    KernelInventoryContainerKind_Stock = 2,
} KernelInventoryContainerKind;

typedef enum KernelInventorySyncState {
    KernelInventorySyncState_NotAvailable = 0,
    KernelInventorySyncState_Syncing = 1,
    KernelInventorySyncState_Ready = 2,
    KernelInventorySyncState_Desynced = 3,
} KernelInventorySyncState;

typedef enum KernelInventoryDeltaType {
    KernelInventoryDeltaType_Add = 0,
    KernelInventoryDeltaType_Update = 1,
    KernelInventoryDeltaType_Remove = 2,
    KernelInventoryDeltaType_Move = 3,
} KernelInventoryDeltaType;

typedef enum KernelInventoryChangeFlag {
    KernelInventoryChange_Quantity = 1u << 0,
    KernelInventoryChange_Cooldown = 1u << 1,
    KernelInventoryChange_PortableState = 1u << 2,
    /* ABI 101. */
    KernelInventoryChange_DropTag = 1u << 3,
    KernelInventoryChange_All =
        KernelInventoryChange_Quantity |
        KernelInventoryChange_Cooldown |
        KernelInventoryChange_PortableState |
        KernelInventoryChange_DropTag,
} KernelInventoryChangeFlag;

typedef struct KernelInventoryDelta {
    uint32_t struct_size;
    KernelInventoryContainerId inventory_container_id;
    uint64_t revision;
    uint8_t type;
    uint8_t reserved0;
    uint16_t slot;
    uint16_t previous_slot;
    uint16_t changed_fields;
    KernelItemInstanceView item;
} KernelInventoryDelta;

typedef struct KernelServerEntityState {
    uint32_t struct_size;
    uint32_t net_id;
    uint16_t entity_type;
    uint16_t actor_type;
    uint32_t owner_peer;
    KernelVec3 position;
    KernelQuat rotation;
    KernelVec3 velocity;
    uint16_t hp;
    uint16_t max_hp;
    uint16_t animation_state;
    uint32_t visual_flags;
    uint32_t valid;
    uint32_t actor_template_id;
    uint8_t active_weapon_slot;
    uint8_t weapon_slot_count;
    uint16_t reserved0;
    uint32_t weapon_ids[KERNEL_MAX_WEAPON_SLOTS];
    uint16_t ammo[KERNEL_MAX_WEAPON_SLOTS];
    // reserve_magazines counts spare full magazines, not spare bullets.
    // UINT16_MAX is allowed as an authored practical maximum for match lengths
    // that should not exhaust reserves in normal play. It is not a sentinel:
    // reload logic decrements it like any other count and must not special-case 65535.
    uint16_t reserve_magazines[KERNEL_MAX_WEAPON_SLOTS];
    uint32_t is_reloading;
    uint32_t reload_remaining_ticks;
    KernelActionRuntimeView action;
    KernelVec3 aim_direction;
    uint32_t item_template_id;
    // Which entity template the entity was created from, or zero. Distinct from
    // actor_template_id, which is only set for actors -- a prop reports nothing
    // there, so this is the only way to ask what a prop is.
    uint32_t entity_template_id;
    KernelItemInstanceId item_instance_id;
    uint8_t world_item_mode;
    uint8_t reserved_item0;
    uint16_t reserved_item1;
    uint32_t carrier_entity_id;
} KernelServerEntityState;

typedef enum KernelColliderShapeType {
    KernelColliderShapeType_Aabb = 0,
    KernelColliderShapeType_Sphere = 1,
    KernelColliderShapeType_OrientedBox = 2,
    KernelColliderShapeType_Segment = 3,
    KernelColliderShapeType_Cone = 4,
    KernelColliderShapeType_Capsule = 5,
    /* An upright column, laid out like a capsule: shape_params.x is the half
     * height, .y the radius. A query shape only, for area effects: an area
     * effect's overlap and the shape the collider query reports for it. Added
     * without a version bump -- no struct changed, and a reader that does not
     * know the value sees a shape it skips. */
    KernelColliderShapeType_Cylinder = 6,
} KernelColliderShapeType;

typedef enum KernelColliderPurpose {
    KernelColliderPurpose_Hit = 1u << 0,
    KernelColliderPurpose_Damage = 1u << 1,
    KernelColliderPurpose_Trigger = 1u << 2,
    KernelColliderPurpose_Vision = 1u << 3,
    KernelColliderPurpose_Movement = 1u << 4,
    // A collider carried by a skeleton bone rather than by the entity root. Kept
    // distinct from _Hit so that adding limbs to a rig does not silently turn
    // every limb into a weapon target: a limb is a hitbox only when the author
    // also sets _Hit on it.
    KernelColliderPurpose_Limb = 1u << 5,
    // The whole of an actor whose bones are what gets hit (ABI 106). Only a
    // template whose skeleton colliders are hit volumes may name it. It is
    // where the actor is -- relevance, aim points, homing, the rewound shot's
    // first test -- and never a damage volume itself: a rewound shot that
    // enters it goes on to test that actor's bones and hits only those, and
    // it is never a physics body, so no live query can stop on it.
    KernelColliderPurpose_Bounds = 1u << 6,
} KernelColliderPurpose;

typedef enum KernelDebugRecordType {
    KernelDebugRecordType_Hit = 1u << 0,
    KernelDebugRecordType_Projectile = 1u << 1,
} KernelDebugRecordType;

#define KERNEL_DEBUG_WILDCARD_U8 UINT8_C(0xff)

typedef struct KernelColliderTemplateDefinition {
    uint32_t struct_size;
    uint32_t template_id;
    uint8_t shape_type;
    uint8_t reserved0;
    uint16_t reserved1;
    KernelVec3 center;
    KernelVec4 shape_params;
    uint32_t purpose_flags;
    uint32_t layer_mask;
    uint32_t lifetime_ticks;
} KernelColliderTemplateDefinition;

typedef struct KernelColliderBindingDefinition {
    uint32_t struct_size;
    uint16_t entity_type;
    uint16_t reserved0;
    uint32_t collider_template_id;
    KernelVec3 local_position;
    KernelQuat local_rotation;
} KernelColliderBindingDefinition;

typedef struct KernelAgentVisionConfig {
    uint32_t struct_size;
    uint8_t camp;
    uint8_t reserved0;
    uint16_t reserved1;
    uint32_t vision_collider_template_id;
    uint32_t max_visible_hostiles;
    uint32_t max_visible_allies;
    uint32_t max_visible_neutrals;
    KernelVec3 local_origin;
    KernelVec3 local_forward;
} KernelAgentVisionConfig;

typedef struct KernelHomingMechanicsDefinition {
    uint32_t struct_size;
    uint8_t homing_mode;
    uint8_t sync_mode;
    uint16_t reserved0;
    uint32_t boost_ticks;
    float lock_on_range;
    float lose_target_range;
    float lock_cone_degrees;
    float max_turn_degrees_per_tick;
    float acceleration;
    float max_speed;
} KernelHomingMechanicsDefinition;

/* What an area effect's overlap is. A cylinder stands upright on the field's
 * centre, radius across and half_height up and down. */
typedef enum KernelAreaEffectShape {
    KernelAreaEffectShape_Sphere = 0,
    KernelAreaEffectShape_Cylinder = 1,
} KernelAreaEffectShape;

/* How a travelling area effect moves. Linear flies the straight line its spawn
 * velocity draws. GroundFollow rides the terrain at hover_height: it climbs and
 * descends slopes no steeper than max_slope_degrees, holds its height where no
 * ground is in reach, and stops at anything steeper -- what counts as terrain
 * being motion_collision_mask. It is stepped tick by tick, so a client can
 * only predict it by running the same steps over the same static world. */
typedef enum KernelAreaEffectMotion {
    KernelAreaEffectMotion_Linear = 0,
    KernelAreaEffectMotion_GroundFollow = 1,
} KernelAreaEffectMotion;

typedef struct KernelAreaEffectMechanicsDefinition {
    uint32_t struct_size;
    float radius;
    uint16_t damage_per_interval;
    uint16_t reserved0;
    uint32_t damage_interval_ticks;
    uint32_t lifetime_ticks;
    float spawn_distance;
    uint32_t collision_mask;
    /* Non-zero lets the area effect reach the actor that fired it -- damage
     * included, since one overlap query feeds both. Zero, the default, keeps
     * the shooter filtered out. */
    uint8_t hit_instigator;
    uint8_t reserved1;
    uint16_t reserved2;
    /* What stops this effect as it travels, as KERNEL_COLLISION_LAYER_TERRAIN
     * and KERNEL_COLLISION_LAYER_STATIC_OBSTACLE bits. Zero means nothing does:
     * the effect is advanced but never swept, which is both the old behaviour
     * and the reason a field that does not need this costs nothing to have it.
     * Distinct from collision_mask, which says who the effect affects. */
    uint32_t motion_collision_mask;
    /* KernelAreaEffectShape. */
    uint8_t shape;
    /* KernelAreaEffectMotion. */
    uint8_t motion;
    uint16_t reserved3;
    /* Cylinder only: from the centre to the top and to the bottom. */
    float half_height;
    /* GroundFollow only. From the ground to the field's centre. */
    float hover_height;
    /* GroundFollow only. Steepest ground ridden, in degrees from level. */
    float max_slope_degrees;
    /* GroundFollow only. The tallest rise taken in one tick; an obstacle any
     * taller stops the field. */
    float step_up;
    /* GroundFollow only. How far below the field's ground level still counts
     * as ground; anything further is a cliff the field holds its height over. */
    float probe_depth;
} KernelAreaEffectMechanicsDefinition;

typedef struct KernelBeamMechanicsDefinition {
    uint32_t struct_size;
    float length;
    float radius;
    uint16_t damage_per_tick;
    uint16_t reserved0;
    uint32_t lifetime_ticks;
    uint32_t collision_mask;
} KernelBeamMechanicsDefinition;

/*
 * Whether a projectile is sent to clients. A derived projectile never is: it
 * only ever descends from a replicated stationary marker a targeted strike
 * landed, through spawns whose every choice is seeded, so a client holding
 * that marker derives it -- position, timing and all -- by running the same
 * simulation. The server still simulates it and deals its damage.
 */
typedef enum KernelProjectileReplication {
    KernelProjectileReplication_Replicated = 0,
    KernelProjectileReplication_Derived = 1,
} KernelProjectileReplication;

typedef enum KernelProjectileLaunchType {
    KernelProjectileLaunchType_None = 0,
    KernelProjectileLaunchType_Descent = 1,
} KernelProjectileLaunchType;

/*
 * Derives a projectile's start and velocity from the point it is spawned at.
 * A zero struct_size is no rule: the spawn point is the start and `speed` is
 * authored.
 *
 * Descent reads the spawn point as the landing target. The projectile starts
 * `height` metres above it, from an azimuth and at an elevation in
 * [elevation_min_degrees, elevation_max_degrees] both picked by a seed of the
 * instigator, action instance, template and launch salt -- never by the spawn
 * direction -- and reaches the target in a straight line after fall_ticks
 * ticks. Its speed is derived, so `speed` stays zero, and only
 * server_snapshot_only is accepted: the start depends on server-side ground.
 *
 * clear_path non-zero (additive within ABI 116: it was reserved, and zero is
 * the descent above): when the map's own terrain stands in the way of the
 * picked fall, others are tried in a fixed order taken from the same seed and
 * the first clear one is flown.
 */
typedef struct KernelProjectileLaunchDefinition {
    uint32_t struct_size;
    uint8_t launch_type;
    uint8_t clear_path;
    uint16_t reserved1;
    float elevation_min_degrees;
    float elevation_max_degrees;
    float height;
    uint32_t fall_ticks;
} KernelProjectileLaunchDefinition;

/* hit_response Bounce (ABI 119): what each contact with the world does to a
 * projectile that hops along the ground. max_hit_count is how many contacts it
 * has; the last one ends it. Off anything level it leaves upward at up_speed,
 * going on the way it was at horizontal_speed; off a wall it turns back, as
 * fast as it came. An actor is not a contact: it is hit once and passed.
 * struct_size zero on every other projectile. */
typedef struct KernelProjectileBounceDefinition {
    uint32_t struct_size;
    float up_speed;
    float horizontal_speed;
} KernelProjectileBounceDefinition;

typedef struct KernelProjectileMechanicsDefinition {
    uint32_t struct_size;
    uint8_t projectile_type;
    uint8_t motion_model;
    uint8_t hit_response;
    uint8_t damage_shape;
    uint8_t sync_mode;
    uint8_t damage_falloff;
    uint16_t damage;
    float speed;
    uint32_t lifetime_ticks;
    KernelVec3 gravity;
    uint32_t collider_template_id;
    uint32_t collision_mask;
    uint32_t max_hit_count;
    KernelHomingMechanicsDefinition homing;
    KernelAreaEffectMechanicsDefinition area_effect;
    KernelBeamMechanicsDefinition beam;
    KernelActionTriggerDefinition projectile_impact_trigger;
    KernelActionTriggerDefinition expired_trigger;
    uint8_t collision_query_mode;
    /* KernelProjectileReplication. Was reserved0 before ABI 94: zero, the
     * default, is replicated, so the layout and every older catalog are
     * unchanged. */
    uint8_t replication;
    uint16_t reserved1;
    KernelProjectileLaunchDefinition launch;
    /* ABI 105. Non-zero: every hit this projectile's damage lands adds
     * `stagger` to the target's meter, zero meaning none. Zero, the default:
     * the stagger is derived from the damage, as before. */
    uint32_t stagger_authored;
    float stagger;
    KernelProjectileBounceDefinition bounce;
} KernelProjectileMechanicsDefinition;

typedef struct KernelProjectileTemplateDefinition {
    uint32_t struct_size;
    uint32_t projectile_template_id;
    /* Was weapon_id, written back by the catalog from whichever weapon named
     * the template (ABI 106). A projectile's weapon is where it was fired
     * from, not what it is, so it now comes from the firing event and this
     * must be zero. */
    uint8_t reserved_weapon_id;
    uint8_t reserved0;
    uint16_t reserved1;
    KernelProjectileMechanicsDefinition mechanics;
} KernelProjectileTemplateDefinition;

typedef struct KernelActorTemplateDefinition {
    uint32_t struct_size;
    uint32_t actor_template_id;
    uint16_t entity_type;
    uint16_t actor_type;
    uint32_t collider_template_id;
    KernelAgentVisionConfig vision;
} KernelActorTemplateDefinition;

typedef struct KernelSkeletonAssetDefinition {
    uint32_t struct_size;
    uint32_t skeleton_asset_id;
    uint64_t skeleton_content_hash;
    const uint8_t* runtime_skeleton_data;
    uint32_t runtime_skeleton_size;
    uint32_t bone_count;
} KernelSkeletonAssetDefinition;

typedef struct KernelSkeletonLegDefinition {
    uint32_t leg_id;
    uint32_t hip_bone_index;
    uint32_t knee_bone_index;
    uint32_t foot_bone_index;
    uint32_t gait_group;
    // Direction the knee should point, in the rig's MODEL space -- despite the
    // name, this is not a hip-local vector. It is handed to IKTwoBoneJob as
    // pole_vector, which ozz documents as model-space. Because it does not
    // rotate with the hip, every leg needs its own value: duplicating a limb
    // and re-aiming its hip does not produce it.
    KernelVec3 pole_local;
    // Hinge axis of the knee, in the KNEE joint's own local space -- the frame
    // IKTwoBoneJob::mid_axis is documented in. Must be roughly parallel to the
    // bind-pose bend plane normal, cross(knee - hip, foot - knee), rotated into
    // that same frame; a rig authored to bend about some other axis will not
    // solve. Required (a zero vector is rejected) so that a rig whose knees
    // hinge elsewhere fails loudly at load instead of silently producing a limb
    // the IK cannot bend.
    //
    // Being knee-local makes this a property of the limb, not of its placement,
    // so it is one value for the whole rig on any skeleton whose legs are
    // copies of each other -- the opposite of pole_local above.
    KernelVec3 mid_axis_local;
    float step_height_meters;
    float max_reach_ratio;
} KernelSkeletonLegDefinition;

/*
 * One collider carried by a bone, in the frame of that bone.
 *
 * Deliberately carries no dimensions. The rigs author their geometry as the
 * bone's own rest scale -- a GEO_ bone whose rest scale is (5, 18, 5) IS a
 * 5x18x5 box -- so the size is already in the skeleton the solve runs on, and
 * repeating it here would create a second copy that can disagree with the rig.
 * The kernel reads it from the bind pose when it materialises the collider.
 *
 * The consequence is that a bone whose dimensions are baked into mesh vertices
 * instead of its scale cannot be described this way; such a bone rests at unit
 * scale and is rejected at load rather than silently registered as a 1m cube.
 */
typedef struct KernelSkeletonColliderDefinition {
    uint32_t bone_index;
    // Which leg this limb belongs to, or KERNEL_MAX_SKELETON_LEGS for a limb
    // that is not part of a leg at all (torso, head, arm).
    uint32_t leg_index;
    // KernelColliderShapeType. Only _OrientedBox and _Sphere are meaningful:
    // the box takes the bone's rest scale as its full extents, and the sphere
    // takes half of it as a radius and requires that scale to be uniform.
    uint8_t shape_type;
    uint8_t reserved0;
    uint16_t hit_zone;
    uint32_t purpose_flags;
    uint32_t layer_mask;
} KernelSkeletonColliderDefinition;

typedef struct KernelSkeletonBindingDefinition {
    uint32_t struct_size;
    uint32_t skeleton_asset_id;
    uint64_t skeleton_content_hash;
    uint32_t bone_count;
    uint32_t root_bone_index;
    uint32_t body_bone_index;
    uint32_t leg_count;
    uint32_t processing_order_count;
    float input_deadzone;
    float step_threshold_meters;
    uint32_t step_duration_ticks;
    uint32_t max_swinging_legs;
    // Body grounding follow (LocomotionTest parity). When body_follow_speed <= 0
    // the physics/character controller owns body height and tilt (legs read the
    // resolved root only as a world anchor). When > 0 the locomotion pass pulls
    // the body height toward the average foothold and tilts toward the average
    // ground normal each tick, smoothed by k = 1 - exp(-body_follow_speed * dt).
    // slope_alignment in [0,1] blends between fully upright (0) and fully aligned
    // with the ground slope (1).
    float body_follow_speed;
    float slope_alignment;
    uint8_t foothold_query_type;
    uint8_t reserved_foothold0;
    uint16_t reserved_foothold1;
    float foothold_query_start_height_meters;
    float foothold_query_distance_meters;
    uint32_t foothold_candidate_count;
    KernelVec2 foothold_candidate_offsets[KERNEL_MAX_FOOTHOLD_CANDIDATES];
    KernelSkeletonLegDefinition legs[KERNEL_MAX_SKELETON_LEGS];
    uint32_t processing_order[KERNEL_MAX_SKELETON_LEGS];
    /*
     * How far below its own bind pose the body is seated, in metres. Zero
     * reproduces the bind pose exactly.
     *
     * This is the knee-bend knob, and it exists because a rig authored with
     * near-straight legs has no reach left to spend. The two-bone solve clamps
     * its target at max_reach_ratio of the limb's own bone length, so a leg
     * resting at 98% of that length can absorb only centimetres of terrain
     * relief before the foot stops tracking the ground. Seating the body lower
     * bends the knees and buys that reach back; it is only meaningful while
     * body_follow_speed > 0, since otherwise the controller owns body height and
     * this has nothing to act on.
     */
    float stance_crouch_meters;
    uint32_t collider_count;
    KernelSkeletonColliderDefinition
        colliders[KERNEL_MAX_SKELETON_COLLIDERS];
} KernelSkeletonBindingDefinition;

typedef struct KernelActionTemplateDefinition {
    /*
     * Action templates contain gameplay policy only.
     * If server-selectable presentation is needed in the future, prefer an
     * abstract presentation_profile_id that clients map to local assets.
     * The native kernel must not bind action templates to Animator state IDs,
     * AnimationClip IDs, Unity-specific fields, or Unity Engine dependencies.
     */
    uint32_t struct_size;
    uint32_t action_template_id;
    uint8_t trigger_mode;
    uint8_t flags;
    uint16_t ammo_cost_per_commit;
    uint32_t commit_offset_ticks;
    uint32_t commit_interval_ticks;
    uint32_t max_commit_count;
    uint32_t recovery_ticks;
    uint32_t hold_input_timeout_ticks;
} KernelActionTemplateDefinition;

typedef struct KernelEntityAiDefinition KernelEntityAiDefinition;
typedef struct KernelEntityTemplateDefinition KernelEntityTemplateDefinition;

typedef struct KernelGameplayCatalogDefinition {
    uint32_t struct_size;
    uint32_t catalog_version;
    uint64_t catalog_hash;
    const KernelActorTemplateDefinition* actor_templates;
    uint32_t actor_template_count;
    const KernelProjectileTemplateDefinition* projectile_templates;
    uint32_t projectile_template_count;
    const KernelColliderTemplateDefinition* collider_templates;
    uint32_t collider_template_count;
    const KernelColliderBindingDefinition* collider_bindings;
    uint32_t collider_binding_count;
    const KernelEntityTemplateDefinition* entity_templates;
    uint32_t entity_template_count;
    const KernelActionTemplateDefinition* action_templates;
    uint32_t action_template_count;
    const KernelItemTemplateDefinition* item_templates;
    uint32_t item_template_count;
    const KernelPropPopulationRuleDefinition* prop_population_rules;
    uint32_t prop_population_rule_count;
    const KernelSkeletonAssetDefinition* skeleton_assets;
    uint32_t skeleton_asset_count;
    const KernelStatusEffectDefinition* status_effects;
    uint32_t status_effect_count;
    /*
     * ABI 104. The catalog's weapons, keyed by weapon_id. Installed in every
     * mode as a read-only table, separate from the per-entity mechanics a
     * server sets with Kernel_ServerSetEntityWeaponMechanics: that is still
     * what fires a weapon. This table is what a pure client reads to know a
     * weapon's shape -- a lock-on weapon's cone -- for its presentation.
     */
    const struct KernelWeaponMechanicsDefinition* weapon_definitions;
    uint32_t weapon_definition_count;
} KernelGameplayCatalogDefinition;

typedef struct KernelGameplayCatalogLoadResult {
    uint32_t struct_size;
    uint32_t status;
    uint32_t catalog_version;
    uint64_t catalog_hash;
    uint32_t projectile_template_count;
    uint32_t collider_template_count;
    uint32_t collider_binding_count;
    uint32_t error_code;
    uint32_t source_kind;
    uint32_t template_kind;
    uint32_t template_id;
    uint32_t field_id;
    int32_t line;
    int32_t column;
    char path[128];
    char field[64];
    char diagnostic[256];
} KernelGameplayCatalogLoadResult;

typedef enum KernelGameplayCatalogSyncState {
    KernelGameplayCatalogSyncState_Idle = 0,
    KernelGameplayCatalogSyncState_Connecting = 1,
    KernelGameplayCatalogSyncState_FetchingManifest = 2,
    KernelGameplayCatalogSyncState_ManifestReady = 3,
    KernelGameplayCatalogSyncState_Downloading = 4,
    KernelGameplayCatalogSyncState_BundleReady = 5,
    KernelGameplayCatalogSyncState_Handshaking = 6,
    KernelGameplayCatalogSyncState_Ready = 7,
    KernelGameplayCatalogSyncState_Failed = 8,
    KernelGameplayCatalogSyncState_Disconnected = 9,
} KernelGameplayCatalogSyncState;

typedef enum KernelGameplayCatalogSyncError {
    KernelGameplayCatalogSyncError_None = 0,
    KernelGameplayCatalogSyncError_Unsupported = 1,
    KernelGameplayCatalogSyncError_BundleUnavailable = 2,
    KernelGameplayCatalogSyncError_VersionMismatch = 3,
    KernelGameplayCatalogSyncError_InvalidManifest = 4,
    KernelGameplayCatalogSyncError_BundleTooLarge = 5,
    KernelGameplayCatalogSyncError_InvalidBundle = 6,
    KernelGameplayCatalogSyncError_Timeout = 7,
    KernelGameplayCatalogSyncError_Disconnected = 8,
    KernelGameplayCatalogSyncError_InvalidState = 9,
    KernelGameplayCatalogSyncError_Transport = 10,
} KernelGameplayCatalogSyncError;

typedef struct KernelGameplayCatalogManifest {
    uint32_t struct_size;
    uint32_t catalog_version;
    uint64_t catalog_hash;
    uint32_t bundle_size;
    uint8_t bundle_sha256[KERNEL_GAMEPLAY_CATALOG_SHA256_SIZE];
    char entry_path[KERNEL_GAMEPLAY_CATALOG_ENTRY_PATH_SIZE];
    char content_namespace[KERNEL_GAMEPLAY_CATALOG_CONTENT_NAMESPACE_SIZE];
} KernelGameplayCatalogManifest;

typedef struct KernelGameplayCatalogSyncServerConfig {
    uint32_t struct_size;
    const uint8_t* bundle_bytes;
    uint32_t bundle_size;
    const char* entry_path;
    const char* content_namespace;
} KernelGameplayCatalogSyncServerConfig;

typedef struct KernelGameplayCatalogSyncClientConfig {
    uint32_t struct_size;
    uint32_t max_bundle_size;
    uint32_t timeout_ms;
} KernelGameplayCatalogSyncClientConfig;

typedef struct KernelGameplayCatalogSyncStatus {
    uint32_t struct_size;
    KernelGameplayCatalogSyncState state;
    KernelGameplayCatalogSyncError error;
    uint32_t received_bundle_size;
    KernelGameplayCatalogManifest manifest;
} KernelGameplayCatalogSyncStatus;

typedef struct KernelBenchmarkStats {
    uint32_t struct_size;
    uint32_t catalog_version;
    uint64_t catalog_hash;
    uint32_t total_entity_count;
    uint32_t projectile_count;
    uint32_t event_spawn_projectile_count;
    uint32_t snapshot_only_projectile_count;
    uint32_t hybrid_projectile_count;
    float event_spawn_ratio;
    float snapshot_only_ratio;
    float hybrid_ratio;
    uint64_t render_solver_cost_us;
    uint64_t projectile_solver_cost_us;
    uint64_t hybrid_correction_cost_us;
    uint64_t grounded_query_count;
    uint64_t grounded_query_cost_us;
    uint64_t kinematic_move_count;
    uint64_t kinematic_move_cost_us;
    uint64_t character_move_count;
    uint64_t character_move_cost_us;
} KernelBenchmarkStats;

typedef struct KernelNetworkStats {
    uint32_t struct_size;
    uint64_t snapshot_bytes_sent;
    uint64_t event_bytes_sent;
    uint64_t reliable_bytes_sent;
    uint64_t unreliable_bytes_sent;
    uint32_t packet_count_sent;
    uint32_t average_packet_size;
    uint32_t max_packet_size;
    uint64_t packet_serialization_cost_us;
    uint64_t packet_deserialization_cost_us;
    uint64_t rtt_us;
    uint64_t jitter_us;
    float loss_ratio;
    uint32_t replication_metadata_timeout_count;
    uint32_t replication_stale_snapshot_drop_count;
    uint32_t collection_mode;
    uint32_t reserved0;
    uint64_t input_bytes_sent;
    uint64_t presentation_bytes_sent;
    uint64_t session_bytes_sent;
    uint64_t local_action_result_bytes_sent;
    uint64_t remote_action_presentation_bytes_sent;
    uint64_t local_action_results_generated;
    uint64_t local_action_results_sent;
    uint64_t local_action_results_accepted;
    uint64_t local_action_results_corrected;
    uint64_t local_action_results_rejected;
    uint64_t local_action_result_server_duplicates_suppressed;
    uint64_t local_action_result_client_duplicates_dropped;
    uint64_t local_action_results_timed_out;
    uint64_t local_action_result_latency_sample_count;
    uint64_t local_action_result_latency_us_total;
    uint64_t local_action_result_latency_us_max;
    uint64_t local_action_result_batch_count;
    uint64_t local_action_result_batch_record_count;
    uint32_t average_local_action_result_batch_size;
    uint32_t max_local_action_result_batch_size;
    uint64_t remote_presentation_records_generated;
    uint64_t remote_presentation_records_sent;
    uint64_t remote_presentation_batch_count;
    uint64_t remote_presentation_batch_record_count;
    uint64_t remote_presentation_relevance_filtered;
    uint64_t remote_presentation_budget_dropped;
    uint64_t remote_presentation_stale_dropped;
    uint64_t remote_presentation_duplicate_dropped;
    uint32_t average_remote_presentation_batch_size;
    uint32_t max_remote_presentation_batch_size;
    uint64_t zero_action_instance_attempts;
    uint64_t action_instance_collisions;
    uint64_t inventory_delta_bytes_sent;
    uint64_t inventory_snapshot_bytes_sent;
    uint64_t prop_state_bytes_sent;
    uint64_t inventory_resync_request_count;
    uint64_t inventory_revision_gap_count;
} KernelNetworkStats;

typedef struct KernelHitDebugInfo {
    uint32_t source_net_id;
    uint32_t target_net_id;
    uint8_t weapon_id;
    uint8_t reserved0;
    uint16_t reserved1;
    KernelVec3 position;
} KernelHitDebugInfo;

typedef struct KernelProjectileDebugInfo {
    uint32_t projectile_net_id;
    uint32_t owner_net_id;
    uint32_t owner_peer;
    uint8_t weapon_id;
    uint8_t motion_model;
    uint8_t sync_mode;
    uint8_t reserved0;
    KernelVec3 position;
    KernelVec3 velocity;
} KernelProjectileDebugInfo;

typedef struct KernelDebugInfo {
    uint32_t struct_size;
    uint32_t tick;
    uint8_t record_type;
    uint8_t flags;
    uint16_t reserved0;
    union {
        KernelHitDebugInfo hit;
        KernelProjectileDebugInfo projectile;
    } data;
} KernelDebugInfo;

typedef struct KernelDebugRecordFilter {
    uint32_t struct_size;
    uint32_t record_type_mask;
    uint32_t source_net_id;
    uint32_t target_net_id;
    uint32_t projectile_net_id;
    uint8_t weapon_id;
    uint8_t motion_model;
    uint8_t sync_mode;
    uint8_t reserved0;
    uint32_t min_tick;
    uint32_t max_tick;
} KernelDebugRecordFilter;

typedef struct KernelColliderShapeQuery {
    uint32_t struct_size;
    uint16_t entity_type_filter;
    uint16_t actor_type_filter;
    uint32_t entity_net_id;
    uint32_t purpose_mask;
} KernelColliderShapeQuery;

typedef struct KernelColliderShapeView {
    uint32_t struct_size;
    uint32_t entity_net_id;
    uint16_t entity_type;
    uint16_t actor_type;
    uint32_t collider_template_id;
    uint8_t shape_type;
    uint8_t reserved1;
    uint16_t reserved2;
    KernelVec3 world_center;
    KernelVec4 shape_params;
    uint32_t purpose_flags;
    uint32_t layer_mask;
    uint32_t collider_id;
    uint32_t owner_net_id;
    KernelQuat world_rotation;
    KernelVec3 segment_start;
    KernelVec3 segment_end;
    uint32_t lifetime_ticks;
    uint32_t remaining_ticks;
    uint32_t has_resolved_damage;
} KernelColliderShapeView;

typedef struct KernelVisionStateQuery {
    uint32_t struct_size;
    uint16_t entity_type_filter;
    uint16_t actor_type_filter;
    uint32_t agent_net_id;
} KernelVisionStateQuery;

typedef struct KernelVisionStateView {
    uint32_t struct_size;
    uint32_t agent_net_id;
    uint16_t entity_type;
    uint8_t camp;
    uint8_t actor_type;
    KernelVec3 vision_origin;
    KernelVec3 vision_forward;
    uint32_t vision_collider_template_id;
    uint32_t resolved_collider_template_id;
    uint32_t visible_hostiles[KERNEL_MAX_VISIBLE_HOSTILES];
    uint32_t visible_hostile_count;
    uint32_t visible_allies[KERNEL_MAX_VISIBLE_ALLIES];
    uint32_t visible_ally_count;
    uint32_t visible_neutrals[KERNEL_MAX_VISIBLE_NEUTRALS];
    uint32_t visible_neutral_count;
    uint32_t current_target_candidate;
    uint8_t relation_to_current_target;
    uint8_t reserved1;
    uint16_t reserved2;
    uint32_t last_seen_target;
    KernelVec3 last_known_target_position;
    float time_since_last_seen_target;
    uint32_t valid;
} KernelVisionStateView;

typedef struct KernelWeaponMechanicsDefinition {
    uint32_t struct_size;
    uint8_t weapon_id;
    uint8_t fire_mode;
    uint16_t magazine_size;
    uint16_t reserve_magazines;
    uint16_t damage;
    float max_range;
    uint8_t pellet_count;
    /*
     * KernelWeaponFireMode_TargetedStrike only: aimed at an actor, the strike
     * lands where that actor will be this many ticks on if it keeps its
     * horizontal velocity. Zero lands under it; every other fire mode ignores
     * it. It takes a byte that was padding, so no other field moves and
     * KERNEL_ABI_VERSION stays.
     */
    uint8_t strike_lead_ticks;
    /*
     * Non-zero: InputButton_MoveJump fires this weapon's jump while it is
     * carried. The jump is the apply_impulse its projectile's expiry names
     * (split strength, with a lockout), at its fire action's cost, refilled
     * after its reload action's length. jump_air_acceleration is how fast the
     * player's input turns it in the air, in m/s^2; zero does not. Both take
     * bytes that were padding, as strike_lead_ticks did.
     */
    uint8_t move_jump;
    uint8_t jump_air_acceleration;
    float pellet_spread;
    uint32_t projectile_template_id;
    uint32_t segment_collider_template_id;
    uint32_t fire_action_template_id;
    uint32_t reload_action_template_id;
    /*
     * What this weapon's shot may touch, as KERNEL_COLLISION_LAYER_* bits.
     * Zero means the engine default, which is what every weapon meant before
     * the field existed. Naming KERNEL_COLLISION_LAYER_LIMB is the only way a
     * hitscan reaches a rig's bones, on the live path and the rewound one
     * alike.
     */
    uint32_t collision_mask;
    /*
     * Melee and lock-on only, and the only place their reach lives: a cone
     * template carries range and fov_degrees, so max_range is not consulted
     * for KernelWeaponFireMode_Melee, _LockInstant or _LockMissile. Zero for
     * every other fire mode. This is
     * the melee counterpart of segment_collider_template_id, kept separate
     * because that one is built as a segment by every consumer that reads it.
     */
    uint32_t melee_collider_template_id;
    /*
     * ABI 119, KernelWeaponFireMode_Projectile only: how far above the
     * shooter's feet its projectile starts, in metres. Zero is the metre every
     * weapon fires from.
     */
    float muzzle_height;
} KernelWeaponMechanicsDefinition;

/* ABI 104. The most arcs a lock draws: a lock weapon's max_hit_count is held
 * to this by the catalog loader. */
#define KERNEL_MAX_LOCK_ARCS 16u

/*
 * What a lock weapon locks from one aim, on this client's view of the world:
 * the nearest actors in its cone, any a static wall hides skipped -- the
 * server's rule, run on what this client draws. Presentation only; the server
 * decides who is hurt. arc_count is the weapon's lock size (max_hit_count):
 * the first target_count arcs end on the locked actors' hitbox centres, in
 * target_net_ids order, nearest first; the rest end at points inside the cone
 * that depend only on the shot (shooter, action instance, commit), so every
 * client draws the same spray for it.
 */
typedef struct KernelLockSelection {
    uint32_t struct_size;
    uint8_t weapon_id;
    uint8_t target_count;
    uint8_t arc_count;
    uint8_t reserved;
    KernelVec3 origin;
    uint32_t target_net_ids[KERNEL_MAX_LOCK_ARCS];
    KernelVec3 arc_ends[KERNEL_MAX_LOCK_ARCS];
} KernelLockSelection;

/*
 * One lock_instant commit by another shooter, resolved when this client's
 * render clock reaches it -- from the shooter's drawn position and aim, against
 * the actors as drawn at that moment. Polled once.
 */
/* KernelLockStrikeEvent.flags (ABI 107): an action graph's lock_strike, not a
 * weapon's commit. shooter_net_id is the graph's instigator (zero for a
 * bottle), commit_index which strike of a repeated run it is, and
 * action_instance_id the projectile_template_id of the shot it struck with --
 * there is no action instance, and no weapon (selection.weapon_id is zero), so
 * that is what to draw it as. The selection's targets are what the server
 * struck, not what this client would lock. */
#define KERNEL_LOCK_STRIKE_FLAG_GRAPH 1u

typedef struct KernelLockStrikeEvent {
    uint32_t struct_size;
    uint32_t shooter_net_id;
    uint32_t action_instance_id;
    uint16_t commit_index;
    /* KERNEL_LOCK_STRIKE_FLAG_*; reserved before ABI 107. */
    uint16_t flags;
    uint32_t server_tick;
    KernelLockSelection selection;
} KernelLockStrikeEvent;

/*
 * A lock_missile in flight, from the server's record: it leaves its shooter on
 * launch_tick and reaches its target on arrival_tick, where the server lands
 * its hit. Draw it against the render clock. Listed until a second after it
 * arrives.
 */
typedef struct KernelLockMissileView {
    uint32_t struct_size;
    uint32_t shooter_net_id;
    uint32_t target_net_id;
    /* The commit it was fired on, counted from zero; for an action graph's,
     * which strike of a repeated run. Restarts with each hold: shooter,
     * launch_tick, commit_index and target together name a missile. */
    uint16_t commit_index;
    /* KERNEL_LOCK_MISSILE_FLAG_*; reserved before ABI 107. */
    uint16_t flags;
    uint32_t launch_tick;
    uint32_t arrival_tick;
    /* With KERNEL_LOCK_MISSILE_FLAG_FROM_ORIGIN, where it leaves from (ABI
     * 107, appended). */
    KernelVec3 origin;
    /* With KERNEL_LOCK_MISSILE_FLAG_FROM_ORIGIN, the shot it is -- what to draw
     * it as, a graph's missile having no weapon; zero for a weapon's (ABI 107,
     * appended). */
    uint32_t projectile_template_id;
} KernelLockMissileView;

/* KernelLockMissileView.flags (ABI 107): an action graph's lock_strike
 * missile, drawn from origin rather than its shooter, which may be zero (a
 * bottle). */
#define KERNEL_LOCK_MISSILE_FLAG_FROM_ORIGIN 1u

typedef struct KernelHomingState {
    uint32_t struct_size;
    uint32_t net_id;
    uint32_t owner_peer;
    uint32_t shooter_net_id;
    uint32_t target_net_id;
    uint8_t homing_mode;
    uint8_t sync_mode;
    uint8_t guidance_phase;
    uint8_t reserved0;
    uint32_t boost_ticks;
    uint32_t guidance_start_tick;
    float lock_on_range;
    float lose_target_range;
    float lock_cone_degrees;
    float max_turn_degrees_per_tick;
    float acceleration;
    float max_speed;
    uint32_t valid;
} KernelHomingState;

typedef struct KernelCombatStateDefinition {
    uint32_t struct_size;
    uint16_t hp;
    uint16_t max_hp;
    uint8_t active_weapon_slot;
    uint8_t weapon_slot_count;
    uint16_t reserved0;
    uint32_t collider_template_id;
    float move_speed_meters_per_second;
    KernelVec3 hitbox_center;
    KernelVec3 hitbox_half_extents;
    uint32_t weapon_ids[KERNEL_MAX_WEAPON_SLOTS];
    uint16_t ammo[KERNEL_MAX_WEAPON_SLOTS];
    // reserve_magazines counts spare full magazines, not spare bullets.
    // UINT16_MAX is allowed as an authored practical maximum for match lengths
    // that should not exhaust reserves in normal play. It is not a sentinel:
    // reload logic decrements it like any other count and must not special-case 65535.
    uint16_t reserve_magazines[KERNEL_MAX_WEAPON_SLOTS];
    /* ABI 111. Zero: the actor only runs, at move_speed_meters_per_second.
     * Otherwise it sprints at this speed for stamina_sprint_ticks ticks from
     * full stamina, and comes back from empty in stamina_recover_ticks; both
     * must then be non-zero (KERNEL_MAX_STAMINA bounds their lcm). */
    float sprint_speed_meters_per_second;
    uint16_t stamina_sprint_ticks;
    uint16_t stamina_recover_ticks;
} KernelCombatStateDefinition;

/* The stamina scale: lcm(stamina_sprint_ticks, stamina_recover_ticks), the
 * owner snapshot's u16. */
#define KERNEL_MAX_STAMINA 65535u

typedef enum KernelMovementControllerType {
    KernelMovementControllerType_None = 0,
    KernelMovementControllerType_Grounded = 1,
    KernelMovementControllerType_Kinematic = 2,
    KernelMovementControllerType_Character = 3,
    /*
     * Flies: holds hover_height_meters of clearance above whatever is beneath
     * it -- terrain or a static obstacle -- and never falls. Moves on the same
     * horizontal input as the others and is stopped by what its movement
     * collision mask names, in every direction.
     */
    KernelMovementControllerType_Hover = 4,
} KernelMovementControllerType;

typedef struct KernelMovementDefinition {
    uint32_t struct_size;
    uint8_t controller_type;
    uint8_t reserved0;
    uint16_t reserved1;
    uint32_t movement_collider_template_id;
    KernelVec3 gravity;
    float max_slope_degrees;
    float step_height;
    float ground_probe_distance;
    float ground_snap_distance;
    float max_yaw_degrees_per_second;
    /*
     * Layers the movement controller sweeps against, as KERNEL_COLLISION_LAYER_*
     * bits. Zero means "the engine default" (terrain, static obstacles and other
     * actors), which is what every controller used before this field existed.
     *
     * It is authored because a body's collision volume is not always the shape
     * that should stop it. A legged actor carries its mass on a capsule metres
     * above the ground with open space underneath; anything that fits under the
     * belly is something it steps over, not something it walks into. Narrowing
     * this to terrain alone is how that is expressed.
     */
    uint32_t movement_collision_mask;
    /*
     * Hover only, and ignored by every other controller. The clearance held
     * between the bottom of the movement capsule and whatever is beneath it,
     * and how fast it may climb or sink to keep it. A finite vertical speed is
     * what makes it rise over an obstacle rather than teleport onto it, and
     * what lets a wall it cannot out-climb in time stop it.
     */
    float hover_height_meters;
    float hover_vertical_speed_meters_per_second;
} KernelMovementDefinition;

// Everything a director needed lived here too: a target count, what to spawn,
// where, a radius, a seed, the director kind and a game-rule id. Directors are
// game_server's now and never reach the kernel, so none of it does either.
struct KernelEntityAiDefinition {
    uint32_t struct_size;
    uint32_t controller_type;
    uint32_t ai_profile_id;
    uint32_t tick_interval;
    uint32_t blackboard_id;
};

/* What happens to an entity once damage takes its health to zero. */
typedef enum KernelDeathPolicy {
    /* By kind: players stay dormant, everything else is destroyed. Zero, so a
     * template that predates the field keeps the behaviour it always had. */
    KernelDeathPolicy_Default = 0,
    /* Despawned the tick it dies. */
    KernelDeathPolicy_Destroy = 1,
    /* Stays in the world, dead: no movement, actions or requests, not hittable,
     * but still the anchor its owner's relevance is measured from. */
    KernelDeathPolicy_Dormant = 2,
} KernelDeathPolicy;

/* A portal (ABI 103): where its teleport action sends an actor, and the prop
 * that marks that spot. struct_size 0 is not a portal. */
typedef struct KernelPortalDefinition {
    uint32_t struct_size;
    /* A prop the kernel spawns at destination when the portal is created and
     * destroys, for the same reason, when the portal goes. 0 for none. */
    uint32_t exit_entity_template_id;
    KernelVec3 destination;
    /* Unit length, y <= 0: a level forward is the way an arrival faces,
     * straight down a drop. */
    KernelVec3 forward;
    uint32_t arrival_grace_ticks;
    uint32_t arrival_immunity_ticks;
} KernelPortalDefinition;

/* A box fixed to an actor's body, in its own frame, the origin at its feet.
 * Which way is ahead is up to what turns the body: a game_server agent without
 * a rig faces -X. */
typedef struct KernelBodyBoxDefinition {
    KernelVec3 center;
    KernelVec3 half_extents;
    uint16_t hit_zone;
    uint16_t reserved0;
} KernelBodyBoxDefinition;

struct KernelEntityTemplateDefinition {
    uint32_t struct_size;
    uint32_t entity_template_id;
    uint16_t entity_type;
    uint16_t actor_type;
    uint32_t actor_template_id;
    uint32_t component_flags;
    uint32_t collider_template_id;
    uint16_t animation_state;
    uint16_t reserved0;
    uint32_t visual_flags;
    KernelCombatStateDefinition combat;
    KernelAgentVisionConfig vision;
    KernelEntityAiDefinition ai;
    KernelMovementDefinition movement;
    KernelActionTriggerDefinition activated_trigger;
    KernelActionTriggerDefinition collision_trigger;
    KernelActionTriggerDefinition health_depleted_trigger;
    KernelActionTriggerDefinition destroy_entity_trigger;
    KernelPropDefinition prop;
    uint32_t collision_trigger_mask;
    KernelSkeletonBindingDefinition skeleton;
    float force_resistance;
    /* Hit stagger profile. stagger_threshold == 0 disables it; a zero
     * stagger_per_damage leaves only hits that author a stagger able to fill
     * the meter. */
    float stagger_threshold;
    float stagger_per_damage;
    float stagger_decay_per_tick;
    uint32_t stagger_decay_delay_ticks;
    uint32_t stagger_ticks;
    uint32_t stagger_immunity_ticks;
    /* A KernelDeathPolicy. */
    uint32_t death_policy;
    /* Ticks a knockback that lands keeps the actor down: rooted, and refusing
     * new actions, from the landing. Zero releases on landing. */
    uint32_t knockdown_recovery_ticks;
    /* A building's shelter (Kernel_ServerEnqueueEntityShelter); props only,
     * zero on everything else. How many actors it holds at once: 0 means
     * KERNEL_SHELTER_CAPACITY, otherwise at most KERNEL_MAX_SHELTER_CAPACITY. */
    uint32_t shelter_capacity;
    /* 0 or 1. Whether its occupants drop out of every agent's vision while
     * inside: nothing sees, chases or aims at them, though an agent keeps its
     * last sighting and may still come looking. */
    uint32_t shelter_hides_occupants;
    /* Props only (ABI 103). A box collider template with the trigger purpose,
     * or 0. Required by, and only meaningful with, the three triggers below. */
    uint32_t trigger_collider_template_id;
    /* Run once for an actor that starts overlapping the trigger volume, every
     * tick it stays, and once when it leaves or stops qualifying. */
    KernelActionTriggerDefinition enter_trigger;
    KernelActionTriggerDefinition overlap_trigger;
    KernelActionTriggerDefinition exit_trigger;
    /* Which camps count, as KERNEL_COLLISION_LAYER_PLAYER_SIDE,
     * _HOSTILE_SIDE and _NEUTRAL bits. Non-zero whenever any of the three
     * triggers is authored, zero otherwise. */
    uint32_t overlap_trigger_mask;
    /* A KernelOverlapInstigators. */
    uint32_t overlap_trigger_instigators;
    /* Props only (ABI 103); see KernelPortalDefinition. */
    KernelPortalDefinition portal;
    /* Actors only (ABI 117). KERNEL_IMMUNE_EFFECT_* bits: such an effect never
     * lands. A status is refused whole. */
    uint32_t immune_effects;
    /* Actors only (ABI 117), and not on one whose skeleton has colliders. With
     * any, the actor is hit on these and only these, so its collider template
     * must be bounds that hold them all. They take its layer. */
    uint32_t body_box_count;
    KernelBodyBoxDefinition body_boxes[KERNEL_MAX_BODY_BOXES];
    /* Actors only (ABI 118). Nonzero when another actor can ride this one
     * (Kernel_ServerMountEntity): the rider's origin is then seat_offset from
     * this actor's, turned with it. In the actor's own frame, as body_boxes
     * are. */
    uint32_t has_seat;
    KernelVec3 seat_offset;
};

/* Who a trigger volume counts, within its overlap_trigger_mask (ABI 103). */
typedef enum KernelOverlapInstigators {
    KernelOverlapInstigators_Actors = 0,
    KernelOverlapInstigators_Players = 1,
} KernelOverlapInstigators;

/* The largest body a game message may carry. */
#define KERNEL_MAX_GAME_MESSAGE_BYTES 512u

/*
 * A message between a client and game_server, in either direction. The kernel
 * delivers it reliably and in order and never reads `payload`: what
 * message_type means, and how its body is laid out, is the game's.
 *
 * Read on a server (Kernel_ServerPollGameMessages), `peer` is the sender and
 * `player_net_id` its player, filled in by the kernel from the session -- never
 * from anything the client wrote. Read on a client (Kernel_PollGameMessages),
 * both are 0.
 */
typedef struct KernelGameMessage {
    uint32_t struct_size;
    uint32_t peer;
    uint32_t player_net_id;
    uint32_t message_type;
    uint32_t payload_size;
    uint8_t payload[KERNEL_MAX_GAME_MESSAGE_BYTES];
} KernelGameMessage;

/* One hit the server applied (Kernel_ServerQueryDamageRecords): what an AI
 * needs to react to being attacked by something it cannot see. */
typedef struct KernelDamageRecord {
    uint32_t struct_size;
    uint32_t tick;
    uint32_t victim_net_id;
    /* Whoever the damage is credited to; 0 when nobody is (an area effect's
     * or a thrown bottle's blast). */
    uint32_t attacker_net_id;
    /* Where it landed, on the victim. */
    KernelVec3 hit_position;
    uint16_t damage;
    /* The weapon it was dealt with (was reserved0). 0 is a weapon too, and also
     * what damage dealt by an action graph (a burn's tick) says: it has none. */
    uint16_t weapon_id;
} KernelDamageRecord;

/* What an agent command asks a player-side agent to become
 * (docs/AI_BEHAVIOR_PLAN.md §8). */
typedef enum KernelAgentCommandBehavior {
    KernelAgentCommandBehavior_None = 0,
    /* Stand guard where it is, or at `position` with
     * KERNEL_AGENT_COMMAND_FLAG_POSITION. */
    KernelAgentCommandBehavior_Guard = 1,
    /* Walk the catalog route named by route_id. */
    KernelAgentCommandBehavior_Patrol = 2,
    /* Go after target_net_id and nothing else. */
    KernelAgentCommandBehavior_LockTarget = 3,
} KernelAgentCommandBehavior;

/*
 * A player's order to one agent on its own side (Kernel_SubmitAgentCommand),
 * carried to game_server, which decides whether to obey and answers with a
 * KernelAgentCommandOutcome. The kernel never reads past the header fields.
 *
 * Read on a server (Kernel_ServerPollAgentCommands), requester_peer and
 * requester_net_id are filled in by the kernel from the session -- never from
 * anything the client wrote; a client leaves them 0.
 */
/* KernelAgentCommand::flags. A Guard command carries a post in `position`. */
#define KERNEL_AGENT_COMMAND_FLAG_POSITION 0x01u

typedef struct KernelAgentCommand {
    uint32_t struct_size;
    uint32_t requester_peer;
    uint32_t requester_net_id;
    uint32_t agent_net_id;
    /* The client's own number, echoed in the outcome. */
    uint64_t request_id;
    /* LockTarget only. */
    uint32_t target_net_id;
    /* Patrol only: a route of the server's catalog, never waypoints. */
    uint16_t route_id;
    /* KernelAgentCommandBehavior. */
    uint8_t behavior;
    /* KERNEL_AGENT_COMMAND_FLAG_*. */
    uint8_t flags;
    /* Guard with KERNEL_AGENT_COMMAND_FLAG_POSITION only: where to stand
     * guard, world space. */
    KernelVec3 position;
    uint32_t reserved0;
} KernelAgentCommand;

typedef enum KernelAgentCommandStatus {
    KernelAgentCommandStatus_Accepted = 0,
    KernelAgentCommandStatus_Rejected = 1,
} KernelAgentCommandStatus;

/* Why game_server refused an agent command. */
typedef enum KernelAgentCommandRejection {
    KernelAgentCommandRejection_None = 0,
    KernelAgentCommandRejection_RequesterDead = 1,
    KernelAgentCommandRejection_AgentMissing = 2,
    KernelAgentCommandRejection_NotPlayerSide = 3,
    KernelAgentCommandRejection_BehaviorNotAllowed = 4,
    /* The agent changed behavior by command too recently. */
    KernelAgentCommandRejection_TooSoon = 5,
    /* The route or the target the behavior needs is missing or wrong. */
    KernelAgentCommandRejection_InvalidData = 6,
    /* This peer is sending commands too fast, or is still cooling down from
     * its last obeyed one. */
    KernelAgentCommandRejection_RateLimited = 7,
} KernelAgentCommandRejection;

/* game_server's answer to one KernelAgentCommand. On a server requester_peer
 * says where Kernel_ServerSendAgentCommandOutcome sends it; on a client it is
 * 0. */
typedef struct KernelAgentCommandOutcome {
    uint32_t struct_size;
    uint32_t requester_peer;
    uint64_t request_id;
    uint32_t agent_net_id;
    /* KernelAgentCommandStatus. */
    uint8_t status;
    /* KernelAgentCommandRejection. */
    uint8_t rejection_reason;
    uint16_t reserved0;
} KernelAgentCommandOutcome;

typedef struct KernelEvent {
    KernelEventType type;
    uint32_t tick;
    uint32_t net_id;
    uint32_t peer_id;
    uint32_t code;
    uint64_t event_time_us;
    uint64_t presentation_time_us;
    int32_t health_delta;
    /* A second entity the event is about, where its type says there is one
     * (UiOpened, ShelterChanged); 0 otherwise. */
    uint32_t related_net_id;
} KernelEvent;

typedef struct KernelEntityLifecycleEvent {
    KernelEntityLifecycleEventType type;
    uint32_t tick;
    uint32_t net_id;
    uint32_t reason;
    uint16_t entity_type;
    uint16_t actor_type;
    uint32_t owner_peer;
    /* For KernelDespawnReason_AimedPickup, the actor who picked it up;
     * 0 otherwise (ABI 114). */
    uint32_t instigator_net_id;
} KernelEntityLifecycleEvent;

/* spdlog's levels, in its order. */
typedef enum KernelLogLevel {
    KernelLogLevel_Trace = 0,
    KernelLogLevel_Debug = 1,
    KernelLogLevel_Info = 2,
    KernelLogLevel_Warn = 3,
    KernelLogLevel_Error = 4,
    KernelLogLevel_Critical = 5,
} KernelLogLevel;

typedef struct KernelLogMessage {
    uint32_t level; /* KernelLogLevel */
    /* Bytes of text before the terminator. A longer line is cut to
     * KERNEL_LOG_MESSAGE_TEXT_SIZE - 1 bytes and sets `truncated`. */
    uint32_t length;
    uint32_t truncated;
    uint32_t reserved;
    /* Counts every line captured since the first poll, so a gap between two
     * consecutive messages is the number dropped between them. */
    uint64_t sequence;
    /* The line as the kernel wrote it, UTF-8, without timestamp or level. */
    char text[KERNEL_LOG_MESSAGE_TEXT_SIZE];
} KernelLogMessage;

#ifdef __cplusplus
}

static_assert(sizeof(KernelActionIntent) == 8, "KernelActionIntent ABI must stay 8 bytes");
static_assert(sizeof(KernelActionInput) == 8, "KernelActionInput ABI must stay 8 bytes");
#endif

#endif  // KERNEL_PUBLIC_KERNEL_TYPES_H_
