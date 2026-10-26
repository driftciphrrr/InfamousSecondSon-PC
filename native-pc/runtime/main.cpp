#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <array>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "character.h"
#include "game_shaders.h"
#include "light_probes.h"
#include "lights.h"
#include "sun_shadows.h"
#include "player.h"
#include "renderer.h"
#include "scene_mesh.h"
#include "textures.h"
#include "world_stream.h"
#include "xpps.h"

using Microsoft::WRL::ComPtr;

namespace {

using Vertex = StreamVertex;  // position, normal, uv

using Vec3 = std::array<float, 3>;

constexpr int kAssembled = -2;  // viewer mode: all placed instances
constexpr wchar_t kWindowClass[] = L"InfamousNativeRuntimeWindow";
constexpr wchar_t kWindowTitle[] = L"Native Runtime - D3D11 viewer";

Vec3 Sub(const Vec3& a, const Vec3& b) { return {a[0] - b[0], a[1] - b[1], a[2] - b[2]}; }
Vec3 Cross(const Vec3& a, const Vec3& b) {
    return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
}

// Converts positions/triangles into a centred, unit-fit mesh with smooth normals.
void BuildMesh(const std::vector<Vec3>& positions, const std::vector<std::uint32_t>& indices,
               std::vector<Vertex>& vertices) {
    Vec3 minimum = positions.front(), maximum = positions.front();
    for (const auto& p : positions) {
        for (int a = 0; a < 3; ++a) {
            minimum[a] = std::min(minimum[a], p[a]);
            maximum[a] = std::max(maximum[a], p[a]);
        }
    }
    const float extent = std::max({maximum[0] - minimum[0], maximum[1] - minimum[1], maximum[2] - minimum[2], 1e-6f});
    const float scale = 2.0f / extent;
    const Vec3 center = {(minimum[0] + maximum[0]) * 0.5f, (minimum[1] + maximum[1]) * 0.5f,
                         (minimum[2] + maximum[2]) * 0.5f};
    std::vector<Vec3> normals(positions.size(), Vec3{0, 0, 0});
    for (std::size_t t = 0; t + 2 < indices.size(); t += 3) {
        const Vec3 n = Cross(Sub(positions[indices[t + 1]], positions[indices[t]]),
                             Sub(positions[indices[t + 2]], positions[indices[t]]));
        for (int k = 0; k < 3; ++k)
            for (int a = 0; a < 3; ++a) normals[indices[t + k]][a] += n[a];
    }
    vertices.clear();
    vertices.reserve(positions.size());
    for (std::size_t i = 0; i < positions.size(); ++i) {
        Vec3 n = normals[i];
        const float len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        if (len > 1e-12f) n = {n[0] / len, n[1] / len, n[2] / len};
        const auto& p = positions[i];
        vertices.push_back({{(p[0] - center[0]) * scale, (p[1] - center[1]) * scale, (p[2] - center[2]) * scale},
                            {n[0], n[1], n[2]},
                            {0.0f, 0.0f}});
    }
}

// Centres and scales an already-built mesh into the [-1, 1] viewing volume.
void FitMesh(std::vector<Vertex>& vertices, Vec3* center_out = nullptr, float* scale_out = nullptr) {
    if (vertices.empty()) return;
    Vec3 lo{1e30f, 1e30f, 1e30f}, hi{-1e30f, -1e30f, -1e30f};
    for (const auto& v : vertices)
        for (int a = 0; a < 3; ++a) {
            lo[a] = std::min(lo[a], v.position[a]);
            hi[a] = std::max(hi[a], v.position[a]);
        }
    const float scale = 2.0f / std::max({hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2], 1e-6f});
    for (auto& v : vertices)
        for (int a = 0; a < 3; ++a) v.position[a] = (v.position[a] - (lo[a] + hi[a]) * 0.5f) * scale;
    if (center_out) *center_out = {(lo[0] + hi[0]) * 0.5f, (lo[1] + hi[1]) * 0.5f, (lo[2] + hi[2]) * 0.5f};
    if (scale_out) *scale_out = scale;
}

bool LoadObj(const std::filesystem::path& path, std::vector<Vec3>& positions, std::vector<std::uint32_t>& indices) {
    std::ifstream input(path);
    if (!input) return false;
    std::string line;
    while (std::getline(input, line)) {
        std::istringstream row(line);
        std::string tag;
        row >> tag;
        if (tag == "v") {
            Vec3 p{};
            if (!(row >> p[0] >> p[1] >> p[2])) return false;
            positions.push_back(p);
        } else if (tag == "f") {
            std::vector<std::uint32_t> face;
            std::string token;
            while (row >> token) {
                int index = 0;
                try {
                    index = std::stoi(token.substr(0, token.find('/')));
                } catch (...) {
                    return false;
                }
                const long long resolved = index > 0 ? index - 1LL : static_cast<long long>(positions.size()) + index;
                if (resolved < 0 || resolved >= static_cast<long long>(positions.size())) return false;
                face.push_back(static_cast<std::uint32_t>(resolved));
            }
            for (std::size_t i = 1; i + 1 < face.size(); ++i) {
                indices.push_back(face[0]);
                indices.push_back(face[i]);
                indices.push_back(face[i + 1]);
            }
        }
    }
    return !positions.empty() && !indices.empty();
}

class Runtime {
public:
    bool Initialize(HWND window) {
        window_ = window;
        return CreateDevice() && renderer_.Initialize(device_.Get());
    }

    bool LoadDefaultCube() {
        std::vector<Vec3> p;
        std::vector<std::uint32_t> idx;
        constexpr int faces[6][4][3] = {
            {{-1,-1,-1},{-1,1,-1},{1,1,-1},{1,-1,-1}}, {{-1,-1,1},{1,-1,1},{1,1,1},{-1,1,1}},
            {{-1,1,-1},{-1,1,1},{1,1,1},{1,1,-1}},     {{-1,-1,-1},{1,-1,-1},{1,-1,1},{-1,-1,1}},
            {{-1,-1,-1},{-1,-1,1},{-1,1,1},{-1,1,-1}}, {{1,-1,-1},{1,1,-1},{1,1,1},{1,-1,1}}};
        for (const auto& f : faces) {
            const auto base = static_cast<std::uint32_t>(p.size());
            for (const auto& c : f) p.push_back({float(c[0]), float(c[1]), float(c[2])});
            for (std::uint32_t k : {0u, 1u, 2u, 0u, 2u, 3u}) idx.push_back(base + k);
        }
        label_ = L"diagnostic cube";
        return Upload(p, idx);
    }

    bool LoadObjFile(const std::filesystem::path& path) {
        std::vector<Vec3> p;
        std::vector<std::uint32_t> idx;
        if (!LoadObj(path, p, idx)) return false;
        label_ = path.filename().wstring();
        return Upload(p, idx);
    }

    bool LoadXpps(const std::filesystem::path& path, std::string& error) {
        if (!xpps::Load(path, pack_, error)) return false;
        pack_name_ = path.filename().wstring();
        has_pack_ = true;
        if (!pack_.instances.empty()) {
            current_object_ = kAssembled;
            return ShowPackSelection();
        }
        // Otherwise start on the mesh object with the most triangles.
        current_object_ = -1;
        std::size_t best = 0;
        for (std::size_t i = 0; i < pack_.objects.size(); ++i) {
            std::size_t tris = 0;
            for (auto r : pack_.objects[i].records) tris += pack_.records[r].indices.size();
            if (tris > best) { best = tris; current_object_ = static_cast<int>(i); }
        }
        return ShowPackSelection();
    }

    // World mode: streams every tile in a placements CSV (tile,dx_cm,dy_cm,...)
    // within `radius_m` of the camera, over a whole-city backdrop from
    // world_seaport.xpps. World space is metres; the camera starts above
    // `start` (or the first tile) in fly mode.
    bool LoadWorld(const std::filesystem::path& csv, const std::filesystem::path& cache, const std::wstring& start,
                   float radius_m, std::wstring& failure) {
        streamer_ = std::make_unique<WorldStreamer>();
        WorldStreamer::Prepare prepare;
        if (world_game_) prepare = [this](const xpps::Pack& pack, const std::wstring&) { return PrepareGameTile(pack); };
        if (!streamer_->Initialize(device_.Get(), csv, cache, cache / L"world_seaport.xpps", radius_m, textures_.get(),
                                   failure, prepare)) {
            streamer_.reset();
            return false;
        }
        std::array<float, 3> origin{};
        const bool have_start = streamer_->TileOrigin(start, origin);
        if (!have_start) origin = {0.0f, 0.0f, 0.0f};
        fly_ = true;
        auto_spin_ = false;
        yaw_ = 0.0f;
        pitch_ = -0.3f;
        eye_ = {origin[0], origin[1] + 90.0f, origin[2] - 150.0f};
        fly_speed_ = 40.0f;
        if (have_start) PlaceHero(cache, start, origin);
        label_ = streamer_->Status();
        UpdateTitle();
        return true;
    }

    // Makes Delsin (hero.xpps) the player: stands him on the street near the
    // start tile's origin with a follow camera. Viewer (x, y-up, z) =
    // resource (x, z, y); player state is in viewer metres.
    void PlaceHero(const std::filesystem::path& cache, const std::wstring& start, const std::array<float, 3>& origin) {
        xpps::Pack tile, hero;
        std::string error;
        if (!xpps::Load(cache / L"hero.xpps", hero, error)) return;
        if (!xpps::Load(cache / (start + L".xpps"), tile, error)) return;
        SceneMesh ground;
        AppendPackInstances(tile, origin[0] * 100.0f, origin[2] * 100.0f, 0.01f, true, nullptr, nullptr, ground);
        float x, y, z;
        if (!FindStandingSpot(ground, origin[0], origin[2], 35.0f, 1.0f, x, y, z)) return;
        y += origin[1];  // the tile's vertical offset (layout dz_cm)
        auto model = std::make_unique<CharacterModel>();
        if (!model->Load(hero, textures_.get(), device_.Get())) return;
        // Dynamic vertex buffer (re-skinned every frame) + static indices.
        D3D11_BUFFER_DESC desc{};
        desc.Usage = D3D11_USAGE_DYNAMIC;
        desc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        desc.ByteWidth = static_cast<UINT>(model->vertex_count() * sizeof(StreamVertex));
        if (FAILED(device_->CreateBuffer(&desc, nullptr, player_vb_.ReleaseAndGetAddressOf()))) return;
        desc = {};
        desc.Usage = D3D11_USAGE_IMMUTABLE;
        desc.BindFlags = D3D11_BIND_INDEX_BUFFER;
        desc.ByteWidth = static_cast<UINT>(model->indices().size() * sizeof(std::uint32_t));
        const D3D11_SUBRESOURCE_DATA init{model->indices().data(), 0, 0};
        if (FAILED(device_->CreateBuffer(&desc, &init, player_ib_.ReleaseAndGetAddressOf()))) return;
        player_ = std::move(model);
        controller_ = std::make_unique<PlayerController>(*streamer_, player_->facing_x());
        controller_->Spawn({x, y, z});
        cam_height_ = y;
        player_mode_ = true;
        // Camera behind the character: look along the model's facing (+/-X).
        yaw_ = -player_->facing_x() * 1.5707963f;
        pitch_ = -0.2f;
        fly_speed_ = 8.0f;
    }

    // One frame of player control: camera-relative input drives the
    // PlayerController (movement, smoke dash, climbing); then Delsin is
    // re-skinned and the follow camera placed.
    void UpdatePlayer(float dt) {
        // Automated test runs (--autowalk/--autodash) ignore the real keyboard.
        const bool focused = GetForegroundWindow() == window_ && !autowalk_ && !autodash_;
        auto down = [&](int key) { return focused && (GetAsyncKeyState(key) & 0x8000) != 0; };
        const float fwd_x = -std::sin(yaw_), fwd_z = std::cos(yaw_);  // camera forward on the ground
        const float right_x = std::cos(yaw_), right_z = std::sin(yaw_);
        const float in_f = (down('W') || autowalk_ ? 1.0f : 0.0f) - (down('S') ? 1.0f : 0.0f);
        const float in_s = (down('D') ? 1.0f : 0.0f) - (down('A') ? 1.0f : 0.0f);
        PlayerInput input;
        input.move_x = in_f * fwd_x + in_s * right_x;
        input.move_z = in_f * fwd_z + in_s * right_z;
        const float ml = std::sqrt(input.move_x * input.move_x + input.move_z * input.move_z);
        if (ml > 1.0f) {
            input.move_x /= ml;
            input.move_z /= ml;
        }
        input.run = down(VK_SHIFT);
        const bool jump = down(VK_SPACE);
        input.jump_pressed = jump && !jump_was_down_;
        jump_was_down_ = jump;
        input.dash = down('E') || down(VK_RBUTTON) || autodash_;
        controller_->Update(input, dt);
        if (trace_ && (trace_timer_ += dt) > 0.25f) {
            trace_timer_ = 0.0f;
            const auto& p = controller_->position();
            trace_ << static_cast<int>(controller_->state()) << (controller_->dashing() ? " dash " : " ") << p[0]
                   << ' ' << p[1] << ' ' << p[2];
            // What lies 0.45 m ahead along the input: wall bands, ground.
            if (std::fabs(input.move_x) + std::fabs(input.move_z) > 0.1f) {
                const float ax = p[0] + input.move_x * 0.45f, az = p[2] + input.move_z * 0.45f;
                float h = 0.0f;
                trace_ << " wall_lo=" << streamer_->Blocked(ax, az, p[1] + 0.3f, p[1] + 0.9f)
                       << " wall_mid=" << streamer_->Blocked(ax, az, p[1] + 0.9f, p[1] + 1.75f)
                       << " wall_hi=" << streamer_->Blocked(ax, az, p[1] + 1.75f, p[1] + 3.0f)
                       << " ground=" << static_cast<int>(streamer_->GroundHeight(ax, az, p[1] + 0.6f, h)) << ':' << h;
                for (int k = 0; k < 8; ++k) {
                    const float a = k * 0.785398f;
                    trace_ << (streamer_->Blocked(p[0] + 0.3f * std::cos(a), p[2] + 0.3f * std::sin(a), p[1] + 0.9f,
                                                  p[1] + 1.75f) ? '#' : '.');
                }
            }
            trace_ << '\n';
            trace_.flush();
        }

        const auto& pos = controller_->position();
        CharacterPlacement place;
        place.x = pos[0] * 100.0f;
        place.y = pos[2] * 100.0f;
        place.z = pos[1] * 100.0f;
        place.yaw = controller_->yaw();
        player_->Skin(controller_->Pose(), place, 0.01f, skinned_);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(context_->Map(player_vb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            std::memcpy(mapped.pData, skinned_.data(), skinned_.size() * sizeof(StreamVertex));
            context_->Unmap(player_vb_.Get(), 0);
        }
        // Follow camera orbiting a point at chest height; it trails smoothly
        // in height so climbs and mantles do not jolt it.
        cam_height_ += (pos[1] - cam_height_) * (1.0f - std::exp(-8.0f * dt));
        const Vec3 f = Forward();
        const Vec3 target{pos[0], cam_height_ + 1.5f, pos[2]};
        eye_ = {target[0] - f[0] * cam_dist_, target[1] - f[1] * cam_dist_, target[2] - f[2] * cam_dist_};
    }

    // Test hooks (--autodash): behave as if E were held.
    void SetAutodash(bool on) { autodash_ = on; }
    // Test hook (--trace <file>): logs state (0 ground, 1 air, 2 climb,
    // 3 mantle) and feet position four times a second.
    void SetTrace(const std::filesystem::path& path) { trace_.open(path); }


    // Test hook (--autowalk): behave as if W were held, for automated captures.
    void SetAutowalk(bool on) { autowalk_ = on; }

    void TogglePlayerMode() {
        if (!player_) return;
        player_mode_ = !player_mode_;
        UpdateTitle();
    }

    void CycleObject(int delta) {
        if (!has_pack_ || pack_.objects.empty()) return;
        const int n = static_cast<int>(pack_.objects.size());
        current_object_ = current_object_ < 0 ? 0 : ((current_object_ + delta) % n + n) % n;
        ShowPackSelection();
    }

    void ToggleProxyQuads() {
        hide_proxy_quads_ = !hide_proxy_quads_;
        if (has_pack_) ShowPackSelection();
    }

    void ShowAllRecords() {
        if (!has_pack_) return;
        current_object_ = pack_.instances.empty() ? -1 : kAssembled;
        ShowPackSelection();
    }

    void Resize(UINT width, UINT height) {
        if (!swap_chain_ || width == 0 || height == 0) return;
        render_target_.Reset();
        depth_view_.Reset();
        depth_buffer_.Reset();
        if (SUCCEEDED(swap_chain_->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0))) {
            if (!CreateRenderTarget() || !CreateDepthTarget(width, height)) return;
            viewport_.Width = static_cast<float>(width);
            viewport_.Height = static_cast<float>(height);
        }
    }

    void Orbit(int dx, int dy) {
        if (camera_locked_) return;
        yaw_ += dx * (fly_ ? -0.004f : 0.01f);
        pitch_ = std::clamp(pitch_ + dy * (fly_ ? -0.004f : 0.01f), -1.5f, 1.5f);
        auto_spin_ = false;
    }
    void Zoom(int wheel) {
        if (camera_locked_) return;
        if (player_mode_) {
            cam_dist_ = std::clamp(cam_dist_ * std::pow(0.9f, wheel / 120.0f), 1.5f, 25.0f);
            return;
        }
        if (fly_) {
            const float hi = streamer_ ? 2000.0f : 5.0f, lo = streamer_ ? 1.0f : 0.002f;
            fly_speed_ = std::clamp(fly_speed_ * std::pow(1.25f, wheel / 120.0f), lo, hi);
            return;
        }
        distance_ = std::clamp(distance_ * std::pow(0.9f, wheel / 120.0f), 0.05f, 50.0f);
    }
    void ToggleSpin() {
        if (!streamer_) auto_spin_ = !auto_spin_;  // Space is jump in world mode
    }
    void ToggleWireframe() { wireframe_ = !wireframe_; UpdateTitle(); }

    // F toggles a free-fly camera, starting from the current orbit eye.
    void ToggleFly() {
        if (streamer_) return;  // world mode is always fly mode
        fly_ = !fly_;
        auto_spin_ = false;
        if (fly_) {
            const Vec3 fwd = Forward();
            eye_ = {-distance_ * fwd[0], -distance_ * fwd[1], -distance_ * fwd[2]};
        }
        UpdateTitle();
    }

    void Render() {
        if (!context_ || !render_target_) return;
        const auto now = std::chrono::steady_clock::now();
        frame_ms_ = std::chrono::duration<float, std::milli>(now - last_frame_).count();
        const float dt = std::min(0.1f, std::chrono::duration<float>(now - last_frame_).count());
        last_frame_ = now;
        frame_dt_ = dt;
        game_seconds_ += dt;
        UpdatePhases(pack_, stoplight_phases_, first_phases_);
        LogSignals();
        if (auto_spin_) yaw_ += dt * 0.5f;
        if (player_mode_ && streamer_) {
            UpdatePlayer(dt);
        } else if (fly_ && GetForegroundWindow() == window_) {
            MoveFly(dt);
        }
        if (streamer_) {
            // Stream around the player when there is one, else the camera.
            streamer_->Update(player_mode_ ? controller_->position() : eye_);
            if ((status_timer_ += dt) > 0.5f) {
                status_timer_ = 0.0f;
                label_ = streamer_->Status();
                if (!GamePath()) UpdateTitle();  // the game path writes its own title
            }
        }

        constexpr float clear_color[] = {0.035f, 0.045f, 0.07f, 1.0f};
        if (!vertices_ && !streamer_) {
            context_->OMSetRenderTargets(1, render_target_.GetAddressOf(), depth_view_.Get());
            context_->ClearRenderTargetView(render_target_.Get(), clear_color);
            swap_chain_->Present(1, 0);
            return;
        }
        const Camera camera = MakeCamera();
        if (GamePath()) {
            RenderGameShaders(camera);
            return;
        }
        const BatchFallbacks& fallbacks = renderer_.fallbacks();
        constexpr UINT stride = sizeof(StreamVertex), offset = 0;
        auto draw_player = [&] {
            if (!player_ || (controller_ && !controller_->visible())) return;  // in smoke form
            ID3D11Buffer* vb = player_vb_.Get();
            context_->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
            context_->IASetIndexBuffer(player_ib_.Get(), DXGI_FORMAT_R32_UINT, 0);
            for (const auto& b : player_->batches()) {
                BindBatch(context_.Get(), b, fallbacks, textured_);
                context_->DrawIndexed(b.count, b.start, 0);
            }
        };
        auto draw_mesh = [&] {
            ID3D11Buffer* vb = vertices_.Get();
            context_->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
            context_->IASetIndexBuffer(indices_.Get(), DXGI_FORMAT_R32_UINT, 0);
            for (const auto& b : batches_) {
                BindBatch(context_.Get(), b, fallbacks, textured_);
                context_->DrawIndexed(b.count, b.start, 0);
            }
        };

        // Sun shadow map: in world mode a 120 m box around Delsin (or ahead
        // of the free camera); otherwise around the fitted mesh.
        if (shadows_) {
            if (streamer_) {
                Vec3 c = player_mode_ ? controller_->position() : eye_;
                if (!player_mode_)
                    for (int a = 0; a < 3; a += 2) c[a] += camera.forward[a] * 40.0f;
                constexpr float half = 60.0f;
                renderer_.RenderShadows(context_.Get(), c, half, 400.0f, [&] {
                    // Casters toward a low sun lie outside the box footprint.
                    streamer_->Draw(context_.Get(), fallbacks, textured_, c[0], c[2], half * 1.5f + 40.0f);
                    draw_player();
                });
            } else {
                renderer_.RenderShadows(context_.Get(), {0.0f, 0.0f, 0.0f}, 1.5f, 10.0f, draw_mesh);
            }
        }

        context_->OMSetRenderTargets(1, render_target_.GetAddressOf(), depth_view_.Get());
        context_->RSSetViewports(1, &viewport_);
        context_->RSSetState(wireframe_ ? wireframe_rasterizer_.Get() : rasterizer_.Get());
        context_->ClearRenderTargetView(render_target_.Get(), clear_color);
        context_->ClearDepthStencilView(depth_view_.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);
        // Fog is in metres, so only in world mode (fitted meshes span ~2 units).
        renderer_.BeginScene(context_.Get(), camera, streamer_ ? 1.0f : 0.0f, shadows_);
        if (streamer_) {
            streamer_->Draw(context_.Get(), fallbacks, textured_);
            draw_player();
            if (controller_) renderer_.DrawParticles(context_.Get(), camera, controller_->Particles());
        } else {
            draw_mesh();
        }
        renderer_.EndScene(context_.Get());
        swap_chain_->Present(1, 0);
    }

    // Draws the assembled pack with the game's own main-pass shaders into
    // the game's G-buffer and shows one of its five targets.
    // One pack's part of the frame: the pack, its GPU copy (null: the pack
    // attached in single-pack mode), its tile's origin in the shared tile
    // space (cm, z up), its probe bases and its traffic-signal phases.
    struct PackDraw {
        const xpps::Pack* pack = nullptr;
        GameShaderRenderer::PackGpu* gpu = nullptr;
        std::array<float, 3> origin{};
        const std::vector<std::uint32_t>* probe_bases = nullptr;
        const std::vector<std::int32_t>* phases = nullptr;
        const std::vector<std::int32_t>* first_phases = nullptr;
    };

    // The packs drawn this frame. World mode: every resident tile, uploading
    // at most one new tile per frame (its pack and probes).
    std::vector<PackDraw> FramePacks() {
        std::vector<PackDraw> out;
        if (!streamer_) {
            out.push_back({&pack_, nullptr, {0, 0, 0}, &probe_bases_, &stoplight_phases_, &first_phases_});
            return out;
        }
        bool uploaded = false;
        streamer_->ForEachResident([&](WorldStreamer::ResidentTile& t) {
            auto* tile = static_cast<GameTile*>(t.user.get());
            if (!tile) return;
            if (!tile->gpu && !tile->upload_tried) {
                if (uploaded) return;
                uploaded = true;
                tile->upload_tried = true;
                std::wstring failure;
                tile->gpu = game_->CreatePack(t.pack, t.name, failure);
                if (!tile->gpu) world_note_ = failure;
                else if (tile->probes.sh.empty() || !game_->SetProbes(*tile->gpu, tile->probes))
                    tile->probe_bases.assign(t.pack.instances.size(), GameShaderRenderer::kNoProbes);
                tile->probes = {};
            }
            if (!tile->gpu) return;
            UpdatePhases(t.pack, tile->phases, tile->first_phases);
            out.push_back({&t.pack, tile->gpu.get(), t.origin_cm, &tile->probe_bases, &tile->phases,
                           &tile->first_phases});
        });
        return out;
    }

    // World mode, on the streamer's loader thread: the tile's baked probe
    // inputs, with the SH of the loaded weather (uploaded by FramePacks).
    std::shared_ptr<void> PrepareGameTile(const xpps::Pack& pack) const {
        auto tile = std::make_shared<GameTile>();
        if (!world_sh_ok_ || ProbeInputsFor(pack, world_sh_, tile->probes, tile->probe_bases)) tile->probes = {};
        return tile;
    }

    // Frustum planes (a, b, c, d; inside >= 0) of a row-vector view_proj in
    // viewer space, normalised; D3D clip: -w <= x, y <= w, 0 <= z <= w.
    static std::array<std::array<float, 4>, 6> FrustumPlanes(const float* vp) {
        std::array<std::array<float, 4>, 6> p{};
        auto col = [&](int j, int i) { return vp[4 * i + j]; };
        for (int i = 0; i < 4; ++i) {
            p[0][i] = col(3, i) + col(0, i);
            p[1][i] = col(3, i) - col(0, i);
            p[2][i] = col(3, i) + col(1, i);
            p[3][i] = col(3, i) - col(1, i);
            p[4][i] = col(2, i);
            p[5][i] = col(3, i) - col(2, i);
        }
        for (auto& q : p) {
            const float l = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2]);
            if (l > 0)
                for (auto& x : q) x /= l;
        }
        return p;
    }

    // A record's bounding sphere in tile space (cm): the dequantisation box
    // (offset +/- scale on each axis) through the instance matrix.
    static void RecordSphere(const float* m, const xpps::DrawRecord& r, const std::array<float, 3>& origin,
                             std::array<float, 3>& center, float& radius) {
        const auto& o = r.dequant_offset;
        float axis = 0.0f;
        for (int k = 0; k < 3; ++k) {
            center[k] = m[4 * k] * o[0] + m[4 * k + 1] * o[1] + m[4 * k + 2] * o[2] + m[4 * k + 3] + origin[k];
            axis = std::max(axis, std::sqrt(m[k] * m[k] + m[4 + k] * m[4 + k] + m[8 + k] * m[8 + k]));
        }
        radius = r.dequant_scale * axis * 1.7320508f;
    }

    // Debug aid: INFAMOUS_PICK="x y" (window pixels) lists, once (60th frame,
    // after INFAMOUS_LIGHTING_DEBUG_SECONDS), every placed draw whose CPU-decoded triangles cover that pixel,
    // nearest first, with the filters the draw loop applies, in
    // <INFAMOUS_LIGHTING_DEBUG>.pick.txt (or pick.txt).
    void PickLog(const Camera& camera, const std::vector<PackDraw>& packs) {
        static int frames = 0;
        static bool done = false;
        static const auto first = std::chrono::steady_clock::now();
        char pick[64], path[512], wait[16];
        std::size_t n = 0;
        const double wait_s =
            getenv_s(&n, wait, sizeof(wait), "INFAMOUS_LIGHTING_DEBUG_SECONDS") == 0 && n > 1 ? std::atof(wait) : 0.0;
        if (done || ++frames < 60 ||
            std::chrono::duration<double>(std::chrono::steady_clock::now() - first).count() < wait_s ||
            getenv_s(&n, pick, sizeof(pick), "INFAMOUS_PICK") != 0 || n <= 1)
            return;
        done = true;
        float px = 0, py = 0;
        if (sscanf_s(pick, "%f %f", &px, &py) != 2) return;
        std::string out = "pick.txt";
        if (getenv_s(&n, path, sizeof(path), "INFAMOUS_LIGHTING_DEBUG") == 0 && n > 1) out = std::string(path) + ".pick.txt";
        const float nx = (px + 0.5f) / viewport_.Width * 2.0f - 1.0f, ny = 1.0f - (py + 0.5f) / viewport_.Height * 2.0f;
        const float* vp = camera.view_proj;
        struct Hit {
            float w;
            std::size_t pack, instance;
        };
        std::vector<Hit> hits;
        for (std::size_t pi = 0; pi < packs.size(); ++pi) {
            const auto& pack = *packs[pi].pack;
            const auto& o = packs[pi].origin;
            for (std::size_t i = 0; i < pack.instances.size(); ++i) {
                const auto& inst = pack.instances[i];
                const auto& r = pack.records[inst.record];
                const float* m = inst.matrix.data();
                std::vector<std::array<float, 4>> c(r.positions.size());
                for (std::size_t k = 0; k < r.positions.size(); ++k) {
                    const auto& v = r.positions[k];
                    const float wx = m[0] * v[0] + m[1] * v[1] + m[2] * v[2] + m[3] + o[0];
                    const float wy = m[4] * v[0] + m[5] * v[1] + m[6] * v[2] + m[7] + o[1];
                    const float wz = m[8] * v[0] + m[9] * v[1] + m[10] * v[2] + m[11] + o[2];
                    const float p[3] = {(wx - fit_center_[0]) * fit_scale_, (wz - fit_center_[1]) * fit_scale_,
                                        (wy - fit_center_[2]) * fit_scale_};
                    for (int j = 0; j < 4; ++j) c[k][j] = p[0] * vp[j] + p[1] * vp[4 + j] + p[2] * vp[8 + j] + vp[12 + j];
                }
                float best = 1e30f;
                for (std::size_t t = 0; t + 2 < r.indices.size(); t += 3) {
                    const auto &a = c[r.indices[t]], &b = c[r.indices[t + 1]], &d = c[r.indices[t + 2]];
                    if (a[3] <= 0 || b[3] <= 0 || d[3] <= 0) continue;
                    const float ax = a[0] / a[3], ay = a[1] / a[3], bx = b[0] / b[3], by = b[1] / b[3],
                                dx = d[0] / d[3], dy = d[1] / d[3];
                    const float area = (bx - ax) * (dy - ay) - (by - ay) * (dx - ax);
                    if (area == 0) continue;
                    const float u = ((bx - nx) * (dy - ny) - (by - ny) * (dx - nx)) / area;
                    const float v = ((dx - nx) * (ay - ny) - (dy - ny) * (ax - nx)) / area;
                    const float w = 1.0f - u - v;
                    if (u < 0 || v < 0 || w < 0) continue;
                    best = std::min(best, 1.0f / (u / a[3] + v / b[3] + w / d[3]));
                }
                if (best < 1e30f) hits.push_back({best, pi, i});
            }
        }
        std::sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) { return a.w < b.w; });
        std::ofstream log(out);
        log << "pick " << px << ' ' << py << " hits " << hits.size() << " packs";
        for (const auto& pd : packs) log << ' ' << pd.origin[0] << ',' << pd.origin[1];
        log << "\n";
        // Where the pixel's ray meets the tile-space ground plane z = 0 (cm):
        // which 100 m cell it falls in when nothing is hit.
        {
            // Solve vp^T [x y z 1] = [nx*w ny*w d*w w] for two clip depths.
            auto unproject = [&](float d, std::array<float, 3>& out) {
                double a[4][5];
                const float t[4] = {nx, ny, d, 1.0f};
                for (int j = 0; j < 4; ++j) {
                    for (int i = 0; i < 3; ++i) a[j][i] = vp[4 * i + j] - t[j] * vp[4 * i + 3];
                    a[j][3] = 0;
                    a[j][4] = -(vp[12 + j] - t[j] * vp[15]);
                }
                // 3 unknowns, use rows 0, 1, 2 (x, y, depth).
                double m[3][4];
                for (int r = 0; r < 3; ++r) {
                    for (int c = 0; c < 3; ++c) m[r][c] = a[r][c];
                    m[r][3] = a[r][4];
                }
                for (int c = 0; c < 3; ++c) {
                    int p = c;
                    for (int r = c + 1; r < 3; ++r)
                        if (std::fabs(m[r][c]) > std::fabs(m[p][c])) p = r;
                    for (int k = 0; k < 4; ++k) std::swap(m[c][k], m[p][k]);
                    if (std::fabs(m[c][c]) < 1e-12) return false;
                    for (int r = 0; r < 3; ++r)
                        if (r != c) {
                            const double f = m[r][c] / m[c][c];
                            for (int k = 0; k < 4; ++k) m[r][k] -= f * m[c][k];
                        }
                }
                for (int i = 0; i < 3; ++i) out[i] = static_cast<float>(m[i][3] / m[i][i]);
                return true;
            };
            std::array<float, 3> p0{}, p1{};
            if (unproject(0.9f, p0) && unproject(0.1f, p1)) {
                // Viewer (x, y up, z) -> tile cm (x, y, z up).
                auto tile = [&](const std::array<float, 3>& v) {
                    return std::array<float, 3>{v[0] / fit_scale_ + fit_center_[0], v[2] / fit_scale_ + fit_center_[2],
                                                v[1] / fit_scale_ + fit_center_[1]};
                };
                const auto a = tile(p0), b = tile(p1);
                for (const float z : {0.0f, -1000.0f, -3000.0f}) {
                    if (b[2] == a[2]) break;
                    const float s = (z - a[2]) / (b[2] - a[2]);
                    const float x = a[0] + s * (b[0] - a[0]), y = a[1] + s * (b[1] - a[1]);
                    log << "ray at z " << z << " cm: tile-space (" << x << ", " << y << ") cell ("
                        << std::lround(x / 10000.0f) * 10000 << ", " << std::lround(y / 10000.0f) * 10000 << ")\n";
                }
            }
        }
        for (const auto& h : hits) {
            const auto& pd = packs[h.pack];
            const auto& inst = pd.pack->instances[h.instance];
            const auto& r = pd.pack->records[inst.record];
            log << "depth " << h.w << " tile_origin_cm " << pd.origin[0] << ',' << pd.origin[1] << " instance "
                << h.instance << " record " << inst.record << std::hex << " offset 0x" << r.offset << " material 0x"
                << r.material << std::dec << " flags " << inst.flags << " streams " << r.stream_count << " tris "
                << r.indices.size() / 3 << " visible " << DrawVisible(inst, *pd.phases, *pd.first_phases) << "\n";
        }
    }

    void RenderGameShaders(const Camera& camera) {
        const auto frame_start = std::chrono::steady_clock::now();
        game_->Resize(static_cast<UINT>(viewport_.Width), static_cast<UINT>(viewport_.Height));
        game_->BeginFrame(context_.Get());
        const auto packs = FramePacks();
        const float* vp = camera.view_proj;
        const auto planes = FrustumPlanes(vp);
        // Pixels per viewer unit at distance 1 (vertical FOV 0.9 rad).
        const float pixels_per_unit = 0.5f * viewport_.Height / std::tan(0.45f);
        int culled = 0;
        forward_skipped_ = 0;
        // Pass 0: G-buffer draws. Pass 1: decals, which read the G-buffer the
        // opaque draws left (GameShaderRenderer::DrawClass). Forward-lit
        // materials are drawn after lighting in the game; not ported yet.
        for (int pass = 0; pass < 2; ++pass) {
        if (pass == 1) game_->BeginDecals(context_.Get());
        for (const auto& pd : packs) {
            const xpps::Pack& pack = *pd.pack;
            const auto& origin = pd.origin;
            // Resource cm (after the instance matrix) -> shared tile space ->
            // viewer space -> clip.
            auto to_clip = [&](const float* m, const std::array<float, 3>& local) {
                const float wx = m[0] * local[0] + m[1] * local[1] + m[2] * local[2] + m[3] + origin[0];
                const float wy = m[4] * local[0] + m[5] * local[1] + m[6] * local[2] + m[7] + origin[1];
                const float wz = m[8] * local[0] + m[9] * local[1] + m[10] * local[2] + m[11] + origin[2];
                const float p[3] = {(wx - fit_center_[0]) * fit_scale_, (wz - fit_center_[1]) * fit_scale_,
                                    (wy - fit_center_[2]) * fit_scale_};
                std::array<float, 4> c{};
                for (int j = 0; j < 4; ++j) c[j] = p[0] * vp[j] + p[1] * vp[4 + j] + p[2] * vp[8 + j] + vp[12 + j];
                return c;
            };
            for (std::size_t i = 0; i < pack.instances.size(); ++i) {
                const auto& inst = pack.instances[i];
                const auto& r = pack.records[inst.record];
                if (!DrawVisible(inst, *pd.phases, *pd.first_phases) || r.stream_count < 2) continue;
                const auto kind = pd.gpu ? game_->Classify(*pd.gpu, r) : game_->Classify(r);
                if (kind == GameShaderRenderer::DrawClass::kForward) {
                    if (pass == 0) ++forward_skipped_;
                    continue;
                }
                if ((kind == GameShaderRenderer::DrawClass::kDecal) != (pass == 1)) continue;
                const float* m = inst.matrix.data();
                if (streamer_) {
                    std::array<float, 3> c;
                    float radius;
                    RecordSphere(m, r, origin, c, radius);
                    const float v[3] = {(c[0] - fit_center_[0]) * fit_scale_, (c[2] - fit_center_[1]) * fit_scale_,
                                        (c[1] - fit_center_[2]) * fit_scale_};
                    bool inside = true;
                    for (const auto& q : planes)
                        if (q[0] * v[0] + q[1] * v[1] + q[2] * v[2] + q[3] < -radius * fit_scale_) inside = false;
                    // Screen-size cull (ours, not the game's LOD/visibility
                    // system, which is not reversed yet): skip draws whose
                    // bounding sphere covers under ~1.5 pixels.
                    const float dx = v[0] - camera.position[0], dy = v[1] - camera.position[1],
                                dz = v[2] - camera.position[2];
                    const float dist2 = dx * dx + dy * dy + dz * dz;
                    const float r_px = radius * fit_scale_ * pixels_per_unit;
                    if (r_px * r_px < 1.5f * 1.5f * dist2) inside = false;
                    if (!inside) {
                        ++culled;
                        continue;
                    }
                }
                // The vertex shader multiplies the normalized position (snorm:
                // raw / 32767) by four rows; fold dequantisation, placement and
                // the camera into them.
                const float q = r.dequant_scale * (32767.0f / 32768.0f);
                auto local = [&](float x, float y, float z) {
                    return std::array<float, 3>{x * q + r.dequant_offset[0], y * q + r.dequant_offset[1],
                                                z * q + r.dequant_offset[2]};
                };
                std::array<std::array<float, 4>, 4> rows{};
                rows[3] = to_clip(m, local(0, 0, 0));
                for (int k = 0; k < 3; ++k) {
                    const auto e = to_clip(m, local(k == 0, k == 1, k == 2));
                    for (int j = 0; j < 4; ++j) rows[k][j] = e[j] - rows[3][j];
                }
                std::array<std::array<float, 3>, 3> normals{};
                for (int k = 0; k < 3; ++k) {
                    // Local axis k in tile space (cm, z up): the space the
                    // lighting pass reconstructs positions and the sun in.
                    std::array<float, 3> d{m[k], m[4 + k], m[8 + k]};
                    const float len = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
                    for (auto& c : d) c = len > 0 ? c / len : 0.0f;
                    normals[k] = d;
                }
                // The tile's own space (cm, z up), where its probe volume
                // lives: columns of the instance matrix times the
                // dequantisation scale, and the placed dequantisation offset.
                std::array<std::array<float, 3>, 4> world{};
                for (int k = 0; k < 3; ++k) {
                    for (int j = 0; j < 3; ++j) world[k][j] = m[4 * j + k] * q;
                    const auto o = r.dequant_offset;
                    world[3][k] = m[4 * k] * o[0] + m[4 * k + 1] * o[1] + m[4 * k + 2] * o[2] + m[4 * k + 3];
                }
                const auto& bases = *pd.probe_bases;
                const std::uint32_t base = i < bases.size() ? bases[i] : GameShaderRenderer::kNoProbes;
                if (pd.gpu)
                    game_->Draw(context_.Get(), *pd.gpu, pack, r, rows, world, normals, base, textures_.get());
                else
                    game_->Draw(context_.Get(), pack, r, rows, world, normals, base, textures_.get());
            }
        }
        }
        game_->EndDecals(context_.Get());
        PickLog(camera, packs);
        const auto t_main = std::chrono::steady_clock::now();
        RenderSunShadows(camera, packs);
        const auto t_shadow = std::chrono::steady_clock::now();
        main_ms_ = std::chrono::duration<float, std::milli>(t_main - frame_start).count();
        shadow_ms_ = std::chrono::duration<float, std::milli>(t_shadow - t_main).count();
        game_->DrawSky(context_.Get(), SkyViewFor(camera), textures_.get());
        const lights::View light_view = LightView(camera);
        lights::Begin(light_records_);
        if (lights_)
            for (const auto& pd : packs) lights::Add(*pd.pack, light_view, light_records_, pd.phases, pd.origin);
        lights::Finish(light_view, light_records_);
        const bool lit =
            game_->RunLighting(context_.Get(), LightingConstants(camera, light_view, light_records_.count), light_records_);
        if (lit) {
            game_->UpdateExposure(context_.Get(), weather_constants_.exposure, frame_dt_);
            game_->RunBloom(context_.Get(), weather_constants_.bloom);
        }
        game_->Present(context_.Get(), render_target_.Get(), viewport_, gbuffer_view_,
                       std::exp2(display_stops_));
        swap_chain_->Present(1, 0);
        if ((game_title_timer_ += frame_dt_) > 0.5f) {
            game_title_timer_ = 0.0f;
            const auto& s = game_->stats();
            static const wchar_t* kViewNames[] = {L"G-buffer 0 albedo", L"G-buffer 1 normal", L"G-buffer 2 material",
                                                  L"G-buffer 3", L"G-buffer 4 ambient", L"LIT (game lighting pass)",
                                                  L"lighting UAV2", L"lighting copy"};
            wchar_t buffer[1024];
            swprintf_s(buffer,
                       L"%.1f ms (main %.0f, shadow %.0f) - %s [%s] - %s (G cycles, [ ] display stops %+.1f) - %d draws, %d unreversed inputs, "
                       L"%d zero-bound, %d without shader, %d decals, %d forward not drawn%s",
                       frame_ms_, main_ms_, shadow_ms_, (streamer_ ? label_ + L" " + world_note_ : pack_name_).c_str(), weather_.c_str(),
                       kViewNames[gbuffer_view_], display_stops_, s.drawn,
                       s.unsupported_inputs, s.zero_bound, s.no_shader, s.decals, forward_skipped_,
                       lit ? L" - game lighting + exposure + tone map; PLACEHOLDERS: probes, BRDF LUT, projected/shadowed lights"
                           : L" - lighting shader not in cache (build_shader_cache.py --lighting)");
            SetWindowTextW(window_, buffer);
        }
    }

    // Sun shadows as 0x191100 renders them (RESEARCH_NOTES "Sun shadow
    // mask"): the cascades (sun_shadows.cpp), each one's casters drawn with
    // the materials' shadow pass, then the resolve into the mask (T#19).
    // Everything in tile space (cm, z up).
    void RenderSunShadows(const Camera& camera, const std::vector<PackDraw>& packs) {
        game_->ClearShadows();
        // G[0xa4] = 0 (e.g. blustery): no direct sun, and 0x191100 skips the pass.
        if (!sun_shadows_ || weather_constants_.sun_scale == 0.0f) return;
        auto tile_dir = [](const std::array<float, 3>& v) { return sun_shadows::Vec3{v[0], v[2], v[1]}; };
        sun_shadows::Inputs in;
        const auto& p = camera.position;
        in.cam_pos = {p[0] / fit_scale_ + fit_center_[0], p[2] / fit_scale_ + fit_center_[2],
                      p[1] / fit_scale_ + fit_center_[1]};
        in.forward = tile_dir(camera.forward);
        in.right = tile_dir(camera.right);
        in.up = tile_dir(camera.up);
        in.fov = 0.9f;  // BuildViewProjection
        in.aspect = camera.aspect;
        float zn, zf;
        DepthRange(zn, zf);
        in.z_near = zn / fit_scale_;
        in.z_far = zf / fit_scale_;
        in.sun_dir = weather_constants_.sun_dir;
        const auto cascades = sun_shadows::Compute(in);
        if (cascades.empty()) return;

        std::vector<GameShaderRenderer::ShadowResolve> resolves;
        for (const auto& c : cascades) {
            game_->BeginShadowCascade(context_.Get(), c.index);
            // Clip-space reach of a 1 cm radius along each clip axis (world
            // mode culls casters outside the cascade's x/y range).
            std::array<float, 2> reach{};
            for (int j = 0; j < 2; ++j)
                reach[j] = std::sqrt(c.clip[0][j] * c.clip[0][j] + c.clip[1][j] * c.clip[1][j] +
                                     c.clip[2][j] * c.clip[2][j]);
            for (const auto& pd : packs) {
                const xpps::Pack& pack = *pd.pack;
                for (std::size_t i = 0; i < pack.instances.size(); ++i) {
                    const auto& inst = pack.instances[i];
                    const auto& r = pack.records[inst.record];
                    if (!DrawVisible(inst, *pd.phases, *pd.first_phases) || r.stream_count < 2) continue;
                    const float* m = inst.matrix.data();
                    if (streamer_) {
                        std::array<float, 3> s;
                        float radius;
                        RecordSphere(m, r, pd.origin, s, radius);
                        bool inside = true;
                        for (int j = 0; j < 2 && inside; ++j) {
                            float v = c.clip[3][j], w = c.clip[3][3];
                            for (int a = 0; a < 3; ++a) {
                                v += s[a] * c.clip[a][j];
                                w += s[a] * c.clip[a][3];
                            }
                            inside = std::fabs(v) <= std::fabs(w) + radius * reach[j];
                        }
                        // Casters under a shadow-map texel (clip spans 2 units
                        // over the map) are skipped too (ours, as above).
                        if (radius * std::max(reach[0], reach[1]) * (0.5f * sun_shadows::kMapSize) < 1.0f)
                            inside = false;
                        if (!inside) continue;
                    }
                    // Normalized position -> shared tile space (as for the
                    // main pass), then -> the cascade's clip space.
                    const float q = r.dequant_scale * (32767.0f / 32768.0f);
                    std::array<std::array<float, 3>, 4> world{};
                    for (int k = 0; k < 3; ++k) {
                        for (int j = 0; j < 3; ++j) world[k][j] = m[4 * j + k] * q;
                        const auto o = r.dequant_offset;
                        world[3][k] = m[4 * k] * o[0] + m[4 * k + 1] * o[1] + m[4 * k + 2] * o[2] + m[4 * k + 3] +
                                      pd.origin[k];
                    }
                    std::array<std::array<float, 4>, 4> rows{};
                    for (int k = 0; k < 4; ++k)
                        for (int j = 0; j < 4; ++j) {
                            float v = k == 3 ? c.clip[3][j] : 0.0f;
                            for (int a = 0; a < 3; ++a) v += world[k][a] * c.clip[a][j];
                            rows[k][j] = v;
                        }
                    if (pd.gpu)
                        game_->DrawShadow(context_.Get(), *pd.gpu, pack, r, rows, textures_.get());
                    else
                        game_->DrawShadow(context_.Get(), pack, r, rows, textures_.get());
                }
            }
            GameShaderRenderer::ShadowResolve s;
            s.cascade = c.index;
            s.last = c.last;
            s.cb6 = c.cb6;
            resolves.push_back(s);
        }
        // cb4 (0x11d360): (u, v, depth, 1) -> tile space, u/v in 0..1 across the screen.
        float inv[16];
        Invert4(camera.view_proj, inv);
        auto to_tile = [&](const float* r) {
            const float s = fit_scale_;
            return std::array<float, 4>{r[0] / s + fit_center_[0] * r[3], r[2] / s + fit_center_[2] * r[3],
                                        r[1] / s + fit_center_[1] * r[3], r[3]};
        };
        float ru[4], rv[4], r1[4];
        for (int j = 0; j < 4; ++j) {
            ru[j] = 2.0f * inv[j];
            rv[j] = -2.0f * inv[4 + j];
            r1[j] = inv[12 + j] - inv[j] + inv[4 + j];
        }
        const std::array<float, 4> rows[4] = {to_tile(ru), to_tile(rv), to_tile(inv + 8), to_tile(r1)};
        std::array<float, 44> cb4{};
        for (int r = 0; r < 4; ++r)
            for (int j = 0; j < 4; ++j) cb4[16 + 4 * r + j] = rows[r][j];
        std::array<float, 28> cb5{};  // 0x11d630: +80 = the sun direction
        for (int k = 0; k < 3; ++k) cb5[20 + k] = weather_constants_.sun_dir[k];
        game_->RunShadowResolve(context_.Get(), resolves, cb4, cb5);
    }

    // The lighting compute shader's constant block, laid out as the game
    // fills it at 0x16ad87.. (RESEARCH_NOTES "Lighting cb0 fill found").
    // The CS works camera-relative (tile space, cm, z up): positions come
    // from pixel coordinates and raw depth, p = R0*x + R1*y + R2*d + R3, then
    // p/p.w, with the game's pixel-centre mapping (0x16ac40 / 0x16bfd0:
    // ndc = (2x + 1)/W - 1, 1 - (2y + 1)/H).
    lights::View LightView(const Camera& camera) const {
        lights::View v;
        const float W = viewport_.Width, H = viewport_.Height;
        float inv[16];
        Invert4(camera.view_proj, inv);  // row-vector: [view, 1] = clip * inv
        // Viewer space -> camera-relative tile space: viewer = ((x - c0) s, (z - c1) s, (y - c2) s).
        const auto& p = camera.position;
        auto to_rel = [&](const float* r) {
            const float s = fit_scale_;
            return std::array<float, 4>{(r[0] - p[0] * r[3]) / s, (r[2] - p[2] * r[3]) / s,
                                        (r[1] - p[1] * r[3]) / s, r[3]};
        };
        float r0[4], r1[4], r3[4];
        for (int j = 0; j < 4; ++j) {
            r0[j] = inv[j] * 2.0f / W;
            r1[j] = inv[4 + j] * -2.0f / H;
            r3[j] = inv[12 + j] + inv[j] * (1.0f / W - 1.0f) + inv[4 + j] * (1.0f - 1.0f / H);
        }
        v.screen = {to_rel(r0), to_rel(r1), to_rel(inv + 8), to_rel(r3)};
        // Homogeneous scale is free; keep w > 0 in front of the camera, which
        // the cull records' plane tests assume.
        const auto& s = v.screen;
        const float w_mid = 0.5f * W * s[0][3] + 0.5f * H * s[1][3] + 0.5f * s[2][3] + s[3][3];
        if (w_mid < 0.0f)
            for (auto& row : v.screen)
                for (auto& x : row) x = -x;
        v.camera = {p[0] / fit_scale_ + fit_center_[0], p[2] / fit_scale_ + fit_center_[2],
                    p[1] / fit_scale_ + fit_center_[1]};
        v.side = {camera.up[0], camera.up[2], camera.up[1]};
        return v;
    }

    std::vector<std::uint32_t> LightingConstants(const Camera& camera, const lights::View& view,
                                                 std::uint32_t light_count) const {
        std::vector<std::uint32_t> w(lights::kCb0Bytes / 4, 0u);
        auto put = [&](int byte, float v) { std::memcpy(&w[byte / 4], &v, 4); };
        auto puti = [&](int byte, std::uint32_t v) { w[byte / 4] = v; };
        const float W = viewport_.Width, H = viewport_.Height;
        for (int r = 0; r < 4; ++r)
            for (int j = 0; j < 4; ++j) put(32 + 16 * r + 4 * j, view.screen[r][j]);
        // +112: camera position minus the render origin (view+0x130 - view+0x420);
        // the origin is the camera here.
        put(112, 0.0f);
        put(116, 0.0f);
        put(120, 0.0f);
        put(0, camera.forward[0]);
        put(4, camera.forward[2]);
        put(8, camera.forward[1]);
        puti(12, static_cast<std::uint32_t>(W));
        puti(16, 0);
        puti(20, 0);
        // 0x16df30: the terminator light's index and the CS's 256-light batches.
        puti(24, light_count);
        puti(28, (light_count + 255) / 256);
        puti(104, 0);  // projected lights (0x418290): not ported yet
        lights::TilePlanes(view, static_cast<unsigned>(W), static_cast<unsigned>(H), w.data());
        // Depth linearisation pair, as 0x583eb0 makes it from the view's
        // near/far (+0x584/+0x588): (1/f, (f-n)/(n f)), here in tile cm.
        float zn, zf;
        DepthRange(zn, zf);
        zn /= fit_scale_;
        zf /= fit_scale_;
        put(96, 1.0f / zf);
        put(100, (zf - zn) / (zn * zf));
        // Weather settings (TIME_OF_DAY_PARAMS) and the G scales (PLACEHOLDER 1).
        // G[0xa4] = the sun's data +0xd8 (0x1b8e60); G[0xa8] = 1 (0x1bc430).
        const float g_a4 = weather_constants_.sun_scale, g_a8 = 1.0f;
        const auto sun = SunColour();
        const auto& wc = weather_constants_;
        put(124, wc.settings[1] != 0.0f ? wc.settings[0] / wc.settings[1] : 0.0f);
        put(128, 0.0f);  // 0x1d1df00 pair: PLACEHOLDER (saturate(0*x + 1) = 1)
        put(132, 1.0f);
        put(136, g_a8 * wc.settings[2]);
        put(140, g_a8 * wc.settings[3]);
        for (int k = 0; k < 3; ++k) {
            put(144 + 4 * k, wc.sun_dir[k]);
            put(160 + 4 * k, g_a4 * sun[k]);
        }
        put(156, g_a8);
        put(172, 0.0f);
        for (int k = 0; k < 9; ++k) put(176 + 4 * k, wc.sky[k]);
        puti(212, 0);  // sky manager fields: PLACEHOLDER
        puti(216, 0);
        puti(220, 0);
        return w;
    }

    // LIGHT +0x340 = 0x60d4c0(HSV->RGB(+0x310), I): rgb / luminance(Rec.709) *
    // max(rgb) * 2^(I - 10); sun_color carries 2^(I - 10), HSV->RGB is 0x616b00.
    std::array<float, 3> SunColour() const {
        const auto& wc = weather_constants_;
        const float h = std::fmod(wc.sun_hsv[0], 360.0f) / 60.0f, s = wc.sun_hsv[1], v = wc.sun_hsv[2];
        const int sector = static_cast<int>(std::floor(h)) % 6;
        const float f = h - std::floor(h), p = v * (1 - s), q = v * (1 - s * f), u = v * (1 - s * (1 - f));
        const float rgb[6][3] = {{v, u, p}, {q, v, p}, {p, v, u}, {p, q, v}, {u, p, v}, {v, p, q}};
        const float* c = rgb[sector < 0 ? 0 : sector];
        const float lum = 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2];
        const float mx = std::max({c[0], c[1], c[2]});
        std::array<float, 3> out{};
        for (int k = 0; k < 3; ++k) out[k] = lum > 0 ? c[k] / lum * mx * wc.sun_color[0] : 0.0f;
        return out;
    }

    static void Invert4(const float* m, float* out) {
        float inv[16];
        inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
        inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
        inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
        inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
        inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
        inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
        inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
        inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
        inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
        inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
        inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
        inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
        inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
        inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
        inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
        inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];
        float det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
        det = det != 0.0f ? 1.0f / det : 0.0f;
        for (int i = 0; i < 16; ++i) out[i] = inv[i] * det;
    }

    // Per-weather constants for the lighting pass, generated from the dump
    // into %LOCALAPPDATA%\InfamousNative\weather\<weather>.txt (never in the
    // repository): "sun_dir x y z", "sun_color r g b" (linear, LIGHT +0x340),
    // "settings ec f0 f4 f8" (TIME_OF_DAY_PARAMS), "sky c0..c8".
    struct WeatherConstants {
        std::array<float, 3> sun_dir{0, 0, -1}, sun_color{1, 1, 1};
        std::array<float, 4> settings{1, 1, 1, 1};
        std::array<float, 9> sky{};
        // "exposure EXPOSURE ADAPT MID_GREY ADAPT_MIN ADAPT_MAX ADAPT_SPEED"
        // (tools/weather_exposure.py).
        GameShaderRenderer::ExposureSettings exposure{};
        // "bloom SCALE SCALE_SKY THRESHOLD THRESHOLD_SKY TOE TOE_SKY"
        std::array<float, 6> bloom{};
        // The sun's LIGHT_DATA: HSV colour (+0xa0) and G[0xa4] (+0xd8, 0x1b8e60).
        std::array<float, 3> sun_hsv{0, 0, 1};
        float sun_scale = 1.0f;
    };
    void LoadWeather(const std::wstring& weather) {
        if (game_) game_->LoadSky(weather);
        weather_ = weather;
        weather_constants_ = {};
        wchar_t* local = nullptr;
        std::size_t n = 0;
        if (_wdupenv_s(&local, &n, L"LOCALAPPDATA") != 0 || !local) return;
        const auto path = std::filesystem::path(local) / L"InfamousNative" / L"weather" / (weather + L".txt");
        free(local);
        std::ifstream in(path);
        std::string line;
        while (std::getline(in, line)) {
            std::istringstream row(line);
            std::string key;
            row >> key;
            auto read = [&](float* dst, int count) {
                for (int i = 0; i < count; ++i) row >> dst[i];
            };
            if (key == "sun_dir") read(weather_constants_.sun_dir.data(), 3);
            else if (key == "sun_color") read(weather_constants_.sun_color.data(), 3);
            else if (key == "settings") read(weather_constants_.settings.data(), 4);
            else if (key == "sky") read(weather_constants_.sky.data(), 9);
            else if (key == "bloom") read(weather_constants_.bloom.data(), 6);
            else if (key == "sun_hsv") read(weather_constants_.sun_hsv.data(), 3);
            else if (key == "sun_scale") read(&weather_constants_.sun_scale, 1);
            else if (key == "exposure") {
                float v[6] = {};
                read(v, 6);
                weather_constants_.exposure = {v[0], v[2], v[3], v[4], v[5], v[1] != 0.0f};
            }
        }
    }

    void AdjustDisplayStops(float delta) { display_stops_ += delta; }

    // The sky pass's view: far-plane unprojection rows (reversed-Z depth 0) as
    // directions from the camera, in tile axes (x, y, z up) = viewer (x, z, y).
    GameShaderRenderer::SkyView SkyViewFor(const Camera& camera) const {
        float inv[16];
        Invert4(camera.view_proj, inv);  // [viewer, w] = [x, y, d, 1] * inv; w = inv[15] at d = 0
        const float w = inv[15] != 0.0f ? inv[15] : 1.0f;
        auto tile = [](float x, float y, float z) { return std::array<float, 3>{x, z, y}; };
        const auto& p = camera.position;
        GameShaderRenderer::SkyView v;
        v.rows[0] = tile(inv[0] / w, inv[1] / w, inv[2] / w);
        v.rows[1] = tile(inv[4] / w, inv[5] / w, inv[6] / w);
        v.rows[2] = tile(inv[12] / w - p[0], inv[13] / w - p[1], inv[14] / w - p[2]);
        v.sun_dir = weather_constants_.sun_dir;
        v.time = std::chrono::duration<float>(std::chrono::steady_clock::now() - start_time_).count();
        return v;
    }

    bool EnableGameShaders(const std::filesystem::path& dir, std::wstring& failure) {
        auto game = std::make_unique<GameShaderRenderer>();
        if (!game->Initialize(device_.Get(), dir, failure)) return false;
        game_ = std::move(game);
        game_mode_ = true;
        return true;
    }

    // After LoadXpps: hand the pack's data block to the game-shader renderer.
    // Also binds the tile's baked light probes with the SH of `weather`
    // (sh-world_seaport(<weather>).xpps next to the pack), when present.
    bool AttachGamePack(const std::filesystem::path& path, const std::wstring& weather, std::wstring& failure) {
        if (!game_) return true;
        LoadWeather(weather);
        if (game_->lighting_available() && gbuffer_view_ == 0) gbuffer_view_ = GameShaderRenderer::kLitView;  // lit view unless --gbuffer chose one
        if (!game_->AttachPack(pack_, path.stem().wstring(), failure)) return false;
        probe_bases_.assign(pack_.instances.size(), GameShaderRenderer::kNoProbes);
        probes::Volume volume;
        if (!probes::FindVolume(pack_, volume)) return true;  // not a city tile
        xpps::Pack sh_pack;
        std::string error;
        const auto sh_path = ShPackPath(path.parent_path(), weather);
        const char* why = nullptr;
        GameShaderRenderer::ProbeInputs in;
        if (!xpps::Load(sh_path, sh_pack, error, true)) why = error.c_str();
        else why = ProbeInputsFor(pack_, sh_pack, in, probe_bases_);
        if (why) {
            const std::string w(why);
            failure = L"No baked light probes for this tile in " + sh_path.wstring() + L": " +
                      std::wstring(w.begin(), w.end());
            return false;
        }
        if (!game_->SetProbes(in)) probe_bases_.assign(pack_.instances.size(), GameShaderRenderer::kNoProbes);
        return true;
    }

    // The city's baked probe SH for a weather; the probe packs use short
    // names for two weathers.
    static std::filesystem::path ShPackPath(const std::filesystem::path& cache, const std::wstring& weather) {
        const std::wstring suffix = weather == L"sunset_candy" ? L"candy" : weather == L"hdr_night" ? L"night" : weather;
        return cache / (L"sh-world_seaport(" + suffix + L").xpps");
    }

    // A tile's probe inputs: its volume, its SH from `sh_pack`, and each
    // drawable vertex's tetrahedron (located in tile space as the engine does
    // at load); `bases` gets each instance's first vertex entry. Returns why
    // not, or null.
    static const char* ProbeInputsFor(const xpps::Pack& pack, const xpps::Pack& sh_pack,
                                      GameShaderRenderer::ProbeInputs& in, std::vector<std::uint32_t>& bases) {
        bases.assign(pack.instances.size(), GameShaderRenderer::kNoProbes);
        probes::Volume volume;
        if (!probes::FindVolume(pack, volume)) return "not a city tile";
        std::uint64_t sh_at = 0;
        std::uint32_t sh_count = 0;
        if (!probes::FindSh(sh_pack, volume.sh_id, sh_at, sh_count)) return "tile's sh- id not found";
        if (sh_count != volume.probe_count) return "probe count mismatch";
        in.tets_at = volume.tets_at;
        in.positions_at = volume.positions_at;
        in.hull_normals_at = volume.hull_normals_at;
        in.matrices.resize(48ull * volume.tet_count);
        std::memcpy(in.matrices.data(), volume.rows.data(), in.matrices.size());
        in.tet_count = volume.tet_count;
        in.probe_count = volume.probe_count;
        in.hull_count = volume.hull_count;
        const auto* sh = sh_pack.raw.data() + sh_pack.data_start + sh_at;
        in.sh.assign(sh, sh + 56ull * sh_count);
        for (std::size_t i = 0; i < pack.instances.size(); ++i) {
            const auto& inst = pack.instances[i];
            const auto& r = pack.records[inst.record];
            if ((inst.flags != 0 && inst.lamp.lamp < 0) || r.stream_count < 2) continue;  // every draw that can show
            bases[i] = static_cast<std::uint32_t>(in.vertex_tets.size());
            const float* m = inst.matrix.data();
            for (const auto& v : r.positions) {
                std::array<float, 3> p;
                for (int k = 0; k < 3; ++k) p[k] = m[4 * k] * v[0] + m[4 * k + 1] * v[1] + m[4 * k + 2] * v[2] + m[4 * k + 3];
                in.vertex_tets.push_back(volume.Locate(p));
            }
        }
        return nullptr;
    }

    // World mode with the game's shaders: tiles keep their packs and are drawn
    // like a single pack, in one shared tile space (cm, z up: tile cm + the
    // tile's grid origin) = viewer metres (x, z, y) / 0.01.
    // Before LoadWorld.
    bool EnableWorldGameShaders(const std::filesystem::path& cache, const std::wstring& weather) {
        if (!game_) return false;
        world_game_ = true;
        fit_center_ = {0.0f, 0.0f, 0.0f};
        fit_scale_ = 0.01f;
        LoadWeather(weather);
        if (game_->lighting_available() && gbuffer_view_ == 0) gbuffer_view_ = GameShaderRenderer::kLitView;
        std::string error;
        world_sh_ok_ = xpps::Load(ShPackPath(cache, weather), world_sh_, error, true);
        if (!world_sh_ok_) world_note_ = L"no baked probe SH for this weather";
        return true;
    }

    void SetGBufferView(int index) { gbuffer_view_ = std::clamp(index, 0, GameShaderRenderer::kViews - 1); }

    // Test hooks: a fixed orbit view (--orbit yaw pitch distance) and the
    // sun shadows off (--no-shadows), for comparisons.
    void SetOrbit(float yaw, float pitch, float distance) {
        yaw_ = yaw;
        pitch_ = pitch;
        distance_ = distance;
        auto_spin_ = false;
        camera_locked_ = true;  // ignore mouse input while capturing
    }
    void SetShadows(bool on) { sun_shadows_ = on; }
    void SetLights(bool on) { lights_ = on; }
    void SetGameTime(double seconds) { game_seconds_ = seconds; }  // test hook: start of the game clock
    // Test hook (world mode): a free camera at viewer (x, y, z) metres
    // looking along yaw / pitch, instead of the player.
    void SetEye(float x, float y, float z, float yaw, float pitch) {
        if (!streamer_) return;
        fly_ = true;
        player_mode_ = false;
        eye_ = {x, y, z};
        yaw_ = yaw;
        pitch_ = pitch;
    }
    void SetOrbitTarget(float x, float y, float z) {
        orbit_target_ = {x, y, z};
        has_orbit_target_ = true;
    }

    void CycleGBufferView() {
        if (game_) gbuffer_view_ = (gbuffer_view_ + 1) % GameShaderRenderer::kViews;
    }

    void ToggleGameShaders() {
        if (game_) game_mode_ = !game_mode_;
        UpdateTitle();
    }

    void SetWeather(int index) {
        if (index >= Renderer::WeatherCount()) return;
        renderer_.SetWeather(index);
        UpdateTitle();
    }

    void ToggleShadows() {
        shadows_ = !shadows_;
        UpdateTitle();
    }

    // Optional: lets packs resolve material albedo textures by hash.
    bool LoadTextureIndex(const std::filesystem::path& index_csv, const std::filesystem::path& cache_dir) {
        auto library = std::make_unique<TextureLibrary>();
        if (!library->Load(index_csv, cache_dir)) return false;
        textures_ = std::move(library);
        return true;
    }

    void ToggleTextures() {
        textured_ = !textured_;
        UpdateTitle();
    }

private:
    bool ShowPackSelection() {
        std::vector<Vec3> p;
        std::vector<std::uint32_t> idx;
        auto append = [&](const xpps::DrawRecord& r) {
            if (r.stream_count < 2) return;  // position-only proxy boxes
            const auto base = static_cast<std::uint32_t>(p.size());
            // Resources are right-handed Z-up; the viewer is left-handed Y-up.
            for (const auto& v : r.positions) p.push_back({v[0], v[2], v[1]});
            for (auto i : r.indices) idx.push_back(base + i);
        };
        if (current_object_ == kAssembled) {
            SceneMesh mesh;
            AppendPackInstances(pack_, 0.0f, 0.0f, 1.0f, hide_proxy_quads_, textures_.get(), device_.Get(), mesh);
            // Characters are entirely skinned (joint-driven) instances: pose them.
            if (mesh.indices.empty())
                BuildCharacter(pack_, CharacterPose{}, CharacterPlacement{}, 1.0f, textures_.get(), device_.Get(), mesh);
            if (mesh.indices.empty()) return false;
            std::size_t textured = 0;
            for (const auto& b : mesh.batches) textured += b.albedo != nullptr;
            wchar_t buffer[256];
            swprintf_s(buffer, L"%s - assembled (%zu tris, %zu/%zu batches textured)", pack_name_.c_str(),
                       mesh.indices.size() / 3, textured, mesh.batches.size());
            label_ = buffer;
            FitMesh(mesh.vertices, &fit_center_, &fit_scale_);
            return UploadVertices(mesh.vertices, mesh.indices, mesh.batches);
        }
        if (current_object_ >= 0) {
            for (auto r : pack_.objects[current_object_].records) append(pack_.records[r]);
        } else {
            for (const auto& r : pack_.records) append(r);
        }
        if (p.empty()) return false;
        wchar_t buffer[256];
        if (current_object_ >= 0) {
            swprintf_s(buffer, L"%s - object %d/%zu (%zu tris)", pack_name_.c_str(), current_object_ + 1,
                       pack_.objects.size(), idx.size() / 3);
        } else {
            swprintf_s(buffer, L"%s - all %zu draw records (%zu tris)", pack_name_.c_str(), pack_.records.size(),
                       idx.size() / 3);
        }
        label_ = buffer;
        return Upload(p, idx);
    }

    bool Upload(const std::vector<Vec3>& positions, const std::vector<std::uint32_t>& indices) {
        std::vector<Vertex> vertices;
        BuildMesh(positions, indices, vertices);
        DrawBatch all;
        all.count = static_cast<UINT>(indices.size());
        return UploadVertices(vertices, indices, {all});
    }

    bool UploadVertices(const std::vector<Vertex>& vertices, const std::vector<std::uint32_t>& indices,
                        std::vector<DrawBatch> batches) {
        ComPtr<ID3D11Buffer> vb, ib;
        D3D11_BUFFER_DESC desc{};
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        desc.ByteWidth = static_cast<UINT>(vertices.size() * sizeof(Vertex));
        D3D11_SUBRESOURCE_DATA initial{};
        initial.pSysMem = vertices.data();
        if (FAILED(device_->CreateBuffer(&desc, &initial, vb.GetAddressOf()))) return false;
        desc.BindFlags = D3D11_BIND_INDEX_BUFFER;
        desc.ByteWidth = static_cast<UINT>(indices.size() * sizeof(std::uint32_t));
        initial.pSysMem = indices.data();
        if (FAILED(device_->CreateBuffer(&desc, &initial, ib.GetAddressOf()))) return false;
        vertices_ = vb;
        indices_ = ib;
        batches_ = std::move(batches);
        UpdateTitle();
        return true;
    }

    void UpdateTitle() {
        std::wstring title = std::wstring(kWindowTitle) + L" - " + label_;
        if (wireframe_) title += L" [wireframe]";
        if (!textured_) title += L" [textures off]";
        title += L" [";
        title += renderer_.weather().name;
        title += shadows_ ? L", 1-4 weather, H shadows]" : L", shadows off]";
        if (player_mode_ && controller_) {
            using S = PlayerController::State;
            const S s = controller_->state();
            title += controller_->dashing() ? L" [smoke dash]"
                     : s == S::kClimb       ? L" [climbing]"
                     : s == S::kMantle      ? L" [mantling]"
                     : s == S::kAir         ? L" [airborne]"
                                            : L"";
        }
        if (player_mode_) {
            title += L" [Delsin: WASD move, Shift run, Space jump/climb, E or right mouse smoke dash, drag camera, "
                     L"wheel zoom, C free-fly]";
        } else if (fly_) {
            title += L" [fly: WASD move, Q/E down/up, Shift fast, drag look, wheel speed";
            title += player_ ? L", C play Delsin]" : L"]";
        }
        SetWindowTextW(window_, title.c_str());
    }

    // World -> view rotation: yaw about Y, then pitch about X (row vectors).
    void Rotation(float r[3][3]) const {
        const float cy = std::cos(yaw_), sy = std::sin(yaw_);
        const float cp = std::cos(pitch_), sp = std::sin(pitch_);
        const float m[3][3] = {{cy, sy * sp, -sy * cp}, {0.0f, cp, sp}, {sy, -cy * sp, cy * cp}};
        std::copy(&m[0][0], &m[0][0] + 9, &r[0][0]);
    }

    Vec3 Forward() const {
        float r[3][3];
        Rotation(r);
        return {r[0][2], r[1][2], r[2][2]};
    }

    void MoveFly(float dt) {
        float r[3][3];
        Rotation(r);
        const Vec3 fwd = {r[0][2], r[1][2], r[2][2]};
        const Vec3 right = {r[0][0], r[1][0], r[2][0]};
        auto down = [](int key) { return (GetAsyncKeyState(key) & 0x8000) != 0; };
        float speed = fly_speed_ * dt;
        if (down(VK_SHIFT)) speed *= 5.0f;
        if (down(VK_CONTROL)) speed *= 0.2f;
        const float f = (down('W') ? 1.0f : 0.0f) - (down('S') ? 1.0f : 0.0f);
        const float s = (down('D') ? 1.0f : 0.0f) - (down('A') ? 1.0f : 0.0f);
        const float u = (down('E') ? 1.0f : 0.0f) - (down('Q') ? 1.0f : 0.0f);
        for (int a = 0; a < 3; ++a) eye_[a] += speed * (f * fwd[a] + s * right[a]);
        eye_[1] += speed * u;
    }

    // Orbit eye: -distance along the view axis from the target (the fitted
    // centre, or --orbit-target given in tile cm).
    std::array<float, 3> OrbitEye() const {
        float r[3][3];
        Rotation(r);
        std::array<float, 3> c{};
        if (has_orbit_target_)
            c = {(orbit_target_[0] - fit_center_[0]) * fit_scale_, (orbit_target_[2] - fit_center_[1]) * fit_scale_,
                 (orbit_target_[1] - fit_center_[2]) * fit_scale_};
        return {c[0] - distance_ * r[0][2], c[1] - distance_ * r[1][2], c[2] - distance_ * r[2][2]};
    }

    Camera MakeCamera() const {
        Camera camera{};
        BuildViewProjection(camera.view_proj);
        float r[3][3];
        Rotation(r);
        camera.right = {r[0][0], r[1][0], r[2][0]};
        camera.up = {r[0][1], r[1][1], r[2][1]};
        camera.forward = {r[0][2], r[1][2], r[2][2]};
        const auto orbit_eye = OrbitEye();
        for (int a = 0; a < 3; ++a) camera.position[a] = fly_ ? eye_[a] : orbit_eye[a];
        camera.tan_half_fov = std::tan(0.45f);
        camera.aspect = viewport_.Height > 0 ? viewport_.Width / viewport_.Height : 1.0f;
        return camera;
    }

    // Frames drawn with the game's own shaders (otherwise the stand-in renderer).
    bool GamePath() const {
        if (!game_ || !game_mode_) return false;
        if (streamer_) return world_game_;
        return has_pack_ && current_object_ == kAssembled;
    }

    // Near/far planes in viewer units: fitted meshes span ~2 units; world mode is metres.
    void DepthRange(float& zn, float& zf) const {
        zn = streamer_ ? 0.5f : 0.001f;
        zf = streamer_ ? 8000.0f : 60.0f;
    }

    void BuildViewProjection(float out[16]) const {
        // Mesh is fit into [-1, 1]. Orbit: camera at -distance along the view
        // axis; fly: camera at eye_. Row-vector convention: view_proj = V * P.
        float r[3][3];
        Rotation(r);
        float t[3];
        if (fly_ || has_orbit_target_) {
            const auto eye = fly_ ? eye_ : OrbitEye();
            for (int j = 0; j < 3; ++j) t[j] = -(eye[0] * r[0][j] + eye[1] * r[1][j] + eye[2] * r[2][j]);
        } else {
            t[0] = 0.0f; t[1] = 0.0f; t[2] = distance_;
        }
        const float aspect = viewport_.Height > 0 ? viewport_.Width / viewport_.Height : 1.0f;
        const float f = 1.0f / std::tan(0.5f * 0.9f);
        float zn, zf;
        DepthRange(zn, zf);
        // The game renders reversed-Z (depth 1 at near, 0 at far/sky): its
        // lighting pass skips depth 0 and linearises with (1/f, (f-n)/(nf)),
        // see 0x583eb0. The game-shader path does the same.
        const bool reversed = GamePath();
        const float q = reversed ? -zn / (zf - zn) : zf / (zf - zn);
        const float c = reversed ? zn * zf / (zf - zn) : -zn * zf / (zf - zn);
        float m[16] = {
            r[0][0] * f / aspect, r[0][1] * f, r[0][2] * q, r[0][2],
            r[1][0] * f / aspect, r[1][1] * f, r[1][2] * q, r[1][2],
            r[2][0] * f / aspect, r[2][1] * f, r[2][2] * q, r[2][2],
            t[0] * f / aspect, t[1] * f, t[2] * q + c, t[2],
        };
        std::copy(std::begin(m), std::end(m), out);
    }

    bool CreateDevice() {
        RECT rect{};
        GetClientRect(window_, &rect);
        const UINT width = static_cast<UINT>(rect.right - rect.left);
        const UINT height = static_cast<UINT>(rect.bottom - rect.top);
        DXGI_SWAP_CHAIN_DESC swap_desc{};
        swap_desc.BufferCount = 2;
        swap_desc.BufferDesc.Width = width;
        swap_desc.BufferDesc.Height = height;
        swap_desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        swap_desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        swap_desc.OutputWindow = window_;
        swap_desc.SampleDesc.Count = 1;
        swap_desc.Windowed = TRUE;
        swap_desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

        constexpr D3D_FEATURE_LEVEL requested[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1};
        D3D_FEATURE_LEVEL created{};
        if (FAILED(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, requested,
                                                 static_cast<UINT>(std::size(requested)), D3D11_SDK_VERSION,
                                                 &swap_desc, swap_chain_.GetAddressOf(), device_.GetAddressOf(),
                                                 &created, context_.GetAddressOf())))
            return false;

        viewport_ = {0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f};
        D3D11_RASTERIZER_DESC rasterizer_desc{};
        rasterizer_desc.FillMode = D3D11_FILL_SOLID;
        rasterizer_desc.CullMode = D3D11_CULL_NONE;
        rasterizer_desc.DepthClipEnable = TRUE;
        if (FAILED(device_->CreateRasterizerState(&rasterizer_desc, rasterizer_.GetAddressOf()))) return false;
        rasterizer_desc.FillMode = D3D11_FILL_WIREFRAME;
        if (FAILED(device_->CreateRasterizerState(&rasterizer_desc, wireframe_rasterizer_.GetAddressOf())))
            return false;
        last_frame_ = std::chrono::steady_clock::now();
        return CreateRenderTarget() && CreateDepthTarget(width, height);
    }

    bool CreateRenderTarget() {
        ComPtr<ID3D11Texture2D> back_buffer;
        if (FAILED(swap_chain_->GetBuffer(0, IID_PPV_ARGS(back_buffer.GetAddressOf())))) return false;
        return SUCCEEDED(device_->CreateRenderTargetView(back_buffer.Get(), nullptr, render_target_.GetAddressOf()));
    }

    bool CreateDepthTarget(UINT width, UINT height) {
        D3D11_TEXTURE2D_DESC depth_desc{};
        depth_desc.Width = width;
        depth_desc.Height = height;
        depth_desc.MipLevels = 1;
        depth_desc.ArraySize = 1;
        depth_desc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
        depth_desc.SampleDesc.Count = 1;
        depth_desc.Usage = D3D11_USAGE_DEFAULT;
        depth_desc.BindFlags = D3D11_BIND_DEPTH_STENCIL;
        if (FAILED(device_->CreateTexture2D(&depth_desc, nullptr, depth_buffer_.GetAddressOf()))) return false;
        return SUCCEEDED(device_->CreateDepthStencilView(depth_buffer_.Get(), nullptr, depth_view_.GetAddressOf()));
    }

    HWND window_{};
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<IDXGISwapChain> swap_chain_;
    ComPtr<ID3D11RenderTargetView> render_target_;
    ComPtr<ID3D11Texture2D> depth_buffer_;
    ComPtr<ID3D11DepthStencilView> depth_view_;
    ComPtr<ID3D11Buffer> vertices_;
    ComPtr<ID3D11Buffer> indices_;
    ComPtr<ID3D11RasterizerState> rasterizer_;
    ComPtr<ID3D11RasterizerState> wireframe_rasterizer_;
    Renderer renderer_;
    std::unique_ptr<GameShaderRenderer> game_;
    bool game_mode_ = false;
    int gbuffer_view_ = 0;
    float frame_dt_ = 0.0f;
    // Game clock (seconds since start) and the traffic-signal phases it gives.
    double game_seconds_ = 0.0;
    std::vector<std::int32_t> stoplight_phases_;
    std::vector<std::int32_t> first_phases_;  // each stoplight's phase when it was first driven

    // Debug aid (INFAMOUS_LIGHTING_DEBUG=<file>): on the 60th frame, list the
    // traffic signals, lamp draws and phases in <file>.signals.txt.
    void LogSignals() {
        static int frames = 0;
        char path[512];
        std::size_t plen = 0;
        if (++frames != 60 || getenv_s(&plen, path, sizeof(path), "INFAMOUS_LIGHTING_DEBUG") != 0 || plen <= 1) return;
        std::ofstream log(std::string(path) + ".signals.txt");
        log << "game_seconds " << game_seconds_ << " stoplights " << pack_.stoplight_count << " intersections "
            << pack_.intersections.size() << "\nphases";
        for (auto p : stoplight_phases_) log << ' ' << p;
        log << '\n';
        for (const auto& inst : pack_.instances)
            if (inst.lamp.lamp >= 0)
                log << (inst.lamp.crosswalk ? "crosswalk" : "mesh") << " stoplight " << inst.lamp.stoplight << " lamp "
                    << inst.lamp.lamp << " flags " << inst.flags << " visible " << DrawVisible(inst) << '\n';
        for (const auto& L : pack_.lights)
            if (L.lamp.lamp >= 0)
                log << "light " << std::hex << L.block << std::dec << " stoplight " << L.lamp.stoplight << " lamp "
                    << L.lamp.lamp << " on " << xpps::LampOn(L.lamp, stoplight_phases_) << '\n';
    }

    // Signal-lamp draws follow their stoplight's phase; other draws with
    // instance flags are joint-driven or hidden by default.
    // A crosswalk mesh is toggled on each crosswalk state change, starting
    // from -1 (0x4fc580). 0x4fc3c0 sets the crosswalk states to (lit, !lit)
    // with lit = phase 1 or 2, so the mesh shows whenever lit equals its value
    // at the first update.
    static bool DrawVisible(const xpps::Instance& inst, const std::vector<std::int32_t>& phases,
                            const std::vector<std::int32_t>& first_phases) {
        if (inst.lamp.lamp >= 0 && static_cast<std::size_t>(inst.lamp.stoplight) < phases.size() &&
            phases[inst.lamp.stoplight] >= 0) {
            const auto phase = phases[inst.lamp.stoplight];
            if (inst.lamp.crosswalk) return (phase > 0) == (first_phases[inst.lamp.stoplight] > 0);
            return phase == inst.lamp.lamp;
        }
        static const bool all = [] {
            char v[4];
            std::size_t n = 0;
            return getenv_s(&n, v, sizeof(v), "INFAMOUS_DRAW_FLAGGED") == 0 && n > 1;
        }();
        return inst.flags == 0 || all;  // INFAMOUS_DRAW_FLAGGED=1: debug, draw hidden instances too
    }
    bool DrawVisible(const xpps::Instance& inst) const { return DrawVisible(inst, stoplight_phases_, first_phases_); }

    // Advances a pack's traffic-signal phases to the game clock; the first
    // phases seen are kept (crosswalk meshes, see DrawVisible).
    void UpdatePhases(const xpps::Pack& pack, std::vector<std::int32_t>& phases,
                      std::vector<std::int32_t>& first_phases) const {
        phases = xpps::StoplightPhases(pack, game_seconds_);
        first_phases.resize(phases.size(), -1);
        for (std::size_t i = 0; i < phases.size(); ++i)
            if (first_phases[i] < 0) first_phases[i] = phases[i];
    }

    // World mode with the game's shaders: what each resident tile adds on
    // the GPU (its pack, probes) and its traffic-signal state.
    struct GameTile {
        GameShaderRenderer::ProbeInputs probes;  // until uploaded
        bool upload_tried = false;
        std::shared_ptr<GameShaderRenderer::PackGpu> gpu;
        std::vector<std::uint32_t> probe_bases;
        std::vector<std::int32_t> phases, first_phases;
    };
    bool world_game_ = false;
    int forward_skipped_ = 0;  // forward-lit draws this frame (drawn after lighting in the game; not ported)
    float game_title_timer_ = 0.0f, frame_ms_ = 0.0f, main_ms_ = 0.0f, shadow_ms_ = 0.0f;
    xpps::Pack world_sh_;  // sh-world_seaport(<weather>).xpps: the city's baked probe SH
    bool world_sh_ok_ = false;
    std::wstring world_note_;
    const std::chrono::steady_clock::time_point start_time_ = std::chrono::steady_clock::now();
    Vec3 fit_center_{0, 0, 0};
    lights::Records light_records_;
    bool lights_ = true;
    std::array<float, 3> orbit_target_{};  // tile cm (test hook)
    bool has_orbit_target_ = false;
    float fit_scale_ = 1.0f;
    std::vector<DrawBatch> batches_;
    bool textured_ = true;
    bool shadows_ = true;
    bool wireframe_{};
    bool auto_spin_ = true;
    bool sun_shadows_ = true, camera_locked_ = false;
    float yaw_ = 0.6f, pitch_ = -0.35f, distance_ = 3.2f;
    bool fly_{};
    Vec3 eye_{0.0f, 0.0f, 0.0f};
    float fly_speed_ = 0.15f;  // viewer units per second (mesh spans about 2 units)
    // Declared before the streamer so it outlives the streamer's loader thread.
    std::unique_ptr<TextureLibrary> textures_;
    std::unique_ptr<WorldStreamer> streamer_;
    // Player (world mode): Delsin, re-skinned each frame. Viewer metres.
    std::unique_ptr<CharacterModel> player_;
    ComPtr<ID3D11Buffer> player_vb_, player_ib_;
    std::vector<StreamVertex> skinned_;
    bool player_mode_ = false;
    bool autowalk_ = false;
    bool autodash_ = false;
    bool jump_was_down_ = false;
    std::ofstream trace_;
    float trace_timer_ = 0.0f;
    std::unique_ptr<PlayerController> controller_;
    float cam_dist_ = 4.5f, cam_height_ = 0.0f;
    float status_timer_ = 0.0f;
    D3D11_VIEWPORT viewport_{};
    std::chrono::steady_clock::time_point last_frame_{};
    std::wstring label_;
    xpps::Pack pack_;
    std::wstring pack_name_;
    std::wstring weather_;
    WeatherConstants weather_constants_;
    float display_stops_ = 0.0f;  // placeholder display exposure for the lit view
    std::vector<std::uint32_t> probe_bases_;  // per instance: first vertex-tetrahedron entry
    bool has_pack_{};
    bool hide_proxy_quads_ = true;
    int current_object_ = -1;
};

Runtime g_runtime;
POINT g_last_mouse{};
bool g_dragging{};

LRESULT CALLBACK WindowProcedure(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
    case WM_KEYDOWN:
        switch (wparam) {
        case VK_F2: g_runtime.ToggleWireframe(); return 0;
        case VK_SPACE: g_runtime.ToggleSpin(); return 0;
        case 'F': g_runtime.ToggleFly(); return 0;
        case VK_NEXT: g_runtime.CycleObject(1); return 0;
        case VK_PRIOR: g_runtime.CycleObject(-1); return 0;
        case VK_HOME: g_runtime.ShowAllRecords(); return 0;
        case 'P': g_runtime.ToggleProxyQuads(); return 0;
        case 'T': g_runtime.ToggleTextures(); return 0;
        case 'C': g_runtime.TogglePlayerMode(); return 0;
        case 'H': g_runtime.ToggleShadows(); return 0;
        case 'G': g_runtime.CycleGBufferView(); return 0;
        case 'M': g_runtime.ToggleGameShaders(); return 0;
        case VK_OEM_4: g_runtime.AdjustDisplayStops(-0.5f); return 0;  // [
        case VK_OEM_6: g_runtime.AdjustDisplayStops(0.5f); return 0;   // ]
        case '1': case '2': case '3': case '4': g_runtime.SetWeather(static_cast<int>(wparam - '1')); return 0;
        case VK_ESCAPE: DestroyWindow(window); return 0;
        default: return DefWindowProcW(window, message, wparam, lparam);
        }
    case WM_LBUTTONDOWN:
        g_dragging = true;
        g_last_mouse = {GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        SetCapture(window);
        return 0;
    case WM_LBUTTONUP:
        g_dragging = false;
        ReleaseCapture();
        return 0;
    case WM_MOUSEMOVE:
        if (g_dragging) {
            const POINT p{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
            g_runtime.Orbit(p.x - g_last_mouse.x, p.y - g_last_mouse.y);
            g_last_mouse = p;
        }
        return 0;
    case WM_MOUSEWHEEL:
        g_runtime.Zoom(GET_WHEEL_DELTA_WPARAM(wparam));
        return 0;
    case WM_SIZE:
        if (wparam != SIZE_MINIMIZED) g_runtime.Resize(LOWORD(lparam), HIWORD(lparam));
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT paint{};
        BeginPaint(window, &paint);
        EndPaint(window, &paint);
        return 0;
    }
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(window, message, wparam, lparam);
    }
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show_command) {
    std::filesystem::path mesh_path, xpps_path, world_csv, cache_dir;
    std::filesystem::path texture_index = L"data\\texture_index.csv";
    std::wstring around;
    std::filesystem::path game_shader_dir;  // --game-shaders <dir | default>
    std::wstring weather = L"blustery";     // --weather: sh-world_seaport(<weather>).xpps
    float radius_m = 250.0f;
    std::array<float, 3> orbit{};
    bool has_orbit = false;
    std::array<float, 5> eye{};
    bool has_eye = false;
    int argument_count = 0;
    LPWSTR* arguments = CommandLineToArgvW(GetCommandLineW(), &argument_count);
    if (arguments) {
        for (int i = 1; i + 1 < argument_count; ++i) {
            const std::wstring flag = arguments[i];
            if (flag == L"--mesh") mesh_path = arguments[++i];
            else if (flag == L"--xpps") xpps_path = arguments[++i];
            else if (flag == L"--world") world_csv = arguments[++i];
            else if (flag == L"--cache") cache_dir = arguments[++i];
            else if (flag == L"--around") around = arguments[++i];
            else if (flag == L"--radius") radius_m = std::stof(arguments[++i]);
            else if (flag == L"--textures") texture_index = arguments[++i];
            else if (flag == L"--trace") g_runtime.SetTrace(arguments[++i]);
            else if (flag == L"--game-shaders") game_shader_dir = arguments[++i];
            else if (flag == L"--weather") weather = arguments[++i];
            else if (flag == L"--gbuffer") g_runtime.SetGBufferView(_wtoi(arguments[++i]));
            else if (flag == L"--orbit-target" && i + 3 < argument_count) {
                g_runtime.SetOrbitTarget(std::stof(arguments[i + 1]), std::stof(arguments[i + 2]), std::stof(arguments[i + 3]));
                i += 3;
            }
            else if (flag == L"--game-time" && i + 1 < argument_count) {
                g_runtime.SetGameTime(std::stod(arguments[i + 1]));
                i += 1;
            }
            else if (flag == L"--eye" && i + 5 < argument_count) {
                for (int k = 0; k < 5; ++k) eye[k] = std::stof(arguments[i + 1 + k]);
                has_eye = true;
                i += 5;
            }
            else if (flag == L"--orbit" && i + 3 < argument_count) {
                orbit = {std::stof(arguments[i + 1]), std::stof(arguments[i + 2]), std::stof(arguments[i + 3])};
                has_orbit = true;
                i += 3;
            }
        }
        for (int i = 1; i < argument_count; ++i)
            if (std::wstring(arguments[i]) == L"--autowalk") g_runtime.SetAutowalk(true);
            else if (std::wstring(arguments[i]) == L"--autodash") g_runtime.SetAutodash(true);
            else if (std::wstring(arguments[i]) == L"--no-shadows") g_runtime.SetShadows(false);
            else if (std::wstring(arguments[i]) == L"--no-lights") g_runtime.SetLights(false);
        LocalFree(arguments);
    }
    WNDCLASSW window_class{};
    window_class.hInstance = instance;
    window_class.lpfnWndProc = WindowProcedure;
    window_class.lpszClassName = kWindowClass;
    window_class.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    window_class.hbrBackground = reinterpret_cast<HBRUSH>(static_cast<INT_PTR>(COLOR_WINDOW + 1));
    if (!RegisterClassW(&window_class)) return 1;

    HWND window = CreateWindowExW(0, kWindowClass, kWindowTitle, WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                                  1280, 800, nullptr, nullptr, instance, nullptr);
    if (!window) return 1;
    if (!g_runtime.Initialize(window)) {
        MessageBoxW(window, L"Direct3D initialization failed on this system.", kWindowTitle, MB_ICONERROR | MB_OK);
        DestroyWindow(window);
        return 1;
    }
    // Texture index paths are relative to the cache folder holding the packs.
    if (cache_dir.empty()) cache_dir = !xpps_path.empty() ? xpps_path.parent_path() : world_csv.parent_path();
    g_runtime.LoadTextureIndex(texture_index, cache_dir);  // optional; untextured without it
    bool loaded = false;
    std::wstring failure;
    bool game_shaders = false;
    if (!game_shader_dir.empty() && (!world_csv.empty() || !xpps_path.empty())) {
        if (game_shader_dir == L"default") {
            wchar_t* local = nullptr;
            std::size_t n = 0;
            if (_wdupenv_s(&local, &n, L"LOCALAPPDATA") == 0 && local) {
                game_shader_dir = std::filesystem::path(local) / L"InfamousNative" / L"shader_cache";
                free(local);
            }
        }
        game_shaders = g_runtime.EnableGameShaders(game_shader_dir, failure);
        if (!game_shaders) {
            MessageBoxW(window, failure.c_str(), kWindowTitle, MB_ICONERROR | MB_OK);
            failure.clear();
        }
    }
    if (!world_csv.empty()) {
        const auto cache = cache_dir.empty() ? world_csv.parent_path() : cache_dir;
        if (game_shaders) g_runtime.EnableWorldGameShaders(cache, weather);
        loaded = g_runtime.LoadWorld(world_csv, cache, around, radius_m, failure);
    } else if (!xpps_path.empty()) {
        std::string error;
        loaded = g_runtime.LoadXpps(xpps_path, error);
        if (!loaded) failure = L"Could not load .xpps resource: " + std::wstring(error.begin(), error.end());
        if (loaded && !g_runtime.AttachGamePack(xpps_path, weather, failure)) {
            MessageBoxW(window, failure.c_str(), kWindowTitle, MB_ICONERROR | MB_OK);
            failure.clear();
        }
    } else if (!mesh_path.empty()) {
        loaded = g_runtime.LoadObjFile(mesh_path);
        if (!loaded) failure = L"Could not load the requested OBJ mesh.";
    } else {
        loaded = g_runtime.LoadDefaultCube();
    }
    if (!loaded) {
        MessageBoxW(window, failure.c_str(), kWindowTitle, MB_ICONERROR | MB_OK);
        DestroyWindow(window);
        return 1;
    }
    if (has_orbit) g_runtime.SetOrbit(orbit[0], orbit[1], orbit[2]);
    if (has_eye) g_runtime.SetEye(eye[0], eye[1], eye[2], eye[3], eye[4]);

    ShowWindow(window, show_command);
    UpdateWindow(window);
    MSG message{};
    while (message.message != WM_QUIT) {
        if (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        } else {
            g_runtime.Render();
        }
    }
    return static_cast<int>(message.wParam);
}
