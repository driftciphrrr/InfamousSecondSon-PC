#pragma once

// Skinned character (e.g. hero.xpps, Delsin) posed procedurally from its
// decoded skin palette. Arm, leg, and knee bones are found from the T-pose
// bind palette geometry and rotated about their joints; vertices are
// linear-blend skinned on the CPU. No animation clips are used yet.

#include <d3d11.h>

#include <array>
#include <cstdint>
#include <vector>

#include "scene_mesh.h"
#include "xpps.h"

class TextureLibrary;

struct CharacterPose {
    float arm_drop_deg = 72.0f;  // 0 = T-pose, 90 = arms straight down
    float arm_swing_deg = 0.0f;  // left arm forward (+) / back (-); right mirrors
    float elbow_deg = 12.0f;     // forearm flexion (both arms)
    float leg_swing_deg = 0.0f;  // left leg forward (+) / back (-); right mirrors
    float knee_left_deg = 0.0f;  // knee flexion
    float knee_right_deg = 0.0f;
    float lean_deg = 0.0f;   // upper body tilts toward the facing direction
    float twist_deg = 0.0f;  // upper body turns about the vertical axis
    float body_drop_cm = 0.0f;  // whole body lowered (step bob, landing dip)
    float arm_reach_deg = 0.0f;  // both arms forward/up together (climbing)
    float leg_lift_deg = 0.0f;   // both thighs forward together (climbing, vaults)
};

// Placement in resource space (cm, Z-up): position and yaw about Z.
struct CharacterPlacement {
    float x = 0, y = 0, z = 0;
    float yaw = 0;
};

class CharacterModel {
public:
    // Picks the outfit variant with the most triangles and prepares bind
    // data, joint pivots, and texture batches. False if the pack is not a
    // skinned character.
    bool Load(const xpps::Pack& pack, TextureLibrary* textures, ID3D11Device* device);

    // Skins into viewer-space vertices (left-handed Y-up; `scale` 0.01 for
    // metres). `out` is resized to vertex_count().
    void Skin(const CharacterPose& pose, const CharacterPlacement& place, float scale,
              std::vector<StreamVertex>& out) const;

    const std::vector<std::uint32_t>& indices() const { return indices_; }
    const std::vector<DrawBatch>& batches() const { return batches_; }
    std::size_t vertex_count() const { return bind_pos_.size(); }

    // Direction the model faces in bind pose along resource X (+1 or -1),
    // derived from where the toes point.
    float facing_x() const { return facing_x_; }

private:
    using Vec3 = std::array<float, 3>;
    enum Part : std::uint8_t { kBody, kTorso, kArmL, kArmR, kForearmL, kForearmR, kThighL, kThighR, kShinL, kShinR };
    static constexpr int kParts = 10;

    std::vector<Vec3> bind_pos_, bind_nrm_;
    std::vector<std::array<std::uint16_t, 4>> bones_;
    std::vector<std::array<float, 4>> weights_;
    std::vector<float> uv_;  // 2 per vertex
    std::vector<std::uint32_t> indices_;
    std::vector<DrawBatch> batches_;
    std::vector<Part> part_;  // per palette bone
    Vec3 shoulder_[2]{}, elbow_[2]{}, hip_[2]{}, knee_[2]{}, pelvis_{};
    float facing_x_ = 1.0f;
};

// Convenience: one static pose appended to a SceneMesh (viewer / props).
bool BuildCharacter(const xpps::Pack& pack, const CharacterPose& pose, const CharacterPlacement& place, float scale,
                    TextureLibrary* textures, ID3D11Device* device, SceneMesh& out);
