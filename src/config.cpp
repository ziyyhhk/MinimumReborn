#include <Geode/Geode.hpp>
#include <algorithm>
#include <cstring>
#include "config.hpp"

#ifdef GEODE_IS_WINDOWS
#include <Windows.h>
#endif

using namespace geode::prelude;

// Settings snapshot.
//
// The keys below must match mod.json exactly. Types follow Geode's mapping:
//   bool  -> getSettingValue<bool>
//   int   -> getSettingValue<int64_t>
//   float -> getSettingValue<float>
//   string-> getSettingValue<std::string>
//
// Profiles are write-through: selecting a named profile writes the profile's values into
// the individual settings once (so the setting store, the native settings page and the
// running config all agree), then fills the snapshot. Selecting Custom changes nothing.
// Editing any individual setting on the native settings page switches the profile to
// Custom (see installSettingListener below) and refreshes the snapshot immediately.
//
// The first refresh of a process ADOPTS the stored profile without applying it. Applying
// on load was the pre-v2.5.0 data-loss bug: the applied-marker is per-process memory, so
// every launch looked like a fresh profile change and rewrote 11 user settings.

namespace reborn {

    namespace {

        Config g_config;
        Counters g_counters;
        std::chrono::steady_clock::time_point g_lastRefresh{};
        std::chrono::steady_clock::time_point g_lastFocusCheck{};
        bool g_focused = true;
        int g_unfocusedPolls = 0;
        std::string g_lastAppliedProfile;
        // True after the first refreshConfig() of this process adopted the stored profile
        // (without applying it). Separate from the marker above: Custom clears the marker
        // so re-picking a named profile re-applies, but must not re-arm the adopt path.
        bool g_profileAdopted = false;
        // Re-entrancy guard for the setting-change listener: setSettingValue broadcasts a
        // change event, so profile application would otherwise flip itself straight back
        // to Custom. Checked by the listener callback.
        bool g_applyingProfile = false;
        bool g_listenerInstalled = false;
        // Last raw `force-backend` string we logged about, so refreshes don't spam.
        std::string g_lastBackendRequestLogged = "\x01unset";

        // Keys a profile application writes (applyProfileValues). Editing any of these on
        // the settings page means "my own configuration", i.e. profile -> Custom.
        bool isProfileOwnedKey(std::string const& key) {
            return key == "renderer-mode" || key == "sprite-fast-path"
                || key == "skip-idle-particles" || key == "cull-offscreen-particles"
                || key == "particle-cull-mode" || key == "scene-cull"
                || key == "batch-culling" || key == "cap-particles"
                || key == "particle-cap" || key == "background-throttle"
                || key == "background-fps" || key == "particle-suppression";
        }

        // Adaptive particle cap state. 0 = inactive (the configured cap is used). Only ever
        // changed from the drawScene hook, i.e. the main thread.
        unsigned int g_adaptiveCap = 0;
        int g_slowWindows = 0;
        int g_fastWindows = 0;

        constexpr unsigned int kAdaptiveFloor = 24;
        constexpr int kSlowWindowsToStep = 2;
        constexpr int kFastWindowsToStep = 6;

        constexpr unsigned int kDefaultParticleCap = 128;
        constexpr int kDefaultBackgroundFps = 20;

        struct ProfileValues {
            char const* name;
            unsigned int particleCap;
            int backgroundFps;
            bool rendererOptimized;
            char const* sceneCull;
            char const* particleCull;
            bool batchCull;
            bool particleSuppression;
        };

        // Only features that exist are listed. No profile claims a feature the build lacks.
        // Default takes the game's draw path unchanged, so the original renderer is what you
        // get; the other profiles turn on the optimized draw path with increasing culling.
        //
        // Balanced turns on the per-quad batch filter. Runtime telemetry showed that GD draws
        // level objects through CCSpriteBatchNode, so per-sprite culling cannot see them; the
        // batch filter works inside the batched path instead. It removes only quads that
        // cannot produce a pixel, keeps atlas order and blend state, and is bounded by a
        // per-frame scan budget, so it is safe as a default rather than an opt-in extra.
        //
        // Performance/Extreme also enable particle SUPPRESSION (v2.6.0): off-screen
        // particle systems skip simulation entirely - no emission, no integration, no
        // quad rebuild, no upload - not just the draw. State freezes off-screen and
        // resumes with the next frame's dt, so there is no catch-up burst.
        constexpr ProfileValues kProfiles[] = {
            {"Default",     256, 20, false, "Off",          "Off",          false, false},
            {"Balanced",    128, 20, true,  "Off",          "Conservative", true,  false},
            {"Performance",  64, 15, true,  "Conservative", "Conservative", true,  true},
            {"Extreme",      32, 10, true,  "Aggressive",   "Aggressive",   true,  true},
        };

        char const* profileName(Profile profile) {
            switch (profile) {
                case Profile::Default: return "Default";
                case Profile::Balanced: return "Balanced";
                case Profile::Performance: return "Performance";
                case Profile::Extreme: return "Extreme";
                default: return "Custom";
            }
        }

        Profile parseProfile(std::string const& value) {
            if (value == "Default") return Profile::Default;
            if (value == "Performance") return Profile::Performance;
            if (value == "Extreme") return Profile::Extreme;
            if (value == "Balanced") return Profile::Balanced;
            return Profile::Custom;
        }

        ProfileValues const* valuesFor(Profile profile) {
            for (auto const& entry : kProfiles) {
                if (std::strcmp(entry.name, profileName(profile)) == 0) return &entry;
            }
            return nullptr;
        }

        Corner parseCorner(std::string const& value) {
            if (value == "Bottom Left") return Corner::BottomLeft;
            if (value == "Bottom Right") return Corner::BottomRight;
            if (value == "Top Left") return Corner::TopLeft;
            return Corner::TopRight;  // mod.json default; also the corrupt-value fallback
        }

        ForceBackend parseForceBackend(std::string const& value) {
            if (value == "OpenGL") return ForceBackend::OpenGL;
            if (value == "Vulkan") return ForceBackend::Vulkan;
            if (value == "Direct3D 11") return ForceBackend::Direct3D11;
            return ForceBackend::Auto;  // includes corrupt/legacy strings: fail safe
        }

        Priority parsePriority(std::string const& value) {
            if (value == "Above Normal") return Priority::AboveNormal;
            if (value == "High") return Priority::High;
            return Priority::Normal;
        }

        CullMode parseCullMode(std::string const& value) {
            if (value == "Aggressive") return CullMode::Aggressive;
            if (value == "Conservative") return CullMode::Conservative;
            return CullMode::Off;
        }

        // Margins are in world units (pixels at 1x zoom). Conservative keeps enough room that
        // a full frame of camera movement at any normal scroll speed cannot reach an object
        // that was rejected; Aggressive trades that buffer for a smaller test.
        double marginFor(CullMode mode, double conservative, double aggressive) {
            switch (mode) {
                case CullMode::Aggressive: return aggressive;
                case CullMode::Conservative: return conservative;
                default: return 0.0;
            }
        }

        // Writes a named profile into the individual settings. Only runs when the profile
        // setting itself changed during this session (see refreshConfig for the adopt
        // path), so it never fights the user's edits. The guard flag stops the
        // setting-change listener from flipping this application back to Custom: every
        // setSettingValue here broadcasts a change event.
        void applyProfileValues(Profile profile) {
            auto const* values = valuesFor(profile);
            if (!values) return;

            g_applyingProfile = true;
            auto* mod = Mod::get();
            mod->setSettingValue<std::string>(
                "renderer-mode", values->rendererOptimized ? "Optimized" : "Engine"
            );
            mod->setSettingValue<bool>("sprite-fast-path", values->rendererOptimized);
            mod->setSettingValue<bool>("skip-idle-particles", values->rendererOptimized);
            mod->setSettingValue<bool>("cull-offscreen-particles", std::strcmp(values->particleCull, "Off") != 0);
            mod->setSettingValue<std::string>("particle-cull-mode", values->particleCull);
            mod->setSettingValue<std::string>("scene-cull", values->sceneCull);
            mod->setSettingValue<bool>("batch-culling", values->batchCull);
            mod->setSettingValue<bool>("particle-suppression", values->particleSuppression);
            mod->setSettingValue<bool>("cap-particles", true);
            mod->setSettingValue<int64_t>("particle-cap", static_cast<int64_t>(values->particleCap));
#ifdef GEODE_IS_WINDOWS
            // Background throttle is deliberately NOT turned on by any profile. It drops the
            // game to Background FPS whenever the window is not in the foreground, and the
            // frame that follows coming back is a visible hitch - which reads exactly like the
            // "lag spikes" users report. The setting stays available and off by default; a
            // profile must not trade a steady frame rate for a stutter on focus change.
            mod->setSettingValue<bool>("background-throttle", false);
            mod->setSettingValue<int64_t>("background-fps", values->backgroundFps);
#endif
            g_applyingProfile = false;
            log::info("Minimum Reborn: applied profile '{}' (particle cap {})", values->name, values->particleCap);
        }

    }

    Config const& config() {
        return g_config;
    }

    char const* profileNameForLog(Profile profile) {
        return profileName(profile);
    }

    Counters& counters() {
        return g_counters;
    }

    unsigned int effectiveParticleCap() {
        auto const& cfg = config();
        if (!cfg.enabled || !cfg.adaptiveCap || g_adaptiveCap == 0) return cfg.particleCap;
        return std::min(cfg.particleCap, g_adaptiveCap);
    }

    void noteFrameHealth(double avgFrameMs, double targetFps, bool inLevel) {
        auto const& cfg = config();
        unsigned int const configured = cfg.particleCap;

        if (!cfg.enabled || !cfg.adaptiveCap || !cfg.capParticles || !cfg.rendererOptimized
            || !inLevel || avgFrameMs <= 0.0 || targetFps <= 0.0) {
            if (g_adaptiveCap != 0) {
                g_adaptiveCap = 0;
                g_slowWindows = 0;
                g_fastWindows = 0;
                g_counters.capStep.store(0);
            }
            return;
        }

        double const targetMs = 1000.0 / targetFps;
        if (avgFrameMs > targetMs * 1.35) {
            g_fastWindows = 0;
            if (++g_slowWindows < kSlowWindowsToStep) return;
            g_slowWindows = 0;

            unsigned int base = g_adaptiveCap == 0 ? configured : g_adaptiveCap;
            unsigned int const next = std::max(base * 3u / 4u, kAdaptiveFloor);
            if (next < configured && next != g_adaptiveCap) {
                g_adaptiveCap = next;
                g_counters.capStep.store(next);
                log::info(
                    "Adaptive cap: particle pool lowered to {} (avg {:.2f} ms, target {:.2f} ms)",
                    next, avgFrameMs, targetMs
                );
            }
        }
        else if (avgFrameMs < targetMs * 1.05) {
            g_slowWindows = 0;
            if (++g_fastWindows < kFastWindowsToStep) return;
            g_fastWindows = 0;

            if (g_adaptiveCap == 0) return;
            unsigned int const next = g_adaptiveCap * 5u / 4u;
            if (next >= configured) {
                g_adaptiveCap = 0;
                g_counters.capStep.store(0);
                log::info("Adaptive cap: recovered, using the configured {} particles", configured);
            }
            else {
                g_adaptiveCap = next;
                g_counters.capStep.store(next);
            }
        }
        else {
            g_slowWindows = 0;
            g_fastWindows = 0;
        }
    }

    void refreshConfig() {
        auto* mod = Mod::get();

        Config c;

        // Profiles apply before the individual values are read, so a profile change takes
        // effect on the same refresh. Switching to Custom clears the marker, so picking the
        // same named profile again later writes its values again.
        //
        // First refresh of the process only ADOPTS the stored profile (marker set, nothing
        // written). The marker is per-process memory, so adopting is what stops every
        // launch from looking like a fresh profile change and clobbering the user's saved
        // individual settings back to profile values (the pre-v2.5.0 bug). A profile the
        // user actually picks during the session still applies immediately.
        c.profile = parseProfile(mod->getSettingValue<std::string>("profile"));
        std::string const profileKey = profileName(c.profile);
        if (!g_profileAdopted) {
            g_profileAdopted = true;
            g_lastAppliedProfile = (c.profile == Profile::Custom) ? std::string{} : profileKey;
        }
        else if (c.profile == Profile::Custom) {
            g_lastAppliedProfile.clear();
        }
        else if (profileKey != g_lastAppliedProfile) {
            g_lastAppliedProfile = profileKey;
            applyProfileValues(c.profile);
        }

        c.enabled = mod->getSettingValue<bool>("enabled");
        c.rendererOptimized = mod->getSettingValue<std::string>("renderer-mode") != "Engine";
        c.spriteFastPath = mod->getSettingValue<bool>("sprite-fast-path");
        c.noopSetterGuard = mod->getSettingValue<bool>("noop-setter-guard");
        c.skipIdleParticles = mod->getSettingValue<bool>("skip-idle-particles");
        c.cullOffscreenParticles = mod->getSettingValue<bool>("cull-offscreen-particles");
        c.particleCull = parseCullMode(mod->getSettingValue<std::string>("particle-cull-mode"));
        c.sceneCull = parseCullMode(mod->getSettingValue<std::string>("scene-cull"));
        c.batchCulling = mod->getSettingValue<bool>("batch-culling");
        c.customShaderFilter = mod->getSettingValue<bool>("custom-shader-filter");
        c.gpuBatchCull = mod->getSettingValue<bool>("gpu-batch-cull");
        c.particleSuppression = mod->getSettingValue<bool>("particle-suppression");
        c.shaderTrace = mod->getSettingValue<bool>("shader-trace");
        c.gpuFrameTime = mod->getSettingValue<bool>("gpu-frame-time");
        c.compactBatchUpload = mod->getSettingValue<bool>("compact-batch-upload");
        c.shaderRtCap = mod->getSettingValue<bool>("shader-rt-cap");
        c.shaderRtScale = std::clamp(
            static_cast<double>(mod->getSettingValue<float>("shader-rt-scale")), 0.1, 1.0
        );

        // Render backend request. Logged only when the raw string changes (including the
        // first refresh), never per poll. The honesty rules live here: GD 2.2081 on
        // Windows is OpenGL-only, so Vulkan/Direct3D 11 requests can never be honored by
        // the game; they are recorded, reported, and treated as Auto. Detection of the
        // actual backend happens in probeBackendIfNeeded(), not here (no GL context is
        // guaranteed at refresh time).
        {
            std::string const rawBackend = mod->getSettingValue<std::string>("force-backend");
            c.forceBackend = parseForceBackend(rawBackend);
            if (rawBackend != g_lastBackendRequestLogged) {
                g_lastBackendRequestLogged = rawBackend;
                if (rawBackend == "Vulkan") {
                    log::info(
                        "Minimum Reborn: Force Render Backend = Vulkan is a request for the next "
                        "restart only; GD 2.2081 (Windows) has no Vulkan backend and this mod cannot "
                        "switch a running game. Detected backend: {} (GL features {}).",
                        detectedBackendName(detectedBackend()),
                        glFeaturesAllowed() ? "on" : "off"
                    );
                }
                else if (rawBackend == "Direct3D 11") {
                    log::warn(
                        "Minimum Reborn: 'Force Render Backend = Direct3D 11' is not supported - "
                        "GD 2.2081 (Windows) has no Direct3D 11 backend. Treating as Auto (game "
                        "default); nothing was changed."
                    );
                }
                else if (rawBackend == "OpenGL") {
                    log::info(
                        "Minimum Reborn: Force Render Backend = OpenGL recorded for the next restart; "
                        "GD 2.2081 (Windows) already runs on OpenGL only. Detected backend: {}.",
                        detectedBackendName(detectedBackend())
                    );
                }
                else if (rawBackend != "Auto") {
                    log::warn(
                        "Minimum Reborn: unknown force-backend value '{}', treating as Auto.",
                        rawBackend
                    );
                }
            }
        }
        c.particleCullMargin = marginFor(c.particleCull, 128.0, 8.0);
        c.sceneCullMargin = marginFor(c.sceneCull, 160.0, 16.0);
        c.capParticles = mod->getSettingValue<bool>("cap-particles");
        c.adaptiveCap = mod->getSettingValue<bool>("adaptive-cap");

        int64_t cap = mod->getSettingValue<int64_t>("particle-cap");
        c.particleCap = static_cast<unsigned int>(std::clamp<int64_t>(cap, 4, 1000));
        int64_t budget = mod->getSettingValue<int64_t>("spawn-budget");
        c.spawnBudget = static_cast<unsigned int>(std::clamp<int64_t>(budget, 0, 200));

        c.editorCulling = mod->getSettingValue<bool>("editor-culling");
        c.editorCull = parseCullMode(mod->getSettingValue<std::string>("editor-cull-mode"));
        c.editorCullMargin = marginFor(c.editorCull, 160.0, 16.0);
        c.noInputDelay = mod->getSettingValue<bool>("no-input-delay");
        c.lowLatency = mod->getSettingValue<bool>("low-latency");

#ifdef GEODE_IS_WINDOWS
        c.renderGate = mod->getSettingValue<bool>("render-gate");
        int64_t gateFps = mod->getSettingValue<int64_t>("render-gate-fps");
        c.renderGateFps = static_cast<double>(std::clamp<int64_t>(gateFps, 30, 360));

        c.backgroundThrottle = mod->getSettingValue<bool>("background-throttle");
        int64_t bgFps = mod->getSettingValue<int64_t>("background-fps");
        c.backgroundFps = static_cast<double>(std::clamp<int64_t>(bgFps, 1, 60));

        c.timerResolution = mod->getSettingValue<bool>("timer-resolution");
        c.disablePowerThrottling = mod->getSettingValue<bool>("disable-power-throttling");
        c.priority = parsePriority(mod->getSettingValue<std::string>("process-priority"));
#else
        c.renderGate = false;
        c.backgroundThrottle = false;
        c.timerResolution = false;
        c.disablePowerThrottling = false;
        c.priority = Priority::Normal;
#endif

        c.showOverlay = mod->getSettingValue<bool>("show-overlay");
        c.overlayDetailed = mod->getSettingValue<std::string>("overlay-detail") == "Detailed";
        c.overlayCorner = parseCorner(mod->getSettingValue<std::string>("overlay-corner"));
        c.overlayScale = std::clamp(mod->getSettingValue<float>("overlay-scale"), 0.2f, 2.0f);
        int64_t opacity = mod->getSettingValue<int64_t>("overlay-opacity");
        c.overlayOpacity = static_cast<std::uint8_t>(std::clamp<int64_t>(opacity, 20, 255));
        int64_t targetFps = mod->getSettingValue<int64_t>("target-fps");
        c.targetFps = static_cast<double>(std::clamp<int64_t>(targetFps, 20, 360));

        g_config = c;
        // Stamp here (not in refreshConfigIfDue): the Loaded-time refresh and any
        // listener/reset refresh also reset the poll clock, instead of the first drawn
        // frame redundantly re-reading every setting.
        g_lastRefresh = std::chrono::steady_clock::now();
        applySystemTuning();
    }

    void refreshConfigIfDue(std::chrono::steady_clock::time_point now) {
        using namespace std::chrono_literals;
        if (now - g_lastRefresh >= 500ms) {
            refreshConfig();
        }
    }

    void installSettingListener() {
        if (g_listenerInstalled) return;
        g_listenerInstalled = true;
        // Geode 5.11.2 API (SettingV3.hpp): listenForAllSettingChanges(callback(key,
        // setting), mod). The handle leaks inside the API; the listener lives for the
        // process, which is exactly the mod's lifetime.
        geode::listenForAllSettingChanges(
            [](auto key, auto setting) {
                (void)setting;
                if (g_applyingProfile) return;
                std::string const changed(key);
                if (changed != "profile" && isProfileOwnedKey(changed)) {
                    // The user's own configuration wins over the profile label. Setting
                    // "profile" fires another event for that key, which this callback
                    // ignores, so there is no loop.
                    Mod::get()->setSettingValue<std::string>("profile", "Custom");
                }
                // Immediate effect instead of waiting for the next 500 ms poll. During a
                // profile application the guard above returns early and refreshConfig's
                // own flow reads the just-written values.
                refreshConfig();
            },
            Mod::get()
        );
    }

    void resetToDefaults() {
        auto* mod = Mod::get();
        // Guard the whole write sequence: the listener would otherwise flip the profile
        // to Custom on the first owned key and fight the reset.
        g_applyingProfile = true;
        mod->setSettingValue<bool>("enabled", true);
        mod->setSettingValue<std::string>("renderer-mode", "Optimized");
        mod->setSettingValue<bool>("sprite-fast-path", true);
        mod->setSettingValue<bool>("noop-setter-guard", false);
        mod->setSettingValue<bool>("skip-idle-particles", true);
        mod->setSettingValue<bool>("cull-offscreen-particles", true);
        mod->setSettingValue<std::string>("particle-cull-mode", "Conservative");
        mod->setSettingValue<std::string>("scene-cull", "Off");
        mod->setSettingValue<bool>("batch-culling", true);
        mod->setSettingValue<bool>("custom-shader-filter", true);
        // GPU batch cull is experimental; reset turns it off.
        mod->setSettingValue<bool>("gpu-batch-cull", false);
        // Compact batch upload likewise; backend request returns to Auto (game default).
        mod->setSettingValue<bool>("compact-batch-upload", false);
        mod->setSettingValue<std::string>("force-backend", "Auto");
        // Retired key: cocos2d already caches program binds, so there is nothing to opt into.
        // Reset it to false so an old install does not leave a misleading value behind.
        mod->setSettingValue<bool>("shader-state-cache", false);
        mod->setSettingValue<bool>("particle-suppression", false);
        mod->setSettingValue<bool>("shader-trace", false);
        mod->setSettingValue<bool>("gpu-frame-time", true);
        mod->setSettingValue<bool>("cap-particles", true);
        mod->setSettingValue<int64_t>("particle-cap", static_cast<int64_t>(kDefaultParticleCap));
        mod->setSettingValue<bool>("adaptive-cap", false);
        mod->setSettingValue<int64_t>("spawn-budget", 0);
        mod->setSettingValue<bool>("no-input-delay", true);
        mod->setSettingValue<bool>("low-latency", false);
        mod->setSettingValue<bool>("editor-culling", true);
        mod->setSettingValue<std::string>("editor-cull-mode", "Conservative");
#ifdef GEODE_IS_WINDOWS
        mod->setSettingValue<bool>("render-gate", false);
        mod->setSettingValue<int64_t>("render-gate-fps", 60);
        mod->setSettingValue<bool>("background-throttle", false);
        mod->setSettingValue<int64_t>("background-fps", kDefaultBackgroundFps);
        mod->setSettingValue<bool>("timer-resolution", true);
        mod->setSettingValue<bool>("disable-power-throttling", true);
        mod->setSettingValue<std::string>("process-priority", "Normal");
#endif
        mod->setSettingValue<bool>("show-overlay", true);
        mod->setSettingValue<int64_t>("benchmark-seconds", 10);
        mod->setSettingValue<std::string>("overlay-detail", "Compact");
        mod->setSettingValue<std::string>("overlay-corner", "Top Right");
        mod->setSettingValue<float>("overlay-scale", 0.5f);
        mod->setSettingValue<int64_t>("overlay-opacity", 200);
        mod->setSettingValue<int64_t>("target-fps", 60);

        g_lastAppliedProfile.clear();
        mod->setSettingValue<std::string>("profile", "Balanced");
        g_applyingProfile = false;
        refreshConfig();
        log::info("Minimum Reborn: settings reset to defaults");
    }

    bool processHasForeground(std::chrono::steady_clock::time_point now) {
#ifdef GEODE_IS_WINDOWS
        using namespace std::chrono_literals;
        if (now - g_lastFocusCheck >= 250ms) {
            g_lastFocusCheck = now;

            // Two independent checks; focused if either says so. Unfocused is reported only
            // after two unfocused polls in a row (~0.5 s), so a one-off wrong answer can
            // never throttle drawing.
            bool const ownsKeyboardFocus = GetFocus() != nullptr;
            bool foregroundIsOurs = false;
            if (HWND foreground = GetForegroundWindow()) {
                DWORD ownerPid = 0;
                GetWindowThreadProcessId(foreground, &ownerPid);
                foregroundIsOurs = ownerPid == GetCurrentProcessId();
            }

            if (ownsKeyboardFocus || foregroundIsOurs) {
                g_unfocusedPolls = 0;
                g_focused = true;
            }
            else if (++g_unfocusedPolls >= 2) {
                g_focused = false;
            }
        }
        return g_focused;
#else
        (void)now;
        return true;
#endif
    }

    bool cachedForeground() {
        return g_focused;
    }

    bool backgroundThrottled(std::chrono::steady_clock::time_point now) {
        return g_config.enabled && g_config.backgroundThrottle && !processHasForeground(now);
    }

    // --- Render backend detection ---
    //
    // GD 2.2081 (Windows) is OpenGL-only: GLFW window + GLEW + opengl32.dll, no Vulkan or
    // Direct3D 11 backend exists in the game (verified against the 2.2081 bindings and
    // the Geode loader sources; see the ForceBackend comment in config.hpp). Detection is
    // therefore conservative by design: the ONLY positive state reachable without guessing
    // is "a live OpenGL context is current and answers glGetString(GL_VERSION)". Module
    // presence (vulkan-1.dll, d3d11.dll) is never treated as proof of anything, and this
    // probe never calls LoadLibrary — GetModuleHandleA only — so it cannot make its own
    // check come true. Under an external opengl32 proxy (ANGLE etc.) the probe still
    // finds a working GL context (which is exactly right: GL calls then work, translated).
    namespace {
        std::atomic<std::uint8_t> g_detectedBackend{static_cast<std::uint8_t>(DetectedBackend::Unknown)};
        bool g_probeDone = false;      // main/render thread only, like the rest of the probe state
        unsigned int g_probeFrames = 0;

        void latchBackend(DetectedBackend detected) {
            g_detectedBackend.store(static_cast<std::uint8_t>(detected), std::memory_order_relaxed);
            g_probeDone = true;
        }
    }

    DetectedBackend detectedBackend() {
        return static_cast<DetectedBackend>(g_detectedBackend.load(std::memory_order_relaxed));
    }

    bool glFeaturesAllowed() {
#ifdef GEODE_IS_WINDOWS
        return detectedBackend() == DetectedBackend::OpenGL;
#else
        // The force-backend setting is Windows-only; non-Windows builds keep the
        // historical assumed-GL behavior (their batch filter compiled and ran that way).
        return true;
#endif
    }

    void probeBackendIfNeeded() {
#ifdef GEODE_IS_WINDOWS
        if (g_probeDone) return;
        ++g_probeFrames;

        HMODULE opengl = GetModuleHandleA("opengl32.dll");
        if (!opengl) {
            if (g_probeFrames >= 3) {
                latchBackend(DetectedBackend::NoGlContext);
                log::warn(
                    "Minimum Reborn: opengl32.dll not loaded after {} drawn frames; GL-only features "
                    "(batch filter, GPU cull/timer, glFinish) disabled, original draws used.",
                    g_probeFrames
                );
            }
            return;
        }

        using WglGetCurrentContextFn = HGLRC (APIENTRY*)();
        using WglGetCurrentDCFn = HDC (APIENTRY*)();
        auto const wglGetCurrentContext = reinterpret_cast<WglGetCurrentContextFn>(
            GetProcAddress(opengl, "wglGetCurrentContext")
        );
        auto const wglGetCurrentDC = reinterpret_cast<WglGetCurrentDCFn>(
            GetProcAddress(opengl, "wglGetCurrentDC")
        );
        // A current context is required before ANY GL call; without one glGetString is
        // undefined behavior in the driver. Three drawn frames is generous: GD creates
        // its context before the main loop's first drawScene.
        if (!wglGetCurrentContext || !wglGetCurrentDC || !wglGetCurrentContext() || !wglGetCurrentDC()) {
            if (g_probeFrames >= 3) {
                latchBackend(DetectedBackend::NoGlContext);
                bool const vulkanLoader = GetModuleHandleA("vulkan-1.dll") != nullptr;
                log::warn(
                    "Minimum Reborn: no OpenGL context observed after {} drawn frames (requested {}); "
                    "GL-only features disabled, original draws used. Vulkan loader {} - loader "
                    "presence alone does not prove the game backend.",
                    g_probeFrames,
                    forceBackendName(config().forceBackend),
                    vulkanLoader ? "present (not proof)" : "absent"
                );
            }
            return;
        }

        using GlGetStringFn = unsigned char const* (APIENTRY*)(unsigned int);
        using GlGetErrorFn = unsigned int (APIENTRY*)();
        auto const glGetString = reinterpret_cast<GlGetStringFn>(GetProcAddress(opengl, "glGetString"));
        if (!glGetString) {
            if (g_probeFrames >= 300) {
                latchBackend(DetectedBackend::Unknown);
                log::warn("Minimum Reborn: glGetString unavailable; backend undetected, GL-only features disabled.");
            }
            return;
        }
        // Bounded one-time drain so stale errors can't poison the version read's verdict.
        if (auto const glGetError = reinterpret_cast<GlGetErrorFn>(GetProcAddress(opengl, "glGetError"))) {
            for (int i = 0; i < 16 && glGetError() != 0; ++i) {}
        }

        char const* version = reinterpret_cast<char const*>(glGetString(0x1F02 /* GL_VERSION */));
        if (version && version[0]) {
            latchBackend(DetectedBackend::OpenGL);
            log::info(
                "Minimum Reborn: detected backend OpenGL (GL_VERSION \"{}\"), requested {} - GL features {}.",
                version,
                forceBackendName(config().forceBackend),
                "on"
            );
            return;
        }
        if (g_probeFrames >= 300) {
            latchBackend(DetectedBackend::Unknown);
            log::warn(
                "Minimum Reborn: OpenGL context present but GL_VERSION unreadable after {} drawn frames; "
                "GL-only features disabled, original draws used.",
                g_probeFrames
            );
        }
#else
        if (!g_probeDone) latchBackend(DetectedBackend::OpenGL);
#endif
    }

    char const* forceBackendName(ForceBackend backend) {
        switch (backend) {
            case ForceBackend::OpenGL: return "OpenGL";
            case ForceBackend::Vulkan: return "Vulkan";
            case ForceBackend::Direct3D11: return "Direct3D 11";
            default: return "Auto";
        }
    }

    char const* detectedBackendName(DetectedBackend backend) {
        switch (backend) {
            case DetectedBackend::OpenGL: return "OpenGL";
            case DetectedBackend::NoGlContext: return "no OpenGL context";
            default: return "Unknown";
        }
    }
}
