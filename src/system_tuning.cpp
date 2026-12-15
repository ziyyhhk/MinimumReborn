#include <Geode/Geode.hpp>
#include "config.hpp"

#ifdef GEODE_IS_WINDOWS
#include <Windows.h>
#include <timeapi.h>
// winmm is linked canonically in CMakeLists.txt; no #pragma comment(lib) needed here.
#endif

using namespace geode::prelude;

// System tuning (Windows only; no-op elsewhere).
//
// These are frame-pacing fixes that are not the game's fault:
//   * 1 ms timer resolution: by default Windows wakes sleeping threads every ~15.6 ms, so a
//     frame that waits for the next vblank can oversleep. timeBeginPeriod(1) asks for 1 ms
//     wakeups (per process on Windows 10 2004+). Undone when the setting is switched off.
//   * Power throttling opt-out: Windows can silently put a background-flagged process on
//     efficiency cores / lower clocks (EcoQoS). The process opts out.
//   * Process priority: optional. Normal by default; High can starve OBS/Discord, so it is
//     never applied automatically.
//
// Every call is only made when the wanted state differs from the applied state, so this is
// safe to call after each config refresh.

namespace reborn {

#ifdef GEODE_IS_WINDOWS

    namespace {

        // Same layout as PROCESS_POWER_THROTTLING_STATE, declared locally so the build does
        // not depend on the Windows SDK version the runner happens to have.
        struct PowerThrottlingState {
            ULONG version;
            ULONG controlMask;
            ULONG stateMask;
        };

        constexpr ULONG kPowerThrottlingVersion = 1;
        constexpr ULONG kPowerThrottlingExecutionSpeed = 0x1;
        constexpr int kProcessPowerThrottling = 4; // PROCESS_INFORMATION_CLASS::ProcessPowerThrottling

        using SetProcessInformationFn = BOOL(WINAPI*)(HANDLE, int, LPVOID, DWORD);

        bool g_timerApplied = false;
        bool g_throttleOptOutApplied = false;
        bool g_throttleUnsupported = false;
        bool g_throttleFailureLogged = false;
        Priority g_priorityApplied = Priority::Normal;
        bool g_priorityInitialized = false;

        // Returns true only when the OS accepted the change. Pre-v2.5.0 this returned
        // void and the caller latched "applied" unconditionally, so a failed call
        // (unsupported class, missing export) silently never applied and never retried.
        bool setPowerThrottlingOptOut(bool optOut) {
            HMODULE kernel = GetModuleHandleA("kernel32.dll");
            if (!kernel) return false;
            auto fn = reinterpret_cast<SetProcessInformationFn>(
                reinterpret_cast<void*>(GetProcAddress(kernel, "SetProcessInformation"))
            );
            if (!fn) {
                g_throttleUnsupported = true;  // pre-Win10-1709 kernel32: never retry
                return false;
            }

            PowerThrottlingState state{};
            state.version = kPowerThrottlingVersion;
            if (optOut) {
                state.controlMask = kPowerThrottlingExecutionSpeed;
                state.stateMask = 0;
            }
            if (fn(GetCurrentProcess(), kProcessPowerThrottling, &state, sizeof(state))) {
                return true;
            }
            if (!g_throttleFailureLogged) {
                g_throttleFailureLogged = true;
                log::warn(
                    "Minimum Reborn: power-throttling opt-out rejected by Windows (error {}); "
                    "will retry on the next settings refresh",
                    static_cast<unsigned long>(GetLastError())
                );
            }
            return false;
        }

        DWORD priorityClassFor(Priority p) {
            switch (p) {
                case Priority::AboveNormal: return ABOVE_NORMAL_PRIORITY_CLASS;
                case Priority::High: return HIGH_PRIORITY_CLASS;
                default: return NORMAL_PRIORITY_CLASS;
            }
        }
    }

    void applySystemTuning() {
        auto const& cfg = config();

        bool const wantTimer = cfg.enabled && cfg.timerResolution;
        if (wantTimer != g_timerApplied) {
            if (wantTimer) {
                if (timeBeginPeriod(1) == TIMERR_NOERROR) g_timerApplied = true;
            }
            else if (timeEndPeriod(1) == TIMERR_NOERROR) {
                // Only drop the applied flag on success: an unchecked failure here
                // (pre-v2.5.0) desynced the count, leaking one timer reference.
                g_timerApplied = false;
            }
        }

        bool const wantOptOut = cfg.enabled && cfg.disablePowerThrottling;
        if (!g_throttleUnsupported && wantOptOut != g_throttleOptOutApplied) {
            // Only latch on OS acceptance (see setPowerThrottlingOptOut).
            if (setPowerThrottlingOptOut(wantOptOut)) {
                g_throttleOptOutApplied = wantOptOut;
            }
        }

        if (!g_priorityInitialized) {
            // Initialize from the OS once: if GD was launched elevated, the old assumed
            // "Normal" made want==applied skip SetPriorityClass entirely, and the UI
            // said Normal while the process stayed High.
            g_priorityInitialized = true;
            switch (GetPriorityClass(GetCurrentProcess())) {
                case HIGH_PRIORITY_CLASS:
                case REALTIME_PRIORITY_CLASS:
                    g_priorityApplied = Priority::High;
                    break;
                case ABOVE_NORMAL_PRIORITY_CLASS:
                    g_priorityApplied = Priority::AboveNormal;
                    break;
                default:
                    break;  // Normal (or exotic classes we don't manage): keep assumption
            }
        }

        Priority const wantPriority = cfg.enabled ? cfg.priority : Priority::Normal;
        if (wantPriority != g_priorityApplied) {
            if (SetPriorityClass(GetCurrentProcess(), priorityClassFor(wantPriority))) {
                g_priorityApplied = wantPriority;
            }
        }
    }

    void shutdownSystemTuning() {
        // Best-effort undo of everything applySystemTuning may have set. Geode 5.11.2
        // has no mod-unload hook available to this mod, so today this runs only if a
        // future lifecycle hook calls it; the in-mod master switch remains the
        // supported undo path (refreshConfig -> applySystemTuning with enabled=false).
        if (g_timerApplied && timeEndPeriod(1) == TIMERR_NOERROR) {
            g_timerApplied = false;
        }
        if (g_throttleOptOutApplied && !g_throttleUnsupported) {
            if (setPowerThrottlingOptOut(false)) {
                g_throttleOptOutApplied = false;
            }
        }
        if (g_priorityApplied != Priority::Normal) {
            if (SetPriorityClass(GetCurrentProcess(), NORMAL_PRIORITY_CLASS)) {
                g_priorityApplied = Priority::Normal;
            }
        }
    }

#else

    void applySystemTuning() {}
    void shutdownSystemTuning() {}

#endif
}
