#include <Geode/Geode.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/ui/GeodeUI.hpp>
#include <Geode/ui/OverlayManager.hpp>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <string>
#include "config.hpp"
#include "frame_stats.hpp"
#include "gpu_cull.hpp"
#include "hud.hpp"
#include "rendering.hpp"

using namespace geode::prelude;

// The custom panel was removed in v2.3.0. Every setting is edited on the native Geode
// settings page, which the MR button on the pause layer opens directly; the panel this
// file used to host was the only thing here. What remains is the performance overlay
// (corner HUD) and the pause-layer button.

namespace {

    char const* bottleneckLabel(reborn::Bottleneck hint) {
        switch (hint) {
            case reborn::Bottleneck::DrawBound: return "draw path busy";
            case reborn::Bottleneck::GpuOrOther: return "GPU or wait";
            default: return "not measured";
        }
    }

    // Performance overlay. Numbers only; no color semantics.
    class StatsHud : public CCNode {
    protected:
        CCLabelBMFont* m_label = nullptr;
        std::string m_lastText;
        bool m_right = false;
        bool m_bottom = false;

        bool init() override {
            if (!CCNode::init()) return false;
            m_label = CCLabelBMFont::create("Minimum Reborn", "chatFont.fnt");
            if (!m_label) return false;
            this->addChild(m_label);
            this->schedule(schedule_selector(StatsHud::tick), 0.25f);
            this->applyLayout();
            return true;
        }

        void applyLayout() {
            auto const& cfg = reborn::config();
            auto const win = CCDirector::get()->getWinSize();
            bool const right = cfg.overlayCorner == reborn::Corner::TopRight
                            || cfg.overlayCorner == reborn::Corner::BottomRight;
            bool const bottom = cfg.overlayCorner == reborn::Corner::BottomLeft
                             || cfg.overlayCorner == reborn::Corner::BottomRight;

            if (right != m_right) {
                m_label->setAlignment(right ? kCCTextAlignmentRight : kCCTextAlignmentLeft);
                m_right = right;
            }
            m_bottom = bottom;
            m_label->setAnchorPoint({right ? 1.f : 0.f, bottom ? 0.f : 1.f});
            m_label->setPosition({
                right ? win.width - 6.f : 6.f,
                bottom ? 6.f : win.height - 6.f
            });
            m_label->setScale(cfg.overlayScale);
            m_label->setOpacity(cfg.overlayOpacity);
            m_label->setColor(ccc3(238, 241, 248));
            m_label->setVisible(cfg.showOverlay && cfg.enabled);
        }

        void tick(float) {
            auto const& cfg = reborn::config();
            this->applyLayout();
            if (!cfg.showOverlay || !cfg.enabled) return;

            auto& counters = reborn::counters();
            auto& stats = reborn::frameStats();
            std::uint32_t const fps = counters.fps.load(std::memory_order_relaxed);
            std::uint32_t const logic = counters.logicFps.load(std::memory_order_relaxed);
            double const avgMs = stats.averageFrameMs(120);
            double const p95Ms = stats.percentileFrameMs(120, 0.95);
            double const lowFps = stats.onePercentLowFps(240);
            double const workMs = stats.averageWorkMs(60);

            // Backend line (shared by Detailed always / Compact only when noteworthy).
            // requested vs detected, stated plainly: GD 2.2081 on Windows is OpenGL-only,
            // so a Vulkan/Direct3D 11 request can never become "active" inside the game.
            char backendText[320];
            {
                auto const requested = cfg.forceBackend;
                auto const detected = reborn::detectedBackend();
                char const* reqName = reborn::forceBackendName(requested);
                if (detected == reborn::DetectedBackend::Unknown) {
                    std::snprintf(backendText, sizeof(backendText),
                        "probing... | GL features off until OpenGL confirmed (requested %s)", reqName);
                }
                else if (detected == reborn::DetectedBackend::NoGlContext) {
                    std::snprintf(backendText, sizeof(backendText),
                        "no OpenGL context observed (not OpenGL) - GL features disabled, original draws used (requested %s)",
                        reqName);
                }
                else if (requested == reborn::ForceBackend::Vulkan) {
                    std::snprintf(backendText, sizeof(backendText),
                        "Vulkan requested - game is OpenGL (GD 2.2081 default); mod cannot switch backends | detected OpenGL | GL features on");
                }
                else if (requested == reborn::ForceBackend::Direct3D11) {
                    std::snprintf(backendText, sizeof(backendText),
                        "Direct3D 11 requested - unsupported in GD 2.2081, treated as Auto | detected OpenGL | GL features on");
                }
                else if (requested == reborn::ForceBackend::OpenGL) {
                    std::snprintf(backendText, sizeof(backendText),
                        "OpenGL requested | detected OpenGL | GL features on");
                }
                else {
                    std::snprintf(backendText, sizeof(backendText),
                        "Auto (game default) | detected OpenGL | GL features on");
                }
            }

            char text[1536];
            if (cfg.overlayDetailed) {
                char lowText[32];
                if (lowFps > 0.5) std::snprintf(lowText, sizeof(lowText), "%.0f", lowFps);
                else std::snprintf(lowText, sizeof(lowText), "--");
                char gpuText[32];
                float const gpuMs = counters.gpuFrameMs.load(std::memory_order_relaxed);
                bool const gpuUsable = cfg.gpuFrameTime && reborn::glFeaturesAllowed();
                if (gpuUsable && gpuMs >= 0.01f) std::snprintf(gpuText, sizeof(gpuText), "%.2f ms", gpuMs);
                else std::snprintf(gpuText, sizeof(gpuText), "--");

                // Features that default off must SAY they are off, or "off" and "broken"
                // are indistinguishable (the pre-v2.5.0 overlay showed raw zeroes).
                auto counterOrOff = [](bool on, std::uint64_t value, char* out, std::size_t outSize) {
                    if (on) std::snprintf(out, outSize, "%llu", static_cast<unsigned long long>(value));
                    else std::snprintf(out, outSize, "-- (off)");
                };
                char suppText[32], traceText[32], gpuBatchesText[32], gpuQuadsText[32];
                counterOrOff(cfg.particleSuppression,
                    counters.particleSimsSuppressed.load(std::memory_order_relaxed), suppText, sizeof(suppText));
                counterOrOff(cfg.shaderTrace,
                    counters.shaderTraceBinds.load(std::memory_order_relaxed), traceText, sizeof(traceText));
                counterOrOff(cfg.gpuBatchCull, reborn::gpuCullBatchesSubmitted(), gpuBatchesText, sizeof(gpuBatchesText));
                counterOrOff(cfg.gpuBatchCull, reborn::gpuCullQuadsScanned(), gpuQuadsText, sizeof(gpuQuadsText));

                // "Other" ineligibility = every bucket except program/budget (the two a
                // tester acts on first). Denominators (draws/quads) are shown because
                // scans==0 means nothing without them.
                std::uint64_t const ineligOther =
                    counters.batchIneligibleTooLarge.load(std::memory_order_relaxed)
                    + counters.batchIneligibleCapacity.load(std::memory_order_relaxed)
                    + counters.batchIneligibleNoAtlasData.load(std::memory_order_relaxed)
                    + counters.batchIneligibleVbo.load(std::memory_order_relaxed)
                    + counters.batchIneligibleManualSort.load(std::memory_order_relaxed)
                    + counters.batchIneligibleGrid.load(std::memory_order_relaxed);

                std::snprintf(
                    text, sizeof(text),
                    "%u FPS%s | avg %.1f ms | p95 %.1f ms | 1%% low %s\n"
                    "logic %u/s | draw %.2f ms (worst %.2f ms) | gpu %s | %s | renderer %s\n"
                    "scene %u/%u/s | sprite fast-out %u/s | particles %u/%u/s | editor %u/%u/s | capped %u/s | noopset %u/s\n"
                    "batch draws %llu (%llu q) scans %llu culls %llu | culled %u q/s fully %llu empty %llu\n"
                    "inelig prog %llu bud %llu large %llu other %llu | proj %llu nocull %llu | seg %llu tierB %llu partial %llu\n"
                    "compact %llu (saved %llu B)\n"
                    "sims supp %s | trace binds %s | gpu batches %s | gpu quads %s\n"
                    "backend: %s",
                    fps,
                    counters.throttled.load(std::memory_order_relaxed) ? " (background)" : "",
                    avgMs, p95Ms, lowText,
                    logic, workMs, stats.worstWorkMs(240), gpuText,
                    bottleneckLabel(static_cast<reborn::Bottleneck>(counters.bottleneck.load(std::memory_order_relaxed))),
                    cfg.rendererOptimized ? "optimized" : "engine",
                    counters.sceneCulledPerSec.load(std::memory_order_relaxed),
                    counters.sceneExaminedPerSec.load(std::memory_order_relaxed),
                    counters.spriteSkipsPerSec.load(std::memory_order_relaxed),
                    counters.particleSkipsPerSec.load(std::memory_order_relaxed),
                    counters.particleExaminedPerSec.load(std::memory_order_relaxed),
                    counters.editorCulledPerSec.load(std::memory_order_relaxed),
                    counters.editorExaminedPerSec.load(std::memory_order_relaxed),
                    counters.cappedPerSec.load(std::memory_order_relaxed),
                    counters.noopSettersPerSec.load(std::memory_order_relaxed),
                    static_cast<unsigned long long>(counters.batchDraws.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(counters.batchQuads.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(counters.batchScans.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(counters.batchCulls.load(std::memory_order_relaxed)),
                    counters.batchQuadsCulledPerSec.load(std::memory_order_relaxed),
                    static_cast<unsigned long long>(counters.batchFullyCulled.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(counters.emptyBatchDrawsSkipped.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(counters.batchIneligibleProgram.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(counters.batchIneligibleBudget.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(counters.batchIneligibleTooLarge.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(ineligOther),
                    static_cast<unsigned long long>(counters.batchProjectionRejected.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(counters.batchScansNoCull.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(counters.batchSegmentedDraws.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(counters.batchTierUnverified.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(counters.batchPartialUploads.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(counters.batchCompactDraws.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(counters.batchCompactBytesSaved.load(std::memory_order_relaxed)),
                    suppText, traceText, gpuBatchesText, gpuQuadsText,
                    backendText
                );
            }
            else {
                // Compact stays one line on the happy path (Auto + detected OpenGL);
                // the backend line appears only when there is something to explain.
                bool const backendWorthShowing = cfg.forceBackend != reborn::ForceBackend::Auto
                    || reborn::detectedBackend() != reborn::DetectedBackend::OpenGL;
                if (backendWorthShowing) {
                    std::snprintf(
                        text, sizeof(text), "%u FPS | %.1f ms | 1%% low %.0f\nbackend: %s",
                        fps, avgMs, lowFps, backendText
                    );
                }
                else {
                    std::snprintf(
                        text, sizeof(text), "%u FPS | %.1f ms | 1%% low %.0f",
                        fps, avgMs, lowFps
                    );
                }
            }

            if (m_lastText != text) {
                m_lastText = text;
                m_label->setString(text);
            }
        }

    public:
        static StatsHud* create() {
            auto* ret = new StatsHud();
            if (ret && ret->init()) {
                ret->autorelease();
                return ret;
            }
            CC_SAFE_DELETE(ret);
            return nullptr;
        }
    };

    bool g_hudCreated = false;
}

void openRebornSettings() {
    // Create the overlay now rather than after 120 drawn frames, so flipping overlay
    // settings here shows an immediate result when the popup closes.
    reborn::ensureHud(999999);
    openSettingsPopup(Mod::get(), true);
}

void installPanelButton(CCNode* layer, CCNode* target, SEL_MenuHandler selector) {
    float const width = 48.f;
    auto* holder = CCNode::create();
    holder->setContentSize({width, width});

    if (auto* icon = CCSprite::create("icon-button.png"_spr)) {
        float const h = icon->getContentSize().height;
        icon->setScale(h > 0.f ? 34.f / h : 1.f);
        icon->setPosition({width / 2.f, width / 2.f});
        holder->addChild(icon, 1);
    }

    auto* button = CCMenuItemSpriteExtra::create(holder, target, selector);
    if (!button) return;
    button->setID("reborn-button"_spr);

    auto* menu = CCMenu::create();
    if (!menu) return;
    menu->setID("reborn-menu"_spr);
    menu->addChild(button);
    menu->setPosition({0.f, 0.f});

    auto* director = CCDirector::get();
    auto const win = director->getWinSize();
    auto const visible = director->getVisibleSize();
    auto const visibleOrigin = director->getVisibleOrigin();
    // Clamp the button CENTER inside the visible rect (origin-aware, half-size margin):
    // the old min/max against visible.width alone could push it off-edge on displays
    // with a non-zero visible origin.
    float const x = std::clamp(
        win.width / 2.f + 205.f,
        visibleOrigin.x + 24.f, visibleOrigin.x + visible.width - 24.f
    );
    float const y = std::clamp(
        win.height / 2.f - 11.f,
        visibleOrigin.y + 24.f, visibleOrigin.y + visible.height - 24.f
    );
    button->setPosition({x, y});
    menu->setTouchPriority(-600);
    layer->addChild(menu, 100);
}

namespace reborn {
    void ensureHud(unsigned int totalFrames) {
        // Create early and let applyLayout control visibility; an overlay created only
        // after frame 300 never appears if the setting is flipped later.
        if (totalFrames < 120) return;
        auto* overlay = OverlayManager::get();
        if (!overlay) return;
        // Revalidate against the live tree instead of trusting g_hudCreated forever:
        // if the overlay manager ever drops/recreates its content, the bool used to
        // stay true and the HUD never came back.
        if (overlay->getChildByID("minimum-reborn-hud"_spr)) {
            g_hudCreated = true;
            return;
        }
        if (g_hudCreated) g_hudCreated = false;
        if (auto* hud = StatsHud::create()) {
            hud->setID("minimum-reborn-hud"_spr);
            overlay->addChild(hud, 99999);
            g_hudCreated = true;
        }
    }
}

class $modify(RebornPauseLayer, PauseLayer) {
    void customSetup() {
        PauseLayer::customSetup();
        installPanelButton(this, this, menu_selector(RebornPauseLayer::onOpenReborn));
    }

    void onOpenReborn(CCObject*) {
        openRebornSettings();
    }
};
