#pragma once

// Delsin's movement and traversal: walking/running with momentum, jumping,
// wall collision with sliding, the smoke dash (Delsin turns into a fast
// cloud of smoke and embers, with a short hover in the air), wall climbing
// with shimmying and climb leaps, and mantling onto ledges/vaulting low
// obstacles. World queries come from the streamed tiles' height and wall
// fields. Viewer metres, Y-up. This is original gameplay code modelled on
// how the game plays, not the game's own implementation.

#include <array>
#include <random>
#include <vector>

#include "character.h"
#include "renderer.h"

class WorldStreamer;

struct PlayerInput {
    float move_x = 0, move_z = 0;  // desired direction in world space, length <= 1
    bool run = false;
    bool jump_pressed = false;  // this frame only
    bool dash = false;          // held
};

class PlayerController {
public:
    enum class State { kGround, kAir, kClimb, kMantle };

    // `facing_x` is CharacterModel::facing_x(): which way the bind pose faces.
    PlayerController(const WorldStreamer& world, float facing_x);

    void Spawn(const std::array<float, 3>& feet);
    void Update(const PlayerInput& input, float dt);

    const std::array<float, 3>& position() const { return pos_; }  // feet
    // Yaw for CharacterPlacement (resource space, about Z).
    float yaw() const { return yaw_; }
    State state() const { return state_; }
    bool dashing() const { return dashing_; }
    // False while Delsin is a cloud of smoke (dashing).
    bool visible() const { return smoke_ < 0.5f; }
    CharacterPose Pose() const;
    std::vector<Particle> Particles() const;

private:
    struct Puff {
        std::array<float, 3> pos, vel;
        float age, life, size0, size1, alpha, glow, rise;
        std::array<float, 3> color;
    };

    void UpdateLocomotion(const PlayerInput& in, float dt);
    void UpdateClimb(const PlayerInput& in, float dt);
    void UpdateMantle(float dt);
    void UpdatePuffs(float dt);

    bool Collides(float x, float z) const;
    bool WallAhead(float x, float z, float dx, float dz, float y_lo, float y_hi) const;
    // Direction into the wall at the player's position (unit x/z), from
    // which neighbouring columns are blocked; false if there is no wall.
    bool WallNormal(float y_lo, float y_hi, float& dx, float& dz) const;
    float MoveHorizontal(float dx, float dz);
    bool TryClimbOrVault(float dx, float dz, bool grounded, bool deliberate);
    bool TryMantle(float dx, float dz, float max_rise);
    void StartMantle(float x, float z, float y);
    void FaceDirection(float dx, float dz, float rate, float dt);

    void EmitSmoke(int count, float speed);
    void EmitEmbers(int count, float speed);
    float Random(float lo, float hi);

    const WorldStreamer& world_;
    float facing_x_ = 1.0f;
    std::array<float, 3> pos_{};
    float yaw_ = 0.0f;
    float vel_x_ = 0.0f, vel_z_ = 0.0f, vel_y_ = 0.0f;
    State state_ = State::kGround;

    // Animation.
    float gait_ = 0.0f, walk_phase_ = 0.0f, run_ = 0.0f, airborne_ = 0.0f, landing_dip_ = 0.0f;
    float accel_lean_ = 0.0f;

    // Smoke dash.
    bool dashing_ = false;
    float smoke_ = 0.0f;           // 0 = solid Delsin, 1 = all smoke
    float air_dash_left_ = 0.8f;   // seconds of dash per jump
    float smoke_emit_ = 0.0f, ember_emit_ = 0.0f;

    // Climbing.
    float climb_dx_ = 0.0f, climb_dz_ = 1.0f, climb_vel_ = 0.0f, climb_phase_ = 0.0f;
    float contact_time_ = 0.0f;

    // Mantle / vault.
    std::array<float, 3> mantle_from_{}, mantle_to_{};
    float mantle_t_ = 0.0f, mantle_duration_ = 0.3f;

    std::vector<Puff> puffs_;
    std::mt19937 rng_{1234};
};
