#ifndef HAS_CODEGEN
#define HAS_CODEGEN
#endif

#include <deque>
#include <vector>
#include <chrono>
#include <cmath>
#include <unordered_map>
#include <fstream>
#include <string>

#include "bsml/BSML.hpp"
#include "bsml/BSML-Lite.hpp"
#include "HMUI/ViewController.hpp"


#include "beatsaber-hook/hooking.hpp"
#include "paper2_scotland2/logger.hpp"
#include "scotland2/modloader.h"

#include "GlobalNamespace/Saber.hpp"
#include "GlobalNamespace/SaberType.hpp"
#include "GlobalNamespace/VRController.hpp"
#include "GlobalNamespace/NoteController.hpp"
#include "GlobalNamespace/ObstacleController.hpp"
#include "UnityEngine/Bounds.hpp"
#include "GlobalNamespace/TrackLaneRing.hpp"
#include "GlobalNamespace/LightWithIdManager.hpp"

#include "UnityEngine/XR/XRNode.hpp"
#include "UnityEngine/Vector3.hpp"
#include "UnityEngine/Quaternion.hpp"
#include "UnityEngine/Color.hpp"
#include "UnityEngine/Camera.hpp"
#include "UnityEngine/Transform.hpp"
#include "UnityEngine/GameObject.hpp"
#include "UnityEngine/Object.hpp"
#include "UnityEngine/PrimitiveType.hpp"
#include "UnityEngine/Collider.hpp"
#include "UnityEngine/Renderer.hpp"
#include "UnityEngine/Material.hpp"
#include "UnityEngine/Shader.hpp"
#include "UnityEngine/Mesh.hpp"
#include "UnityEngine/MeshFilter.hpp"
#include "UnityEngine/MeshRenderer.hpp"
#include "UnityEngine/Time.hpp"
#include "UnityEngine/SceneManagement/Scene.hpp"
#include "UnityEngine/SceneManagement/SceneManager.hpp"

static modloader::ModInfo modInfo{MOD_ID, VERSION, 0};
constexpr auto Logger = Paper::ConstLoggerContext("MindCum");

struct BladeSample {
    std::chrono::steady_clock::time_point timestamp;
    UnityEngine::Vector3 bottomPos;
    UnityEngine::Vector3 topPos;
};

struct PoseSample {
    std::chrono::steady_clock::time_point timestamp;
    UnityEngine::Vector3 position;
    UnityEngine::Quaternion rotation;
};

static float SABER_LATENCY_MS = 280;
static constexpr int SABER_ECHO_COUNT = 14;

static float HEAD_LATENCY_MS = 240;

// Veils: the soft color around the edge of view. Kept off-center so notes stay readable.
static constexpr int   LAYER_COUNT = 6;        // delayed afterimage layers
static constexpr int   COLUMNS = 64;           // smoothness around your view
static constexpr int   ROWS = 9;               // smoothness from inner to outer edge
static float INNER_DEG = 34.0f;      // degrees away from where you look
static float OUTER_DEG = 78.0f;
static constexpr float VEIL_DISTANCE = 3.0f;
static float WARP_DEG = 7.0f;        // how much the edges melt
static constexpr float MOVE_BOOST = 2.0f;      // extra melting when your head moves
static float DRIFT = 0.12f;
static float HUE_SPEED = 0.15f;
static float VEIL_ALPHA = 0.38f;
static float SWIRL = 0.06f;          // saber echo corkscrew size (meters)
static constexpr float TWO_PI = 6.2831853f;

// On/off switches for the settings menu
static bool veilsOn = true;
static bool sabersOn = true;
static bool notesOn = true;
static bool wallsOn = true;
static bool ringsOn = true;

// ---- Shared helpers ----
static bool IsPaused() {
    return UnityEngine::Time::get_timeScale() < 0.01f;
}

// Drop samples older than the delay, keeping one just past it
template <typename T>
static void TrimHistory(std::deque<T>& history, std::chrono::steady_clock::time_point now, int latencyMs) {
    while (history.size() > 1 &&
           std::chrono::duration_cast<std::chrono::milliseconds>(now - history[1].timestamp).count() >= latencyMs) {
        history.pop_front();
    }
}

// frac 0 = newest sample, 1 = oldest
template <typename T>
static const T& Delayed(const std::deque<T>& history, float frac) {
    size_t newest = history.size() - 1;
    return history[newest - static_cast<size_t>(newest * frac)];
}

static UnityEngine::Color Rainbow(float hue, float saturation) {
    return UnityEngine::Color::HSVToRGB(std::fmod(hue, 1.0f), saturation, 1.0f);
}

struct SaberTrail {
    std::deque<BladeSample> history;
    std::vector<UnityEngine::GameObject*> ghosts;
    std::vector<UnityEngine::Material*> materials;
    std::chrono::steady_clock::time_point lastTick{};
};

struct HeadVeils {
    std::deque<PoseSample> history;
    std::vector<UnityEngine::GameObject*> veils;
    std::vector<UnityEngine::Material*> materials;
    std::vector<UnityEngine::Mesh*> meshes;
    std::chrono::steady_clock::time_point lastUpdate{};
};

static std::unordered_map<void*, SaberTrail> saberTrails;

// We only listen to the lights. Overriding their colors left them stuck.
static float LIGHT_GLOW = 0.5f;      // how much veils brighten on a flash
static constexpr float LIGHT_SQUEEZE = 6.0f;   // degrees veils pull inward on a flash
static std::unordered_map<int, float> lightLevels;
static float lightTarget = 0.0f;  // jumps when a light turns on, then fades
static float lightPulse = 0.0f;   // smoothed, so it swells instead of strobing
static float lightHue = 0.0f;     // color wheel shift, pushed along by the lights

// Note echoes are short and faint, otherwise they hide the next notes
static constexpr int   NOTE_ECHO_COUNT = 4;
static float   NOTE_LATENCY_MS = 160;
static float NOTE_SWIRL = 0.25f;   // meters
static float NOTE_ALPHA = 0.18f;

struct NoteTrail {
    std::deque<PoseSample> history;
    std::vector<UnityEngine::GameObject*> ghosts;
    std::vector<UnityEngine::Material*> materials;
    std::chrono::steady_clock::time_point lastTick{};
};

static std::unordered_map<void*, NoteTrail> noteTrails;

// The game reuses note objects, so old history must go or echoes jump across the track
static void HideStaleNotes(std::chrono::steady_clock::time_point now) {
    bool paused = IsPaused();
    for (auto& [key, trail] : noteTrails) {
        auto since = std::chrono::duration_cast<std::chrono::milliseconds>(now - trail.lastTick).count();
        if (!paused && since <= 35) continue;
        for (auto* go : trail.ghosts) {
            if (go && go->get_activeSelf()) go->SetActive(false);
        }
        trail.history.clear();
    }
}
static HeadVeils headVeils;
static auto startTime = std::chrono::steady_clock::now();

static void SetTrailVisible(SaberTrail& trail, bool visible) {
    for (auto* go : trail.ghosts) {
        if (go && go->get_activeSelf() != visible) {
            go->SetActive(visible);
        }
    }
}

static void SetVeilsVisible(bool visible) {
    for (auto* go : headVeils.veils) {
        if (go && go->get_activeSelf() != visible) {
            go->SetActive(visible);
        }
    }
}

static void EnsureSaberGhosts(SaberTrail& trail) {
    bool needsRebuild = trail.ghosts.empty();
    if (!needsRebuild) {
        for (auto* go : trail.ghosts) {
            if (!go) { needsRebuild = true; break; }
        }
    }
    if (!needsRebuild) return;

    trail.ghosts.clear();
    trail.materials.clear();
    auto shader = UnityEngine::Shader::Find(StringW("Sprites/Default"));

    for (int i = 0; i < SABER_ECHO_COUNT; i++) {
        auto capsule = UnityEngine::GameObject::CreatePrimitive(UnityEngine::PrimitiveType::Capsule);
        capsule->set_name(StringW("MindCumSpectralEcho"));
        if (auto col = capsule->GetComponent<UnityEngine::Collider*>()) {
            UnityEngine::Object::Destroy(col);
        }
        if (auto renderer = capsule->GetComponent<UnityEngine::Renderer*>()) {
            auto mat = UnityEngine::Material::New_ctor(shader);
            renderer->set_material(mat);
            trail.materials.push_back(mat);
        } else {
            trail.materials.push_back(nullptr);
        }
        trail.ghosts.push_back(capsule);
    }
}

static void DestroyHeadVeils() {
    for (auto* go : headVeils.veils) if (go) UnityEngine::Object::Destroy(go);
    for (auto* m : headVeils.materials) if (m) UnityEngine::Object::Destroy(m);
    for (auto* m : headVeils.meshes) if (m) UnityEngine::Object::Destroy(m);
    headVeils.veils.clear();
    headVeils.materials.clear();
    headVeils.meshes.clear();
}

static void EnsureVeils() {
    if (!headVeils.veils.empty()) return;
    auto shader = UnityEngine::Shader::Find(StringW("Sprites/Default"));

    for (int i = 0; i < LAYER_COUNT; i++) {
        auto go = UnityEngine::GameObject::New_ctor(StringW("MindCumVeil"));
        auto mesh = UnityEngine::Mesh::New_ctor();
        auto mat = UnityEngine::Material::New_ctor(shader);

        // Start with every point at zero, then join neighbors into triangles
        ArrayW<UnityEngine::Vector3> verts((COLUMNS + 1) * ROWS);
        ArrayW<int32_t> tris(COLUMNS * (ROWS - 1) * 6);
        int n = 0;
        for (int c = 0; c < COLUMNS; c++) {
            for (int r = 0; r < ROWS - 1; r++) {
                int a = c * ROWS + r;
                int b = a + ROWS;
                tris[n++] = a; tris[n++] = b; tris[n++] = a + 1;
                tris[n++] = a + 1; tris[n++] = b; tris[n++] = b + 1;
            }
        }
        mesh->set_vertices(verts);
        mesh->set_triangles(tris);

        go->AddComponent<UnityEngine::MeshFilter*>()->set_mesh(mesh);
        go->AddComponent<UnityEngine::MeshRenderer*>()->set_material(mat);

        headVeils.veils.push_back(go);
        headVeils.meshes.push_back(mesh);
        headVeils.materials.push_back(mat);
    }
}

// Three out-of-step waves: drifts smoothly without an obvious loop
static float Wobble(float t, float seed) {
    return (std::sin(t * 0.73f + seed)
          + 0.6f * std::sin(t * 1.17f + seed * 2.3f)
          + 0.35f * std::sin(t * 1.91f + seed * 4.1f)) / 1.95f;
}

// Melting amount (-1 to 1 ish) at one angle. Whole numbers times angle leave no seam.
static float Melt(float angle, float t, float seed) {
    float bend = 0.0f;
    for (int k = 2; k <= 5; k++) {
        bend += std::sin(k * angle + 4.0f * Wobble(t * 0.5f, seed + k))
              * Wobble(t * 0.8f, seed + k * 3.0f) / (k * 0.5f);
    }
    return bend;
}

// Wall trails are outlines only: solid copies would hide notes behind them
static constexpr int   WALL_ECHO_COUNT = 3;
static float   WALL_LATENCY_MS = 200;
static float WALL_ALPHA = 0.3f;

struct WallTrail {
    std::deque<PoseSample> history;
    std::vector<UnityEngine::GameObject*> ghosts;   // each holds 12 edge bars
    std::vector<UnityEngine::Material*> materials;
    std::chrono::steady_clock::time_point lastTick{};
};

static std::unordered_map<void*, WallTrail> wallTrails;

static void HideStaleWalls(std::chrono::steady_clock::time_point now) {
    bool paused = IsPaused();
    for (auto& [key, trail] : wallTrails) {
        auto since = std::chrono::duration_cast<std::chrono::milliseconds>(now - trail.lastTick).count();
        if (!paused && since <= 35) continue;
        for (auto* go : trail.ghosts) {
            if (go && go->get_activeSelf()) go->SetActive(false);
        }
        trail.history.clear();
    }
}

static void UpdateFrameState() {
    auto now = std::chrono::steady_clock::now();
    if (std::chrono::duration_cast<std::chrono::milliseconds>(now - headVeils.lastUpdate).count() < 4) {
        return;
    }
    headVeils.lastUpdate = now;
    HideStaleNotes(now);
    HideStaleWalls(now);
    lightPulse += (lightTarget - lightPulse) * 0.15f;
    lightTarget *= 0.93f;

    // Check if any gameplay Saber updated within the last 35ms (false when in menu or paused)
    bool anySaberActive = false;
    bool paused = IsPaused();
    for (auto& [key, trail] : saberTrails) {
        auto sinceLastTick = std::chrono::duration_cast<std::chrono::milliseconds>(now - trail.lastTick).count();
        if (!paused && sinceLastTick <= 35) {
            anySaberActive = true;
            SetTrailVisible(trail, true);
        } else {
            SetTrailVisible(trail, false);
            trail.history.clear(); // Clear stale trail so unpausing doesn't snap across the room
        }
    }

    if (!anySaberActive) {
        SetVeilsVisible(false);
        headVeils.history.clear();
        return;
    }

    if (!veilsOn) {
        SetVeilsVisible(false);
        return;
    }

    auto mainCam = UnityEngine::Camera::get_main();
    if (!mainCam) return;

    auto camTr = mainCam->get_transform();
    headVeils.history.push_back({now, camTr->get_position(), camTr->get_rotation()});

    TrimHistory(headVeils.history, now, HEAD_LATENCY_MS);

    EnsureVeils();
    SetVeilsVisible(true);

    float t = std::chrono::duration<float>(now - startTime).count();

    // How much has your head moved across the delay window? 0 = still, 1 = a lot
    const UnityEngine::Vector3 ahead{0.0f, 0.0f, 1.0f};
    const auto& oldest = headVeils.history.front();
    const auto& newest = headVeils.history.back();
    float turned = UnityEngine::Vector3::op_Subtraction(
        UnityEngine::Quaternion::op_Multiply(newest.rotation, ahead),
        UnityEngine::Quaternion::op_Multiply(oldest.rotation, ahead)).get_magnitude();
    float moved = UnityEngine::Vector3::op_Subtraction(newest.position, oldest.position).get_magnitude();
    static float energy = 0.0f;
    energy += (std::fmin(1.0f, (turned + moved) * 3.0f) - energy) * 0.08f;

    for (int i = 0; i < LAYER_COUNT; i++) {
        if (i >= static_cast<int>(headVeils.veils.size()) || !headVeils.veils[i]) continue;

        // Same delayed afterimage logic: later layers show older head poses
        float frac = static_cast<float>(i + 1) / static_cast<float>(LAYER_COUNT);
        const auto& sample = Delayed(headVeils.history, frac);

        float seed = i * 0.9f;
        UnityEngine::Vector3 offset{
            DRIFT * frac * Wobble(t * 0.9f, seed + 11.0f),
            DRIFT * frac * Wobble(t * 0.9f, seed + 23.0f),
            0.0f
        };
        auto tr = headVeils.veils[i]->get_transform();
        tr->set_position(UnityEngine::Vector3::op_Addition(
            sample.position, UnityEngine::Quaternion::op_Multiply(sample.rotation, offset)));
        tr->set_rotation(sample.rotation);

        ArrayW<UnityEngine::Vector3> verts((COLUMNS + 1) * ROWS);
        ArrayW<UnityEngine::Color> colors((COLUMNS + 1) * ROWS);
        float warp = WARP_DEG * (1.0f + MOVE_BOOST * energy + lightPulse);
        float layerAlpha = VEIL_ALPHA * (1.0f - frac * 0.7f) * (1.0f + LIGHT_GLOW * lightPulse);

        for (int c = 0; c <= COLUMNS; c++) {
            float angle = TWO_PI * c / COLUMNS;
            float inner = INNER_DEG - LIGHT_SQUEEZE * lightPulse + warp * Melt(angle, t, seed);
            float outer = OUTER_DEG + warp * Melt(angle, t, seed + 31.0f);
            float swirl = 1.5f * Wobble(t * 0.3f, seed);

            for (int r = 0; r < ROWS; r++) {
                float v = static_cast<float>(r) / (ROWS - 1);   // 0 inner, 1 outer
                float theta = (inner + (outer - inner) * v) * TWO_PI / 360.0f;

                // sphere, not a flat ring: this is what reaches into peripheral vision
                int k = c * ROWS + r;
                verts[k] = {
                    VEIL_DISTANCE * std::sin(theta) * std::cos(angle),
                    VEIL_DISTANCE * std::sin(theta) * std::sin(angle),
                    VEIL_DISTANCE * std::cos(theta)
                };

                // Liquid color bands that flow and twist
                float flow = std::sin(3.0f * angle + 7.0f * v + swirl - t * 1.3f + 2.0f * Wobble(t, seed));
                UnityEngine::Color rgb = Rainbow(2.0f + t * HUE_SPEED + 2.0f * c / COLUMNS
                    + 0.6f * v + 0.18f * flow + frac * 0.4f + lightHue, 0.9f);
                // hard edges looked like HUD elements, so fade both sides
                float edge = std::sin(v * TWO_PI * 0.5f);
                colors[k] = {rgb.r, rgb.g, rgb.b, layerAlpha * edge * edge * (0.7f + 0.3f * flow)};
            }
        }

        auto* mesh = headVeils.meshes[i];
        mesh->set_vertices(verts);
        mesh->set_colors(colors);
        mesh->RecalculateBounds();
    }
}

MAKE_HOOK_MATCH(
    NoteController_ManualUpdate,
    &GlobalNamespace::NoteController::ManualUpdate,
    void,
    GlobalNamespace::NoteController* self
) {
    NoteController_ManualUpdate(self);
    if (!notesOn) return;
    if (IsPaused()) return;

    // Borrow the game's mesh so bombs echo as bombs
    auto filter = self->GetComponentInChildren<UnityEngine::MeshFilter*>();
    if (!filter) return;
    auto meshTr = filter->get_transform();

    auto& trail = noteTrails[self];
    auto now = std::chrono::steady_clock::now();
    trail.lastTick = now;
    trail.history.push_back({now, meshTr->get_position(), meshTr->get_rotation()});
    TrimHistory(trail.history, now, NOTE_LATENCY_MS);

    if (trail.ghosts.empty()) {
        auto shader = UnityEngine::Shader::Find(StringW("Sprites/Default"));
        for (int i = 0; i < NOTE_ECHO_COUNT; i++) {
            auto go = UnityEngine::GameObject::New_ctor(StringW("MindCumNoteEcho"));
            auto mat = UnityEngine::Material::New_ctor(shader);
            go->AddComponent<UnityEngine::MeshFilter*>();
            go->AddComponent<UnityEngine::MeshRenderer*>()->set_material(mat);
            trail.ghosts.push_back(go);
            trail.materials.push_back(mat);
        }
    }

    float t = std::chrono::duration<float>(now - startTime).count();

    for (int i = 0; i < NOTE_ECHO_COUNT; i++) {
        auto* go = trail.ghosts[i];
        if (!go) continue;
        float frac = static_cast<float>(i + 1) / static_cast<float>(NOTE_ECHO_COUNT);
        const auto& sample = Delayed(trail.history, frac);

        // Pooled notes can change between block and bomb, so copy the shape each time
        go->GetComponent<UnityEngine::MeshFilter*>()->set_sharedMesh(filter->get_sharedMesh());
        go->SetActive(true);

        float swirl = t * 5.0f - frac * 6.0f;
        auto tr = go->get_transform();
        tr->set_position(UnityEngine::Vector3::op_Addition(sample.position, UnityEngine::Vector3{
            std::cos(swirl) * NOTE_SWIRL * frac,
            std::sin(swirl) * NOTE_SWIRL * frac,
            0.0f
        }));
        tr->set_rotation(sample.rotation);
        tr->set_localScale(UnityEngine::Vector3::op_Multiply(meshTr->get_lossyScale(), 1.0f + 0.3f * frac));

        UnityEngine::Color rgb = Rainbow(t * 0.5f + frac * 0.8f + lightHue, 0.95f);
        trail.materials[i]->set_color({rgb.r, rgb.g, rgb.b, NOTE_ALPHA * (1.0f - frac * 0.7f)});
    }
}

MAKE_HOOK_MATCH(
    LightWithIdManager_SetColorForId,
    &GlobalNamespace::LightWithIdManager::SetColorForId,
    void,
    GlobalNamespace::LightWithIdManager* self,
    int lightId,
    UnityEngine::Color color
) {
    LightWithIdManager_SetColorForId(self, lightId, color); // unchanged: the game keeps its own colors

    float& last = lightLevels[lightId];
    float rise = color.a - last;
    last = color.a;
    if (rise > 0.05f) {
        lightTarget = std::fmin(1.0f, lightTarget + rise * 0.5f);
        lightHue = std::fmod(lightHue + rise * 0.04f, 1.0f);
    }
}

// Ring trails. Each ring has several meshes, so the caps here protect frame rate.
static constexpr int   TRACK_ECHO_COUNT = 3;
static float   TRACK_LATENCY_MS = 350;
static constexpr int   TRACK_MAX_PARTS = 8;      // meshes copied per ring
static float TRACK_ALPHA = 0.35f;

struct RingPart {
    UnityEngine::Transform* source;
    std::vector<UnityEngine::GameObject*> ghosts;
    std::vector<UnityEngine::Material*> materials;
};

struct TrackTrail {
    std::deque<PoseSample> history;
    std::vector<RingPart> parts;
    bool built = false;
};

static std::unordered_map<void*, TrackTrail> trackTrails;

static void BuildTrackGhosts(TrackTrail& trail, GlobalNamespace::TrackLaneRing* ring) {
    trail.built = true;
    auto shader = UnityEngine::Shader::Find(StringW("Sprites/Default"));
    auto filters = ring->GetComponentsInChildren<UnityEngine::MeshFilter*>();
    for (auto filter : filters) {
        if (static_cast<int>(trail.parts.size()) >= TRACK_MAX_PARTS) break;
        RingPart part;
        part.source = filter->get_transform();
        for (int i = 0; i < TRACK_ECHO_COUNT; i++) {
            auto go = UnityEngine::GameObject::New_ctor(StringW("MindCumRingEcho"));
            auto mat = UnityEngine::Material::New_ctor(shader);
            go->AddComponent<UnityEngine::MeshFilter*>()->set_sharedMesh(filter->get_sharedMesh());
            go->AddComponent<UnityEngine::MeshRenderer*>()->set_material(mat);
            go->get_transform()->set_localScale(part.source->get_lossyScale());
            go->SetActive(false);
            part.ghosts.push_back(go);
            part.materials.push_back(mat);
        }
        trail.parts.push_back(part);
    }
}

MAKE_HOOK_MATCH(
    TrackLaneRing_LateUpdateRing,
    &GlobalNamespace::TrackLaneRing::LateUpdateRing,
    void,
    GlobalNamespace::TrackLaneRing* self,
    float interpolationFactor
) {
    TrackLaneRing_LateUpdateRing(self, interpolationFactor);
    if (!ringsOn) return;

    auto& trail = trackTrails[self];
    if (!trail.built) {
        BuildTrackGhosts(trail, self);
    }

    auto root = self->get_transform();
    auto rootPos = root->get_position();
    auto rootRot = root->get_rotation();
    auto now = std::chrono::steady_clock::now();
    trail.history.push_back({now, rootPos, rootRot});
    TrimHistory(trail.history, now, TRACK_LATENCY_MS);

    float t = std::chrono::duration<float>(now - startTime).count();
    auto unrotate = UnityEngine::Quaternion::Inverse(rootRot);

    for (int i = 0; i < TRACK_ECHO_COUNT; i++) {
        float frac = static_cast<float>(i + 1) / static_cast<float>(TRACK_ECHO_COUNT);
        const auto& sample = Delayed(trail.history, frac);

        // Only show an echo while the ring is actually turning or sliding
        bool moving = UnityEngine::Quaternion::Angle(rootRot, sample.rotation) > 0.5f
            || UnityEngine::Vector3::op_Subtraction(rootPos, sample.position).get_magnitude() > 0.05f;

        UnityEngine::Color rgb = Rainbow(t * 0.45f + frac * 0.85f, 0.95f);

        for (auto& part : trail.parts) {
            auto* go = part.ghosts[i];
            if (!go) continue;
            go->SetActive(moving);
            if (!moving) continue;

            // Where this piece sat relative to the ring, replayed on the older ring pose
            auto offset = UnityEngine::Quaternion::op_Multiply(unrotate,
                UnityEngine::Vector3::op_Subtraction(part.source->get_position(), rootPos));
            auto turn = UnityEngine::Quaternion::op_Multiply(unrotate, part.source->get_rotation());
            auto tr = go->get_transform();
            tr->set_position(UnityEngine::Vector3::op_Addition(sample.position,
                UnityEngine::Quaternion::op_Multiply(sample.rotation, offset)));
            tr->set_rotation(UnityEngine::Quaternion::op_Multiply(sample.rotation, turn));
            part.materials[i]->set_color({rgb.r, rgb.g, rgb.b, TRACK_ALPHA * (1.0f - frac * 0.7f)});
        }
    }
}

MAKE_HOOK_MATCH(
    SceneManager_Internal_ActiveSceneChanged,
    &UnityEngine::SceneManagement::SceneManager::Internal_ActiveSceneChanged,
    void,
    UnityEngine::SceneManagement::Scene previousActiveScene,
    UnityEngine::SceneManagement::Scene newActiveScene
) {
    for (auto& [key, trail] : saberTrails) {
        for (auto* go : trail.ghosts) {
            if (go) UnityEngine::Object::Destroy(go);
        }
    }
    saberTrails.clear();

    for (auto& [key, trail] : trackTrails) {
        for (auto& part : trail.parts) {
            for (auto* go : part.ghosts) if (go) UnityEngine::Object::Destroy(go);
            for (auto* m : part.materials) if (m) UnityEngine::Object::Destroy(m);
        }
    }
    trackTrails.clear();

    for (auto& [key, trail] : noteTrails) {
        for (auto* go : trail.ghosts) if (go) UnityEngine::Object::Destroy(go);
        for (auto* m : trail.materials) if (m) UnityEngine::Object::Destroy(m);
    }
    noteTrails.clear();

    for (auto& [key, trail] : wallTrails) {
        for (auto* go : trail.ghosts) if (go) UnityEngine::Object::Destroy(go);
        for (auto* m : trail.materials) if (m) UnityEngine::Object::Destroy(m);
    }
    wallTrails.clear();
    lightLevels.clear();
    lightTarget = lightPulse = 0.0f;

    DestroyHeadVeils();
    headVeils.history.clear();

    SceneManager_Internal_ActiveSceneChanged(previousActiveScene, newActiveScene);
}

MAKE_HOOK_MATCH(
    ObstacleController_ManualUpdate,
    &GlobalNamespace::ObstacleController::ManualUpdate,
    void,
    GlobalNamespace::ObstacleController* self
) {
    ObstacleController_ManualUpdate(self);
    if (!wallsOn) return;
    if (IsPaused()) return;

    auto wallTr = self->get_transform();
    auto bounds = self->get_bounds();
    auto size = bounds.get_size();

    auto& trail = wallTrails[self];
    auto now = std::chrono::steady_clock::now();
    trail.lastTick = now;
    trail.history.push_back({now, wallTr->TransformPoint(bounds.get_center()), wallTr->get_rotation()});
    TrimHistory(trail.history, now, WALL_LATENCY_MS);

    if (trail.ghosts.empty()) {
        auto shader = UnityEngine::Shader::Find(StringW("Sprites/Default"));
        for (int i = 0; i < WALL_ECHO_COUNT; i++) {
            auto parent = UnityEngine::GameObject::New_ctor(StringW("MindCumWallEcho"));
            auto mat = UnityEngine::Material::New_ctor(shader);
            for (int e = 0; e < 12; e++) {
                auto bar = UnityEngine::GameObject::CreatePrimitive(UnityEngine::PrimitiveType::Cube);
                if (auto col = bar->GetComponent<UnityEngine::Collider*>()) {
                    UnityEngine::Object::Destroy(col);
                }
                bar->GetComponent<UnityEngine::Renderer*>()->set_material(mat);
                bar->get_transform()->SetParent(parent->get_transform(), false);
            }
            trail.ghosts.push_back(parent);
            trail.materials.push_back(mat);
        }
    }

    float t = std::chrono::duration<float>(now - startTime).count();
    float half[3] = {size.x * 0.5f, size.y * 0.5f, size.z * 0.5f};
    constexpr float THICK = 0.025f;

    for (int i = 0; i < WALL_ECHO_COUNT; i++) {
        auto* go = trail.ghosts[i];
        if (!go) continue;
        float frac = static_cast<float>(i + 1) / static_cast<float>(WALL_ECHO_COUNT);
        const auto& sample = Delayed(trail.history, frac);

        go->SetActive(true);
        auto tr = go->get_transform();
        float swirl = t * 4.0f - frac * 5.0f;
        tr->set_position(UnityEngine::Vector3::op_Addition(sample.position, UnityEngine::Vector3{
            std::cos(swirl) * 0.08f * frac,
            std::sin(swirl) * 0.08f * frac,
            0.0f
        }));
        tr->set_rotation(sample.rotation);

        // 4 edges along each of the 3 axes. Resized every frame because walls are reused.
        for (int e = 0; e < 12; e++) {
            int axis = e / 4;
            int u = (axis + 1) % 3, v = (axis + 2) % 3;
            float pos[3] = {0.0f, 0.0f, 0.0f};
            float scale[3] = {THICK, THICK, THICK};
            pos[u] = (e & 1) ? half[u] : -half[u];
            pos[v] = (e & 2) ? half[v] : -half[v];
            scale[axis] = half[axis] * 2.0f;
            auto bar = tr->GetChild(e);
            bar->set_localPosition({pos[0], pos[1], pos[2]});
            bar->set_localScale({scale[0], scale[1], scale[2]});
        }

        UnityEngine::Color rgb = Rainbow(t * 0.4f + frac * 0.8f + lightHue, 0.95f);
        trail.materials[i]->set_color({rgb.r, rgb.g, rgb.b, WALL_ALPHA * (1.0f - frac * 0.6f)});
    }
}

MAKE_HOOK_MATCH(
    VRController_Update,
    &GlobalNamespace::VRController::Update,
    void,
    GlobalNamespace::VRController* self
) {
    VRController_Update(self);
    if (self->get_node() == UnityEngine::XR::XRNode::LeftHand) {
        UpdateFrameState();

    }
}

MAKE_HOOK_MATCH(
    Saber_ManualUpdate,
    &GlobalNamespace::Saber::ManualUpdate,
    void,
    GlobalNamespace::Saber* self
) {
    Saber_ManualUpdate(self);
    if (!self->get_isActiveAndEnabled()) return;
    if (IsPaused()) {
        UpdateFrameState(); // hides everything while paused
        return;
    }

    auto bottom = self->get_saberBladeBottomPos();
    auto top = self->get_saberBladeTopPos();

    auto& trail = saberTrails[self];
    auto now = std::chrono::steady_clock::now();
    trail.lastTick = now;
    if (!sabersOn) {
        UpdateFrameState(); // veils still need the gameplay check
        return;
    }
    trail.history.push_back({now, bottom, top});

    TrimHistory(trail.history, now, SABER_LATENCY_MS);

    EnsureSaberGhosts(trail);
    SetTrailVisible(trail, true);

    float elapsedSec = std::chrono::duration<float>(now - startTime).count();
    float handOffset = (self->get_saberType() == GlobalNamespace::SaberType::SaberA) ? 0.0f : 0.5f;

    for (int i = 0; i < SABER_ECHO_COUNT; i++) {
        if (i >= static_cast<int>(trail.ghosts.size()) || !trail.ghosts[i]) continue;

        float frac = static_cast<float>(i + 1) / static_cast<float>(SABER_ECHO_COUNT);
        const auto& sample = Delayed(trail.history, frac);
        UnityEngine::Vector3 dir = UnityEngine::Vector3::op_Subtraction(sample.topPos, sample.bottomPos);
        float length = dir.get_magnitude();
        if (length < 0.001f) continue;

        UnityEngine::Vector3 mid = UnityEngine::Vector3::op_Multiply(
            UnityEngine::Vector3::op_Addition(sample.bottomPos, sample.topPos),
            0.5f
        );

        // Corkscrew: older echoes drift further from the real saber, even when you hold still
        float swirlAngle = elapsedSec * 5.0f - frac * 9.0f + handOffset * TWO_PI;
        mid = UnityEngine::Vector3::op_Addition(mid, UnityEngine::Vector3{
            std::cos(swirlAngle) * SWIRL * frac,
            std::sin(swirlAngle) * SWIRL * frac,
            0.0f
        });

        float pulse = 0.022f + 0.014f * std::sin(elapsedSec * 6.0f - frac * 5.0f);
        UnityEngine::Quaternion lookRot = UnityEngine::Quaternion::LookRotation(dir);
        UnityEngine::Quaternion tilt90 = UnityEngine::Quaternion::Euler(90.0f, 0.0f, 0.0f);

        auto ghostTr = trail.ghosts[i]->get_transform();
        ghostTr->set_position(mid);
        ghostTr->set_rotation(UnityEngine::Quaternion::op_Multiply(lookRot, tilt90));
        ghostTr->set_localScale({pulse, length * 0.5f, pulse});

        if (trail.materials[i]) {
            UnityEngine::Color rgb = Rainbow(elapsedSec * 0.45f + handOffset + frac * 0.85f, 0.95f);
            float alpha = 0.65f * (1.0f - frac * 0.85f);
            trail.materials[i]->set_color({rgb.r, rgb.g, rgb.b, alpha});
        }
    }

    UpdateFrameState();
}

// ---- Settings file ----
struct FloatSetting { const char* key; const char* label; float* value; float step, min, max; };
struct BoolSetting { const char* key; const char* label; bool* value; };

static const FloatSetting floatSettings[] = {
    {"VEIL_ALPHA", "Veil strength", &VEIL_ALPHA, 0.02f, 0.0f, 1.0f},
    {"INNER_DEG", "Veil inner edge", &INNER_DEG, 2.0f, 20.0f, 60.0f},
    {"OUTER_DEG", "Veil outer edge", &OUTER_DEG, 2.0f, 62.0f, 100.0f},
    {"WARP_DEG", "Veil melting", &WARP_DEG, 1.0f, 0.0f, 25.0f},
    {"HUE_SPEED", "Color speed", &HUE_SPEED, 0.05f, 0.0f, 1.0f},
    {"DRIFT", "Veil drift", &DRIFT, 0.02f, 0.0f, 0.5f},
    {"LIGHT_GLOW", "Light pulse", &LIGHT_GLOW, 0.1f, 0.0f, 1.5f},
    {"HEAD_LATENCY_MS", "Veil delay (ms)", &HEAD_LATENCY_MS, 20.0f, 40.0f, 800.0f},
    {"SABER_LATENCY_MS", "Saber delay (ms)", &SABER_LATENCY_MS, 20.0f, 40.0f, 800.0f},
    {"SWIRL", "Saber swirl", &SWIRL, 0.01f, 0.0f, 0.3f},
    {"NOTE_ALPHA", "Note strength", &NOTE_ALPHA, 0.02f, 0.0f, 0.8f},
    {"NOTE_SWIRL", "Note swirl", &NOTE_SWIRL, 0.02f, 0.0f, 0.6f},
    {"NOTE_LATENCY_MS", "Note delay (ms)", &NOTE_LATENCY_MS, 20.0f, 40.0f, 500.0f},
    {"WALL_ALPHA", "Wall strength", &WALL_ALPHA, 0.05f, 0.0f, 1.0f},
    {"WALL_LATENCY_MS", "Wall delay (ms)", &WALL_LATENCY_MS, 20.0f, 40.0f, 600.0f},
    {"TRACK_ALPHA", "Ring strength", &TRACK_ALPHA, 0.05f, 0.0f, 1.0f},
    {"TRACK_LATENCY_MS", "Ring delay (ms)", &TRACK_LATENCY_MS, 50.0f, 50.0f, 1000.0f},
};

static const BoolSetting boolSettings[] = {
    {"veilsOn", "Veils", &veilsOn},
    {"sabersOn", "Saber trails", &sabersOn},
    {"notesOn", "Note trails", &notesOn},
    {"wallsOn", "Wall trails", &wallsOn},
    {"ringsOn", "Ring trails", &ringsOn},
};

static const char* SETTINGS_PATH = "/sdcard/ModData/com.beatgames.beatsaber/Configs/MindCum.txt";

// One "name value" pair per line
static void SaveSettings() {
    std::ofstream file(SETTINGS_PATH);
    for (auto& s : floatSettings) file << s.key << ' ' << *s.value << '\n';
    for (auto& s : boolSettings) file << s.key << ' ' << *s.value << '\n';
}

static void LoadSettings() {
    std::ifstream file(SETTINGS_PATH);
    std::string key;
    float value;
    while (file >> key >> value) {
        for (auto& s : floatSettings) if (key == s.key) *s.value = std::fmin(s.max, std::fmax(s.min, value));
        for (auto& s : boolSettings) if (key == s.key) *s.value = value != 0.0f;
    }
}

static void SettingsDidActivate(HMUI::ViewController* self, bool firstActivation, bool, bool) {
    if (!firstActivation) return; // the menu only needs building once

    auto container = BSML::Lite::CreateScrollableSettingsContainer(self->get_transform());
    for (auto& s : boolSettings) {
        bool* target = s.value;
        BSML::Lite::CreateToggle(container->get_transform(), s.label, *target, [target](bool v) {
            *target = v;
            SaveSettings();
        });
    }
    for (auto& s : floatSettings) {
        float* target = s.value;
        BSML::Lite::CreateSliderSetting(container->get_transform(), s.label, s.step, *target, s.min, s.max, [target](float v) {
            *target = v;
            SaveSettings();
        });
    }
}

extern "C" __attribute__((visibility("default"))) void setup(CModInfo* info) {
    *info = modInfo.to_c();
    Paper::Logger::RegisterFileContextId("MindCum");
    Logger.info("MindCum setup complete!");
}

extern "C" __attribute__((visibility("default"))) void load() {
    LoadSettings();
    BSML::Init();
    BSML::Register::RegisterSettingsMenu("MindCum", SettingsDidActivate, false);
    Logger.info("Installing MindCum hooks");
    INSTALL_HOOK(Logger, SceneManager_Internal_ActiveSceneChanged);
    INSTALL_HOOK(Logger, VRController_Update);
    INSTALL_HOOK(Logger, ObstacleController_ManualUpdate);
    INSTALL_HOOK(Logger, TrackLaneRing_LateUpdateRing);
    INSTALL_HOOK(Logger, LightWithIdManager_SetColorForId);
    INSTALL_HOOK(Logger, NoteController_ManualUpdate);
    INSTALL_HOOK(Logger, Saber_ManualUpdate);
}