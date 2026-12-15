#include <Geode/Geode.hpp>
#ifdef GEODE_IS_WINDOWS
// glFinish, used by the low-latency mode to drain the driver queue after the frame is
// submitted. Declared here through the Windows SDK header rather than through a cocos
// internal header, so the hook does not depend on which cocos header happens to be included.
#include <gl/GL.h>
#endif
#include <Geode/modify/CCDirector.hpp>
#include <Geode/modify/CCScheduler.hpp>
#include <algorithm>
#include <chrono>
#include "config.hpp"
#include "frame_stats.hpp"
#include "gpu_timer.hpp"
#include "hud.hpp"
#include "rendering.hpp"

using namespace geode::prelude;

// Frame hook: measurement, the render gate and the per-second counters.
//
// Measurement
//   Every drawn frame is timed with std::chrono::steady_clock (wall clock), not with the
//   game's delta time, so the numbers do not depend on how the game paces its loop. The
//   rolling window holds the last 240 drawn frames. Nothing here allocates.
//
// Render gate (opt-in, off by default)
//   Replaces "draw every frame" with "draw at Render FPS while the scheduler keeps its
//   normal rate". A skipped frame runs exactly what the proven Draw Divide implementation
//   runs: one scheduler update with the delta the main loop already computed. It does NOT
//   call calculateDeltaTime(), so simulation speed, physics and input processing are
//   untouched; the game keeps reading input on the same schedule it always did. Only the
//   number of rendered frames changes.
//
//   While the window is unfocused the gate draws at Background FPS (default 20) instead.
//   Nobody is looking, so the GPU and driver are freed for other work.
//
//   The gate never applies during the first 300 frames (loading), while a scene switch is
//   pending, or when it is disabled. It is never on by default.
//
// Input latency
//   The mod adds no input hook, no queue, no buffer, no lock and no thread. Input is read
//   by the game on the main thread exactly as before. Skipped render frames do not postpone
//   input processing; the scheduler still runs on those frames. See README for the
//   distinction between input processing, render frame time and display latency.

namespace reborn {

    namespace {
        FrameStats g_frameStats;
        constexpr int kBottleneckWindow = 60;
    }

    FrameStats& frameStats() {
        return g_frameStats;
    }
}

namespace {

    using Clock = std::chrono::steady_clock;
    constexpr std::uint32_t kSettleFrames = 300;

    struct GateState {
        Clock::time_point last = Clock::now();
        Clock::time_point lastDrawn = Clock::now();
        Clock::time_point windowStart = Clock::now();
        Clock::time_point fpsStart = Clock::now();
        double accum = 0.0;
        std::uint32_t windowDrawn = 0;
        std::uint32_t windowAll = 0;
        std::uint64_t seenScheduler = 0;
        std::uint64_t seenSpriteSkips = 0;
        std::uint64_t seenParticleSkips = 0;
        std::uint64_t seenCapped = 0;
        std::uint64_t seenLogicOnly = 0;
        std::uint64_t seenSceneCulled = 0;
        std::uint64_t seenSceneExamined = 0;
        std::uint64_t seenParticleExamined = 0;
        std::uint64_t seenEditorCulled = 0;
        std::uint64_t seenEditorExamined = 0;
        std::uint64_t seenInvisibleParticles = 0;
        std::uint64_t seenBatchCulls = 0;
        std::uint64_t seenBatchScans = 0;
        std::uint64_t seenBatchQuadsCulled = 0;
        std::uint64_t seenNoopSetters = 0;
        bool throttledShown = false;
    };

    GateState& state() {
        static GateState s;
        return s;
    }

    // Refreshes fps, logic fps, bottleneck hint and the per-second proof counters.
    // Runs twice a second; the values in between are plain loads by the overlay.
    void closeWindow(Clock::time_point now, bool measurable) {
        auto& s = state();
        auto& counters = reborn::counters();

        double const span = std::chrono::duration<double>(now - s.fpsStart).count();
        if (span < 0.5) return;

        std::uint32_t const drawn = s.windowDrawn;
        std::uint32_t const fps = static_cast<std::uint32_t>(static_cast<double>(drawn) / span + 0.5);
        counters.fps.store(fps);

        std::uint64_t const updates = counters.schedulerUpdates.load(std::memory_order_relaxed);
        std::uint64_t const updateDelta = updates >= s.seenScheduler ? updates - s.seenScheduler : 0;
        s.seenScheduler = updates;
        counters.logicFps.store(static_cast<std::uint32_t>(
            updateDelta > 0 ? static_cast<double>(updateDelta) / span : static_cast<double>(s.windowAll) / span
        ));

        auto const spriteSkips = counters.invisibleSpriteDrawsSkipped.load(std::memory_order_relaxed);
        auto const idleSkips = counters.idleParticleDrawsSkipped.load(std::memory_order_relaxed);
        auto const offscreenSkips = counters.offscreenParticleDrawsSkipped.load(std::memory_order_relaxed);
        // Invisible-particle skips (opacity/scale 0) are particle skips too; pre-v2.5.0
        // they were published but excluded from this rate, understating the overlay.
        auto const invisibleParticleSkips = counters.invisibleParticleDrawsSkipped.load(std::memory_order_relaxed);
        auto const capped = counters.particlePoolsCapped.load(std::memory_order_relaxed);
        auto const logicOnly = counters.framesLogicOnly.load(std::memory_order_relaxed);

        counters.spriteSkipsPerSec.store(static_cast<std::uint32_t>(
            static_cast<double>(spriteSkips - s.seenSpriteSkips) / span + 0.5
        ));
        counters.particleSkipsPerSec.store(static_cast<std::uint32_t>(
            static_cast<double>(idleSkips + offscreenSkips + invisibleParticleSkips - s.seenParticleSkips) / span + 0.5
        ));
        counters.cappedPerSec.store(static_cast<std::uint32_t>(
            static_cast<double>(capped - s.seenCapped) / span + 0.5
        ));
        counters.logicOnlyPerSec.store(static_cast<std::uint32_t>(
            static_cast<double>(logicOnly - s.seenLogicOnly) / span + 0.5
        ));
        auto const sceneCulled = counters.sceneSpriteDrawsSkipped.load(std::memory_order_relaxed);
        auto const sceneExamined = counters.sceneSpritesExamined.load(std::memory_order_relaxed);
        auto const particleExamined = counters.particleSystemsExamined.load(std::memory_order_relaxed);
        counters.sceneCulledPerSec.store(static_cast<std::uint32_t>(
            static_cast<double>(sceneCulled - s.seenSceneCulled) / span + 0.5
        ));
        counters.sceneExaminedPerSec.store(static_cast<std::uint32_t>(
            static_cast<double>(sceneExamined - s.seenSceneExamined) / span + 0.5
        ));
        counters.particleExaminedPerSec.store(static_cast<std::uint32_t>(
            static_cast<double>(particleExamined - s.seenParticleExamined) / span + 0.5
        ));
        auto const editorCulled = counters.editorSpriteDrawsSkipped.load(std::memory_order_relaxed)
                                + counters.editorParticleDrawsSkipped.load(std::memory_order_relaxed);
        counters.editorCulledPerSec.store(static_cast<std::uint32_t>(
            static_cast<double>(editorCulled - s.seenEditorCulled) / span + 0.5
        ));
        s.seenEditorCulled = editorCulled;

        // Editor denominator: culled-per-second meant nothing without examined-per-second.
        auto const editorExamined = counters.editorSpritesExamined.load(std::memory_order_relaxed)
                                  + counters.editorParticlesExamined.load(std::memory_order_relaxed);
        counters.editorExaminedPerSec.store(static_cast<std::uint32_t>(
            static_cast<double>(editorExamined - s.seenEditorExamined) / span + 0.5
        ));
        s.seenEditorExamined = editorExamined;

        // Batch rates. Pre-v2.5.0 the batch counters were session-cumulative totals only,
        // so toggling batch-culling mid-session showed no delta on the overlay.
        auto const batchCulls = counters.batchCulls.load(std::memory_order_relaxed);
        auto const batchScans = counters.batchScans.load(std::memory_order_relaxed);
        auto const batchQuadsCulled = counters.batchQuadsCulled.load(std::memory_order_relaxed);
        counters.batchCullsPerSec.store(static_cast<std::uint32_t>(
            static_cast<double>(batchCulls - s.seenBatchCulls) / span + 0.5
        ));
        counters.batchScansPerSec.store(static_cast<std::uint32_t>(
            static_cast<double>(batchScans - s.seenBatchScans) / span + 0.5
        ));
        counters.batchQuadsCulledPerSec.store(static_cast<std::uint32_t>(
            static_cast<double>(batchQuadsCulled - s.seenBatchQuadsCulled) / span + 0.5
        ));
        s.seenBatchCulls = batchCulls;
        s.seenBatchScans = batchScans;
        s.seenBatchQuadsCulled = batchQuadsCulled;

        auto const noopSetters = counters.noopSettersSkipped.load(std::memory_order_relaxed);
        counters.noopSettersPerSec.store(static_cast<std::uint32_t>(
            static_cast<double>(noopSetters - s.seenNoopSetters) / span + 0.5
        ));
        s.seenNoopSetters = noopSetters;

        s.seenSpriteSkips = spriteSkips;
        s.seenParticleSkips = idleSkips + offscreenSkips + invisibleParticleSkips;
        s.seenInvisibleParticles = invisibleParticleSkips;
        s.seenCapped = capped;
        s.seenLogicOnly = logicOnly;
        s.seenSceneCulled = sceneCulled;
        s.seenSceneExamined = sceneExamined;
        s.seenParticleExamined = particleExamined;

        // Bottleneck hint from this mod's own numbers. workMs is the CPU time of the
        // drawScene call (traversal + GL submission), frameMs is the wall time between
        // drawn frames. If most of a frame is spent submitting, the draw path is the
        // limiter; if very little is spent there, the time goes to the GPU or to waiting.
        // It is a hint, not a GPU measurement: there is deliberately no GPU timer.
        auto const& stats = reborn::frameStats();
        double const frameMs = stats.averageFrameMs(reborn::kBottleneckWindow);
        double const workMs = stats.averageWorkMs(reborn::kBottleneckWindow);
        if (!measurable || stats.size() < 30 || frameMs <= 0.05 || workMs <= 0.0) {
            counters.bottleneck.store(static_cast<std::uint8_t>(reborn::Bottleneck::Unknown));
        }
        else {
            double const ratio = workMs / frameMs;
            auto const hint = ratio >= 0.7 ? reborn::Bottleneck::DrawBound
                            : ratio <= 0.4 ? reborn::Bottleneck::GpuOrOther
                            : reborn::Bottleneck::Unknown;
            counters.bottleneck.store(static_cast<std::uint8_t>(hint));
        }

        // Adaptive particle cap (opt-in): looks at the same window, steps the pool size down
        // while drawn frames stay slow and relaxes it when they recover. Never touches timing.
        // Gated on the same >=30-sample minimum as the bottleneck hint above: right after
        // startup/resume a handful of frames must not step the cap on noise.
        if (measurable && stats.size() >= 30) {
            reborn::noteFrameHealth(frameMs, reborn::config().targetFps, PlayLayer::get() != nullptr);
        }
        s.windowDrawn = 0;
        s.windowAll = 0;
        s.fpsStart = now;
    }

}

struct RebornSchedulerTick : Modify<RebornSchedulerTick, CCScheduler> {
    void update(float dt) {
        // No Additional Input Delay: when enabled, the mod does not even increment a
        // counter before the game's scheduler runs. The counter is updated after the
        // original call, so the scheduler (which drives level updates and timers) enters
        // exactly the code path it would have without this hook. This is an ordering
        // guarantee, not a claim about hardware latency.
        if (reborn::config().noInputDelay) {
            CCScheduler::update(dt);
            ++reborn::counters().schedulerUpdates;
        }
        else {
            ++reborn::counters().schedulerUpdates;
            CCScheduler::update(dt);
        }
    }
};

struct RebornFrameGate : Modify<RebornFrameGate, CCDirector> {
    void drawScene() {
        using namespace std::chrono_literals;
        auto& s = state();
        auto& counters = reborn::counters();

        Clock::time_point const now = Clock::now();
        double const rawDelta = std::chrono::duration<double>(now - s.last).count();
        s.last = now;
        double const wallDelta = std::min(rawDelta, 0.25);

        // Refresh BEFORE renderFrameBegin so the Flags snapshot and every config() read
        // this frame share one generation. (Pre-v2.5.0 Begin ran first: on every poll
        // frame culling used stale flags while gating/timing used new values.)
        // With No Additional Input Delay the refresh is deferred to the post-draw
        // blocks below instead, keeping setting lookups out of the pre-input path; the
        // next frame's snapshot then sees it with no mixed-generation frame. The
        // setting-change listener also refreshes immediately on popup edits.
        if (!reborn::config().noInputDelay) {
            reborn::refreshConfigIfDue(now);
        }

        // Starts the per-frame viewport snapshot, the transform cache generation and the
        // particle spawn budget before anything can create or draw a node.
        reborn::renderFrameBegin();

        auto const& cfg = reborn::config();

        auto const totalFrames = this->getTotalFrames();
        // With No Additional Input Delay on, the pre-update path uses the cached focus
        // answer and the Win32 probe runs after the scene has been drawn. The cache is at
        // most one frame old and is still refreshed at the same 250 ms cadence.
        bool const focused = cfg.noInputDelay ? reborn::cachedForeground()
                                              : reborn::processHasForeground(now);
        bool const resumed = rawDelta > 1.0;

        if (resumed) {
            s.fpsStart = now;
            s.windowStart = now;
            s.windowDrawn = 0;
            s.windowAll = 0;
            s.lastDrawn = now;
            s.accum = 0.0;
            // Re-baseline EVERY seen* field, not just the scheduler: the others stayed
            // stale across a suspend while fpsStart reset, so the next closeWindow divided
            // pre-suspend deltas by a fresh ~0.5 s span (one-window telemetry spike).
            s.seenScheduler = counters.schedulerUpdates.load(std::memory_order_relaxed);
            s.seenSpriteSkips = counters.invisibleSpriteDrawsSkipped.load(std::memory_order_relaxed);
            s.seenParticleSkips = counters.idleParticleDrawsSkipped.load(std::memory_order_relaxed)
                                + counters.offscreenParticleDrawsSkipped.load(std::memory_order_relaxed)
                                + counters.invisibleParticleDrawsSkipped.load(std::memory_order_relaxed);
            s.seenInvisibleParticles = counters.invisibleParticleDrawsSkipped.load(std::memory_order_relaxed);
            s.seenCapped = counters.particlePoolsCapped.load(std::memory_order_relaxed);
            s.seenLogicOnly = counters.framesLogicOnly.load(std::memory_order_relaxed);
            s.seenSceneCulled = counters.sceneSpriteDrawsSkipped.load(std::memory_order_relaxed);
            s.seenSceneExamined = counters.sceneSpritesExamined.load(std::memory_order_relaxed);
            s.seenParticleExamined = counters.particleSystemsExamined.load(std::memory_order_relaxed);
            s.seenEditorCulled = counters.editorSpriteDrawsSkipped.load(std::memory_order_relaxed)
                               + counters.editorParticleDrawsSkipped.load(std::memory_order_relaxed);
            s.seenEditorExamined = counters.editorSpritesExamined.load(std::memory_order_relaxed)
                                 + counters.editorParticlesExamined.load(std::memory_order_relaxed);
            s.seenBatchCulls = counters.batchCulls.load(std::memory_order_relaxed);
            s.seenBatchScans = counters.batchScans.load(std::memory_order_relaxed);
            s.seenBatchQuadsCulled = counters.batchQuadsCulled.load(std::memory_order_relaxed);
            s.seenNoopSetters = counters.noopSettersSkipped.load(std::memory_order_relaxed);
            reborn::frameStats().clear();
        }
        bool const measurable = totalFrames >= kSettleFrames && focused && !resumed;

        ++s.windowAll;
        if (!cfg.noInputDelay) closeWindow(now, measurable);

        // The gate is decided per frame. interval 0 means "draw every frame".
        double interval = 0.0;
        if (cfg.enabled) {
            if (cfg.backgroundThrottle && !focused) {
                interval = 1.0 / cfg.backgroundFps;
            }
            else if (cfg.renderGate && PlayLayer::get() != nullptr) {
                interval = 1.0 / cfg.renderGateFps;
            }
        }
        bool const throttled = cfg.enabled && cfg.backgroundThrottle && !focused;
        if (throttled != s.throttledShown) {
            s.throttledShown = throttled;
            counters.throttled.store(throttled);
        }

        // `resumed` forces a draw: after a >1 s gap the clamped wallDelta slice (0.25 s)
        // would under-simulate a logic-only step, and calculateDeltaTime on the drawn
        // frame re-anchors the game's own dt.
        bool const mustDraw = interval <= 0.0
                           || resumed
                           || totalFrames < kSettleFrames
                           || this->getNextScene() != nullptr;

        if (!mustDraw) {
            s.accum += wallDelta;
            if (s.accum < interval) {
                // Logic-only frame: no clear, no scene visit, no swap. Physics and input
                // processing still run on the scheduler's normal schedule.
                // Pass this frame's own wall-clock slice, NOT getDeltaTime(): the drawn
                // path's calculateDeltaTime is skipped here, so m_fDeltaTime is frozen at
                // the last drawn frame's value and replaying it (pre-v2.5.0) amplified
                // any hitch dt across every logic frame until the next draw.
                if (!this->isPaused()) {
                    this->getScheduler()->update(static_cast<float>(wallDelta));
                }
                ++counters.framesLogicOnly;
                reborn::renderFrameEnd();
                if (cfg.noInputDelay) {
                    // Aggregation, the foreground probe and the deferred config refresh
                    // happen after the game's update.
                    Clock::time_point const afterUpdate = Clock::now();
                    reborn::processHasForeground(afterUpdate);
                    reborn::refreshConfigIfDue(afterUpdate);
                    closeWindow(afterUpdate, measurable);
                    ++counters.deferredBookkeeping;
                }
                return;
            }
            s.accum -= interval;
            // Fell more than one interval behind: drop the backlog instead of drawing in a
            // burst (a burst would look like a stutter and would not help anyone).
            if (s.accum > interval) s.accum = 0.0;
        }
        else {
            s.accum = 0.0;
        }

        Clock::time_point const drawStart = Clock::now();
        reborn::gpuTimerBegin();
        CCDirector::drawScene();
        reborn::gpuTimerEnd();
        Clock::time_point const drawEnd = Clock::now();

#ifdef GEODE_IS_WINDOWS
        // Low latency: let the GPU catch up before the next frame starts, so the driver
        // cannot queue several frames ahead of the display and a click is not stuck behind
        // them. Placed after drawEnd, so the wait shows up in the frame-to-frame period and
        // not inside the mod's own draw time.
        if (cfg.enabled && cfg.lowLatency && reborn::glFeaturesAllowed()) {
            Clock::time_point const drainStart = Clock::now();
            glFinish();
            Clock::time_point const drainEnd = Clock::now();
            ++counters.lowLatencyDrains;
            // The wait is real frame cost, but it must not be charged to the *next* frame's
            // delta: the render gate accumulates wall time between hooks, so leaving the
            // drain inside it would silently push the effective render rate below the
            // requested one and make pacing uneven. Advancing the sample point by the drain
            // duration keeps the gate honest without hiding the cost from frameMs, which is
            // measured from the previous draw's start.
            s.last += (drainEnd - drainStart);
        }
#endif

        ++counters.framesDrawn;
        ++s.windowDrawn;
        // Fold this frame's draw-path counters into the published atomics (one pass per
        // frame instead of one locked increment per sprite).
        reborn::renderFrameEnd();

        if (measurable) {
            double const frameMs = std::chrono::duration<double, std::milli>(drawStart - s.lastDrawn).count();
            double const workMs = std::chrono::duration<double, std::milli>(drawEnd - drawStart).count();
            // Feeds the overlay's rolling averages. No benchmark records remain in this build.
            reborn::frameStats().push(std::min(frameMs, 1000.0), workMs);
        }
        s.lastDrawn = drawStart;

        if (cfg.noInputDelay) {
            // Statistics, benchmark aggregation, the Win32 focus probe and the deferred
            // config refresh are all moved behind the game's scene draw. Nothing in this
            // mod then runs before input processing or the scheduler update in a frame.
            reborn::processHasForeground(drawEnd);
            reborn::refreshConfigIfDue(drawEnd);
            closeWindow(drawEnd, measurable);
            ++counters.deferredBookkeeping;
        }

        reborn::ensureHud(totalFrames);
    }
};
