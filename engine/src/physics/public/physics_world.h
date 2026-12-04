#ifndef PHYSICS_PUBLIC_PHYSICS_WORLD_H_
#define PHYSICS_PUBLIC_PHYSICS_WORLD_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "physics/public/collision_types.h"

namespace network_example::physics {

struct PhysicsWorldConfig {
    std::uint32_t query_worker_count = 0;
    bool enable_query_stats = false;
};

struct CollisionQueryStats {
    std::uint64_t ray_query_count = 0;
    std::uint64_t shape_cast_query_count = 0;
    std::uint64_t overlap_query_count = 0;
    std::uint64_t broadphase_layer_filter_checks = 0;
    std::uint64_t broadphase_layers_accepted = 0;
    std::uint64_t damageable_actor_broadphase_layers_accepted = 0;
    // Per-bone limb colliders. Kept separate from the damageable counters so a
    // benchmark can show that a query which does not ask for limbs pays nothing
    // for them however many rigs are in the world.
    std::uint64_t actor_limb_broadphase_layers_accepted = 0;
    std::uint64_t object_layer_filter_checks = 0;
    std::uint64_t object_layers_accepted = 0;
    std::uint64_t player_object_layers_accepted = 0;
    std::uint64_t hostile_object_layers_accepted = 0;
    std::uint64_t neutral_object_layers_accepted = 0;
    std::uint64_t actor_limb_object_layers_accepted = 0;
    std::uint64_t raw_jolt_hits_collected = 0;
    std::uint64_t final_hits_accepted = 0;
    std::uint64_t defensive_post_filter_rejections = 0;
};

// The triangles of a static scene artifact (the NKMJOLT1 MeshShape that
// load_static_scene takes), for drawing what the kernel collides with:
// `positions` holds x, y, z per vertex (vertices shared by triangles are
// welded), `indices` three per triangle in the shape's own order. That order
// is Jolt's front face, cross(b - a, c - a) pointing out of the surface; with
// the kernel's axes being Unity's, the same order is Unity's front face too.
bool static_scene_triangles(
    std::span<const std::uint8_t> artifact,
    std::vector<float>* positions,
    std::vector<std::uint32_t>* indices,
    std::string* error);

class PhysicsWorld final {
public:
    explicit PhysicsWorld(const PhysicsWorldConfig& config = {});
    ~PhysicsWorld();

    PhysicsWorld(PhysicsWorld&&) noexcept;
    PhysicsWorld& operator=(PhysicsWorld&&) noexcept;
    PhysicsWorld(const PhysicsWorld&) = delete;
    PhysicsWorld& operator=(const PhysicsWorld&) = delete;

    bool valid() const;
    std::uint32_t query_worker_count() const;
    // Bodies in the Jolt world now, and the ceiling Init sized it for. Past
    // the ceiling CreateAndAddBody fails and the collider is simply absent.
    std::uint32_t body_count() const;
    static constexpr std::uint32_t kMaxBodies = 4096;
    CollisionQueryStats query_stats() const;
    void reset_query_stats();

    // Restores a static scene artifact as one static terrain body at
    // `position` (the scene's own origin lands there; no rotation). A collider
    // id already in this world is replaced, so callers that must not replace
    // anything check has_object first.
    bool load_static_scene(
        std::span<const std::uint8_t> artifact,
        const CollisionObjectIdentity& identity,
        std::string* error,
        const glm::vec3& position = glm::vec3(0.0f));
    bool has_object(std::uint32_t collider_id) const;
    bool upsert_object(const CollisionObjectDescriptor& object, std::string* error);
    bool remove_object(std::uint32_t collider_id);
    bool set_object_enabled(std::uint32_t collider_id, bool enabled);
    bool set_object_transform(
        std::uint32_t collider_id,
        const glm::vec3& position,
        const glm::quat& rotation);

    // Performs broad phase maintenance and must be called periodically -- once
    // per tick after the world has been synced is the intended cadence.
    //
    // This world is query-only and never steps a simulation, so it never gets
    // the tree rebuild that PhysicsSystem::Update would normally provide. Jolt
    // reclaims broad phase nodes only during that rebuild, so without this call
    // adding bodies drains the node allocator for good and Jolt aborts the
    // process with "QuadTree: Out of nodes!" once it is empty. Cheap to call on
    // a world whose bodies have not changed: it no-ops unless a body entered or
    // left the broad phase since the last call.
    void optimize_broad_phase();

    std::vector<CollisionHit> ray_cast_all(const RayCastRequest& request) const;
    std::vector<CollisionHit> shape_cast_all(const ShapeCastRequest& request) const;
    std::vector<CollisionHit> overlap_all(const OverlapRequest& request) const;
    bool ray_cast_closest(const RayCastRequest& request, CollisionHit* hit) const;
    bool shape_cast_closest(const ShapeCastRequest& request, CollisionHit* hit) const;

    bool upsert_character(
        const CharacterDescriptor& character,
        std::string* error);
    bool remove_character(std::uint32_t character_id);
    bool move_character(
        const CharacterMoveRequest& request,
        CharacterMoveResult* result,
        std::string* error);

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace network_example::physics

#endif  // PHYSICS_PUBLIC_PHYSICS_WORLD_H_
