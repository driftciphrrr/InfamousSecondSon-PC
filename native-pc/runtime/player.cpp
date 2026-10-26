#include "player.h"

#include <algorithm>
#include <cmath>

#include "world_stream.h"

namespace {

constexpr float kPi = 3.14159265f;
constexpr float kGravity = 25.0f;
constexpr float kStep = 0.6f;               // tallest ledge walked up without climbing
constexpr float kBodyLo = 0.9f, kBodyHi = 1.75f;  // collision band above the feet
constexpr float kRadius = 0.3f;
constexpr float kAirDash = 0.8f;            // seconds of smoke dash per jump

float Ease(float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

float Blend(float rate, float dt) { return 1.0f - std::exp(-rate * dt); }

}  // namespace

PlayerController::PlayerController(const WorldStreamer& world, float facing_x)
    : world_(world), facing_x_(facing_x) {}

void PlayerController::Spawn(const std::array<float, 3>& feet) {
    pos_ = feet;
    vel_x_ = vel_z_ = vel_y_ = 0.0f;
    state_ = State::kGround;
    dashing_ = false;
    smoke_ = 0.0f;
    air_dash_left_ = kAirDash;
    puffs_.clear();
}

float PlayerController::Random(float lo, float hi) {
    return std::uniform_real_distribution<float>(lo, hi)(rng_);
}

// ---------------------------------------------------------------- queries --

// True when the body column (radius 0.3 m, waist to head) at (x, z) would
// overlap a wall, or the only surfaces there are higher than a step.
bool PlayerController::Collides(float x, float z) const {
    const float lo = pos_[1] + kBodyLo, hi = pos_[1] + kBodyHi;
    if (world_.Blocked(x, z, lo, hi)) return true;
    for (int k = 0; k < 8; ++k) {
        const float a = k * kPi / 4.0f;
        if (world_.Blocked(x + kRadius * std::cos(a), z + kRadius * std::sin(a), lo, hi)) return true;
    }
    float h;
    return world_.GroundHeight(x, z, pos_[1] + kStep, h) == WorldStreamer::Ground::kOnlyAbove;
}

bool PlayerController::WallAhead(float x, float z, float dx, float dz, float y_lo, float y_hi) const {
    for (float d : {0.4f, 0.65f})
        if (world_.Blocked(x + dx * d, z + dz * d, y_lo, y_hi)) return true;
    return false;
}

bool PlayerController::WallNormal(float y_lo, float y_hi, float& dx, float& dz) const {
    float sx = 0.0f, sz = 0.0f;
    for (int k = 0; k < 16; ++k) {
        const float a = k * kPi / 8.0f, cx = std::cos(a), cz = std::sin(a);
        if (world_.Blocked(pos_[0] + cx * 0.6f, pos_[2] + cz * 0.6f, y_lo, y_hi)) {
            sx += cx;
            sz += cz;
        }
    }
    const float len = std::sqrt(sx * sx + sz * sz);
    if (len < 0.5f) return false;
    dx = sx / len;
    dz = sz / len;
    return true;
}

// Moves by (dx, dz) in sub-steps, sliding along walls: a blocked step is
// retried along each axis alone and the blocked velocity is cancelled.
float PlayerController::MoveHorizontal(float dx, float dz) {
    const bool stuck = Collides(pos_[0], pos_[2]);  // spawned inside something: walk free
    const int steps = std::max(1, static_cast<int>(std::ceil(std::max(std::fabs(dx), std::fabs(dz)) / 0.15f)));
    const float sx = dx / steps, sz = dz / steps;
    float travelled = 0.0f;
    for (int i = 0; i < steps; ++i) {
        const float x = pos_[0], z = pos_[2];
        if (stuck || !Collides(x + sx, z + sz)) {
            pos_[0] += sx;
            pos_[2] += sz;
            travelled += std::sqrt(sx * sx + sz * sz);
        } else if (sx != 0.0f && !Collides(x + sx, z)) {
            pos_[0] += sx;
            travelled += std::fabs(sx);
            vel_z_ = 0.0f;
        } else if (sz != 0.0f && !Collides(x, z + sz)) {
            pos_[2] += sz;
            travelled += std::fabs(sz);
            vel_x_ = 0.0f;
        } else {
            vel_x_ = vel_z_ = 0.0f;
            break;
        }
    }
    return travelled;
}

void PlayerController::FaceDirection(float dx, float dz, float rate, float dt) {
    const float target = std::atan2(facing_x_ * dz, facing_x_ * dx);
    yaw_ += std::remainder(target - yaw_, 2.0f * kPi) * Blend(rate, dt);
}

// --------------------------------------------------------------- update --

void PlayerController::Update(const PlayerInput& input, float dt) {
    switch (state_) {
    case State::kGround:
    case State::kAir: UpdateLocomotion(input, dt); break;
    case State::kClimb: UpdateClimb(input, dt); break;
    case State::kMantle: UpdateMantle(dt); break;
    }
    // Smoke form fades in fast and out a little slower (Delsin re-forms).
    smoke_ += ((dashing_ ? 1.0f : 0.0f) - smoke_) * Blend(dashing_ ? 25.0f : 12.0f, dt);
    landing_dip_ *= std::exp(-6.0f * dt);
    airborne_ += ((state_ == State::kAir ? 1.0f : 0.0f) - airborne_) * Blend(10.0f, dt);
    UpdatePuffs(dt);
}

void PlayerController::UpdateLocomotion(const PlayerInput& in, float dt) {
    bool grounded = state_ == State::kGround;
    float mx = in.move_x, mz = in.move_z;
    const float ml = std::sqrt(mx * mx + mz * mz);
    if (ml > 1e-3f) {
        mx /= ml;
        mz /= ml;
    }

    // Smoke dash: hold to stay in smoke form; limited time in the air.
    const bool want_dash = in.dash && (grounded || air_dash_left_ > 0.0f);
    if (want_dash && !dashing_) {
        EmitSmoke(28, 2.5f);
        EmitEmbers(18, 4.0f);
    } else if (!want_dash && dashing_) {
        EmitSmoke(14, 1.2f);
    }
    dashing_ = want_dash;
    if (dashing_ && !grounded) air_dash_left_ -= dt;

    // Momentum: velocity eases toward the target; little control in the air.
    const float top = dashing_ ? 15.0f : (in.run ? 7.5f : 3.0f);
    const float rate = dashing_ ? 14.0f : grounded ? (ml > 1e-3f ? 9.0f : 12.0f) : 2.0f;
    float want_x = 0.0f, want_z = 0.0f;
    if (ml > 1e-3f) {
        const float amount = std::min(1.0f, ml) * top;
        want_x = mx * amount;
        want_z = mz * amount;
    } else if (dashing_) {  // no stick input: dash the way Delsin faces
        want_x = facing_x_ * std::cos(yaw_) * top;
        want_z = facing_x_ * std::sin(yaw_) * top;
    }
    const float k = Blend(rate, dt);
    vel_x_ += (want_x - vel_x_) * k;
    vel_z_ += (want_z - vel_z_) * k;
    const float moved = MoveHorizontal(vel_x_ * dt, vel_z_ * dt);
    const float speed = dt > 0.0f ? moved / dt : 0.0f;
    const float vl = std::sqrt(vel_x_ * vel_x_ + vel_z_ * vel_z_);
    if (vl > 0.3f) FaceDirection(vel_x_, vel_z_, dashing_ ? 18.0f : 10.0f, dt);

    // Pushing into a wall: climb it (from the air, after a moment on the
    // ground, or right away with Space), or vault/mantle a low ledge.
    if (ml > 0.5f && !dashing_ && Collides(pos_[0] + mx * 0.45f, pos_[2] + mz * 0.45f)) {
        contact_time_ += dt;
        const bool deliberate = !grounded || in.jump_pressed;
        if ((deliberate || contact_time_ > 0.2f) && TryClimbOrVault(mx, mz, grounded, deliberate)) return;
    } else {
        contact_time_ = 0.0f;
    }

    // Vertical: step up at most kStep, otherwise fall onto the ground below.
    float ground = 0.0f;
    const auto status = world_.GroundHeight(pos_[0], pos_[2], pos_[1] + kStep, ground);
    if (grounded && in.jump_pressed) {
        vel_y_ = 8.0f;
        grounded = false;
    }
    if (status != WorldStreamer::Ground::kFound) {
        vel_y_ = 0.0f;  // tile not streamed in yet: hold height
        grounded = true;
    } else if (grounded && pos_[1] - ground < kStep) {
        pos_[1] = ground;
        vel_y_ = 0.0f;
    } else {
        grounded = false;
        if (dashing_) {
            // Smoke hovers: gravity is suspended, a fall is damped.
            vel_y_ = std::max(vel_y_ * std::exp(-6.0f * dt), -1.0f);
        } else {
            vel_y_ -= kGravity * dt;
        }
        pos_[1] += vel_y_ * dt;
        if (pos_[1] <= ground) {
            landing_dip_ = std::max(landing_dip_, std::clamp(-vel_y_ / 14.0f, 0.0f, 1.0f));
            pos_[1] = ground;
            vel_y_ = 0.0f;
            grounded = true;
        }
    }
    if (grounded) air_dash_left_ = kAirDash;
    state_ = grounded ? State::kGround : State::kAir;

    // Gait: 3 m/s walk ~0.55, 7.5 m/s run = 1. Phase advances with distance.
    gait_ += (std::clamp(speed / 5.5f, 0.0f, 1.0f) - gait_) * Blend(8.0f, dt);
    run_ = std::clamp((speed - 3.0f) / 4.5f, 0.0f, 1.0f);
    walk_phase_ += moved / (1.6f + 1.2f * run_) * 2.0f * kPi;
    accel_lean_ = std::clamp((std::sqrt(want_x * want_x + want_z * want_z) - vl) * 1.5f, -6.0f, 8.0f);
}

// Contact with an obstacle while pushing along (dx, dz).
bool PlayerController::TryClimbOrVault(float dx, float dz, bool grounded, bool deliberate) {
    // Low ledge (up to 2 m) with room on top: mantle/vault straight onto it.
    if (TryMantle(dx, dz, 2.0f)) return true;
    // A wall: grab it. Climb straight into the wall, not along the stick.
    const float y = pos_[1];
    float nx = dx, nz = dz;
    if (!WallNormal(y + 0.3f, y + 2.2f, nx, nz)) {
        if (!WallAhead(pos_[0], pos_[2], dx, dz, y + 0.3f, y + 2.2f)) return false;
        nx = dx;
        nz = dz;
    }
    // Running along a wall only grabs it when heading into it (or jumping).
    if (nx * dx + nz * dz < (deliberate ? 0.35f : 0.75f)) return false;
    state_ = State::kClimb;
    climb_dx_ = nx;
    climb_dz_ = nz;
    climb_vel_ = grounded ? 3.0f : std::max(vel_y_, 2.0f);  // jumping at a wall carries upward
    vel_x_ = vel_z_ = vel_y_ = 0.0f;
    dashing_ = false;
    contact_time_ = 0.0f;
    return true;
}

// Looks for a walkable top within reach ahead (at most `max_rise` above the
// feet, with head room) and starts a mantle onto it.
bool PlayerController::TryMantle(float dx, float dz, float max_rise) {
    const float y = pos_[1];
    for (float d : {0.5f, 0.8f, 1.1f}) {
        const float x = pos_[0] + dx * d, z = pos_[2] + dz * d;
        float h;
        if (world_.GroundHeight(x, z, y + max_rise, h) != WorldStreamer::Ground::kFound) continue;
        if (h < y - 0.25f || world_.Blocked(x, z, h + 0.3f, h + 1.7f)) continue;
        // Whatever is in the way must be below chest height on the way over
        // (so a building wall is never vaulted into its interior).
        const float top = std::max(h, y);
        bool clear = true;
        for (float s = 0.3f; s < d + 0.01f && clear; s += 0.2f)
            clear = !world_.Blocked(pos_[0] + dx * s, pos_[2] + dz * s, top + 1.25f, top + 1.9f);
        if (!clear) continue;
        // Something to climb over: the top is raised, or a low wall stands
        // between here and there (a railing or parapet).
        if (h > y + 0.3f || WallAhead(pos_[0], pos_[2], dx, dz, y + 0.2f, top + 1.25f)) {
            StartMantle(x + dx * 0.25f, z + dz * 0.25f, h);
            return true;
        }
    }
    return false;
}

void PlayerController::StartMantle(float x, float z, float y) {
    state_ = State::kMantle;
    mantle_from_ = pos_;
    mantle_to_ = {x, y, z};
    mantle_t_ = 0.0f;
    mantle_duration_ = 0.25f + 0.08f * std::clamp(y - pos_[1], 0.0f, 2.5f);
    vel_x_ = vel_z_ = vel_y_ = 0.0f;
    dashing_ = false;
}

void PlayerController::UpdateMantle(float dt) {
    mantle_t_ += dt / mantle_duration_;
    const float t = std::min(mantle_t_, 1.0f);
    // Up first, then over the edge.
    pos_[1] = mantle_from_[1] + (mantle_to_[1] - mantle_from_[1]) * Ease(t / 0.6f);
    const float h = Ease((t - 0.3f) / 0.7f);
    pos_[0] = mantle_from_[0] + (mantle_to_[0] - mantle_from_[0]) * h;
    pos_[2] = mantle_from_[2] + (mantle_to_[2] - mantle_from_[2]) * h;
    FaceDirection(mantle_to_[0] - mantle_from_[0], mantle_to_[2] - mantle_from_[2], 12.0f, dt);
    if (mantle_t_ >= 1.0f) {
        pos_ = mantle_to_;
        state_ = State::kGround;
        landing_dip_ = std::max(landing_dip_, 0.35f);
        air_dash_left_ = kAirDash;
    }
}

void PlayerController::UpdateClimb(const PlayerInput& in, float dt) {
    const float dx = climb_dx_, dz = climb_dz_;
    const float rx = dz, rz = -dx;  // to the right when facing the wall
    const float up_in = in.move_x * dx + in.move_z * dz;
    const float side_in = in.move_x * rx + in.move_z * rz;
    FaceDirection(dx, dz, 14.0f, dt);

    if (in.jump_pressed) {
        if (up_in < -0.3f) {  // kick off backwards
            state_ = State::kAir;
            vel_x_ = -dx * 5.0f;
            vel_z_ = -dz * 5.0f;
            vel_y_ = 7.0f;
            return;
        }
        climb_vel_ = 9.5f;  // climb leap
        EmitSmoke(6, 0.8f);
    }
    if (up_in < -0.5f || in.dash) {  // let go
        state_ = State::kAir;
        vel_x_ = -dx * 1.5f;
        vel_z_ = -dz * 1.5f;
        vel_y_ = 0.0f;
        return;
    }
    const float target = up_in > 0.3f ? (in.run ? 6.0f : 4.5f) : 0.0f;
    if (climb_vel_ > target) {
        climb_vel_ = std::max(target, climb_vel_ - 14.0f * dt);
    } else {
        climb_vel_ += (target - climb_vel_) * Blend(10.0f, dt);
    }
    pos_[1] += climb_vel_ * dt;
    climb_phase_ += climb_vel_ * dt / 1.4f * 2.0f * kPi;

    // Shimmy sideways while the wall continues.
    if (std::fabs(side_in) > 0.3f) {
        const float s = side_in * 2.5f * dt;
        const float x = pos_[0] + rx * s, z = pos_[2] + rz * s;
        const float y = pos_[1];
        if (WallAhead(x, z, dx, dz, y + 0.3f, y + 1.9f) && !world_.Blocked(x, z, y + kBodyLo, y + kBodyHi)) {
            pos_[0] = x;
            pos_[2] = z;
            climb_phase_ += std::fabs(s) / 1.4f * 2.0f * kPi;
        }
    }

    // Top of the wall: pull up onto it, or fall if the wall just ended.
    const float y = pos_[1];
    if (!WallAhead(pos_[0], pos_[2], dx, dz, y + 0.6f, y + 1.9f)) {
        if (TryMantle(dx, dz, 2.0f)) return;
        if (!WallAhead(pos_[0], pos_[2], dx, dz, y - 0.5f, y + 1.9f)) {
            state_ = State::kAir;
            vel_y_ = std::min(climb_vel_, 3.0f);
        }
    }
}

// -------------------------------------------------------------- particles --

void PlayerController::EmitSmoke(int count, float speed) {
    for (int i = 0; i < count; ++i) {
        Puff p{};
        p.pos = {pos_[0] + Random(-0.25f, 0.25f), pos_[1] + Random(0.1f, 1.8f), pos_[2] + Random(-0.25f, 0.25f)};
        p.vel = {-vel_x_ * 0.12f + Random(-speed, speed), Random(-0.3f, 0.6f) * speed,
                 -vel_z_ * 0.12f + Random(-speed, speed)};
        p.life = Random(0.6f, 1.2f);
        p.size0 = Random(0.22f, 0.35f);
        p.size1 = Random(0.6f, 1.0f);
        p.alpha = Random(0.5f, 0.8f);
        p.rise = 0.8f;
        const float g = Random(0.05f, 0.22f);
        p.color = {g * 1.05f, g, g};
        if (Random(0.0f, 1.0f) < 0.08f) p.color = {0.28f, 0.06f, 0.04f};  // ember-lit wisps
        puffs_.push_back(p);
    }
}

void PlayerController::EmitEmbers(int count, float speed) {
    for (int i = 0; i < count; ++i) {
        Puff p{};
        p.pos = {pos_[0] + Random(-0.25f, 0.25f), pos_[1] + Random(0.2f, 1.7f), pos_[2] + Random(-0.25f, 0.25f)};
        p.vel = {-vel_x_ * 0.05f + Random(-speed, speed), Random(-0.2f, 1.0f) * speed,
                 -vel_z_ * 0.05f + Random(-speed, speed)};
        p.life = Random(0.35f, 0.8f);
        p.size0 = Random(0.02f, 0.04f);
        p.size1 = 0.008f;
        p.alpha = 1.0f;
        p.glow = 1.0f;
        p.rise = 0.4f;
        p.color = {1.0f, Random(0.12f, 0.3f), 0.04f};
        puffs_.push_back(p);
    }
}

void PlayerController::UpdatePuffs(float dt) {
    if (dashing_) {
        smoke_emit_ += dt * 170.0f;
        ember_emit_ += dt * 45.0f;
        const int s = static_cast<int>(smoke_emit_), e = static_cast<int>(ember_emit_);
        smoke_emit_ -= s;
        ember_emit_ -= e;
        EmitSmoke(s, 0.5f);
        EmitEmbers(e, 1.2f);
    }
    for (auto& p : puffs_) {
        p.age += dt;
        const float drag = std::exp(-2.5f * dt);
        for (auto& v : p.vel) v *= drag;
        p.vel[1] += p.rise * dt;
        for (int a = 0; a < 3; ++a) p.pos[a] += p.vel[a] * dt;
    }
    puffs_.erase(std::remove_if(puffs_.begin(), puffs_.end(), [](const Puff& p) { return p.age >= p.life; }),
                 puffs_.end());
    if (puffs_.size() > 4000) puffs_.erase(puffs_.begin(), puffs_.begin() + (puffs_.size() - 4000));
}

std::vector<Particle> PlayerController::Particles() const {
    std::vector<Particle> out;
    out.reserve(puffs_.size());
    for (const auto& p : puffs_) {
        const float t = p.age / p.life;
        Particle q;
        q.position = p.pos;
        q.size = p.size0 + (p.size1 - p.size0) * std::sqrt(t);
        q.color = p.color;
        q.alpha = p.alpha * std::min(1.0f, t * 10.0f) * std::pow(1.0f - t, 1.5f);
        q.glow = p.glow;
        out.push_back(q);
    }
    return out;
}

// ------------------------------------------------------------------ pose --

CharacterPose PlayerController::Pose() const {
    CharacterPose pose;
    if (state_ == State::kClimb) {
        // Hand over hand: arms reach up the wall, knees pump.
        const float s = std::sin(climb_phase_), c = std::cos(climb_phase_);
        pose.arm_drop_deg = 90.0f;
        pose.arm_reach_deg = 140.0f;
        pose.arm_swing_deg = 28.0f * s;
        pose.elbow_deg = 30.0f + 25.0f * std::fabs(c);
        pose.leg_lift_deg = 30.0f;
        pose.leg_swing_deg = 22.0f * s;
        pose.knee_left_deg = 65.0f + 30.0f * s;
        pose.knee_right_deg = 65.0f - 30.0f * s;
        pose.lean_deg = 6.0f;
        return pose;
    }
    if (state_ == State::kMantle) {
        // Push down on the ledge and swing the legs up and over.
        const float t = std::clamp(mantle_t_, 0.0f, 1.0f);
        pose.arm_drop_deg = 90.0f;
        pose.arm_reach_deg = 110.0f * (1.0f - t) + 20.0f;
        pose.elbow_deg = 50.0f * (1.0f - t) + 15.0f;
        pose.leg_lift_deg = 55.0f * std::sin(t * kPi);
        pose.knee_left_deg = 30.0f + 70.0f * std::sin(t * kPi);
        pose.knee_right_deg = 30.0f + 55.0f * std::sin(t * kPi);
        pose.lean_deg = 25.0f * (1.0f - t);
        return pose;
    }
    const float sw = std::sin(walk_phase_), cw = std::cos(walk_phase_);
    const float run = run_;
    pose.arm_drop_deg = 74.0f - 6.0f * run;
    pose.leg_swing_deg = gait_ * (34.0f + 14.0f * run) * sw;
    pose.arm_swing_deg = -gait_ * (28.0f + 18.0f * run) * sw;
    pose.elbow_deg = 14.0f + gait_ * (10.0f + 55.0f * run);
    pose.knee_left_deg = 5.0f + gait_ * (40.0f + 40.0f * run) * std::max(0.0f, cw);
    pose.knee_right_deg = 5.0f + gait_ * (40.0f + 40.0f * run) * std::max(0.0f, -cw);
    pose.lean_deg = gait_ * (3.0f + 9.0f * run) + accel_lean_;
    pose.twist_deg = gait_ * (5.0f + 4.0f * run) * sw;
    pose.body_drop_cm = gait_ * (2.0f + 3.0f * run) * std::fabs(sw) + landing_dip_ * 14.0f;
    // In the air: tuck the legs and lift the arms, blended smoothly.
    const float air = airborne_;
    pose.knee_left_deg += (50.0f - pose.knee_left_deg) * air;
    pose.knee_right_deg += (35.0f - pose.knee_right_deg) * air;
    pose.leg_swing_deg += (18.0f - pose.leg_swing_deg) * air;
    pose.arm_drop_deg += (55.0f - pose.arm_drop_deg) * air;
    // Landing: bend both knees with the dip.
    pose.knee_left_deg += landing_dip_ * 35.0f;
    pose.knee_right_deg += landing_dip_ * 35.0f;
    return pose;
}
