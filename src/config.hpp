#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>

// Minimum Reborn: shared, cached state.
//
// The mod hooks functions that run thousands of times per frame (CCSprite::draw and
// CCParticleSystemQuad::draw). Mod::getSettingValue does a string-keyed lookup and may
// touch the setting store, so the hooks never read settings directly: they read this
// plain snapshot. It is refreshed on load, about twice a second from the
// CCDirector::drawScene hook, and immediately when any setting changes on the Geode
// settings page (installSettingListener() in config.cpp).
//
// All writes happen on the main thread. The counters are atomics only so that a stray
// log/read path can never observe a torn value.

namespace reborn {

    enum class Profile : std::uint8_t { Custom = 0, Default, Balanced, Performance, Extreme };

    enum class Corner : std::uint8_t { TopLeft = 0, TopRight, BottomLeft, BottomRight };

    // 0 = Normal, 1 = Above Normal, 2 = High (Windows only).
    enum class Priority : std::uint8_t { Normal = 0, AboveNormal = 1, High = 2 };

    // How far outside the viewport an object has to be before its draw is skipped.
    // Conservative uses a generous margin, Aggressive a small one. Off disables the test.
    enum class CullMode : std::uint8_t { Off = 0, Conservative, Aggressive };

    // Player-requested render backend (the `force-backend` setting). This is a *request
    // recorded for the next launch*, not a switch Minimum Reborn can flip: Geometry Dash
    // 2.2081 on Windows ships exactly one backend (OpenGL via GLFW/GLEW) — there is no
    // Vulkan or Direct3D 11 backend in the game to select. Vulkan/Direct3D 11 therefore
    // behave as Auto and are reported honestly (log + overlay), never claimed active.
    // The only way those APIs can appear under GD is an external opengl32.dll proxy
    // (e.g. ANGLE) placed next to the executable before launch, outside this mod.
    enum class ForceBackend : std::uint8_t { Auto = 0, OpenGL, Vulkan, Direct3D11 };

    // Backend actually detected at runtime, probed on the render thread inside the first
    // drawn frames. Only a live OpenGL context is positive proof; there is deliberately
    // no "Vulkan confirmed" state — module presence (vulkan-1.dll) proves nothing.
    // Unknown and NoGlContext both mean: GL-only features stay off (fail-open).
    enum class DetectedBackend : std::uint8_t { Unknown = 0, OpenGL, NoGlContext };

    struct Config {
        bool enabled = true;

        // Renderer mode. False = the game's draw path is taken unchanged for every node;
        // true = Minimum Reborn's draw path (fast-outs + culling) is active.
        bool rendererOptimized = true;

        // Rendering fast paths.
        bool spriteFastPath = true;      // skip draw() for sprites that cannot produce pixels
        // No-op setter guard (experimental, default OFF): CCNode setters return early
        // when the new value exactly equals the current field, for NON-sprite nodes
        // only (see the hook comment in rendering.cpp for why sprites/opacity/color are
        // excluded). NaN never compares equal, never skips.
        bool noopSetterGuard = false;
        bool skipIdleParticles = true;   // skip draw() for particle systems with no live particles
        bool cullOffscreenParticles = true;
        CullMode particleCull = CullMode::Conservative;
        // Matches mod.json's default ("Off", Balanced profile). The struct default is only
        // visible before the first refreshConfig(), but the three sources must agree.
        CullMode sceneCull = CullMode::Off;
        // Per-quad filtering inside CCSpriteBatchNode::draw, the path GD uses for level
        // objects. The batch keeps its single GL draw, blend state and atlas order, but
        // quads that cannot produce a pixel (zero area or fully off-screen) are left out of
        // the index list. Draw-only, fail-open; see rendering.cpp section 4.
        bool batchCulling = true;
        // Custom-shader extension to the batch filter: a batch's custom program is filtered
        // only when its vertex stage is byte-identical to the stock PositionTextureColor
        // program's vertex stage (the shape of fragment-only effects). Anything else draws
        // untouched. Win64-only; on other targets only the stock program is filtered.
        bool customShaderFilter = true;
        // GPU per-quad batch filter (experimental, opt-in, Windows only): the same scan the
        // CPU filter performs, run as a GL 4.3 compute shader over the atlas vertex VBO, with
        // the result submitted through glDrawElementsIndirect. Only batches larger than 1024
        // quads use it; anything GL < 4.3 or any failure falls back to the CPU filter.
        bool gpuBatchCull = false;
        // Compact-upload batch draw (Windows, opt-in, off by default like the GPU filter):
        // instead of uploading the whole atlas vertex buffer, only the kept quads are
        // copied into a mod-owned staging buffer and uploaded. Gated further on atlas
        // dirty + kept<=50% + >=32 culled quads (see rendering.cpp); any doubt falls back
        // to the existing filtered draw. Off until measured on a dense level.
        bool compactBatchUpload = false;
        // ShaderLayer render-target cap (experimental, opt-in, off by default): after the
        // game's own setupShader runs, replace its render texture with one scaled by
        // shaderRtScale (uniformly, aspect preserved). Shader effects then shade fewer
        // fragments - the dominant cost of shader-heavy levels. Post-process looks
        // blurrier; pixelate/split-screen visuals are unverified. Never profile-owned
        // (a visual/hardware choice, like forceBackend). Gameplay scenes only.
        bool shaderRtCap = false;
        double shaderRtScale = 0.5;
        // Requested render backend (see ForceBackend). Never profile-owned: a profile must
        // not silently override a hardware/game choice, and it only applies at restart.
        ForceBackend forceBackend = ForceBackend::Auto;
        // Full suppression of off-screen particle simulation: update() is skipped for
        // systems whose live particles are fully outside the expanded view. Opt-in.
        bool particleSuppression = false;
        // Diagnostic: per-frame program-bind accounting, flushed to the log every 5 s.
        // Zero behavior change; counts and logs only.
        bool shaderTrace = false;
        // GPU frame-time via GL_TIME_ELAPSED. Measurement only; never touches GL state.
        bool gpuFrameTime = true;
        double particleCullMargin = 128.0;   // world units kept around the viewport (matches marginFor Conservative)
        double sceneCullMargin = 160.0;      // matches marginFor Conservative
        bool capParticles = true;
        bool adaptiveCap = false;        // lowers the cap while drawn frames stay slow
        unsigned int particleCap = 128;
        unsigned int spawnBudget = 0;    // particle systems per frame that get a full pool; 0 = off

        // Editor-only culling. Applies the same draw-only visibility tests while the level
        // editor is open, independently of the gameplay scene/particle settings. Object data,
        // selection, serialization and editing callbacks are never touched.
        bool editorCulling = true;
        CullMode editorCull = CullMode::Conservative;
        double editorCullMargin = 160.0;

        // No Additional Input Delay: moves every piece of mod bookkeeping out of the part of
        // the frame that runs before the game's scheduler update and scene draw. The mod then
        // executes no instrumentation, statistics or Win32 probe before the game processes
        // input and simulation. It does not change the game's input code, timing or FPS cap.
        bool noInputDelay = true;

        // Low latency: drain the GPU queue once the frame has been submitted, so the driver
        // cannot hold several frames in flight ahead of the display. This is the approach the
        // original Minimum takes (its own `low-latency` setting, MIT, same author); it is
        // reimplemented here rather than copied. It lowers input-to-screen delay at the cost
        // of frame rate, so it is opt-in and off by default.
        bool lowLatency = false;

        // Render gate. Off by default. Draws at a fixed rate while the scheduler keeps
        // running at the game's normal rate (or 20 fps while the window is unfocused).
        bool renderGate = false;
        double renderGateFps = 60.0;
        // Default false everywhere (mod.json, struct, reset, profiles): drawing at
        // Background FPS while unfocused causes a visible hitch on refocus that reads
        // exactly like the lag spikes users report. Opt in explicitly if wanted.
        bool backgroundThrottle = false;
        double backgroundFps = 20.0;

        // Monitor.
        bool showOverlay = true;
        bool overlayDetailed = false;
        Corner overlayCorner = Corner::TopRight;
        float overlayScale = 0.5f;
        std::uint8_t overlayOpacity = 200;
        double targetFps = 60.0;

        // System (Windows).
        bool timerResolution = true;
        bool disablePowerThrottling = true;
        Priority priority = Priority::Normal;

        Profile profile = Profile::Balanced;
    };

    // Proof-of-work counters. Monotonic; the overlay shows deltas per second plus totals.
    struct Counters {
        std::atomic<std::uint64_t> invisibleSpriteDrawsSkipped{0};
        std::atomic<std::uint64_t> invisibleParticleDrawsSkipped{0};
        std::atomic<std::uint64_t> idleParticleDrawsSkipped{0};
        std::atomic<std::uint64_t> offscreenParticleDrawsSkipped{0};
        std::atomic<std::uint64_t> particlePoolsCapped{0};
        std::atomic<std::uint64_t> particleSystemsCreated{0};
        std::atomic<std::uint64_t> framesDrawn{0};
        std::atomic<std::uint64_t> framesLogicOnly{0};
        std::atomic<std::uint64_t> schedulerUpdates{0};

        // Scene visibility culling. "Examined" counts viewport tests actually performed,
        // "culled" counts tests that returned "skip this draw".
        std::atomic<std::uint64_t> sceneSpritesExamined{0};
        std::atomic<std::uint64_t> sceneSpriteDrawsSkipped{0};
        std::atomic<std::uint64_t> particleSystemsExamined{0};

        // Batch-node telemetry. GD renders level objects through CCSpriteBatchNode, so these
        // counts show how much of the scene actually reaches the per-sprite hook. batchCulls
        // counts batches where the per-quad filter removed at least one quad;
        // batchQuadsCulled counts the individual quads left out of those draws.
        std::atomic<std::uint64_t> batchDraws{0};
        std::atomic<std::uint64_t> batchQuads{0};
        std::atomic<std::uint64_t> emptyBatchDrawsSkipped{0};
        std::atomic<std::uint64_t> batchCulls{0};
        std::atomic<std::uint64_t> batchFullyCulled{0};
        std::atomic<std::uint64_t> batchScans{0};
        std::atomic<std::uint64_t> batchQuadsCulled{0};
        // Why-rejected funnel for the batch filter. Before v2.5.0 every eligibility gate
        // fell through to the original draw with no trace, so "optimization does nothing"
        // was undiagnosable: batchScans==0 could mean the filter is off, or one gate
        // rejects every batch. These counters name the gate. batchScansNoCull counts
        // scans that ran but removed nothing (kept>=total, incl. projection rejects).
        std::atomic<std::uint64_t> batchIneligibleTooLarge{0};
        std::atomic<std::uint64_t> batchIneligibleCapacity{0};
        std::atomic<std::uint64_t> batchIneligibleNoAtlasData{0};
        std::atomic<std::uint64_t> batchIneligibleVbo{0};
        std::atomic<std::uint64_t> batchIneligibleManualSort{0};
        std::atomic<std::uint64_t> batchIneligibleGrid{0};
        std::atomic<std::uint64_t> batchIneligibleProgram{0};
        std::atomic<std::uint64_t> batchIneligibleBudget{0};
        std::atomic<std::uint64_t> batchIneligibleBackend{0};
        std::atomic<std::uint64_t> batchSegmentedDraws{0};
        std::atomic<std::uint64_t> batchTierUnverified{0};
        std::atomic<std::uint64_t> batchPartialUploads{0};
        std::atomic<std::uint64_t> batchPartialBytesSaved{0};
        std::atomic<std::uint64_t> batchRegrownRejected{0};
        std::atomic<std::uint64_t> batchProjectionRejected{0};
        std::atomic<std::uint64_t> batchScansNoCull{0};
        // Compact-upload path (compact-batch-upload): submitted draws, kept quads,
        // estimated bus bytes saved vs the full-atlas upload, and gate fallbacks.
        std::atomic<std::uint64_t> batchCompactDraws{0};
        std::atomic<std::uint64_t> batchCompactQuads{0};
        std::atomic<std::uint64_t> batchCompactBytesSaved{0};
        std::atomic<std::uint64_t> batchCompactFallbacks{0};
        // Batch draws the backend gate turned away from GL submission (see
        // glFeaturesAllowed). Nonzero while the game backend is not confirmed OpenGL.
        std::atomic<std::uint64_t> backendBlocked{0};
        // Frames whose viewport snapshot was unusable (director null or non-finite
        // visible size): every visibility test answers "draw" on those frames.
        std::atomic<std::uint64_t> viewInvalidFrames{0};
        // No-op setter guard skips (see Config::noopSetterGuard).
        std::atomic<std::uint64_t> noopSettersSkipped{0};
        // Particle suppression (particle-suppression) reports through these, as does the
        // diagnostic shader-trace bind accounting.
        std::atomic<std::uint64_t> particleSimsSuppressed{0};
        std::atomic<std::uint64_t> shaderTraceBinds{0};
        std::atomic<std::uint64_t> shaderTraceRedundant{0};
        std::atomic<float> gpuFrameMs{0.f};

        // Editor-only culling. Kept apart from the gameplay counters so a claim about editor
        // behavior can be checked on its own.
        std::atomic<std::uint64_t> editorSpritesExamined{0};
        std::atomic<std::uint64_t> editorSpriteDrawsSkipped{0};
        std::atomic<std::uint64_t> editorParticlesExamined{0};
        std::atomic<std::uint64_t> editorParticleDrawsSkipped{0};
        std::atomic<std::uint64_t> deferredBookkeeping{0};
        std::atomic<std::uint64_t> lowLatencyDrains{0};

        std::atomic<std::uint32_t> fps{0};        // drawn frames per second, wall clock
        std::atomic<std::uint32_t> logicFps{0};   // scheduler updates per second
        std::atomic<std::uint8_t> bottleneck{0};  // Bottleneck enum below
        std::atomic<bool> throttled{false};

        // Deltas for the last measurement window (0.5 s), filled by the frame hook.
        std::atomic<std::uint32_t> spriteSkipsPerSec{0};
        std::atomic<std::uint32_t> particleSkipsPerSec{0};
        std::atomic<std::uint32_t> logicOnlyPerSec{0};
        std::atomic<std::uint32_t> cappedPerSec{0};
        std::atomic<std::uint32_t> sceneCulledPerSec{0};
        std::atomic<std::uint32_t> sceneExaminedPerSec{0};
        std::atomic<std::uint32_t> particleExaminedPerSec{0};
        std::atomic<std::uint32_t> editorCulledPerSec{0};
        std::atomic<std::uint32_t> editorExaminedPerSec{0};
        std::atomic<std::uint32_t> batchCullsPerSec{0};
        std::atomic<std::uint32_t> batchScansPerSec{0};
        std::atomic<std::uint32_t> batchQuadsCulledPerSec{0};
        std::atomic<std::uint32_t> noopSettersPerSec{0};
        std::atomic<std::uint32_t> capStep{0};   // 0 = configured cap, >0 = adaptive cap in effect
    };

    // 0 = unknown, 1 = main-thread/draw bound hint, 2 = GPU or outside-draw hint.
    enum class Bottleneck : std::uint8_t { Unknown = 0, DrawBound = 1, GpuOrOther = 2 };

    Config const& config();
    Counters& counters();

    // Display name of a profile (for logs). "Custom" for Profile::Custom.
    char const* profileNameForLog(Profile profile);

    void refreshConfig();
    void refreshConfigIfDue(std::chrono::steady_clock::time_point now);

    // Writes every setting back to its documented default (profile Balanced), then refreshes.
    void resetToDefaults();

    // Windows only; no-op elsewhere. Cheap when nothing changed.
    void applySystemTuning();

    // Undoes every Windows system-tuning change this process applied (timer resolution,
    // power-throttling opt-out, priority). Geode 5.11.2 exposes no mod-unload lifecycle
    // hook this mod can use, so on Geode-level disable/unload the tuning otherwise leaks
    // until process exit; this exists so a future hook (or an explicit call) can undo it.
    void shutdownSystemTuning();

    // Registers the setting-change listener (once, from $on_mod(Loaded), before the first
    // refresh): editing a profile-owned setting flips the profile to Custom and refreshes
    // the snapshot immediately, so edits (a) take effect at once and (b) survive restart
    // instead of being overwritten by the next profile apply. Idempotent.
    void installSettingListener();

    // Windows only: true unless the game window is positively known to be in the background.
    // Polls at most every 250 ms; needs two unfocused polls in a row.
    bool processHasForeground(std::chrono::steady_clock::time_point now);

    // Last focus answer without performing a Win32 probe. Used when the input-delay setting
    // defers the probe to after the scene has been drawn.
    bool cachedForeground();

    // Adaptive particle cap (opt-in). Called about twice a second with the average frame time
    // of drawn frames. Lowers the cap in steps while frames stay slow, relaxes back towards
    // the configured cap when they recover. Never touches physics, timing or input.
    void noteFrameHealth(double avgFrameMs, double targetFps, bool inLevel);

    // True while drawing is being limited because the window is not focused.
    bool backgroundThrottled(std::chrono::steady_clock::time_point now);

    // --- Render backend detection (see ForceBackend / DetectedBackend) ---
    // Probe state lives outside Config: refreshConfig() replaces the whole struct, which
    // would wipe a latch stored inside it.
    DetectedBackend detectedBackend();
    // True only when a live OpenGL context has been positively confirmed on Windows
    // (or unconditionally on non-Windows builds, where the setting does not exist and
    // the historical GL assumption stands). Every raw-GL submission in this mod (batch
    // filter draw, GPU compute cull, GPU timer, glFinish, shader-source reads) must be
    // gated on this and fail open to the original draw when it is false. CPU-side
    // fast-outs (sprite/particle skips branching before draw) are backend-agnostic and
    // are NOT gated.
    bool glFeaturesAllowed();
    // Called once per drawn frame from renderFrameBegin(). Cheap no-op once latched.
    // Main/render thread only; must run with the game's GL context current.
    void probeBackendIfNeeded();
    char const* forceBackendName(ForceBackend backend);
    char const* detectedBackendName(DetectedBackend backend);
}
