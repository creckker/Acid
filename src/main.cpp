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
constexpr auto Logger = Paper::ConstLoggerContext("Acid");

using Clock = std::chrono::steady_clock;

struct BladeSample {
    Clock::time_point t;
    UnityEngine::Vector3 bottom, top;
};

struct PoseSample {
    Clock::time_point t;
    UnityEngine::Vector3 pos;
    UnityEngine::Quaternion rot;
};

// Tuned by feel on Quest 3. 280 is where the saber trail stops feeling
// like it's lagging behind the blade and starts feeling like a ghost.
static float SABER_LATENCY_MS = 280;
static constexpr int SABER_ECHO_COUNT = 14;
static float SABER_SWIRL = 0.06f;

// Veils: the soft color band around the edge of view. 240ms of head
// delay is enough that a quick turn smears the edge without the whole
// thing feeling drunk.
static float HEAD_LATENCY_MS = 240;
static constexpr int LAYER_COUNT = 6;
static constexpr int COLUMNS = 64;
static constexpr int ROWS = 9;
static float INNER_DEG = 34.0f;
static float OUTER_DEG = 78.0f;
static constexpr float VEIL_DISTANCE = 3.0f;
static float WARP_DEG = 7.0f;
static constexpr float MOVE_BOOST = 2.0f;
static float DRIFT = 0.12f;
static float HUE_SPEED = 0.15f;
static float VEIL_ALPHA = 0.38f;

// Notes are short and faint on purpose. Any longer and the echo of note N
// sits on top of note N+1 and you can't read the next one.
static float NOTE_LATENCY_MS = 160;
static constexpr int NOTE_ECHO_COUNT = 4;
static float NOTE_SWIRL = 0.25f;
static float NOTE_ALPHA = 0.18f;

// Walls are outlines only. A solid delayed copy hides notes behind it.
static float WALL_LATENCY_MS = 200;
static constexpr int WALL_ECHO_COUNT = 3;
static float WALL_ALPHA = 0.3f;

// Each ring has a bunch of meshes. 8 parts * 3 echoes = 24 ghosts per
// ring, and there are 4 rings, and they're all being rebuilt every frame.
// Cap it or the framerate tanks on the first big slide.
static float TRACK_LATENCY_MS = 350;
static constexpr int TRACK_ECHO_COUNT = 3;
static constexpr int TRACK_MAX_PARTS = 8;
static float TRACK_ALPHA = 0.35f;

// Light pulse. We only listen — overriding the light colors left the
// game's own lights stuck after a flash. So we read the alpha, track
// rising edges, and drive the veil brightness from that.
static float LIGHT_GLOW = 0.5f;
static constexpr float LIGHT_SQUEEZE = 6.0f;

static constexpr float TWO_PI = 6.2831853f;

static bool veilsOn = true;
static bool sabersOn = true;
static bool notesOn = true;
static bool wallsOn = true;
static bool ringsOn = true;

static auto startTime = Clock::now();

// ---- small utilities ----

static bool IsPaused() {
    return UnityEngine::Time::get_timeScale() < 0.01f;
}

static float nowSec() {
    return std::chrono::duration<float>(Clock::now() - startTime).count();
}

// Drop old samples but keep one just past the cutoff, otherwise the
// delayed lookup reads past the end when the history is short.
template <typename T>
static void trim(std::deque<T>& h, Clock::time_point now, int latMs) {
    while (h.size() > 1 &&
           std::chrono::duration_cast<std::chrono::milliseconds>(now - h[1].t).count() >= latMs) {
        h.pop_front();
    }
}

// frac 0 = newest, 1 = oldest
template <typename T>
static const T& delayed(const std::deque<T>& h, float frac) {
    size_t n = h.size() - 1;
    return h[n - static_cast<size_t>(n * frac)];
}

static UnityEngine::Color rainbow(float hue, float sat) {
    return UnityEngine::Color::HSVToRGB(std::fmod(hue, 1.0f), sat, 1.0f);
}

static void showAll(std::vector<UnityEngine::GameObject*>& gos, bool on) {
    for (auto* g : gos)
        if (g && g->get_activeSelf() != on) g->SetActive(on);
}

static void killAll(std::vector<UnityEngine::GameObject*>& gos) {
    for (auto* g : gos) if (g) UnityEngine::Object::Destroy(g);
    gos.clear();
}

static void killMats(std::vector<UnityEngine::Material*>& mats) {
    for (auto* m : mats) if (m) UnityEngine::Object::Destroy(m);
    mats.clear();
}

// ---- per-object trails ----

// Saber: capsule ghosts, repositioned to a delayed copy of the blade.
struct SaberTrail {
    std::deque<BladeSample> hist;
    std::vector<UnityEngine::GameObject*> ghosts;
    std::vector<UnityEngine::Material*> mats;
    Clock::time_point last{};
};

static std::unordered_map<void*, SaberTrail> saberTrails;

static void ensureSaberGhosts(SaberTrail& tr) {
    if (!tr.ghosts.empty()) {
        // Some objects can get destroyed out from under us on scene
        // change if the hook fires in a weird order. Rebuild if any is null.
        bool allGood = true;
        for (auto* g : tr.ghosts) if (!g) { allGood = false; break; }
        if (allGood) return;
    }
    tr.ghosts.clear();
    tr.mats.clear();

    auto shader = UnityEngine::Shader::Find(StringW("Sprites/Default"));

    for (int i = 0; i < SABER_ECHO_COUNT; i++) {
        auto cap = UnityEngine::GameObject::CreatePrimitive(UnityEngine::PrimitiveType::Capsule);
        cap->set_name(StringW("AcidSpectralEcho"));
        // Primitives come with a collider. It's a ghost, it doesn't need one.
        if (auto col = cap->GetComponent<UnityEngine::Collider*>())
            UnityEngine::Object::Destroy(col);

        UnityEngine::Material* mat = nullptr;
        if (auto r = cap->GetComponent<UnityEngine::Renderer*>()) {
            mat = UnityEngine::Material::New_ctor(shader);
            r->set_material(mat);
        }
        tr.ghosts.push_back(cap);
        tr.mats.push_back(mat);
    }
}

static void updateSaberTrail(SaberTrail& tr, float t, GlobalNamespace::SaberType type) {
    float hand = (type == GlobalNamespace::SaberType::SaberA) ? 0.0f : 0.5f;

    for (int i = 0; i < SABER_ECHO_COUNT; i++) {
        if (i >= (int)tr.ghosts.size() || !tr.ghosts[i]) continue;

        float frac = (i + 1) / (float)SABER_ECHO_COUNT;
        const auto& s = delayed(tr.hist, frac);

        auto dir = UnityEngine::Vector3::op_Subtraction(s.top, s.bottom);
        float len = dir.get_magnitude();
        if (len < 0.001f) continue;

        auto mid = UnityEngine::Vector3::op_Multiply(
            UnityEngine::Vector3::op_Addition(s.bottom, s.top), 0.5f);

        // Corkscrew. Older echoes spiral further out from the real blade
        // even when you hold still, so the trail has motion instead of
        // just being a frozen copy.
        float sw = t * 5.0f - frac * 9.0f + hand * TWO_PI;
        mid = UnityEngine::Vector3::op_Addition(mid, UnityEngine::Vector3{
            std::cos(sw) * SABER_SWIRL * frac,
            std::sin(sw) * SABER_SWIRL * frac,
            0.0f
        });

        // Capsule radius pulses slightly. Static radius looked like a
        // solid bar, pulsing reads as "energy".
        float r = 0.022f + 0.014f * std::sin(t * 6.0f - frac * 5.0f);

        auto look = UnityEngine::Quaternion::LookRotation(dir);
        auto tilt = UnityEngine::Quaternion::Euler(90.0f, 0.0f, 0.0f);

        auto gt = tr.ghosts[i]->get_transform();
        gt->set_position(mid);
        gt->set_rotation(UnityEngine::Quaternion::op_Multiply(look, tilt));
        gt->set_localScale({r, len * 0.5f, r});

        if (tr.mats[i]) {
            auto c = rainbow(t * 0.45f + hand + frac * 0.85f, 0.95f);
            tr.mats[i]->set_color({c.r, c.g, c.b, 0.65f * (1.0f - frac * 0.85f)});
        }
    }
}

// Notes: pooled by the game, which is the whole problem. The same
// NoteController object is reused for different notes, so if we keep its
// history across reuse the echo jumps across the track. We clear the
// history when the controller stops getting ticked for 35ms.
struct NoteTrail {
    std::deque<PoseSample> hist;
    std::vector<UnityEngine::GameObject*> ghosts;
    std::vector<UnityEngine::Material*> mats;
    Clock::time_point last{};
};

static std::unordered_map<void*, NoteTrail> noteTrails;

static void hideStaleNotes(Clock::time_point now) {
    bool paused = IsPaused();
    for (auto& [k, tr] : noteTrails) {
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - tr.last).count();
        if (!paused && ms <= 35) continue;
        showAll(tr.ghosts, false);
        tr.hist.clear();
    }
}

// Walls: outline-only echoes. 12 cube bars per ghost, one per box edge.
struct WallTrail {
    std::deque<PoseSample> hist;
    std::vector<UnityEngine::GameObject*> ghosts;
    std::vector<UnityEngine::Material*> mats;
    Clock::time_point last{};
};

static std::unordered_map<void*, WallTrail> wallTrails;

static void hideStaleWalls(Clock::time_point now) {
    bool paused = IsPaused();
    for (auto& [k, tr] : wallTrails) {
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - tr.last).count();
        if (!paused && ms <= 35) continue;
        showAll(tr.ghosts, false);
        tr.hist.clear();
    }
}

// ---- ring trails ----

struct RingPart {
    UnityEngine::Transform* src;
    std::vector<UnityEngine::GameObject*> ghosts;
    std::vector<UnityEngine::Material*> mats;
};

struct TrackTrail {
    std::deque<PoseSample> hist;
    std::vector<RingPart> parts;
    bool built = false;
};

static std::unordered_map<void*, TrackTrail> trackTrails;

static void buildTrackGhosts(TrackTrail& tr, GlobalNamespace::TrackLaneRing* ring) {
    tr.built = true;
    auto shader = UnityEngine::Shader::Find(StringW("Sprites/Default"));
    auto filters = ring->GetComponentsInChildren<UnityEngine::MeshFilter*>();
    for (auto f : filters) {
        if ((int)tr.parts.size() >= TRACK_MAX_PARTS) break;
        RingPart p;
        p.src = f->get_transform();
        for (int i = 0; i < TRACK_ECHO_COUNT; i++) {
            auto g = UnityEngine::GameObject::New_ctor(StringW("AcidRingEcho"));
            auto m = UnityEngine::Material::New_ctor(shader);
            g->AddComponent<UnityEngine::MeshFilter*>()->set_sharedMesh(f->get_sharedMesh());
            g->AddComponent<UnityEngine::MeshRenderer*>()->set_material(m);
            g->get_transform()->set_localScale(p.src->get_lossyScale());
            g->SetActive(false);
            p.ghosts.push_back(g);
            p.mats.push_back(m);
        }
        tr.parts.push_back(p);
    }
}

// ---- head veils ----

static float wobble(float t, float seed) {
    return (std::sin(t * 0.73f + seed)
          + 0.6f * std::sin(t * 1.17f + seed * 2.3f)
          + 0.35f * std::sin(t * 1.91f + seed * 4.1f)) / 1.95f;
}

static float melt(float angle, float t, float seed) {
    float b = 0.0f;
    for (int k = 2; k <= 5; k++) {
        b += std::sin(k * angle + 4.0f * wobble(t * 0.5f, seed + k))
           * wobble(t * 0.8f, seed + k * 3.0f) / (k * 0.5f);
    }
    return b;
}

struct HeadVeils {
    std::deque<PoseSample> hist;
    std::vector<UnityEngine::GameObject*> veils;
    std::vector<UnityEngine::Material*> mats;
    std::vector<UnityEngine::Mesh*> meshes;
    Clock::time_point last{};
};

static HeadVeils headVeils;

static void killVeils() {
    killAll(headVeils.veils);
    killMats(headVeils.mats);
    for (auto* m : headVeils.meshes) if (m) UnityEngine::Object::Destroy(m);
    headVeils.meshes.clear();
}

static void ensureVeils() {
    if (!headVeils.veils.empty()) return;
    auto shader = UnityEngine::Shader::Find(StringW("Sprites/Default"));

    for (int i = 0; i < LAYER_COUNT; i++) {
        auto go = UnityEngine::GameObject::New_ctor(StringW("AcidVeil"));
        auto mesh = UnityEngine::Mesh::New_ctor();
        auto mat = UnityEngine::Material::New_ctor(shader);

        // Cylinder-ish mesh: COLUMNS+1 rings of ROWS verts each. We fill
        // verts later every frame; here we just build the index buffer.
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
        headVeils.mats.push_back(mat);
    }
}

// Light state. Shared between the SetColorForId hook and the veil update.
static std::unordered_map<int, float> lightLevels;
static float lightTarget = 0.0f;
static float lightPulse = 0.0f;
static float lightHue = 0.0f;

// Big one. Called from the left-hand controller update and from saber
// update, so it has a 4ms guard — otherwise we'd be rebuilding 3500 verts
// twice a frame for no reason.
static void updateFrameState() {
    auto now = Clock::now();
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - headVeils.last).count();
    if (ms < 4) return;
    headVeils.last = now;

    hideStaleNotes(now);
    hideStaleWalls(now);

    lightPulse += (lightTarget - lightPulse) * 0.15f;
    lightTarget *= 0.93f;

    // A saber is "active" if its ManualUpdate ran in the last 35ms.
    // If no saber is active we're in a menu or paused, so hide the veils
    // and clear history. Otherwise when you unpause the veil snaps across
    // the room from the old head pose.
    bool anySaber = false;
    bool paused = IsPaused();
    for (auto& [k, tr] : saberTrails) {
        auto s = std::chrono::duration_cast<std::chrono::milliseconds>(now - tr.last).count();
        bool active = !paused && s <= 35;
        anySaber |= active;
        showAll(tr.ghosts, active);
        if (!active) tr.hist.clear();
    }

    if (!anySaber || !veilsOn) {
        showAll(headVeils.veils, false);
        if (!anySaber) headVeils.hist.clear();
        return;
    }

    auto cam = UnityEngine::Camera::get_main();
    if (!cam) return;

    auto ct = cam->get_transform();
    headVeils.hist.push_back({now, ct->get_position(), ct->get_rotation()});
    trim(headVeils.hist, now, HEAD_LATENCY_MS);

    ensureVeils();
    showAll(headVeils.veils, true);

    float t = nowSec();

    // Energy: how much the head moved during the delay window. 0 = still,
    // ~1 = a lot. Feeds into the melt amplitude so a quick turn smears the
    // edges harder.
    const UnityEngine::Vector3 ahead{0, 0, 1};
    const auto& old = headVeils.hist.front();
    const auto& neu = headVeils.hist.back();
    float turned = UnityEngine::Vector3::op_Subtraction(
        UnityEngine::Quaternion::op_Multiply(neu.rot, ahead),
        UnityEngine::Quaternion::op_Multiply(old.rot, ahead)).get_magnitude();
    float moved = UnityEngine::Vector3::op_Subtraction(neu.pos, old.pos).get_magnitude();
    static float energy = 0.0f;
    energy += (std::fmin(1.0f, (turned + moved) * 3.0f) - energy) * 0.08f;

    float warp = WARP_DEG * (1.0f + MOVE_BOOST * energy + lightPulse);

    // The per-layer work is expensive: 6 layers * 65 * 9 = 3510 verts,
    // plus colors. Keep this loop tight — no allocations in it.
    for (int i = 0; i < LAYER_COUNT; i++) {
        if (i >= (int)headVeils.veils.size() || !headVeils.veils[i]) continue;

        float frac = (i + 1) / (float)LAYER_COUNT;
        const auto& s = delayed(headVeils.hist, frac);
        float seed = i * 0.9f;

        // Layer position: delayed head pose + small drift so layers don't
        // all sit exactly on top of each other.
        UnityEngine::Vector3 off{
            DRIFT * frac * wobble(t * 0.9f, seed + 11.0f),
            DRIFT * frac * wobble(t * 0.9f, seed + 23.0f),
            0
        };
        auto vtr = headVeils.veils[i]->get_transform();
        vtr->set_position(UnityEngine::Vector3::op_Addition(
            s.pos, UnityEngine::Quaternion::op_Multiply(s.rot, off)));
        vtr->set_rotation(s.rot);

        ArrayW<UnityEngine::Vector3> verts((COLUMNS + 1) * ROWS);
        ArrayW<UnityEngine::Color> cols((COLUMNS + 1) * ROWS);

        float layerA = VEIL_ALPHA * (1.0f - frac * 0.7f) * (1.0f + LIGHT_GLOW * lightPulse);

        for (int c = 0; c <= COLUMNS; c++) {
            float angle = TWO_PI * c / COLUMNS;
            // Inner and outer radius both wobble with angle. Integer
            // multiples of angle keep the seam continuous at 0/2pi.
            float inner = INNER_DEG - LIGHT_SQUEEZE * lightPulse + warp * melt(angle, t, seed);
            float outer = OUTER_DEG + warp * melt(angle, t, seed + 31.0f);
            float swirl = 1.5f * wobble(t * 0.3f, seed);

            for (int r = 0; r < ROWS; r++) {
                float v = r / (float)(ROWS - 1); // 0 inner, 1 outer
                float theta = (inner + (outer - inner) * v) * TWO_PI / 360.0f;

                int k = c * ROWS + r;
                // Spherical shell, not a flat ring — this is what reaches
                // into peripheral vision instead of just sitting in front.
                verts[k] = {
                    VEIL_DISTANCE * std::sin(theta) * std::cos(angle),
                    VEIL_DISTANCE * std::sin(theta) * std::sin(angle),
                    VEIL_DISTANCE * std::cos(theta)
                };

                // Liquid bands. flow is a 2D sine over (angle, v) that
                // twists over time and with the layer seed.
                float flow = std::sin(3.0f * angle + 7.0f * v + swirl - t * 1.3f
                                    + 2.0f * wobble(t, seed));
                auto rgb = rainbow(2.0f + t * HUE_SPEED + 2.0f * c / COLUMNS
                                   + 0.6f * v + 0.18f * flow + frac * 0.4f + lightHue, 0.9f);
                // Fade both the inner and outer edges. Hard edges read as
                // a HUD element, which is not what we want.
                float edge = std::sin(v * TWO_PI * 0.5f);
                cols[k] = {rgb.r, rgb.g, rgb.b,
                           layerA * edge * edge * (0.7f + 0.3f * flow)};
            }
        }

        auto* mesh = headVeils.meshes[i];
        mesh->set_vertices(verts);
        mesh->set_colors(cols);
        mesh->RecalculateBounds();
    }
}

// ---- hooks ----

MAKE_HOOK_MATCH(
    NoteController_ManualUpdate,
    &GlobalNamespace::NoteController::ManualUpdate,
    void,
    GlobalNamespace::NoteController* self
) {
    NoteController_ManualUpdate(self);
    if (!notesOn || IsPaused()) return;

    // Borrow the game's mesh so bombs echo as bombs and blocks echo as
    // blocks. The game swaps this mesh when it reuses the controller, so
    // we have to re-copy it every frame.
    auto filter = self->GetComponentInChildren<UnityEngine::MeshFilter*>();
    if (!filter) return;
    auto meshTr = filter->get_transform();

    auto& tr = noteTrails[self];
    auto now = Clock::now();
    tr.last = now;
    tr.hist.push_back({now, meshTr->get_position(), meshTr->get_rotation()});
    trim(tr.hist, now, NOTE_LATENCY_MS);

    if (tr.ghosts.empty()) {
        auto shader = UnityEngine::Shader::Find(StringW("Sprites/Default"));
        for (int i = 0; i < NOTE_ECHO_COUNT; i++) {
            auto g = UnityEngine::GameObject::New_ctor(StringW("AcidNoteEcho"));
            auto m = UnityEngine::Material::New_ctor(shader);
            g->AddComponent<UnityEngine::MeshFilter*>();
            g->AddComponent<UnityEngine::MeshRenderer*>()->set_material(m);
            tr.ghosts.push_back(g);
            tr.mats.push_back(m);
        }
    }

    float t = nowSec();

    for (int i = 0; i < NOTE_ECHO_COUNT; i++) {
        auto* g = tr.ghosts[i];
        if (!g) continue;
        float frac = (i + 1) / (float)NOTE_ECHO_COUNT;
        const auto& s = delayed(tr.hist, frac);

        g->GetComponent<UnityEngine::MeshFilter*>()->set_sharedMesh(filter->get_sharedMesh());
        g->SetActive(true);

        float sw = t * 5.0f - frac * 6.0f;
        auto gt = g->get_transform();
        gt->set_position(UnityEngine::Vector3::op_Addition(s.pos, UnityEngine::Vector3{
            std::cos(sw) * NOTE_SWIRL * frac,
            std::sin(sw) * NOTE_SWIRL * frac,
            0
        }));
        gt->set_rotation(s.rot);
        gt->set_localScale(UnityEngine::Vector3::op_Multiply(meshTr->get_lossyScale(),
                                                             1.0f + 0.3f * frac));

        auto c = rainbow(t * 0.5f + frac * 0.8f + lightHue, 0.95f);
        tr.mats[i]->set_color({c.r, c.g, c.b, NOTE_ALPHA * (1.0f - frac * 0.7f)});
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
    // Do NOT override the color. Tried that — the game's own lights got
    // stuck after a flash. Just listen for rising alpha edges.
    LightWithIdManager_SetColorForId(self, lightId, color);

    float& last = lightLevels[lightId];
    float rise = color.a - last;
    last = color.a;
    if (rise > 0.05f) {
        lightTarget = std::fmin(1.0f, lightTarget + rise * 0.5f);
        lightHue = std::fmod(lightHue + rise * 0.04f, 1.0f);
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

    auto& tr = trackTrails[self];
    if (!tr.built) buildTrackGhosts(tr, self);

    auto root = self->get_transform();
    auto rp = root->get_position();
    auto rr = root->get_rotation();
    auto now = Clock::now();
    tr.hist.push_back({now, rp, rr});
    trim(tr.hist, now, TRACK_LATENCY_MS);

    float t = nowSec();
    auto unrot = UnityEngine::Quaternion::Inverse(rr);

    for (int i = 0; i < TRACK_ECHO_COUNT; i++) {
        float frac = (i + 1) / (float)TRACK_ECHO_COUNT;
        const auto& s = delayed(tr.hist, frac);

        // Only show an echo while the ring is actually moving. When a
        // ring is static, echoes just sit on top of the real ring and
        // look like z-fighting.
        bool moving = UnityEngine::Quaternion::Angle(rr, s.rot) > 0.5f
            || UnityEngine::Vector3::op_Subtraction(rp, s.pos).get_magnitude() > 0.05f;

        auto c = rainbow(t * 0.45f + frac * 0.85f, 0.95f);

        for (auto& p : tr.parts) {
            auto* g = p.ghosts[i];
            if (!g) continue;
            g->SetActive(moving);
            if (!moving) continue;

            // Each part sits at a fixed offset/rotation relative to the
            // ring root. Recompute that in the ring's local frame and
            // replay it on the delayed ring pose.
            auto off = UnityEngine::Quaternion::op_Multiply(unrot,
                UnityEngine::Vector3::op_Subtraction(p.src->get_position(), rp));
            auto turn = UnityEngine::Quaternion::op_Multiply(unrot, p.src->get_rotation());
            auto gt = g->get_transform();
            gt->set_position(UnityEngine::Vector3::op_Addition(s.pos,
                UnityEngine::Quaternion::op_Multiply(s.rot, off)));
            gt->set_rotation(UnityEngine::Quaternion::op_Multiply(s.rot, turn));
            p.mats[i]->set_color({c.r, c.g, c.b, TRACK_ALPHA * (1.0f - frac * 0.7f)});
        }
    }
}

MAKE_HOOK_MATCH(
    ObstacleController_ManualUpdate,
    &GlobalNamespace::ObstacleController::ManualUpdate,
    void,
    GlobalNamespace::ObstacleController* self
) {
    ObstacleController_ManualUpdate(self);
    if (!wallsOn || IsPaused()) return;

    auto wtr = self->get_transform();
    auto bounds = self->get_bounds();
    auto size = bounds.get_size();

    auto& tr = wallTrails[self];
    auto now = Clock::now();
    tr.last = now;
    tr.hist.push_back({now, wtr->TransformPoint(bounds.get_center()), wtr->get_rotation()});
    trim(tr.hist, now, WALL_LATENCY_MS);

    if (tr.ghosts.empty()) {
        auto shader = UnityEngine::Shader::Find(StringW("Sprites/Default"));
        for (int i = 0; i < WALL_ECHO_COUNT; i++) {
            auto parent = UnityEngine::GameObject::New_ctor(StringW("AcidWallEcho"));
            auto m = UnityEngine::Material::New_ctor(shader);
            // 12 cube bars, one per box edge. Parent is the wall ghost
            // transform; bars are parented so we only move the parent.
            for (int e = 0; e < 12; e++) {
                auto bar = UnityEngine::GameObject::CreatePrimitive(UnityEngine::PrimitiveType::Cube);
                if (auto col = bar->GetComponent<UnityEngine::Collider*>())
                    UnityEngine::Object::Destroy(col);
                bar->GetComponent<UnityEngine::Renderer*>()->set_material(m);
                bar->get_transform()->SetParent(parent->get_transform(), false);
            }
            tr.ghosts.push_back(parent);
            tr.mats.push_back(m);
        }
    }

    float t = nowSec();
    float half[3] = {size.x * 0.5f, size.y * 0.5f, size.z * 0.5f};
    constexpr float THICK = 0.025f;

    for (int i = 0; i < WALL_ECHO_COUNT; i++) {
        auto* g = tr.ghosts[i];
        if (!g) continue;
        float frac = (i + 1) / (float)WALL_ECHO_COUNT;
        const auto& s = delayed(tr.hist, frac);

        g->SetActive(true);
        auto gt = g->get_transform();
        float sw = t * 4.0f - frac * 5.0f;
        gt->set_position(UnityEngine::Vector3::op_Addition(s.pos, UnityEngine::Vector3{
            std::cos(sw) * 0.08f * frac,
            std::sin(sw) * 0.08f * frac,
            0
        }));
        gt->set_rotation(s.rot);

        // Rebuild the 12 edge bars every frame. Walls are pooled, so the
        // bounds change under us when the game reuses a controller.
        for (int e = 0; e < 12; e++) {
            int axis = e / 4;
            int u = (axis + 1) % 3, v = (axis + 2) % 3;
            float pos[3] = {0, 0, 0};
            float sc[3] = {THICK, THICK, THICK};
            pos[u] = (e & 1) ? half[u] : -half[u];
            pos[v] = (e & 2) ? half[v] : -half[v];
            sc[axis] = half[axis] * 2.0f;
            auto bar = gt->GetChild(e);
            bar->set_localPosition({pos[0], pos[1], pos[2]});
            bar->set_localScale({sc[0], sc[1], sc[2]});
        }

        auto c = rainbow(t * 0.4f + frac * 0.8f + lightHue, 0.95f);
        tr.mats[i]->set_color({c.r, c.g, c.b, WALL_ALPHA * (1.0f - frac * 0.6f)});
    }
}

MAKE_HOOK_MATCH(
    SceneManager_Internal_ActiveSceneChanged,
    &UnityEngine::SceneManagement::SceneManager::Internal_ActiveSceneChanged,
    void,
    UnityEngine::SceneManagement::Scene previousActiveScene,
    UnityEngine::SceneManagement::Scene newActiveScene
) {
    // Everything has to go on scene change. The game keeps Saber and
    // NoteController objects alive across scenes, and if we keep the
    // maps keyed by the old pointers we'll be writing into objects the
    // scene manager has already torn down.
    for (auto& [k, tr] : saberTrails) { killAll(tr.ghosts); killMats(tr.mats); }
    saberTrails.clear();

    for (auto& [k, tr] : trackTrails) {
        for (auto& p : tr.parts) { killAll(p.ghosts); killMats(p.mats); }
    }
    trackTrails.clear();

    for (auto& [k, tr] : noteTrails) { killAll(tr.ghosts); killMats(tr.mats); }
    noteTrails.clear();

    for (auto& [k, tr] : wallTrails) { killAll(tr.ghosts); killMats(tr.mats); }
    wallTrails.clear();

    lightLevels.clear();
    lightTarget = lightPulse = 0.0f;

    killVeils();
    headVeils.hist.clear();

    SceneManager_Internal_ActiveSceneChanged(previousActiveScene, newActiveScene);
}

MAKE_HOOK_MATCH(
    VRController_Update,
    &GlobalNamespace::VRController::Update,
    void,
    GlobalNamespace::VRController* self
) {
    VRController_Update(self);
    // Piggyback on the left-hand controller's update to drive the veil
    // update once per frame. Saber update also calls this, but the 4ms
    // guard inside updateFrameState dedupes.
    if (self->get_node() == UnityEngine::XR::XRNode::LeftHand)
        updateFrameState();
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
        updateFrameState(); // hides everything while paused
        return;
    }

    auto& tr = saberTrails[self];
    auto now = Clock::now();
    tr.last = now;
    if (!sabersOn) {
        updateFrameState(); // still need the gameplay check for veils
        return;
    }

    tr.hist.push_back({now, self->get_saberBladeBottomPos(), self->get_saberBladeTopPos()});
    trim(tr.hist, now, SABER_LATENCY_MS);

    ensureSaberGhosts(tr);
    showAll(tr.ghosts, true);

    updateSaberTrail(tr, nowSec(), self->get_saberType());
    updateFrameState();
}

// ---- settings ----

struct FloatSetting { const char* key; const char* label; float* value; float step, min, max; };
struct BoolSetting  { const char* key; const char* label; bool* value; };

static const FloatSetting floatSettings[] = {
    {"VEIL_ALPHA",       "Veil strength",    &VEIL_ALPHA,       0.02f, 0.0f,  1.0f},
    {"INNER_DEG",        "Veil inner edge",  &INNER_DEG,        2.0f,  20.0f, 60.0f},
    {"OUTER_DEG",        "Veil outer edge",  &OUTER_DEG,        2.0f,  62.0f, 100.0f},
    {"WARP_DEG",         "Veil melting",     &WARP_DEG,         1.0f,  0.0f,  25.0f},
    {"HUE_SPEED",        "Color speed",      &HUE_SPEED,        0.05f, 0.0f,  1.0f},
    {"DRIFT",            "Veil drift",       &DRIFT,            0.02f, 0.0f,  0.5f},
    {"LIGHT_GLOW",       "Light pulse",      &LIGHT_GLOW,       0.1f,  0.0f,  1.5f},
    {"HEAD_LATENCY_MS",  "Veil delay (ms)",  &HEAD_LATENCY_MS,  20.0f, 40.0f, 800.0f},
    {"SABER_LATENCY_MS", "Saber delay (ms)", &SABER_LATENCY_MS, 20.0f, 40.0f, 800.0f},
    {"SABER_SWIRL",      "Saber swirl",      &SABER_SWIRL,      0.01f, 0.0f,  0.3f},
    {"NOTE_ALPHA",       "Note strength",    &NOTE_ALPHA,       0.02f, 0.0f,  0.8f},
    {"NOTE_SWIRL",       "Note swirl",       &NOTE_SWIRL,       0.02f, 0.0f,  0.6f},
    {"NOTE_LATENCY_MS",  "Note delay (ms)",  &NOTE_LATENCY_MS,  20.0f, 40.0f, 500.0f},
    {"WALL_ALPHA",       "Wall strength",    &WALL_ALPHA,       0.05f, 0.0f,  1.0f},
    {"WALL_LATENCY_MS",  "Wall delay (ms)",  &WALL_LATENCY_MS,  20.0f, 40.0f, 600.0f},
    {"TRACK_ALPHA",      "Ring strength",    &TRACK_ALPHA,      0.05f, 0.0f,  1.0f},
    {"TRACK_LATENCY_MS", "Ring delay (ms)",  &TRACK_LATENCY_MS, 50.0f, 50.0f, 1000.0f},
};

static const BoolSetting boolSettings[] = {
    {"veilsOn",  "Veils",        &veilsOn},
    {"sabersOn", "Saber trails", &sabersOn},
    {"notesOn",  "Note trails",  &notesOn},
    {"wallsOn",  "Wall trails",  &wallsOn},
    {"ringsOn",  "Ring trails",  &ringsOn},
};

static const char* SETTINGS_PATH =
    "/sdcard/ModData/com.beatgames.beatsaber/Configs/Acid.txt";

static void saveSettings() {
    std::ofstream f(SETTINGS_PATH);
    if (!f) { Logger.warn("couldn't open settings for write"); return; }
    for (auto& s : floatSettings) f << s.key << ' ' << *s.value << '\n';
    for (auto& s : boolSettings)  f << s.key << ' ' << *s.value << '\n';
}

static void loadSettings() {
    std::ifstream f(SETTINGS_PATH);
    if (!f) return; // first run, defaults are fine
    std::string key;
    float v;
    while (f >> key >> v) {
        for (auto& s : floatSettings)
            if (key == s.key) *s.value = std::fmin(s.max, std::fmax(s.min, v));
        for (auto& s : boolSettings)
            if (key == s.key) *s.value = v != 0.0f;
    }
}

static void settingsDidActivate(HMUI::ViewController* self, bool first, bool, bool) {
    if (!first) return; // menu is built once and reused

    auto c = BSML::Lite::CreateScrollableSettingsContainer(self->get_transform());
    for (auto& s : boolSettings) {
        auto* tgt = s.value;
        BSML::Lite::CreateToggle(c->get_transform(), s.label, *tgt,
            [tgt](bool v) { *tgt = v; saveSettings(); });
    }
    for (auto& s : floatSettings) {
        auto* tgt = s.value;
        BSML::Lite::CreateSliderSetting(c->get_transform(), s.label, s.step,
            *tgt, s.min, s.max,
            [tgt](float v) { *tgt = v; saveSettings(); });
    }
}

extern "C" __attribute__((visibility("default"))) void setup(CModInfo* info) {
    *info = modInfo.to_c();
    Paper::Logger::RegisterFileContextId("Acid");
    Logger.info("Acid setup complete!");
}

extern "C" __attribute__((visibility("default"))) void load() {
    loadSettings();
    BSML::Init();
    BSML::Register::RegisterSettingsMenu("Acid", settingsDidActivate, false);
    Logger.info("Installing Acid hooks");
    INSTALL_HOOK(Logger, SceneManager_Internal_ActiveSceneChanged);
    INSTALL_HOOK(Logger, VRController_Update);
    INSTALL_HOOK(Logger, ObstacleController_ManualUpdate);
    INSTALL_HOOK(Logger, TrackLaneRing_LateUpdateRing);
    INSTALL_HOOK(Logger, LightWithIdManager_SetColorForId);
    INSTALL_HOOK(Logger, NoteController_ManualUpdate);
    INSTALL_HOOK(Logger, Saber_ManualUpdate);
}