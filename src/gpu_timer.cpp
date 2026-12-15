#include <Geode/Geode.hpp>

#ifdef GEODE_IS_WINDOWS
#include <Windows.h>
#include <chrono>
#include "config.hpp"
#include "gpu_timer.hpp"

namespace reborn {

    namespace {
        // glew32.dll exports GLEW's function-pointer tables (double-underscore data symbols),
        // not an import library this toolchain can link, so the entry points come from
        // GetProcAddress at runtime - the same pattern ModImpl uses for the game's own
        // symbols. GD initializes GLEW at startup, which fills these in.
        using GenQueries = void (APIENTRY*)(unsigned int n, unsigned int* ids);
        using BeginQuery = void (APIENTRY*)(unsigned int target, unsigned int id);
        using EndQuery = void (APIENTRY*)(unsigned int target);
        using GetQueryObjectuiv = void (APIENTRY*)(unsigned int id, unsigned int pname, unsigned int* params);

        GenQueries p_genQueries = nullptr;
        BeginQuery p_beginQuery = nullptr;
        EndQuery p_endQuery = nullptr;
        GetQueryObjectuiv p_getQueryObjectuiv = nullptr;

        // cocos OGLES headers #define these GL constants, so the mod's own are renamed.
        unsigned int const kTimeElapsedQueryTarget = 0x88BF;
        unsigned int const kQueryResult = 0x87CB;
        unsigned int const kQueryResultAvailable = 0x8866;

        bool resolveGl() {
            if (p_genQueries) return true;
            // Game-owned module only: loading a foreign glew32.dll copy ourselves would
            // hand back uninitialized table slots. If GD hasn't loaded it yet, retry
            // next second (see timerReady) instead of latching off.
            HMODULE mod = GetModuleHandleA("glew32.dll");
            if (!mod) return false;
            auto const genVar = reinterpret_cast<GenQueries*>(GetProcAddress(mod, "__glewGenQueries"));
            auto const beginVar = reinterpret_cast<BeginQuery*>(GetProcAddress(mod, "__glewBeginQuery"));
            auto const endVar = reinterpret_cast<EndQuery*>(GetProcAddress(mod, "__glewEndQuery"));
            auto const getObjVar = reinterpret_cast<GetQueryObjectuiv*>(GetProcAddress(mod, "__glewGetQueryObjectuiv"));
            if (!genVar || !beginVar || !endVar || !getObjVar) return false;
            // GLEW leaves these null when the context lacks the feature (anything below
            // GL 1.5). Null here means no GL query support yet (pre-glewInit) or at all:
            // report not-ready and let the caller retry, never cache a half-resolution.
            if (!*genVar || !*beginVar || !*endVar || !*getObjVar) return false;
            p_genQueries = *genVar;
            p_beginQuery = *beginVar;
            p_endQuery = *endVar;
            p_getQueryObjectuiv = *getObjVar;
            return true;
        }

        // Rotating ring of query objects with an explicit lifecycle per slot. The
        // pre-v2.5.0 single-query version re-began the same object while its previous
        // result was still pending, which discards that result per GL semantics — on a
        // pipelined driver the result is usually not ready one frame later, so nearly
        // every sample was thrown away and the overlay stayed "--".
        enum class QueryState : std::uint8_t { Idle, Active, Pending };
        constexpr std::size_t kQueryRingSize = 4;

        struct QuerySlot {
            unsigned int id = 0;
            QueryState state = QueryState::Idle;
        };

        QuerySlot g_ring[kQueryRingSize];
        std::size_t g_ringNext = 0;
        int g_activeSlot = -1;
        bool g_ringReady = false;
        std::chrono::steady_clock::time_point g_lastResolveAttempt{};

        bool timerReady() {
            if (g_ringReady) return true;
            // Success-only latch with throttled retry: any transient (glew32.dll not
            // loaded yet, tables null pre-glewInit, no current context) retries at most
            // once a second instead of disabling the timer for the whole session —
            // the pre-v2.5.0 behavior, where g_initialized latched before probing.
            auto const now = std::chrono::steady_clock::now();
            if (g_lastResolveAttempt.time_since_epoch().count() != 0
                && now - g_lastResolveAttempt < std::chrono::seconds(1)) {
                return false;
            }
            g_lastResolveAttempt = now;
            // Calling driver entry points with no current GL context is undefined;
            // GenQueries would silently write 0. Wait for a real context.
            if (!wglGetCurrentContext()) return false;
            if (!resolveGl()) return false;
            for (auto& slot : g_ring) {
                p_genQueries(1, &slot.id);
                if (!slot.id) return false;
                slot.state = QueryState::Idle;
            }
            g_ringReady = true;
            return true;
        }

        // Harvests every Pending result that is already available (non-blocking poll,
        // never waits on the GPU). Pending-but-unavailable slots keep their state and
        // their result — the whole point of the ring.
        void collectResults() {
            if (!g_ringReady) return;
            for (auto& slot : g_ring) {
                if (slot.state != QueryState::Pending) continue;
                unsigned int available = 0;
                p_getQueryObjectuiv(slot.id, kQueryResultAvailable, &available);
                if (!available) continue;
                unsigned int nanoseconds = 0;
                p_getQueryObjectuiv(slot.id, kQueryResult, &nanoseconds);
                slot.state = QueryState::Idle;
                // A driver answer of zero or garbage never reaches the overlay.
                double const ms = static_cast<double>(nanoseconds) / 1e6;
                if (ms > 0.0 && ms < 1000.0) {
                    counters().gpuFrameMs.store(static_cast<float>(ms));
                }
            }
        }
    }

    void gpuTimerBegin() {
        auto const& cfg = config();
        // Harvest first even when disabled, so a pending result is never stranded and
        // re-enabling later can't publish a stale frame's time.
        collectResults();
        if (!cfg.enabled || !cfg.gpuFrameTime || !glFeaturesAllowed()) {
            // Keep the overlay honest: no stale value displayed while disabled.
            counters().gpuFrameMs.store(0.f);
            return;
        }
        if (!timerReady()) return;

        // Begin only an Idle slot; if every slot is Active/Pending this frame's
        // measurement is skipped (the ring drains within a few frames at any sane
        // pipeline depth) instead of discarding a pending result.
        for (std::size_t probe = 0; probe < kQueryRingSize; ++probe) {
            std::size_t const idx = (g_ringNext + probe) % kQueryRingSize;
            if (g_ring[idx].state != QueryState::Idle) continue;
            p_beginQuery(kTimeElapsedQueryTarget, g_ring[idx].id);
            g_ring[idx].state = QueryState::Active;
            g_activeSlot = static_cast<int>(idx);
            g_ringNext = (idx + 1) % kQueryRingSize;
            return;
        }
    }

    void gpuTimerEnd() {
        // Only an actually-begun query is ended: pre-v2.5.0 one bool conflated Active
        // and Pending, so a disabled Begin still produced a spurious EndQuery every
        // frame (GL_INVALID_OPERATION) and stranded the pending state.
        if (g_activeSlot < 0) return;
        auto& slot = g_ring[static_cast<std::size_t>(g_activeSlot)];
        if (slot.state == QueryState::Active) {
            p_endQuery(kTimeElapsedQueryTarget);
            slot.state = QueryState::Pending;
        }
        g_activeSlot = -1;
    }

}

#else

namespace reborn {
    void gpuTimerBegin() {}
    void gpuTimerEnd() {}
}

#endif
