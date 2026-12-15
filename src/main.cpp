#include <Geode/Geode.hpp>
#include "config.hpp"

using namespace geode::prelude;

// Minimum Reborn entry point.
//
// Everything the mod does is installed by Geode hooks (CCSprite, CCParticleSystemQuad,
// CCDirector, CCScheduler, PauseLayer). No hook is installed repeatedly and there is no
// background thread. Loading only snapshots the settings and applies the Windows system
// tuning; a failure in system tuning is harmless because every call is checked.

$on_mod(Loaded) {
    // Listener first: profile-owned edits flip the profile to Custom and refresh
    // immediately from then on. The first refresh below adopts (never applies) the
    // stored profile, so existing users' settings survive the upgrade untouched.
    reborn::installSettingListener();
    reborn::refreshConfig();
    auto const& cfg = reborn::config();
    log::info(
        "Minimum Reborn loaded: enabled={}, rendererOptimized={}, spriteFastPath={}, "
        "particles(idle={}, cull={}, cap={}/{}, budget={}), batchCulling={}, customShaderFilter={}, "
        "gpuBatchCull={}, compactBatchUpload={}, renderGate={} ({} fps), overlay={}, profile={}, "
        "forceBackend={} (detected: {} until first drawn frames)",
        cfg.enabled,
        cfg.rendererOptimized,
        cfg.spriteFastPath,
        cfg.skipIdleParticles,
        cfg.cullOffscreenParticles,
        cfg.capParticles,
        cfg.particleCap,
        cfg.spawnBudget,
        cfg.batchCulling,
        cfg.customShaderFilter,
        cfg.gpuBatchCull,
        cfg.compactBatchUpload,
        cfg.renderGate,
        static_cast<int>(cfg.renderGateFps),
        cfg.showOverlay,
        reborn::profileNameForLog(cfg.profile),
        reborn::forceBackendName(cfg.forceBackend),
        reborn::detectedBackendName(reborn::detectedBackend())
    );
}
