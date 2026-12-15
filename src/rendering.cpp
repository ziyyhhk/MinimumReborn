#include <Geode/Geode.hpp>
#ifdef GEODE_IS_WINDOWS
#include <gl/GL.h>
#endif
#include <Geode/cocos/effects/CCGrid.h>
#include <Geode/cocos/kazmath/include/kazmath/GL/matrix.h>
#include <Geode/cocos/shaders/CCGLProgram.h>
#include <Geode/cocos/shaders/CCShaderCache.h>
#include <Geode/cocos/shaders/ccGLStateCache.h>
#include <Geode/cocos/misc_nodes/CCRenderTexture.h>
#include <Geode/cocos/textures/CCTextureAtlas.h>
#include <Geode/modify/CCGLProgram.hpp>
#include <Geode/modify/CCParticleSystem.hpp>
#include <Geode/modify/CCParticleSystemQuad.hpp>
#include <Geode/modify/CCNode.hpp>
#include <Geode/modify/CCSprite.hpp>
#include <Geode/modify/CCSpriteBatchNode.hpp>
#include <Geode/modify/CCTextureAtlas.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/LevelEditorLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/ShaderLayer.hpp>
#include <Geode/utils/cocos.hpp>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include "config.hpp"
#include "gpu_cull.hpp"
#include "rendering.hpp"

using namespace geode::prelude;

// Optimized draw path
//
// Everything in this file runs inside the game's normal draw traversal. Each function can
// skip a draw submission; none of them changes transforms, updates, physics, timers or input.
// With renderer mode = Engine (or the master switch off) every hook calls the original
// cocos2d function unchanged.
//
// ---------------------------------------------------------------------------------------
// 1. CCSprite fast-out
// ---------------------------------------------------------------------------------------
// CCSprite::draw always sets up the quad, updates the model-view-projection uniform, binds
// the program/texture and submits a draw call. Sprites that cannot produce a pixel still pay
// all of it:
//   * opacity 0              (faded-out decorations, hidden effect layers)
//   * scale 0 on either axis (collapsed sprites)
//   * empty content size     (placeholder sprites with no quad)
// Skipping draw() for exactly those cases cannot change the image: the quad covers zero
// pixels, children are drawn by visit() independently of the parent's draw(), and no shared
// state is set up for anyone else.
//
// ---------------------------------------------------------------------------------------
// 2. Scene visibility culling (sprites)
// ---------------------------------------------------------------------------------------
// A sprite whose whole quad is outside the viewport (plus a margin) cannot contribute a
// pixel. The test is done per sprite, in world coordinates:
//
//   * the parent's world basis (origin + two unit vectors) is computed once per frame per
//     parent and cached. In a level thousands of objects share one parent, so the expensive
//     convertToWorldSpace walk is paid a handful of times per frame, not per object.
//   * the sprite is reduced to a circle around its anchor point: radius = distance from the
//     anchor to the farthest corner of the unrotated bounding box, scaled by the parent. A
//     rotation happens about the anchor in cocos2d, so that circle covers the sprite at any
//     rotation and any scale - the test can never reject a visible sprite because of rotation.
//   * the circle is tested against the viewport expanded by the configured margin, which
//     absorbs camera movement between one test and the next.
//   * no parent, non-finite values, empty bounds or a degenerate basis all answer "draw".
//
// Only draw() is skipped. visit() still runs, so node updates, animations, triggers, children
// and physics are completely untouched.
//
// ---------------------------------------------------------------------------------------
// 3. Particle systems
// ---------------------------------------------------------------------------------------
// * Idle: no draw at all at zero live particles.
// * Off-screen: a live particle system whose live particles lie fully outside the visible
//   rect is not drawn. The AABB is measured from the actual particle positions of this
//   frame (plus each particle's own size), mapped to the world through the emitter's own
//   rotation, scale and origin, and tested against the expanded viewport with the same
//   world-space corner test the sprite fast-out uses. It still updates (unless
//   suppression is on), so emission timing, lifetimes and motion are unchanged. Covers
//   Relative, Grouped AND Free position types (Free since v2.6.0, using stock's
//   world-space translation correction) for non-batched systems; batched systems draw in
//   batch-node space and are always drawn. There is no emitter-on-screen shortcut: an
//   on-screen emitter can spray every particle off-screen.
// * Pool cap: clamping the requested pool BEFORE the original initWithTotalParticles runs
//   means the particle, quad and index buffers are all allocated for the capped size, so no
//   code can ever index past its buffer. Only affects systems created afterwards.
// * Spawn budget: once N systems have been created in one frame during a level, further
//   systems still exist but get a pool of 4, so an effect burst looks thinner instead of
//   stalling the frame. Off by default.
//
// Culling modes: Conservative keeps a generous margin (default). Aggressive keeps a small
// one and is meant for checking how much draw work the culling actually removes. Both are
// draw-only.
//
// ---------------------------------------------------------------------------------------
// 4. Batched level objects: per-quad filtering
// ---------------------------------------------------------------------------------------
// Level objects are submitted through CCSpriteBatchNode::draw, one GL draw per batch. A
// batch can hold thousands of quads. GD's visibility pass hides an object by collapsing its
// four vertices to (0,0,0), but the batch still uploads and shades every hidden quad.
//
// This path keeps the batch's single GL draw, its blend state and its atlas order, and
// rewrites only the index list so that quads which cannot produce a pixel are not submitted:
//
//   * zero-area quads (GD's hidden objects, collapsed sprites) are dropped;
//   * quads whose four projected corners lie fully outside the clip volume plus a small
//     margin are dropped. Every surviving quad keeps its original position in atlas order,
//     so overlapping objects blend in exactly the same sequence as before.
//
// Safety rules, all fail-open:
//   * only the stock PositionTextureColor program is filtered, or - on Windows - a custom
//     program whose vertex stage is verified byte-identical to the stock pass-through, the
//     shape of fragment-only effects. A spatial distortion that could move vertices always
//     draws untouched.
//   * no active grid; a grid redirects rendering and invalidates the screen-space test.
//   * the child updateTransform pass runs first - exactly where the original runs it - and
//     getTotalQuads() is read again afterwards because the pass can grow the atlas.
//   * each vertex is projected through P * MV. A non-finite value, w <= 0, an unusual
//     projection or more than 16,383 quads falls back to the original draw.
//   * the filtered index list lives in the mod's own buffer. The atlas's VBO and index
//     buffer are never modified, except for the normal dirty upload, which uploads the same
//     full [0,total) range the original draw would.
//   * a per-frame scan budget of 65,536 quads bounds the CPU cost. A batch that does not fit
//     in the remaining budget is drawn untested.
//   * if no quad survives, the GL submission is skipped entirely. The atlas dirty flag is
//     left set, so the next draw that needs the buffer uploads it once, normally.
//
// Only draw() is affected; visit(), updates, triggers, physics and object management are
// untouched.
//
// ---------------------------------------------------------------------------------------
// 5. What "shader culling" can honestly mean here
// ---------------------------------------------------------------------------------------
// cocos2d-x sets up the shader per node inside draw(): CCGLProgram activation, the vertex
// attribute pointers, the texture bind and only then the draw call. Every skip in this file
// returns *before* that sequence, so the work that is actually avoided per skipped node is:
//   * the program activation and uniform setup (texture, GL state),
//   * the vertex attribute pointers,
//   * the draw call itself (and for a particle system, the per-frame quad buffer rebuild),
//   * the fragment work those triangles would have produced.
// That is the defensible version of "avoiding shader setup for objects that will not be
// rendered", and it is measured: the counters on the Detailed overlay only move when a draw()
// call is really not submitted.
//
// What is NOT done, because the engine does not allow it safely from a mod:
//   * no shader is compiled, replaced or re-bound, and no GL program cache is kept - the
//     bindings GD uses are per-node and can change under a batch, so caching them would
//     change state that other nodes depend on;
//   * no draw is reordered, merged or re-batched, so blending, glow, clipping and z-order
//     stay exactly as the game produced them;
//   * no object is culled on its center alone - sprites use a rotation-safe circle around
//     the node position covering the whole diagonal, particle systems add their worst-case
//     reach (speed, life, acceleration, radius, position variance and particle size) scaled
//     to world units, and both keep a margin;
//   * no geometry is rewritten in the atlas and no batch is split, merged or reordered. The
//     filtered path only selects a subset of the atlas's existing quads through its own
//     index list, in atlas order; every kept quad is byte-identical to the original draw.
//
// What this is NOT: a replacement renderer. Draw order, blending, glow, clipping, shaders and
// texture state are untouched because every kept draw still goes through the original
// cocos2d function in the original order.

namespace reborn {

    // ---------------------------------------------------------------------------------------
    // Dirty-range atlas upload tracking (v2.6.0)
    // ---------------------------------------------------------------------------------------
    // The stock draw uploads the WHOLE atlas vertex buffer (total x 96 bytes) whenever
    // any single quad in it changed. In a dense level with one moving group that is
    // megabytes per frame for a handful of changed quads. This tracks, per atlas, the
    // min/max quad index written through CCTextureAtlas::updateQuad since the last
    // upload, plus whether the VBO is known to hold a complete upload of the current
    // total/capacity. When it is, uploadAtlasVerticesIfDirty uploads only the recorded
    // byte range; the rest of the VBO already holds the current bytes. ANY doubt -
    // unknown atlas, total/capacity changed, structural insert/remove/resize (hooked,
    // invalidates the slot), range spanning >75% of the atlas - falls back to the full
    // upload, which re-establishes the known-complete state. Main thread only, fixed
    // 64-slot direct-mapped table, no allocation.
    struct AtlasUploadSlot {
        CCTextureAtlas* atlas = nullptr;
        unsigned int uploadedTotal = 0;  // total the VBO is known-complete for (0 = unknown)
        unsigned int capacity = 0;
        unsigned int dirtyMin = 0;
        unsigned int dirtyMax = 0;
        bool hasRange = false;
    };

    AtlasUploadSlot g_atlasSlots[64];

    AtlasUploadSlot& atlasSlotFor(CCTextureAtlas* atlas) {
        auto const idx = static_cast<std::size_t>(
            (reinterpret_cast<std::uintptr_t>(atlas) >> 4u) % 64u
        );
        AtlasUploadSlot& slot = g_atlasSlots[idx];
        if (slot.atlas != atlas) {
            slot = AtlasUploadSlot{};
            slot.atlas = atlas;
        }
        return slot;
    }

    void noteAtlasQuadDirty(CCTextureAtlas* atlas, unsigned int index) {
        if (!atlas) return;
        AtlasUploadSlot& slot = atlasSlotFor(atlas);
        if (!slot.hasRange) {
            slot.dirtyMin = slot.dirtyMax = index;
            slot.hasRange = true;
        }
        else {
            if (index < slot.dirtyMin) slot.dirtyMin = index;
            if (index > slot.dirtyMax) slot.dirtyMax = index;
        }
    }

    void invalidateAtlasUpload(CCTextureAtlas* atlas) {
        if (!atlas) return;
        AtlasUploadSlot& slot = atlasSlotFor(atlas);
        slot.uploadedTotal = 0;
        slot.capacity = 0;
        slot.hasRange = false;
    }

    // Uploads the atlas dirty range and clears the dirty flag. Shared by the CPU, GPU
    // and segmented filter paths. Full-range upload is byte-identical to the original
    // draw; a dirty-range upload writes exactly the quads recorded since the VBO was
    // last known-complete (see above) and leaves the rest untouched.
    // Reads m_pQuads directly: CCTextureAtlas::getQuads() sets m_bDirty on every call
    // upstream, which would force a full upload per filtered batch even when nothing
    // changed (pre-v2.5.0 waste; the original draw reads the field directly too).
    void uploadAtlasVerticesIfDirty(CCTextureAtlas* atlas, unsigned int total) {
        glBindBuffer(GL_ARRAY_BUFFER, atlas->m_pBuffersVBO[0]);
        if (atlas->m_bDirty) {
            AtlasUploadSlot& slot = atlasSlotFor(atlas);
            unsigned int const rangeQuads = slot.hasRange
                ? (slot.dirtyMax - slot.dirtyMin + 1u)
                : total;
            bool const canPartial = slot.hasRange
                && slot.uploadedTotal == total
                && slot.capacity == atlas->getCapacity()
                && slot.dirtyMax < total
                && static_cast<std::uint64_t>(rangeQuads) * 4ull <= static_cast<std::uint64_t>(total) * 3ull;
            if (canPartial) {
                glBufferSubData(
                    GL_ARRAY_BUFFER,
                    static_cast<GLsizeiptr>(sizeof(ccV3F_C4B_T2F_Quad) * slot.dirtyMin),
                    static_cast<GLsizeiptr>(sizeof(ccV3F_C4B_T2F_Quad) * rangeQuads),
                    atlas->m_pQuads + slot.dirtyMin
                );
                counters().batchPartialUploads.fetch_add(1, std::memory_order_relaxed);
                counters().batchPartialBytesSaved.fetch_add(
                    static_cast<std::uint64_t>(sizeof(ccV3F_C4B_T2F_Quad) * (total - rangeQuads)),
                    std::memory_order_relaxed
                );
            }
            else {
                glBufferSubData(
                    GL_ARRAY_BUFFER, 0,
                    static_cast<GLsizeiptr>(sizeof(ccV3F_C4B_T2F_Quad) * total),
                    atlas->m_pQuads
                );
                slot.uploadedTotal = total;
                slot.capacity = atlas->getCapacity();
            }
            atlas->m_bDirty = false;
            slot.hasRange = false;
        }
        glBindBuffer(GL_ARRAY_BUFFER, 0);
    }

    // Enables PosColorTex attributes and binds the interleaved pointers against the given
    // vertex buffer (optionally offset into it). The buffer binding captured at
    // glVertexAttribPointer time persists.
    void setupVertexAttribsForBufferOffset(GLuint vbo, std::size_t byteOffset) {
        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        ccGLEnableVertexAttribs(kCCVertexAttribFlag_PosColorTex);
        GLsizei const stride = static_cast<GLsizei>(sizeof(ccV3F_C4B_T2F));
        auto const ptr = [byteOffset](std::size_t fieldOffset) {
            return reinterpret_cast<GLvoid const*>(byteOffset + fieldOffset);
        };
        glVertexAttribPointer(
            kCCVertexAttrib_Position, 3, GL_FLOAT, GL_FALSE, stride,
            ptr(offsetof(ccV3F_C4B_T2F, vertices))
        );
        glVertexAttribPointer(
            kCCVertexAttrib_Color, 4, GL_UNSIGNED_BYTE, GL_TRUE, stride,
            ptr(offsetof(ccV3F_C4B_T2F, colors))
        );
        glVertexAttribPointer(
            kCCVertexAttrib_TexCoords, 2, GL_FLOAT, GL_FALSE, stride,
            ptr(offsetof(ccV3F_C4B_T2F, texCoords))
        );
        glBindBuffer(GL_ARRAY_BUFFER, 0);
    }

    void setupVertexAttribsForBuffer(GLuint vbo) {
        setupVertexAttribsForBufferOffset(vbo, 0);
    }

    void setupAtlasVertexAttribs(CCTextureAtlas* atlas) {
        setupVertexAttribsForBuffer(atlas->m_pBuffersVBO[0]);
    }

}

namespace {

    struct ViewRect {
        double left = 0.0;
        double bottom = 0.0;
        double right = 0.0;
        double top = 0.0;
        bool valid = false;
    };

    ViewRect g_view;
    unsigned g_frameId = 1;
    std::uint64_t g_frameCreatedBase = 0;
    bool g_editorFrame = false;

    // Per-frame snapshot of the switches the draw hooks consult. Reading them costs one
    // bool test per node instead of a config lookup plus several field reads, which
    // matters because the sprite hook runs tens of thousands of times per frame.
    // Everything is refreshed once in renderFrameBegin(), on the same thread that draws,
    // AFTER any due config refresh, so the whole frame shares one generation. Declared
    // here (top of file) because batch eligibility reads it too.
    struct Flags {
        bool any = false;
        bool spriteFastPath = false;
        bool sceneCull = false;
        bool editorCull = false;
        bool particleIdle = false;
        bool particleCull = false;
        bool editor = false;
        bool batchCull = false;
        bool customShaderFilter = false;
        bool gpuBatchCull = false;
        bool compactBatch = false;
        bool shaderTrace = false;
        // Particle simulation suppression, fully gated at snapshot time (enabled +
        // Optimized + setting + the active scene's cull policy). The update hook runs
        // in scheduler phase and reads this snapshot from the previous frame.
        bool particleSuppress = false;
        bool noopSetterGuard = false;
        bool shaderRtCap = false;
        float shaderRtScale = 0.5f;
        double sceneMargin = 160.0;
        double editorMargin = 160.0;
        double particleMargin = 128.0;
        double suppressMargin = 128.0;
    };

    Flags g_flags;

    // Batch culling scans every quad in the atlas, which is cheap per quad but could add
    // up in a level with giant batches. This is the per-frame CPU budget, in quads. Once
    // it is spent, batches are drawn untested for the rest of the frame - the cost of the
    // feature is capped no matter how big the scene is.
    // Bounds the CPU cost; a dense shader level can carry ~50k quads per frame, so the cap
    // is the whole GD object limit rather than a guess at typical density.
    constexpr std::uint64_t kBatchScanBudget = 65536;
    std::uint64_t g_batchScanBudget = kBatchScanBudget;

    // Local -> world mapping of a node: world = origin + x * ux + y * uy.
    struct Basis {
        CCPoint origin;
        CCPoint ux;
        CCPoint uy;
    };

    struct Slot {
        CCNode const* node = nullptr;
        // A node freed and reallocated at the same address inside one frame would otherwise
        // be handed back the previous occupant's basis, so the entry also carries two cheap
        // identity fields that differ for any different node.
        CCNode const* parent = nullptr;
        CCPoint position{};
        unsigned frame = 0;
        Basis basis;
    };

    // Direct-mapped, rebuilt every frame because transforms change with the camera. A miss
    // overwrites the slot; nothing grows and nothing is kept across frames.
    //
    // 256 slots proved too few: a busy scene walks past the cache line of a parent that is
    // visited again later in the same frame, and every one of those misses costs three
    // convertToWorldSpace calls - the mod's own worst source of extra frame time, in the path
    // that is supposed to remove frame time. Two changes: more slots, and a one-entry memo for
    // the overwhelmingly common case of consecutive siblings sharing a parent, which makes the
    // typical cost of the test a single pointer compare.
    constexpr unsigned kTransformSlots = 1024;
    Slot g_slots[kTransformSlots];

    struct Memo {
        CCNode const* node = nullptr;
        CCNode const* parent = nullptr;
        // Position is part of the key (mirrors Slot): without it, a node moved in place
        // between sibling examines was handed the pre-move basis by the memo fast path.
        CCPoint position{};
        Basis basis;
    };

    Memo g_memo;
    unsigned g_memoFrame = 0;

    bool isFinite(float value) {
        return std::isfinite(value);
    }

    bool basisOf(CCNode* node, Basis& out) {
        if (!node) return false;

        if (g_memoFrame == g_frameId && g_memo.node == node
            && g_memo.parent == node->getParent()
            && g_memo.position.x == node->getPositionX()
            && g_memo.position.y == node->getPositionY()) {
            out = g_memo.basis;
            return true;
        }

        auto const key = reinterpret_cast<std::uintptr_t>(node);
        Slot& slot = g_slots[(key >> 4u) % kTransformSlots];
        bool const same = slot.frame == g_frameId && slot.node == node
                       && slot.parent == node->getParent()
                       && slot.position.x == node->getPositionX()
                       && slot.position.y == node->getPositionY();
        if (same) {
            out = slot.basis;
            g_memo.node = node;
            g_memo.parent = node->getParent();
            g_memo.position = slot.position;
            g_memo.basis = slot.basis;
            g_memoFrame = g_frameId;
            return true;
        }

        CCPoint const origin = node->convertToWorldSpace(ccp(0.f, 0.f));
        CCPoint const unitX = node->convertToWorldSpace(ccp(1.f, 0.f));
        CCPoint const unitY = node->convertToWorldSpace(ccp(0.f, 1.f));
        if (!isFinite(origin.x) || !isFinite(origin.y)
            || !isFinite(unitX.x) || !isFinite(unitX.y)
            || !isFinite(unitY.x) || !isFinite(unitY.y)) {
            return false;
        }

        Basis b;
        b.origin = origin;
        b.ux = ccp(unitX.x - origin.x, unitX.y - origin.y);
        b.uy = ccp(unitY.x - origin.x, unitY.y - origin.y);
        if ((b.ux.x == 0.f && b.ux.y == 0.f) || (b.uy.x == 0.f && b.uy.y == 0.f)) {
            return false;
        }

        // The viewport rect is in the running scene's space. A node detached from that
        // scene (overlay content, transient trees during transitions) must fail open
        // rather than be tested against a rect it does not live in. Walked only on a
        // cache miss, like the convertToWorldSpace calls above.
        {
            CCNode* root = node;
            while (CCNode* parent = root->getParent()) root = parent;
            auto* director = CCDirector::get();
            if (director) {
                if (auto* scene = director->getRunningScene()) {
                    if (root != scene) return false;
                }
            }
        }

        slot.node = node;
        slot.parent = node->getParent();
        slot.position = node->getPosition();
        slot.frame = g_frameId;
        slot.basis = b;
        g_memo.node = node;
        g_memo.parent = node->getParent();
        g_memo.position = slot.position;
        g_memo.basis = b;
        g_memoFrame = g_frameId;
        out = b;
        return true;
    }

    // Squared largest singular value of the basis matrix (columns ux, uy): the true
    // worst-case stretch of a sheared/rotated parent chain. The pre-v2.5.0 version took
    // max(|ux|^2, |uy|^2), which understates sigma_max^2 by up to 2x for sheared bases —
    // enough for a large sprite's edge pixels to be false-culled at the 16-unit margin.
    // Per-sprite hot path still never needs a square root of the final radius: the test
    // compares squared distance against squared radius (one sqrt here, on a miss path).
    double basisScaleSquared(Basis const& b) {
        double const a = static_cast<double>(b.ux.x) * b.ux.x + static_cast<double>(b.ux.y) * b.ux.y;
        double const c = static_cast<double>(b.uy.x) * b.uy.x + static_cast<double>(b.uy.y) * b.uy.y;
        double const dot = static_cast<double>(b.ux.x) * b.uy.x + static_cast<double>(b.ux.y) * b.uy.y;
        double const disc = (a - c) * (a - c) + 4.0 * dot * dot;
        return (a + c + std::sqrt(disc > 0.0 ? disc : 0.0)) * 0.5;
    }

    CCPoint toWorld(Basis const& b, CCPoint local) {
        return ccp(b.origin.x + local.x * b.ux.x + local.y * b.uy.x,
                   b.origin.y + local.x * b.ux.y + local.y * b.uy.y);
    }

    // Circle vs viewport expanded by margin, tested without a square root: distance
    // from the circle center to the expanded rectangle, squared, against radius squared.
    bool circleTouchesSquared(double cx, double cy, double radiusSquared, double margin) {
        if (!g_view.valid) return true;
        double const left = g_view.left - margin;
        double const bottom = g_view.bottom - margin;
        double const right = g_view.right + margin;
        double const top = g_view.top + margin;
        double const dx = cx < left ? left - cx : (cx > right ? cx - right : 0.0);
        double const dy = cy < bottom ? bottom - cy : (cy > top ? cy - top : 0.0);
        return dx * dx + dy * dy <= radiusSquared;
    }

    // True when the whole sprite is outside the expanded viewport. Conservative by
    // construction: any doubt (missing parent, bad numbers, empty bounds) answers false.
    bool spriteOffScreen(CCSprite* sprite, double margin) {
        CCNode* parent = sprite->getParent();
        if (!parent) return false;
        // The radius bound assumes a plain position/rotation/scale transform. A skewed
        // sprite can paint outside it, so skew fails open to "draw".
        if (sprite->getSkewX() != 0.f || sprite->getSkewY() != 0.f) return false;

        // The sprite's quad is contentSize * scale, placed relative to its anchor point. The
        // anchor is not queried (the binding differs between engines), so the radius covers
        // the whole diagonal measured from the node position: correct for any anchor, any
        // rotation and any scale, at the cost of keeping a few sprites that a tighter bound
        // would reject.
        CCSize const size = sprite->getContentSize();
        if (!(size.width > 0.f) || !(size.height > 0.f)) return false;

        double const scale = std::max(
            std::fabs(static_cast<double>(sprite->getScaleX())),
            std::fabs(static_cast<double>(sprite->getScaleY()))
        );
        double const radiusSquared =
            (static_cast<double>(size.width) * size.width + static_cast<double>(size.height) * size.height)
            * scale * scale;
        if (!std::isfinite(radiusSquared)) return false;

        Basis basis;
        if (!basisOf(parent, basis)) return false;

        CCPoint const center = toWorld(basis, sprite->getPosition());
        if (!isFinite(center.x) || !isFinite(center.y)) return false;

        return !circleTouchesSquared(
            center.x, center.y, radiusSquared * basisScaleSquared(basis), margin
        );
    }

    // True when a particle system cannot paint anything inside the expanded view.
    // Covers all three position types for NON-batched systems (batched systems draw in
    // batch-node space and fail open below):
    //   * Relative: stock correction uses LOCAL positions (current = node position,
    //     startPos = node position at particle init);
    //   * Free: the same stock formula, but current/startPos are WORLD positions
    //     (convertToWorldSpace at update/init), verified against cocos2d-x 2.2.1
    //     CCParticleSystem::update in v2.6.0 - previously Free was excluded entirely;
    //   * Grouped: simulation positions are already emitter-local, no correction.
    //
    // The bound is measured from the same particle data this frame draws - including the same
    // per-particle translation correction cocos2d applies, and the emitter's
    // own world basis for position, rotation and scale. The local AABB (expanded by each
    // particle's own size) is mapped through the emitter's frame; the containing
    // world-space rectangle therefore holds every quad this frame will submit. Any doubt
    // answers "draw". (GD's fork may tweak Free handling; the Conservative margin absorbs
    // small divergences, and every non-finite input fails open.)
    bool particleOffScreen(CCParticleSystem* system, double margin) {
        tCCPositionType const type = system->getPositionType();
        if (type != kCCPositionTypeRelative && type != kCCPositionTypeGrouped
            && type != kCCPositionTypeFree) return false;

        // Batched systems submit quads in the BATCH node's space, not the emitter's:
        // stock update() adds m_obPosition for batched systems and the predicted AABB
        // below (emitter basis o local pos) would be in the wrong space, risking false
        // culls/freezes. Fail open; the batch node's own draw path handles visibility.
        if (system->getBatchNode()) return false;

        // The emitter's own world basis, including its rotation and scale - not just the
        // parent's, which would under-bound a rotated or scaled emitter.
        Basis basis;
        if (!basisOf(system, basis)) return false;

        CCPoint const world = basis.origin;
        if (!isFinite(world.x) || !isFinite(world.y)) return false;

        // No emitter-on-screen shortcut (removed in v2.5.0): an on-screen emitter can
        // spray every live particle off-screen, so "emitter visible" never implied "a
        // particle is visible" — the shortcut made this cull unreachable for exactly the
        // systems worth culling, while the examined counters kept incrementing. The
        // AABB scan below is bounded by the (capped) pool size and runs ≤2x per system
        // per frame (draw cull + optional suppression).

        unsigned int const count = system->m_uParticleCount;
        if (count == 0) return false;  // idle systems go through the idle skip, never through a cull
        tCCParticle const* particles = system->m_pParticles;
        if (!particles) return false;

        // Draw-local position exactly as stock update() computes newPos (non-batched):
        // Relative subtracts the LOCAL translation delta, Free subtracts the WORLD
        // translation delta (current world origin = basis.origin), Grouped uses the
        // simulation position as-is. The world AABB below maps draw-local through the
        // emitter basis, which is where the quad is actually submitted.
        CCPoint const current = (type == kCCPositionTypeFree)
            ? basis.origin
            : CCPoint(system->getPositionX(), system->getPositionY());

        double minX = 0.0, maxX = 0.0, minY = 0.0, maxY = 0.0;
        for (unsigned int i = 0; i < count; ++i) {
            CCPoint const rel(particles[i].pos);
            float const size = particles[i].size;
            if (!isFinite(rel.x) || !isFinite(rel.y) || !isFinite(size)) return false;
            // startPos feeds the Relative/Free correction below; a garbage value (e.g.
            // after a live type switch) would produce a finite-but-wrong AABB. Fail
            // open instead. (Grouped never reads startPos; stock doesn't set it there.)
            if (type != kCCPositionTypeGrouped
                && (!isFinite(particles[i].startPos.x) || !isFinite(particles[i].startPos.y))) {
                return false;
            }

            CCPoint const draw = (type == kCCPositionTypeGrouped)
                ? rel
                : ccp(rel.x - (current.x - particles[i].startPos.x),
                      rel.y - (current.y - particles[i].startPos.y));

            // Rotated particle quads reach size*sqrt(2)/2 per axis, not size/2; the old
            // pad under-bounded by ~0.21*size and could clip a visible corner sliver of
            // large rotated particles at the Aggressive margin.
            float const pad = size > 0.f ? size * 0.7072f : 0.f;
            double const x0 = static_cast<double>(draw.x) - pad;
            double const x1 = static_cast<double>(draw.x) + pad;
            double const y0 = static_cast<double>(draw.y) - pad;
            double const y1 = static_cast<double>(draw.y) + pad;
            if (i == 0) {
                minX = x0; maxX = x1; minY = y0; maxY = y1;
            } else {
                minX = std::min(minX, x0); maxX = std::max(maxX, x1);
                minY = std::min(minY, y0); maxY = std::max(maxY, y1);
            }
        }

        // The particle AABB is a rotated rectangle in world space; its exact containing
        // rectangle is a tighter bound than the old circle test, so more off-screen systems can
        // be skipped without changing any pixel. Any doubt answers "draw".
        CCPoint const p00 = toWorld(basis, ccp(static_cast<float>(minX), static_cast<float>(minY)));
        CCPoint const p10 = toWorld(basis, ccp(static_cast<float>(maxX), static_cast<float>(minY)));
        CCPoint const p01 = toWorld(basis, ccp(static_cast<float>(minX), static_cast<float>(maxY)));
        CCPoint const p11 = toWorld(basis, ccp(static_cast<float>(maxX), static_cast<float>(maxY)));
        if (!g_view.valid) return false;

        double const left = std::min(std::min(p00.x, p10.x), std::min(p01.x, p11.x));
        double const right = std::max(std::max(p00.x, p10.x), std::max(p01.x, p11.x));
        double const bottom = std::min(std::min(p00.y, p10.y), std::min(p01.y, p11.y));
        double const top = std::max(std::max(p00.y, p10.y), std::max(p01.y, p11.y));

        return right < g_view.left - margin || left > g_view.right + margin
            || top < g_view.bottom - margin || bottom > g_view.top + margin;
    }

    // ---------------------------------------------------------------------------------------
    // Batched level objects: per-quad filter
    // ---------------------------------------------------------------------------------------
    // The draw call only sees an index list. Rebuilding that list lets one batch keep its
    // single GL submission while dropping quads that cannot paint. The scan runs on the
    // vertex data the original draw would submit, so there is no separate visibility model
    // to disagree with the engine.
    constexpr unsigned int kMaxFilterQuads = 16383;  // 4 * 16383 + 3 = 65535
    constexpr double kFilterNdcMargin = 0.005;
    // Batches larger than this are scanned by the GL 4.3 compute path when it is enabled;
    // smaller ones stay on the CPU filter, where a dispatch plus its barrier would cost
    // more than the scan. The threshold is a static tuning constant, not a setting.
    constexpr unsigned int kGpuBatchCullMinQuads = 1024;

    // Static storage: one consumer on the main thread and a fixed upper bound, so the draw
    // path never allocates.
    GLushort g_filterIndices[kMaxFilterQuads * 6];

    bool projectionIsScreenSpace(kmMat4 const& projection) {
        for (float const value : projection.mat) {
            if (!std::isfinite(value)) return false;
        }
        // Standard cocos2d 2D projection: w row = (0,0,0,1). A 3D camera, a grid or a custom
        // projection fails this test and gets the original draw.
        return std::fabs(projection.mat[3]) < 1e-6f
            && std::fabs(projection.mat[7]) < 1e-6f
            && std::fabs(projection.mat[11]) < 1e-6f
            && std::fabs(projection.mat[15] - 1.f) < 1e-6f;
    }

    // Custom shader programs are verified at draw time, with no cross-frame cache: cocos
    // programs can keep the same handle while their source changes only outside the frame, so
    // a verdict held across frames could mis-judge a reused handle. The verification itself is
    // a handful of GL calls per batch, bounded by the number of batches per frame.
    constexpr GLint kMaxShaderSourceBytes = 8192;

    bool readVertexSource(GLuint program, char* out, GLsizei maxBytes, GLsizei* outLength) {
#ifdef GEODE_IS_WINDOWS
        GLsizei count = 0;
        GLuint shaders[4] = {};
        glGetAttachedShaders(program, 4, &count, shaders);
        if (count > 0) {
            for (GLsizei i = 0; i < count; ++i) {
                GLint type = 0;
                glGetShaderiv(shaders[i], GL_SHADER_TYPE, &type);
                if (type != GL_VERTEX_SHADER) continue;
                GLint length = 0;
                glGetShaderiv(shaders[i], GL_SHADER_SOURCE_LENGTH, &length);
                // A bad-length first vertex shader used to return false immediately
                // instead of looking at the next attached shader; skip instead. The
                // authoritative length is the one glGetShaderSource itself returns
                // (characters written, excluding the NUL), not GL_SHADER_SOURCE_LENGTH
                // (which includes it and which some drivers report for discarded source).
                if (length <= 0 || length > static_cast<GLint>(maxBytes)) {
                    continue;
                }
                GLsizei actual = 0;
                glGetShaderSource(shaders[i], maxBytes, &actual, out);
                if (actual <= 0 || actual >= maxBytes) continue;
                *outLength = actual;
                return true;
            }
        }
        return false;
#else
        (void)program; (void)out; (void)maxBytes; (void)outLength;
        return false;
#endif
    }

    // How much the batch filter may trust a batch's shader program (v2.6.0 tiers):
    //   Passthrough - stock program, or (Windows, custom-shader-filter on) a vertex stage
    //     byte-identical to stock. Full filter: zero-area AND fully-off-clip drops.
    //   Unverified  - a real program we could not prove passthrough. Restricted filter:
    //     only quads whose four vertices are IDENTICAL in model space are dropped. That
    //     is GD's own hidden-object marker (updateTransform collapses hidden sprites to
    //     (0,0,0) x4): a point has no area for any vertex stage that is a function of
    //     position to rasterize, and every custom vertex stage in GD's shader-object
    //     system is a fullscreen fragment effect, not a per-object displacer. This tier
    //     exists because the pre-v2.6.0 all-or-nothing gate rejected EVERY batch on any
    //     level whose program instance/source readback didn't match assumptions.
    //   None        - no program at all, GL backend unconfirmed, or the user turned the
    //     custom-shader filter off for a non-stock program. Batch draws untouched.
    enum class ProgramTier : std::uint8_t { None = 0, Unverified, Passthrough };

    // Per-frame tier cache: the source-readback verification costs ~6 GL calls and runs
    // per batch per frame for non-stock programs (dozens of batches sharing one program
    // paid it dozens of times). A program's vertex source cannot change mid-frame in GD
    // (shader programs are built at level/load time), so verdicts are cached by GL
    // program handle for the current frame only and recomputed next frame.
    struct TierCacheEntry {
        CCGLProgram* programPtr = nullptr;
        GLuint program = 0;
        unsigned int frame = 0;
        ProgramTier tier = ProgramTier::None;
    };
    TierCacheEntry g_tierCache[16];
    unsigned int g_tierCacheNext = 0;

    ProgramTier batchProgramTier(CCSpriteBatchNode* batch) {
        // Shader-source introspection is raw GL: never issue it without a confirmed
        // OpenGL context (the batch eligibility gate already counts this case; this is
        // belt-and-braces for any future caller).
        if (!reborn::glFeaturesAllowed()) return ProgramTier::None;
        CCGLProgram* program = batch->getShaderProgram();
        if (!program) return ProgramTier::None;

        GLuint const glProgram = program->getProgram();
        // Keyed by (pointer, handle): a GL name can be reused after a delete, and a
        // pointer after a free - requiring both makes a stale hit need both collisions
        // in the same frame. Handle 0 (unlinked) is never cached: unrelated unlinked
        // programs would collide on it. Worst case for any residual stale hit is one
        // frame of wrong-tier filtering, self-correcting next frame (cache is per-frame).
        for (auto const& entry : g_tierCache) {
            if (entry.programPtr == program && entry.program == glProgram
                && entry.frame == g_frameId) return entry.tier;
        }
        auto finish = [glProgram, program](ProgramTier tier) {
            if (glProgram != 0) {
                TierCacheEntry& slot = g_tierCache[g_tierCacheNext];
                g_tierCacheNext = (g_tierCacheNext + 1) % 16;
                slot.programPtr = program;
                slot.program = glProgram;
                slot.frame = g_frameId;
                slot.tier = tier;
            }
            return tier;
        };

        CCShaderCache* cache = CCShaderCache::sharedShaderCache();
        CCGLProgram* stock = cache ? cache->programForKey(kCCShader_PositionTextureColor)
                                   : nullptr;
        if (stock && program == stock) return finish(ProgramTier::Passthrough);
        // Non-stock program: the user setting gates even the restricted tier (turning
        // Custom Shader Filter off means "don't touch custom-program batches at all").
        // (The stock pointer itself returned Passthrough above regardless of the
        // setting; stock batches are the normal path.)
        if (!g_flags.customShaderFilter) return finish(ProgramTier::None);
        if (!stock) return finish(ProgramTier::Unverified);

#ifdef GEODE_IS_WINDOWS
        char custom[kMaxShaderSourceBytes] = {};
        char stockSource[kMaxShaderSourceBytes] = {};
        GLsizei lenCustom = -1, lenStock = -1;
        if (readVertexSource(program->getProgram(), custom,
                             kMaxShaderSourceBytes, &lenCustom)
            && readVertexSource(stock->getProgram(), stockSource,
                                kMaxShaderSourceBytes, &lenStock)
            && lenCustom == lenStock && lenCustom > 0
            && std::memcmp(custom, stockSource, static_cast<size_t>(lenCustom)) == 0) {
            return finish(ProgramTier::Passthrough);
        }
        return finish(ProgramTier::Unverified);
#else
        return finish(ProgramTier::Unverified);
#endif
    }

    // Why a batch was rejected by the filter, or None when eligible. Pre-v2.5.0 this was
    // a bare bool: every gate fell through to the original draw invisibly, which is how
    // "the optimization didn't work" shipped undiagnosed. Each reason has a counter.
    enum class BatchReject : std::uint8_t {
        None = 0, TooLarge, Capacity, NoAtlasData, Vbo, ManualSort, Grid, Program, Budget, Backend
    };

    char const* batchRejectName(BatchReject reject) {
        switch (reject) {
            case BatchReject::TooLarge: return "empty batch";
            case BatchReject::Capacity: return "over atlas capacity";
            case BatchReject::NoAtlasData: return "no quad data/texture";
            case BatchReject::Vbo: return "no vertex VBO";
            case BatchReject::ManualSort: return "manual child sort pending";
            case BatchReject::Grid: return "active grid";
            case BatchReject::Program: return "unverifiable shader program";
            case BatchReject::Budget: return "per-frame scan budget exhausted";
            case BatchReject::Backend: return "backend not confirmed OpenGL";
            default: return "eligible";
        }
    }

    // One warning per reason per session: a tester grepping the log after 30 seconds gets
    // the funnel immediately, without needing the Detailed overlay.
    void noteBatchRejectOnce(BatchReject reject, unsigned int total) {
        static bool seen[10] = {};
        int const idx = static_cast<int>(reject);
        if (idx <= 0 || idx > 9 || seen[idx]) return;
        seen[idx] = true;
        log::warn(
            "Minimum Reborn: batch filter ineligible ({}), batch of {} quads drawn unfiltered "
            "(first occurrence this session)",
            batchRejectName(reject), total
        );
    }

    // Checks that can be made before the child transform pass. The caller re-checks the quad
    // count afterwards because updateTransform can grow the atlas. On a None return,
    // tierOut holds the program tier the scan must respect. Batches larger than
    // kMaxFilterQuads are ELIGIBLE again (v2.6.0): the caller segments them.
    BatchReject batchFilterEligible(
        CCSpriteBatchNode* batch, CCTextureAtlas* atlas, unsigned int total, ProgramTier& tierOut
    ) {
        tierOut = ProgramTier::None;
        // Raw-GL submission requires a confirmed OpenGL context. On stock GD 2.2081 this
        // latches OpenGL within the first drawn frames; until then (and under any
        // non-GL backend) batches draw untouched and this counter says so.
        if (!reborn::glFeaturesAllowed()) return BatchReject::Backend;
        if (!atlas) return BatchReject::NoAtlasData;
        if (total == 0) return BatchReject::TooLarge;
        if (total > atlas->getCapacity()) return BatchReject::Capacity;
        if (!atlas->m_pQuads || !atlas->getTexture()) return BatchReject::NoAtlasData;
        // Only VBO[0] (vertices) is required: the filtered and compact draws bind it plus
        // their own index source and never touch VBO[1]. Requiring [1] (pre-v2.5.0) could
        // reject every batch on a fork that keeps indices client-side.
        if (atlas->m_pBuffersVBO[0] == 0) return BatchReject::Vbo;
        if (batch->m_bManualSortAllChildrenDirty) return BatchReject::ManualSort;
        CCGridBase* grid = batch->getGrid();
        if (grid && grid->isActive()) return BatchReject::Grid;
        tierOut = batchProgramTier(batch);
        if (tierOut == ProgramTier::None) return BatchReject::Program;
        if (g_batchScanBudget < total) return BatchReject::Budget;
        return BatchReject::None;
    }

    // Sentinel for "projection unusable, scan not performed" (fail open to whole draw).
    // Distinct from returning `total` so the caller can COUNT it: pre-v2.5.0 a permanent
    // non-screen projection looked exactly like "scanning, culling nothing".
    constexpr unsigned int kFilterAborted = static_cast<unsigned int>(-1);

    // Scans quads [startQuad, startQuad+segTotal) and writes SEGMENT-LOCAL indices
    // (vertex i of the segment is index i*4) for the kept quads, in atlas order.
    // Returns the kept count, or kFilterAborted when the projection is not screen-space
    // (fail open). Identical-vertex quads (GD's collapsed hidden objects) are dropped
    // under every program tier; fully-off-clip and degenerate-area drops additionally
    // require dropOutside (verified passthrough program tier).
    unsigned int filterBatchQuads(
        CCTextureAtlas* atlas, unsigned int startQuad, unsigned int segTotal,
        GLushort* indices, bool dropOutside
    ) {
        kmMat4 projection{};
        kmMat4 modelview{};
        kmGLGetMatrix(KM_GL_PROJECTION, &projection);
        kmGLGetMatrix(KM_GL_MODELVIEW, &modelview);
        if (!projectionIsScreenSpace(projection)) return kFilterAborted;

        kmMat4 mvp{};
        kmMat4Multiply(&mvp, &projection, &modelview);

        ccV3F_C4B_T2F_Quad const* quads = atlas->m_pQuads;
        if (!quads) return kFilterAborted;

        // Exact-affine fast path (v2.7.0): node-transform MVPs in GD are affine with
        // w-row exactly (0,0,0,1), making clip w identically 1.0. When the composed
        // matrix matches EXACTLY (bit-for-bit), skipping the divide is bit-identical
        // to the precise path - no decision can change - and saves 4 divides + 12
        // multiplies per quad across the whole scan. Any non-exact matrix (camera
        // effects, custom projections) takes the precise path unchanged.
        bool const affineExact = mvp.mat[3] == 0.f && mvp.mat[7] == 0.f
            && mvp.mat[11] == 0.f && mvp.mat[15] == 1.f;

        unsigned int kept = 0;
        for (unsigned int local = 0; local < segTotal; ++local) {
            unsigned int const i = startQuad + local;
            ccV3F_C4B_T2F_Quad const& quad = quads[i];
            float const xs[4] = {
                quad.tl.vertices.x, quad.bl.vertices.x, quad.tr.vertices.x, quad.br.vertices.x
            };
            float const ys[4] = {
                quad.tl.vertices.y, quad.bl.vertices.y, quad.tr.vertices.y, quad.br.vertices.y
            };
            float const zs[4] = {
                quad.tl.vertices.z, quad.bl.vertices.z, quad.tr.vertices.z, quad.br.vertices.z
            };

            // GD's hidden-object marker: four identical vertices. Dropped under every
            // program tier (including Unverified) - a collapsed point quad has no area
            // to rasterize. NaN vertices compare unequal and fall through to the
            // fail-open usable check below, which keeps the quad.
            if (xs[1] == xs[0] && xs[2] == xs[0] && xs[3] == xs[0]
                && ys[1] == ys[0] && ys[2] == ys[0] && ys[3] == ys[0]
                && zs[1] == zs[0] && zs[2] == zs[0] && zs[3] == zs[0]) {
                continue;
            }

            double ndcX[4] = {};
            double ndcY[4] = {};
            double minX = 0.0, maxX = 0.0, minY = 0.0, maxY = 0.0;
            bool usable = true;

            for (int v = 0; v < 4; ++v) {
                double const x = xs[v];
                double const y = ys[v];
                double const z = zs[v];
                double const cx = mvp.mat[0] * x + mvp.mat[4] * y + mvp.mat[8] * z + mvp.mat[12];
                double const cy = mvp.mat[1] * x + mvp.mat[5] * y + mvp.mat[9] * z + mvp.mat[13];
                if (affineExact) {
                    if (!std::isfinite(cx) || !std::isfinite(cy)) {
                        usable = false;
                        break;
                    }
                    ndcX[v] = cx;  // cw is exactly 1.0 by the gate above
                    ndcY[v] = cy;
                }
                else {
                    double const cw = mvp.mat[3] * x + mvp.mat[7] * y + mvp.mat[11] * z + mvp.mat[15];
                    if (!std::isfinite(cx) || !std::isfinite(cy) || !std::isfinite(cw) || cw <= 1e-6) {
                        usable = false;
                        break;
                    }
                    ndcX[v] = cx / cw;
                    ndcY[v] = cy / cw;
                }
                if (!std::isfinite(ndcX[v]) || !std::isfinite(ndcY[v])) {
                    usable = false;
                    break;
                }
                if (v == 0) {
                    minX = maxX = ndcX[v];
                    minY = maxY = ndcY[v];
                } else {
                    minX = std::min(minX, ndcX[v]);
                    maxX = std::max(maxX, ndcX[v]);
                    minY = std::min(minY, ndcY[v]);
                    maxY = std::max(maxY, ndcY[v]);
                }
            }

            if (usable) {
                bool const outside =
                    maxX < -1.0 - kFilterNdcMargin || minX > 1.0 + kFilterNdcMargin ||
                    maxY < -1.0 - kFilterNdcMargin || minY > 1.0 + kFilterNdcMargin;
                // Drop only when BOTH triangles are degenerate. The old single cross
                // product (bl-tl)x(tr-tl) assumed a parallelogram (true for batch sprite
                // quads, and GD's hidden objects are four identical corners); testing
                // both triangles is correct for arbitrary quads and costs one cross.
                double const ax = ndcX[1] - ndcX[0];
                double const ay = ndcY[1] - ndcY[0];
                double const bx = ndcX[2] - ndcX[0];
                double const by = ndcY[2] - ndcY[0];
                double const area1 = std::fabs(ax * by - ay * bx);
                // Second rendered triangle is (br, tr, bl): indices (3, 2, 1).
                double const cx = ndcX[2] - ndcX[3];
                double const cy = ndcY[2] - ndcY[3];
                double const dx = ndcX[1] - ndcX[3];
                double const dy = ndcY[1] - ndcY[3];
                double const area2 = std::fabs(cx * dy - cy * dx);
                // Off-clip / degenerate-area drops judge the quad by its ORIGINAL
                // positions, which is only sound when the vertex stage provably passes
                // positions through (Passthrough tier). Unverified tiers already
                // dropped identical-vertex quads above and keep everything else.
                if (dropOutside && (outside || (area1 < 1e-12 && area2 < 1e-12))) continue;
            }

            GLushort const base = static_cast<GLushort>(local * 4);
            GLushort* out = indices + kept * 6;
            out[0] = base;
            out[1] = static_cast<GLushort>(base + 1);
            out[2] = static_cast<GLushort>(base + 2);
            out[3] = static_cast<GLushort>(base + 3);
            out[4] = static_cast<GLushort>(base + 2);
            out[5] = static_cast<GLushort>(base + 1);
            ++kept;
        }
        return kept;
    }

    // Same tail as CCTextureAtlas::drawNumberOfQuads for the non-VAO Windows path, except the
    // element buffer is unbound and the filtered list is supplied from client memory. The
    // vertex upload is byte-for-byte the range the original would upload, so a later,
    // unfiltered draw of this atlas sees identical VBO contents.
    void drawFilteredAtlas(
        CCTextureAtlas* atlas, unsigned int total, unsigned int kept, GLushort const* indices
    ) {
        if (!atlas || kept == 0) return;
        CCTexture2D* texture = atlas->getTexture();
        if (!texture) return;

        ccGLBindTexture2D(texture->getName());

        reborn::uploadAtlasVerticesIfDirty(atlas, total);

        // The client-index draw below assumes the compatibility profile with VAO 0 as
        // the (unused) bound array object, like stock GD-Windows. If a VAO were ever
        // bound, setupAtlasVertexAttribs' glVertexAttribPointer calls and the
        // element-buffer unbind would write into THAT VAO and corrupt later draws.
        // Park VAO 0 around the setup+draw and restore afterwards; a no-op (one query)
        // on GD's actual non-VAO build.
        constexpr GLint kGlVertexArrayBinding = 0x8074;
        GLint boundVao = 0;
        glGetIntegerv(kGlVertexArrayBinding, &boundVao);
        if (boundVao != 0) glBindVertexArray(0);

        reborn::setupAtlasVertexAttribs(atlas);

        // With no element buffer bound, the pointer addresses client memory. That is legal in
        // the compatibility context cocos2d 2.2 creates on Windows.
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
        glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(kept * 6), GL_UNSIGNED_SHORT, indices);

        glBindBuffer(GL_ARRAY_BUFFER, 0);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
        if (boundVao != 0) glBindVertexArray(static_cast<GLuint>(boundVao));
        CC_INCREMENT_GL_DRAWS(1);
    }

    // ---------------------------------------------------------------------------------------
    // Compact-upload batch draw (opt-in, compact-batch-upload, off by default)
    // ---------------------------------------------------------------------------------------
    // The filtered draw above still uploads the ENTIRE atlas vertex buffer whenever the
    // atlas is dirty (96 bytes x total), even if most quads were filtered out. This path
    // instead copies only the kept quads into a mod-owned staging buffer and uploads
    // 96 x kept bytes to a mod-owned ring VBO, drawing with a pre-generated sequential
    // index buffer (the pattern depends only on `kept`, never on WHICH quads survived,
    // so it is generated once and never rewritten — no buffer-reuse hazard on it).
    //
    // Dirty-flag rule (the subtle part): this path NEVER clears atlas->m_bDirty and never
    // touches the atlas VBO. Clearing the flag without uploading would poison the next
    // whole-batch draw, which trusts !dirty == in-sync. Leaving it set is always safe:
    // the next atlas-VBO consumer re-uploads the full range itself. The kept-set changes
    // with the camera every frame, so there is no cross-frame validity to exploit in v1:
    // every compact draw recopies + re-uploads. Callers gate on dirty-after-pass so a
    // clean atlas (where the filtered path uploads nothing) never takes this path.
    constexpr unsigned int kCompactMinCulledQuads = 32;
    constexpr unsigned int kCompactRingSlots = 4;

    ccV3F_C4B_T2F_Quad g_compactStaging[kMaxFilterQuads];
    GLushort g_compactIndexPattern[kMaxFilterQuads * 6];

    struct CompactSlot {
        GLuint vbo = 0;
        unsigned int capacityQuads = 0;
    };
    CompactSlot g_compactSlots[kCompactRingSlots];
    unsigned int g_compactNextSlot = 0;
    GLuint g_compactIndexBuffer = 0;
    bool g_compactIndexPatternFilled = false;
    bool g_compactFailed = false;  // latched: buffer creation failed under a live context

    // Ensures the sequential index EBO exists and the ring slot for this draw has room.
    // On failure returns false with nothing left bound (caller falls back to the
    // filtered draw in the same setup state). The slot is only ADVANCED after a
    // successful submit in drawCompactAtlas.
    bool ensureCompactBuffers(unsigned int kept, unsigned int& slotIndex) {
        if (g_compactFailed) return false;
        slotIndex = g_compactNextSlot;
        CompactSlot& slot = g_compactSlots[slotIndex];

        if (!g_compactIndexBuffer) {
            if (!g_compactIndexPatternFilled) {
                for (unsigned int i = 0; i < kMaxFilterQuads; ++i) {
                    GLushort* out = g_compactIndexPattern + i * 6;
                    GLushort const base = static_cast<GLushort>(i * 4);
                    out[0] = base;
                    out[1] = static_cast<GLushort>(base + 1);
                    out[2] = static_cast<GLushort>(base + 2);
                    out[3] = static_cast<GLushort>(base + 3);
                    out[4] = static_cast<GLushort>(base + 2);
                    out[5] = static_cast<GLushort>(base + 1);
                }
                g_compactIndexPatternFilled = true;
            }
            glGenBuffers(1, &g_compactIndexBuffer);
            if (!g_compactIndexBuffer) {
                g_compactFailed = true;
                log::warn("Minimum Reborn: compact index buffer creation failed; compact path disabled this session");
                return false;
            }
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g_compactIndexBuffer);
            glBufferData(
                GL_ELEMENT_ARRAY_BUFFER,
                static_cast<GLsizeiptr>(sizeof(g_compactIndexPattern)),
                g_compactIndexPattern, GL_STATIC_DRAW
            );
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
        }

        if (!slot.vbo) {
            glGenBuffers(1, &slot.vbo);
            if (!slot.vbo) {
                g_compactFailed = true;
                log::warn("Minimum Reborn: compact vertex buffer creation failed; compact path disabled this session");
                return false;
            }
        }
        if (kept > slot.capacityQuads) {
            glBindBuffer(GL_ARRAY_BUFFER, slot.vbo);
            glBufferData(
                GL_ARRAY_BUFFER,
                static_cast<GLsizeiptr>(sizeof(ccV3F_C4B_T2F_Quad) * kept),
                nullptr, GL_STREAM_DRAW
            );
            glBindBuffer(GL_ARRAY_BUFFER, 0);
            slot.capacityQuads = kept;
        }
        return true;
    }

    enum class CompactResult { Submitted, FellBack };

    // Draws the kept quads (selected by `indices` into the atlas, atlas order preserved)
    // from the compact staging upload. Caller has already run CC_NODE_DRAW_SETUP + blend,
    // exactly like the filtered path. FellBack guarantees nothing was drawn and no GL
    // state is left bound beyond what the caller's setup already established.
    CompactResult drawCompactAtlas(
        CCTextureAtlas* atlas, unsigned int kept, GLushort const* indices
    ) {
        if (!atlas || kept == 0 || kept > kMaxFilterQuads) return CompactResult::FellBack;
        CCTexture2D* texture = atlas->getTexture();
        if (!texture || !atlas->m_pQuads) return CompactResult::FellBack;

        unsigned int slotIndex = 0;
        if (!ensureCompactBuffers(kept, slotIndex)) return CompactResult::FellBack;
        CompactSlot& slot = g_compactSlots[slotIndex];

        ccV3F_C4B_T2F_Quad const* quads = atlas->m_pQuads;
        for (unsigned int j = 0; j < kept; ++j) {
            g_compactStaging[j] = quads[indices[j * 6] >> 2];
        }

        ccGLBindTexture2D(texture->getName());
        glBindBuffer(GL_ARRAY_BUFFER, slot.vbo);
        glBufferSubData(
            GL_ARRAY_BUFFER, 0,
            static_cast<GLsizeiptr>(sizeof(ccV3F_C4B_T2F_Quad) * kept),
            g_compactStaging
        );
        glBindBuffer(GL_ARRAY_BUFFER, 0);

        reborn::setupVertexAttribsForBuffer(slot.vbo);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g_compactIndexBuffer);
        glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(kept * 6), GL_UNSIGNED_SHORT, nullptr);

        glBindBuffer(GL_ARRAY_BUFFER, 0);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
        CC_INCREMENT_GL_DRAWS(1);

        g_compactNextSlot = (slotIndex + 1) % kCompactRingSlots;
        return CompactResult::Submitted;
    }

    // ---------------------------------------------------------------------------------------
    // TRACE (diagnostic)
    //
    // Everything in this block exists to answer one question: which path do the GD 2.2
    // shader gameplay objects actually take? It only runs while the `shader-trace`
    // setting is on; nothing here allocates and every line of state is fixed-size. The
    // window flushes every 5 s to the Geode log: totals, binds per batch, top 5 GL
    // program objects by bind count. No behavior depends on this block; it only counts.
    // ---------------------------------------------------------------------------------------
    constexpr unsigned kTraceSlots = 48;
    constexpr auto kTraceWindow = std::chrono::seconds(5);

    struct TraceEntry {
        GLuint program = 0;
        std::uint64_t binds = 0;
        std::uint64_t redundant = 0;
    };

    TraceEntry g_trace[kTraceSlots];
    std::uint64_t g_traceBinds = 0;
    std::uint64_t g_traceRedundant = 0;
    std::uint64_t g_traceBatches = 0;
    std::uint64_t g_traceBatchBinds = 0;
    std::uint64_t g_traceMaxBatchBinds = 0;
    std::uint64_t g_traceUntracked = 0;
    unsigned g_traceCurrentBatchBinds = 0;
    bool g_traceInBatch = false;
    std::chrono::steady_clock::time_point g_traceLastFlush = std::chrono::steady_clock::now();

    // CPU timings for the GD-side paths that a 2.2 shader level exercises. Wall-clock
    // steady_clock around each call; flushed with the same 5 s window as the bind counts.
    struct TraceTiming {
        std::uint64_t totalNs = 0;
        std::uint64_t maxNs = 0;
        std::uint64_t calls = 0;
    };

    TraceTiming g_traceVisibility;
    TraceTiming g_traceEditorVisibility;
    TraceTiming g_traceShaderLayer;
    TraceTiming g_traceShaderVisit;
    std::uint64_t g_traceBatchScanNs = 0;
    std::uint64_t g_traceBatchScanQuads = 0;
    std::uint64_t g_traceBatchScans = 0;

    void traceNoteTime(TraceTiming& timing, std::chrono::steady_clock::duration elapsed) {
        auto const ns = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count()
        );
        timing.totalNs += ns;
        if (ns > timing.maxNs) timing.maxNs = ns;
        ++timing.calls;
    }

    void traceProgramBind(GLuint program, bool redundant) {
        ++g_traceBinds;
        if (redundant) ++g_traceRedundant;
        for (auto& entry : g_trace) {
            if (entry.program == program) {
                ++entry.binds;
                if (redundant) ++entry.redundant;
                return;
            }
        }
        for (auto& entry : g_trace) {
            if (entry.program == 0) {
                entry.program = program;
                entry.binds = 1;
                entry.redundant = redundant ? 1 : 0;
                return;
            }
        }
        // Table full of live programs: keep the ones already tracked, count this one as lost.
        ++g_traceUntracked;
    }

    void traceNoteBatchStart() {
        g_traceInBatch = true;
        g_traceCurrentBatchBinds = 0;
    }

    void traceNoteBatchEnd() {
        if (!g_traceInBatch) return;
        g_traceInBatch = false;
        ++g_traceBatches;
        g_traceBatchBinds += g_traceCurrentBatchBinds;
        if (g_traceCurrentBatchBinds > g_traceMaxBatchBinds) {
            g_traceMaxBatchBinds = g_traceCurrentBatchBinds;
        }
        g_traceCurrentBatchBinds = 0;
    }

    void traceNoteWindowBind(bool redundant) {
        if (!g_traceInBatch) return;
        if (redundant) return;  // a switch, not a redundant bind, is what matters per batch
        ++g_traceCurrentBatchBinds;
    }

    std::string traceTopPrograms() {
        TraceEntry top[5]{};
        for (auto const& entry : g_trace) {
            if (entry.program == 0 || entry.binds == 0) continue;
            for (int i = 0; i < 5; ++i) {
                if (entry.binds > top[i].binds) {
                    for (int j = 4; j > i; --j) top[j] = top[j - 1];
                    top[i] = entry;
                    break;
                }
            }
        }
        std::string out;
        for (auto const& entry : top) {
            if (entry.program == 0) break;
            if (!out.empty()) out += ", ";
            out += "prog " + std::to_string(entry.program) + " x" + std::to_string(entry.binds);
        }
        return out;
    }

    struct TraceFlush {
        std::uint64_t binds = 0;
        std::uint64_t redundant = 0;
    };

    // Called from renderFrameEnd(); cheap when disabled (one bool + one clock read per frame).
    // Returns the window's deltas so the caller can publish them once the flush ran.
    void traceResetWindow() {
        for (auto& entry : g_trace) entry = TraceEntry{};
        g_traceBinds = 0;
        g_traceRedundant = 0;
        g_traceBatches = 0;
        g_traceBatchBinds = 0;
        g_traceMaxBatchBinds = 0;
        g_traceUntracked = 0;
        g_traceVisibility = TraceTiming{};
        g_traceEditorVisibility = TraceTiming{};
        g_traceShaderLayer = TraceTiming{};
        g_traceShaderVisit = TraceTiming{};
        g_traceBatchScanNs = 0;
        g_traceBatchScanQuads = 0;
        g_traceBatchScans = 0;
    }

    TraceFlush traceMaybeFlush(std::chrono::steady_clock::time_point now) {
        TraceFlush out;
        if (!g_flags.shaderTrace) {
            // Clear instead of early-returning with stale state: pre-v2.5.0 the window
            // survived across an off->on toggle and resurfaced as a phantom flush.
            traceResetWindow();
            g_traceLastFlush = now;
            return out;
        }
        if (now - g_traceLastFlush < kTraceWindow) return out;
        g_traceLastFlush = now;

        out.binds = g_traceBinds;
        out.redundant = g_traceRedundant;

        auto const avgMs = [](TraceTiming const& timing) {
            return timing.calls > 0
                ? static_cast<double>(timing.totalNs) / static_cast<double>(timing.calls) / 1e6
                : 0.0;
        };
        auto const maxMs = [](TraceTiming const& timing) {
            return static_cast<double>(timing.maxNs) / 1e6;
        };

        log::info(
            "shader-trace: binds {} (redundant {}), batches {}, binds/batch avg {:.1f} max {}, "
            "untracked {}, top programs [{}]",
            g_traceBinds, g_traceRedundant, g_traceBatches,
            g_traceBatches > 0 ? static_cast<double>(g_traceBatchBinds) / g_traceBatches : 0.0,
            g_traceMaxBatchBinds, g_traceUntracked, traceTopPrograms()
        );
        log::info(
            "gd-trace: visibility {:.3f}/{:.3f} ms avg/max ({}), editor {:.3f}/{:.3f} ({}), "
            "shader-layer {:.3f}/{:.3f} ({}), shader-visit {:.3f}/{:.3f} ({}), "
            "batch scan {:.1f} us avg, {} quads in {} scans",
            avgMs(g_traceVisibility), maxMs(g_traceVisibility), g_traceVisibility.calls,
            avgMs(g_traceEditorVisibility), maxMs(g_traceEditorVisibility), g_traceEditorVisibility.calls,
            avgMs(g_traceShaderLayer), maxMs(g_traceShaderLayer), g_traceShaderLayer.calls,
            avgMs(g_traceShaderVisit), maxMs(g_traceShaderVisit), g_traceShaderVisit.calls,
            g_traceBatchScans > 0
                ? static_cast<double>(g_traceBatchScanNs) / static_cast<double>(g_traceBatchScans) / 1e3
                : 0.0,
            g_traceBatchScanQuads, g_traceBatchScans
        );

        traceResetWindow();
        return out;
    }

    // Hot-path counters.
    //
    // The draw hooks run once per sprite and once per particle system, which in a busy level
    // is tens of thousands of times per frame. A std::atomic increment is a locked read-
    // modify-write, so counting per object would make the *instrumentation* one of the more
    // expensive things in the frame - exactly what an optimization layer must not do. The
    // hooks therefore bump plain 64-bit integers here (main thread only, no tearing concern)
    // and renderFrameEnd() folds them into the published atomics once per frame.
    struct HotCounts {
        std::uint64_t invisibleSprites = 0;
        std::uint64_t sceneExamined = 0;
        std::uint64_t sceneSkipped = 0;
        std::uint64_t particleExamined = 0;
        std::uint64_t particleOffscreenSkipped = 0;
        std::uint64_t particleIdleSkipped = 0;
        std::uint64_t particleInvisibleSkipped = 0;
        std::uint64_t editorSpritesExamined = 0;
        std::uint64_t editorSpritesSkipped = 0;
        std::uint64_t editorParticlesExamined = 0;
        std::uint64_t editorParticlesSkipped = 0;
        std::uint64_t batchDraws = 0;
        std::uint64_t batchQuads = 0;
        std::uint64_t emptyBatches = 0;
        std::uint64_t batchCulled = 0;       // batches with at least one quad removed
        std::uint64_t batchFullyCulled = 0;  // batches with no visible quads
        std::uint64_t batchScans = 0;        // batches scanned
        std::uint64_t batchQuadsCulled = 0;  // individual quads removed
        // Why-rejected funnel (see BatchReject) + scan outcomes, folded per frame.
        std::uint64_t batchIneligTooLarge = 0;
        std::uint64_t batchIneligCapacity = 0;
        std::uint64_t batchIneligNoAtlasData = 0;
        std::uint64_t batchIneligVbo = 0;
        std::uint64_t batchIneligManualSort = 0;
        std::uint64_t batchIneligGrid = 0;
        std::uint64_t batchIneligProgram = 0;
        std::uint64_t batchIneligBudget = 0;
        std::uint64_t batchIneligBackend = 0;
        std::uint64_t batchSegmentedDraws = 0;
        std::uint64_t batchTierUnverified = 0;
        std::uint64_t batchRegrownRejected = 0;
        std::uint64_t batchProjectionRejected = 0;
        std::uint64_t batchScansNoCull = 0;
        std::uint64_t batchCompactDraws = 0;
        std::uint64_t batchCompactQuads = 0;
        std::uint64_t batchCompactBytesSaved = 0;
        std::uint64_t batchCompactFallbacks = 0;
        std::uint64_t backendBlocked = 0;
        std::uint64_t viewInvalidFrames = 0;
        std::uint64_t noopSetters = 0;
        std::uint64_t particleSimsSuppressed = 0;
        std::uint64_t shaderTraceBinds = 0;
        std::uint64_t shaderTraceRedundant = 0;
    };

    HotCounts g_hot;

    void add(std::atomic<std::uint64_t>& target, std::uint64_t& source) {
        if (source == 0) return;
        target.fetch_add(source, std::memory_order_relaxed);
        source = 0;
    }

    std::uint64_t createdEarlierThisFrame() {
        std::uint64_t const total = reborn::counters().particleSystemsCreated.load(std::memory_order_relaxed);
        return total >= g_frameCreatedBase ? total - g_frameCreatedBase : 0;
    }

    unsigned int limitedPool(unsigned int requested, std::uint64_t createdEarlier) {
        auto const& cfg = reborn::config();
        if (!cfg.enabled || !cfg.rendererOptimized) return requested;

        unsigned int pool = requested;
        if (cfg.spawnBudget > 0 && PlayLayer::get() != nullptr && createdEarlier >= cfg.spawnBudget) {
            pool = std::min(pool, 4u);
        }
        if (cfg.capParticles) {
            pool = std::min(pool, reborn::effectiveParticleCap());
        }
        if (pool < requested) ++reborn::counters().particlePoolsCapped;
        return pool;
    }

}  // namespace

namespace reborn {

    void renderFrameBegin() {
        ++g_frameId;
        // Backend probe: cheap no-op once latched (first drawn frames only). Runs here,
        // inside drawScene with the game's GL context current, before any hook below
        // consults glFeaturesAllowed() this frame.
        probeBackendIfNeeded();
        {
            auto const& c = config();
            bool const on = c.enabled && c.rendererOptimized;
            // One cheap scene check per frame, shared by every draw hook and needed by
            // the suppression snapshot below. The editor is a separate scene from
            // PlayLayer; both use the same draw hooks, so the culling policy is selected
            // here rather than by installing editor-only hooks.
            bool const editorNow = LevelEditorLayer::get() != nullptr;
            g_editorFrame = editorNow;
            g_flags.editor = editorNow;
            g_flags.any = on && (c.spriteFastPath
                              || c.sceneCull != CullMode::Off
                              || (c.cullOffscreenParticles && c.particleCull != CullMode::Off)
                              || c.skipIdleParticles
                              || (c.editorCulling && c.editorCull != CullMode::Off)
                              || c.batchCulling);
            g_flags.spriteFastPath = on && c.spriteFastPath;
            g_flags.noopSetterGuard = on && c.noopSetterGuard;
            g_flags.sceneCull = on && c.sceneCull != CullMode::Off;
            g_flags.editorCull = on && c.editorCulling && c.editorCull != CullMode::Off;
            g_flags.particleIdle = on && c.skipIdleParticles;
            g_flags.particleCull = on && c.cullOffscreenParticles && c.particleCull != CullMode::Off;
            g_flags.batchCull = on && c.batchCulling;
            g_flags.customShaderFilter = on && c.customShaderFilter;
            g_flags.gpuBatchCull = on && c.gpuBatchCull;
            g_flags.compactBatch = on && c.compactBatchUpload;
            // Shader RT cap is gameplay-only (editor preview stays stock resolution).
            g_flags.shaderRtCap = on && c.shaderRtCap && !editorNow;
            g_flags.shaderRtScale = static_cast<float>(c.shaderRtScale);
            // Diagnostic only; deliberately NOT gated on `on` (trace hooks have always
            // run independent of the master switch, and they change no behavior).
            g_flags.shaderTrace = c.shaderTrace;
            // Suppression is fully gated HERE (pre-v2.5.0 the update hook read config()
            // directly and froze simulation even in Engine mode, with the gameplay
            // margin in the editor, and margin 0 when the cull mode was Off).
            g_flags.particleSuppress = on && c.particleSuppression
                && (editorNow
                        ? (c.editorCulling && c.editorCull != CullMode::Off)
                        : (c.cullOffscreenParticles && c.particleCull != CullMode::Off));
            g_flags.sceneMargin = c.sceneCullMargin;
            g_flags.editorMargin = c.editorCullMargin;
            g_flags.particleMargin = c.particleCullMargin;
            g_flags.suppressMargin = editorNow ? c.editorCullMargin : c.particleCullMargin;
        }
        g_frameCreatedBase = counters().particleSystemsCreated.load(std::memory_order_relaxed);
        // Each frame gets a fresh batch-scan budget; the previous frame's spend does not
        // carry over, so one huge level cannot starve the next.
        g_batchScanBudget = kBatchScanBudget;

        // The visible rect lives in the scene's coordinate space, which is the space
        // convertToWorldSpace() reports into. If it is not usable, every test answers "draw".
        auto* director = CCDirector::get();
        if (!director) {
            g_view.valid = false;
            ++g_hot.viewInvalidFrames;
            return;
        }
        CCSize const size = director->getVisibleSize();
        CCPoint const origin = director->getVisibleOrigin();
        bool const usable = size.width > 0.f && size.height > 0.f
                         && isFinite(size.width) && isFinite(size.height)
                         && isFinite(origin.x) && isFinite(origin.y);
        if (!usable) {
            g_view.valid = false;
            ++g_hot.viewInvalidFrames;
            return;
        }
        g_view.left = origin.x;
        g_view.bottom = origin.y;
        g_view.right = origin.x + size.width;
        g_view.top = origin.y + size.height;
        g_view.valid = true;
    }

    void renderFrameEnd() {
        auto& c = counters();
        add(c.invisibleSpriteDrawsSkipped, g_hot.invisibleSprites);
        add(c.sceneSpritesExamined, g_hot.sceneExamined);
        add(c.sceneSpriteDrawsSkipped, g_hot.sceneSkipped);
        add(c.particleSystemsExamined, g_hot.particleExamined);
        add(c.offscreenParticleDrawsSkipped, g_hot.particleOffscreenSkipped);
        add(c.idleParticleDrawsSkipped, g_hot.particleIdleSkipped);
        add(c.invisibleParticleDrawsSkipped, g_hot.particleInvisibleSkipped);
        add(c.editorSpritesExamined, g_hot.editorSpritesExamined);
        add(c.editorSpriteDrawsSkipped, g_hot.editorSpritesSkipped);
        add(c.editorParticlesExamined, g_hot.editorParticlesExamined);
        add(c.editorParticleDrawsSkipped, g_hot.editorParticlesSkipped);
        add(c.batchDraws, g_hot.batchDraws);
        add(c.batchQuads, g_hot.batchQuads);
        add(c.emptyBatchDrawsSkipped, g_hot.emptyBatches);
        add(c.batchCulls, g_hot.batchCulled);
        add(c.batchFullyCulled, g_hot.batchFullyCulled);
        add(c.batchScans, g_hot.batchScans);
        add(c.batchQuadsCulled, g_hot.batchQuadsCulled);
        add(c.batchIneligibleTooLarge, g_hot.batchIneligTooLarge);
        add(c.batchIneligibleCapacity, g_hot.batchIneligCapacity);
        add(c.batchIneligibleNoAtlasData, g_hot.batchIneligNoAtlasData);
        add(c.batchIneligibleVbo, g_hot.batchIneligVbo);
        add(c.batchIneligibleManualSort, g_hot.batchIneligManualSort);
        add(c.batchIneligibleGrid, g_hot.batchIneligGrid);
        add(c.batchIneligibleProgram, g_hot.batchIneligProgram);
        add(c.batchIneligibleBudget, g_hot.batchIneligBudget);
        add(c.batchIneligibleBackend, g_hot.batchIneligBackend);
        add(c.batchSegmentedDraws, g_hot.batchSegmentedDraws);
        add(c.batchTierUnverified, g_hot.batchTierUnverified);
        add(c.batchRegrownRejected, g_hot.batchRegrownRejected);
        add(c.batchProjectionRejected, g_hot.batchProjectionRejected);
        add(c.batchScansNoCull, g_hot.batchScansNoCull);
        add(c.batchCompactDraws, g_hot.batchCompactDraws);
        add(c.batchCompactQuads, g_hot.batchCompactQuads);
        add(c.batchCompactBytesSaved, g_hot.batchCompactBytesSaved);
        add(c.batchCompactFallbacks, g_hot.batchCompactFallbacks);
        add(c.backendBlocked, g_hot.backendBlocked);
        add(c.viewInvalidFrames, g_hot.viewInvalidFrames);
        add(c.noopSettersSkipped, g_hot.noopSetters);
        auto const flush = traceMaybeFlush(std::chrono::steady_clock::now());
        g_hot.shaderTraceBinds += flush.binds;
        g_hot.shaderTraceRedundant += flush.redundant;

        add(c.particleSimsSuppressed, g_hot.particleSimsSuppressed);
        add(c.shaderTraceBinds, g_hot.shaderTraceBinds);
        add(c.shaderTraceRedundant, g_hot.shaderTraceRedundant);
    }

    unsigned int effectiveParticleCap();  // defined in config.cpp (adaptive step included)

    bool inEditor() {
        return g_editorFrame;
    }

    bool visibilityCullingActive() {
        auto const& cfg = config();
        if (!cfg.enabled || !cfg.rendererOptimized) return false;
        if (g_editorFrame) {
            return cfg.editorCulling && cfg.editorCull != CullMode::Off;
        }
        return cfg.sceneCull != CullMode::Off
            || (cfg.cullOffscreenParticles && cfg.particleCull != reborn::CullMode::Off)
            || cfg.batchCulling;
    }
}

// The sprite hook. This is a real branch in the draw path of every sprite, so it stays small:
// the fast-out is three field reads; the visibility test is one cached basis lookup, one
// circle test and - only on a miss - three convertToWorldSpace calls for the parent.
struct SpriteDrawFastPath : Modify<SpriteDrawFastPath, CCSprite> {
    void draw() {
        if (g_flags.any) {
            if (g_flags.spriteFastPath) {
                // Zero scale collapses the quad geometrically (safe under any program
                // that keeps vertices where the transform puts them, stock included).
                if (this->getScaleX() == 0.f || this->getScaleY() == 0.f) {
                    ++g_hot.invisibleSprites;
                    return;
                }
                // Own opacity 0, blend-guarded like the displayed-opacity case below
                // (pre-v2.5.0 this branch was unconditional): with a premultiplied or
                // additive GL_ONE source factor, vertex alpha 0 does NOT zero the
                // contribution unless the program folds alpha into RGB (modifyRGB off),
                // so an opacity-0 sprite can still paint. GL_SRC_ALPHA as the source
                // factor multiplies the whole fragment color by alpha, which makes the
                // skip provable. Displayed opacity includes cascading, so own==0 implies
                // displayed==0 and this branch stays the cheap first check.
                if (this->getOpacity() == 0 && this->getBlendFunc().src == GL_SRC_ALPHA) {
                    ++g_hot.invisibleSprites;
                    return;
                }
                // Inherited opacity, guarded by the blend equation. A node under a faded-out
                // layer renders with displayed opacity 0, but that only guarantees zero
                // contribution when the blend multiplies the source by its alpha, which is
                // what GL_SRC_ALPHA as the source factor does (standard alpha blend and
                // additive blend both use it). Premultiplied blends use GL_ONE there, so a
                // program that ignores vertex alpha could still paint - those nodes are
                // drawn, and the skip stays provably correct.
                if (this->getDisplayedOpacity() == 0
                    && this->getBlendFunc().src == GL_SRC_ALPHA) {
                    ++g_hot.invisibleSprites;
                    return;
                }
                CCSize const size = this->getContentSize();
                // Exactly zero only: a negative size (if ever set) produces a flipped
                // quad with real area upstream, and NaN comparisons are false (draw).
                if (size.width == 0.f || size.height == 0.f) {
                    ++g_hot.invisibleSprites;
                    return;
                }
            }
            if (g_flags.editor) {
                // The editor has its own policy. Object data, selection and serialization are
                // never involved: this only decides whether a sprite's draw is submitted.
                if (g_flags.editorCull) {
                    ++g_hot.editorSpritesExamined;
                    if (spriteOffScreen(this, g_flags.editorMargin)) {
                        ++g_hot.editorSpritesSkipped;
                        return;
                    }
                }
            }
            else if (g_flags.sceneCull) {
                ++g_hot.sceneExamined;
                if (spriteOffScreen(this, g_flags.sceneMargin)) {
                    ++g_hot.sceneSkipped;
                    return;
                }
            }
        }
        CCSprite::draw();
    }
};

// No-op setter guard (v2.7.0, experimental, default OFF). Adversarially reviewed
// before shipping; the scope is deliberately narrow because the broad version does not
// work as advertised:
//   * CCSprite/GameObject override the CCPoint-form setters in GD: a CCNode-level hook
//     only sees their internal qualified CCNode:: call, after which the wrapper still
//     runs SET_DIRTY_RECURSIVELY / updateColor - so for batched level objects there is
//     NO cascade to save. Hooking the sprite layer instead would skip undocumented
//     GD-side effects (followers, rects) and is rejected.
//   * Opacity/color are NOT guarded: getOpacity() returns the real value, while stock
//     setOpacity also resets displayed opacity (cascade divergence) - comparing the
//     wrong value changes pixels.
//   * What remains, honestly: plain (non-sprite) nodes entered through these setters,
//     where an exactly-equal value can return early. Plain nodes recompute their
//     matrix from fields at visit() every frame, so skipping a redundant set cannot
//     lose a resync poke the way a batched sprite's cached quad could - sprites are
//     therefore excluded entirely (dynamic_cast check).
// Equality is exact including signbit (NaN never skips; -0.0 does not skip a +0.0
// field), fields are read directly (getters are virtual and overridable downstream),
// and setRotation requires BOTH rotation axes to already equal the value (stock
// setRotation writes both; getRotation alone reads only X).
struct NoopSetterGuard : Modify<NoopSetterGuard, CCNode> {
    bool setterGuardActive() {
        return g_flags.noopSetterGuard && !dynamic_cast<CCSprite*>(this);
    }
    static bool sameFloat(float a, float b) {
        return a == b && std::signbit(a) == std::signbit(b);
    }
    void setPosition(CCPoint const& position) {
        if (setterGuardActive()
            && sameFloat(position.x, m_obPosition.x) && sameFloat(position.y, m_obPosition.y)) {
            ++g_hot.noopSetters;
            return;
        }
        CCNode::setPosition(position);
    }
    void setPosition(float x, float y) {
        if (setterGuardActive()
            && sameFloat(x, m_obPosition.x) && sameFloat(y, m_obPosition.y)) {
            ++g_hot.noopSetters;
            return;
        }
        CCNode::setPosition(x, y);
    }
    void setPositionX(float x) {
        if (setterGuardActive() && sameFloat(x, m_obPosition.x)) {
            ++g_hot.noopSetters;
            return;
        }
        CCNode::setPositionX(x);
    }
    void setPositionY(float y) {
        if (setterGuardActive() && sameFloat(y, m_obPosition.y)) {
            ++g_hot.noopSetters;
            return;
        }
        CCNode::setPositionY(y);
    }
    void setRotation(float rotation) {
        if (setterGuardActive()
            && sameFloat(rotation, m_fRotationX) && sameFloat(rotation, m_fRotationY)) {
            ++g_hot.noopSetters;
            return;
        }
        CCNode::setRotation(rotation);
    }
    void setScaleX(float scaleX) {
        if (setterGuardActive() && sameFloat(scaleX, m_fScaleX)) {
            ++g_hot.noopSetters;
            return;
        }
        CCNode::setScaleX(scaleX);
    }
    void setScaleY(float scaleY) {
        if (setterGuardActive() && sameFloat(scaleY, m_fScaleY)) {
            ++g_hot.noopSetters;
            return;
        }
        CCNode::setScaleY(scaleY);
    }
    void setVisible(bool visible) {
        if (setterGuardActive() && visible == m_bVisible) {
            ++g_hot.noopSetters;
            return;
        }
        CCNode::setVisible(visible);
    }
};

// Dirty-range tracking hooks for partial atlas uploads (see uploadAtlasVerticesIfDirty
// in the reborn block above). updateQuad expands the recorded range; every structural
// change that shifts quad indices invalidates the slot so the next upload is full.
struct AtlasUploadTracker : Modify<AtlasUploadTracker, CCTextureAtlas> {
    void updateQuad(ccV3F_C4B_T2F_Quad* quad, unsigned int index) {
        reborn::noteAtlasQuadDirty(this, index);
        CCTextureAtlas::updateQuad(quad, index);
    }
    void insertQuad(ccV3F_C4B_T2F_Quad* quad, unsigned int index) {
        reborn::invalidateAtlasUpload(this);
        CCTextureAtlas::insertQuad(quad, index);
    }
    void insertQuads(ccV3F_C4B_T2F_Quad* quads, unsigned int index, unsigned int amount) {
        reborn::invalidateAtlasUpload(this);
        CCTextureAtlas::insertQuads(quads, index, amount);
    }
    void insertQuadFromIndex(unsigned int fromIndex, unsigned int newIndex) {
        reborn::invalidateAtlasUpload(this);
        CCTextureAtlas::insertQuadFromIndex(fromIndex, newIndex);
    }
    void removeQuadAtIndex(unsigned int index) {
        reborn::invalidateAtlasUpload(this);
        CCTextureAtlas::removeQuadAtIndex(index);
    }
    bool resizeCapacity(unsigned int n) {
        reborn::invalidateAtlasUpload(this);
        return CCTextureAtlas::resizeCapacity(n);
    }
};

// Per-quad filtering inside CCSpriteBatchNode::draw, the path GD uses for level objects.
// The batch keeps its single GL submission, its blend state and its atlas order; only quads
// that cannot produce a pixel are left out of the index list. The child updateTransform pass
// and the atlas dirty upload still run exactly where they did. Any unexpected state falls
// back to the original draw. See section 4 at the top of this file.
struct BatchNodeTelemetry : Modify<BatchNodeTelemetry, CCSpriteBatchNode> {
    void draw() {
        // Denominator first, unconditionally: batch draws/quads are counted even in
        // Engine mode and with the master switch off, so the overlay can always answer
        // "did any batch reach this hook at all". (Pre-v2.5.0 these froze at 0 whenever
        // g_flags.any was false, making Engine runs look batch-less.)
        ++g_hot.batchDraws;
        CCTextureAtlas* atlas = m_pobTextureAtlas;
        if (!atlas) {
            bool const traceNoAtlas = g_flags.shaderTrace;
            if (traceNoAtlas) traceNoteBatchStart();
            CCSpriteBatchNode::draw();
            if (traceNoAtlas) traceNoteBatchEnd();
            return;
        }

        unsigned int total = atlas->getTotalQuads();
        g_hot.batchQuads += total;

        if (g_flags.any) {
            // Empty batches are common while effects expire. The original draw would bind
            // the program and texture and then submit zero quads; skipping that changes
            // no pixels and no state anyone reads afterwards (draw(), not visit()).
            if (total == 0) {
                ++g_hot.emptyBatches;
                return;
            }

            ProgramTier tier = ProgramTier::None;
            BatchReject const reject = g_flags.batchCull
                ? batchFilterEligible(this, atlas, total, tier)
                : BatchReject::None;
            if (g_flags.batchCull && reject != BatchReject::None) {
                noteBatchRejectOnce(reject, total);
                switch (reject) {
                    case BatchReject::TooLarge: ++g_hot.batchIneligTooLarge; break;
                    case BatchReject::Capacity: ++g_hot.batchIneligCapacity; break;
                    case BatchReject::NoAtlasData: ++g_hot.batchIneligNoAtlasData; break;
                    case BatchReject::Vbo: ++g_hot.batchIneligVbo; break;
                    case BatchReject::ManualSort: ++g_hot.batchIneligManualSort; break;
                    case BatchReject::Grid: ++g_hot.batchIneligGrid; break;
                    case BatchReject::Program: ++g_hot.batchIneligProgram; break;
                    case BatchReject::Budget: ++g_hot.batchIneligBudget; break;
                    case BatchReject::Backend:
                        ++g_hot.batchIneligBackend;
                        ++g_hot.backendBlocked;
                        break;
                    default: break;
                }
            }
            else if (g_flags.batchCull) {
                // The original draw runs this pass immediately before it submits. It has to
                // run before the scan so the vertex data describes this frame; the pass is
                // dirty-flag guarded, so the original would not repeat real work.
                bool const dirtyBeforePass = atlas->m_bDirty;
                (void)dirtyBeforePass;
                CCArray* children = getChildren();
                if (children && children->count() > 0) {
                    for (CCSprite* child : getChildrenExt<CCSprite>()) {
                        if (child) child->updateTransform();
                    }
                }

                total = atlas->getTotalQuads();
                if (total == 0) {
                    ++g_hot.emptyBatches;
                    return;
                }
                // Dirty state the ORIGINAL draw would act on this frame. Captured here,
                // before the GPU block below (which uploads and clears it), for the
                // compact path's gate.
                bool const dirtyAfterPass = atlas->m_bDirty;
                // The pass can grow the atlas. Re-check every bound before indexing, and
                // draw whole if the grown batch does not fit the remaining scan budget.
                // (The 16,383-quad index cap no longer rejects here: oversized batches
                // take the segmented path below, v2.6.0.)
                if (total > atlas->getCapacity() || total > g_batchScanBudget) {
                    ++g_hot.batchRegrownRejected;
                    drawWholeBatch();
                    return;
                }

                g_batchScanBudget -= total;

                if (tier == ProgramTier::Unverified) ++g_hot.batchTierUnverified;

                // Oversized batches: filter in <=16,383-quad segments with segment-local
                // indices and an offset into the atlas VBO. The GPU and compact paths
                // stay single-segment only (their buffers are sized for one segment).
                if (total > kMaxFilterQuads) {
                    drawSegmentedBatch(atlas, total, tier);
                    return;
                }

                // GPU compute path for large batches (opt-in). One dispatch, no readback,
                // indices built on the GPU, submitted with glDrawElementsIndirect. Any
                // failure falls back to the CPU filter below with nothing drawn and no
                // GL state left bound. The CPU path re-uploads nothing (the dirty flag was
                // cleared above).
                // GPU path judges quads by original positions: Passthrough tier only.
                if (g_flags.gpuBatchCull && tier == ProgramTier::Passthrough
                    && total > kGpuBatchCullMinQuads) {
                    CC_NODE_DRAW_SETUP();
                    ccGLBlendFunc(m_blendFunc.src, m_blendFunc.dst);
                    reborn::uploadAtlasVerticesIfDirty(atlas, total);
                    if (reborn::drawBatchGpuCull(
                            atlas, total, this->getShaderProgram()->getProgram())
                        == reborn::GpuCullResult::Submitted) {
                        return;
                    }
                    // Submitted nothing; the CPU filter runs below instead.
                }
                ++g_hot.batchScans;
                unsigned int kept = 0;
                if (g_flags.shaderTrace) {
                    auto const scanStart = std::chrono::steady_clock::now();
                    kept = filterBatchQuads(atlas, 0, total, g_filterIndices, tier == ProgramTier::Passthrough);
                    auto const scanTime = std::chrono::steady_clock::now() - scanStart;
                    g_traceBatchScanNs += static_cast<std::uint64_t>(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(scanTime).count()
                    );
                    g_traceBatchScanQuads += total;
                    ++g_traceBatchScans;
                }
                else {
                    kept = filterBatchQuads(atlas, 0, total, g_filterIndices, tier == ProgramTier::Passthrough);
                }

                if (kept == kFilterAborted) {
                    ++g_hot.batchProjectionRejected;
                    drawWholeBatch();
                    return;
                }
                if (kept >= total) {
                    ++g_hot.batchScansNoCull;
                    drawWholeBatch();
                    return;
                }

                ++g_hot.batchCulled;
                g_hot.batchQuadsCulled += total - kept;
                if (kept == 0) {
                    ++g_hot.batchFullyCulled;
                    // No GL work at all. The atlas dirty flag stays set (unless the GPU
                    // attempt above already uploaded), so the next draw that needs the
                    // buffer uploads the full vertex range normally.
                    return;
                }

                bool const traceDraw = g_flags.shaderTrace;
                if (traceDraw) traceNoteBatchStart();
                CC_NODE_DRAW_SETUP();
                ccGLBlendFunc(m_blendFunc.src, m_blendFunc.dst);
                // Compact upload: only when the original would have uploaded the whole
                // atlas anyway (dirty), at least half the quads were culled, and enough
                // quads were culled to amortize the staging copy. Any refusal falls back
                // to the filtered draw below in the same setup state.
                bool const tryCompact = g_flags.compactBatch
                    && dirtyAfterPass
                    && kept * 2 <= total
                    && (total - kept) >= kCompactMinCulledQuads;
                bool submittedCompact = false;
                if (tryCompact) {
                    submittedCompact = drawCompactAtlas(atlas, kept, g_filterIndices)
                        == CompactResult::Submitted;
                    if (submittedCompact) {
                        ++g_hot.batchCompactDraws;
                        g_hot.batchCompactQuads += kept;
                        g_hot.batchCompactBytesSaved +=
                            96ull * (total - kept) + 12ull * kept;
                    }
                    else {
                        ++g_hot.batchCompactFallbacks;
                    }
                }
                if (!submittedCompact) {
                    drawFilteredAtlas(atlas, total, kept, g_filterIndices);
                }
                if (traceDraw) traceNoteBatchEnd();
                return;
            }
        }

        bool const trace = g_flags.shaderTrace;
        if (trace) traceNoteBatchStart();
        CCSpriteBatchNode::draw();
        if (trace) traceNoteBatchEnd();
    }

private:
    // Whole-batch draw via the ORIGINAL function (setup + blend + its own updateTransform
    // pass + drawQuads), not a hand-rolled replica: the manual pass above already ran, so
    // the original's pass is a dirty-guarded no-op, and calling the original keeps this
    // correct even if GD's batch draw grows extra steps the replica would miss.
    void drawWholeBatch() {
        bool const trace = g_flags.shaderTrace;
        if (trace) traceNoteBatchStart();
        CCSpriteBatchNode::draw();
        if (trace) traceNoteBatchEnd();
    }

    // Segmented filtered draw for batches over the 16,383-quad index cap (v2.6.0).
    // Pre-v2.6.0 such batches drew whole forever - exactly the dense levels where the
    // filter matters most. Each segment is scanned with segment-local indices and
    // submitted with the vertex attribute pointers offset into the atlas VBO; atlas
    // order (hence blending) is preserved across segments, and a fully-culled segment
    // submits nothing. The caller already ran the updateTransform pass, deducted the
    // scan budget for the WHOLE batch, and re-checked capacity; the projection is
    // pre-checked here before anything is drawn so an unusable projection still falls
    // back to one untouched original draw. GPU/compact paths don't apply (single
    // segment buffers) - segmented batches use this CPU path.
    void drawSegmentedBatch(CCTextureAtlas* atlas, unsigned int total, ProgramTier tier) {
        ++g_hot.batchSegmentedDraws;
        bool const dropOutside = tier == ProgramTier::Passthrough;

        kmMat4 projection{};
        kmGLGetMatrix(KM_GL_PROJECTION, &projection);
        if (!projectionIsScreenSpace(projection)) {
            ++g_hot.batchProjectionRejected;
            drawWholeBatch();
            return;
        }

        auto fillSequential = [](unsigned int count) {
            for (unsigned int j = 0; j < count; ++j) {
                GLushort* out = g_filterIndices + j * 6;
                GLushort const base = static_cast<GLushort>(j * 4);
                out[0] = base;
                out[1] = static_cast<GLushort>(base + 1);
                out[2] = static_cast<GLushort>(base + 2);
                out[3] = static_cast<GLushort>(base + 3);
                out[4] = static_cast<GLushort>(base + 2);
                out[5] = static_cast<GLushort>(base + 1);
            }
        };

        bool const trace = g_flags.shaderTrace;
        if (trace) traceNoteBatchStart();
        CC_NODE_DRAW_SETUP();
        ccGLBlendFunc(m_blendFunc.src, m_blendFunc.dst);
        ccGLBindTexture2D(atlas->getTexture()->getName());
        reborn::uploadAtlasVerticesIfDirty(atlas, total);

        constexpr GLint kGlVertexArrayBinding = 0x8074;
        GLint boundVao = 0;
        glGetIntegerv(kGlVertexArrayBinding, &boundVao);
        if (boundVao != 0) glBindVertexArray(0);

        for (unsigned int segStart = 0; segStart < total; segStart += kMaxFilterQuads) {
            unsigned int const segTotal = std::min(kMaxFilterQuads, total - segStart);
            ++g_hot.batchScans;
            unsigned int kept = 0;
            if (trace) {
                auto const scanStart = std::chrono::steady_clock::now();
                kept = filterBatchQuads(atlas, segStart, segTotal, g_filterIndices, dropOutside);
                auto const scanTime = std::chrono::steady_clock::now() - scanStart;
                g_traceBatchScanNs += static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(scanTime).count()
                );
                g_traceBatchScanQuads += segTotal;
                ++g_traceBatchScans;
            }
            else {
                kept = filterBatchQuads(atlas, segStart, segTotal, g_filterIndices, dropOutside);
            }
            if (kept == kFilterAborted) {
                // Projection was pre-checked and quads were eligibility-checked, so
                // this is unreachable in practice; fail open per segment regardless.
                ++g_hot.batchProjectionRejected;
                fillSequential(segTotal);
                kept = segTotal;
            }
            if (kept < segTotal) {
                ++g_hot.batchCulled;
                g_hot.batchQuadsCulled += segTotal - kept;
            }
            else {
                ++g_hot.batchScansNoCull;
            }
            if (kept == 0) {
                ++g_hot.batchFullyCulled;
                continue;
            }
            reborn::setupVertexAttribsForBufferOffset(
                atlas->m_pBuffersVBO[0],
                static_cast<std::size_t>(segStart) * sizeof(ccV3F_C4B_T2F_Quad)
            );
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
            glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(kept * 6), GL_UNSIGNED_SHORT, g_filterIndices);
            CC_INCREMENT_GL_DRAWS(1);
        }

        glBindBuffer(GL_ARRAY_BUFFER, 0);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
        if (boundVao != 0) glBindVertexArray(static_cast<GLuint>(boundVao));
        if (trace) traceNoteBatchEnd();
    }
};

struct ParticleDrawFastPath : Modify<ParticleDrawFastPath, CCParticleSystemQuad> {
    bool initWithTotalParticles(unsigned int total, bool flag) {
        std::uint64_t const earlier = createdEarlierThisFrame();
        ++reborn::counters().particleSystemsCreated;
        return CCParticleSystemQuad::initWithTotalParticles(limitedPool(total, earlier), flag);
    }

    void setTotalParticles(unsigned int total) {
        CCParticleSystemQuad::setTotalParticles(
            limitedPool(total, createdEarlierThisFrame())
        );
    }

    void draw() {
        if (g_flags.any) {
            // Zero scale collapses every quad geometrically. Zero opacity is gated on
            // the particle fast-path switch (particleIdle snapshot): pre-v2.5.0 it fired
            // whenever ANY feature was on, could not be disabled independently, and had
            // no blend guard (an alpha-ignoring additive/custom system at opacity 0
            // could still paint; same class as the sprite case). Simulation still
            // updates either way; only this draw submission is skipped.
            if (this->getScaleX() == 0.f || this->getScaleY() == 0.f) {
                ++g_hot.particleInvisibleSkipped;
                return;
            }
            if (g_flags.particleIdle && this->getOpacity() == 0) {
                ++g_hot.particleInvisibleSkipped;
                return;
            }
            if (g_flags.particleIdle && m_uParticleCount == 0) {
                ++g_hot.particleIdleSkipped;
                return;
            }
            if (m_uParticleCount > 0 && g_flags.editor) {
                if (g_flags.editorCull) {
                    ++g_hot.editorParticlesExamined;
                    if (particleOffScreen(this, g_flags.editorMargin)) {
                        ++g_hot.editorParticlesSkipped;
                        return;
                    }
                }
            }
            else if (g_flags.particleCull && m_uParticleCount > 0) {
                ++g_hot.particleExamined;
                if (particleOffScreen(this, g_flags.particleMargin)) {
                    ++g_hot.particleOffscreenSkipped;
                    return;
                }
            }
        }
        CCParticleSystemQuad::draw();
    }
};

// Diagnostic-only program-bind accounting. When shader-trace is off this is a pass-through.
// The old shader-state-cache skip is gone: cocos2d already routes binds through
// ccGLUseProgram's own state cache (CC_ENABLE_GL_STATE_CACHE), so a second cache here was
// redundant, and its per-bind glGetIntegerv was itself a driver call.
struct ShaderBindTrace : Modify<ShaderBindTrace, CCGLProgram> {
    void use() {
#ifdef GEODE_IS_WINDOWS
        // The GL_CURRENT_PROGRAM query is raw GL: only issue it with a confirmed
        // OpenGL context. CPU bind counting/timings stay backend-agnostic.
        if (g_flags.shaderTrace && reborn::glFeaturesAllowed()) {
            GLint bound = 0;
            glGetIntegerv(GL_CURRENT_PROGRAM, &bound);
            bool const redundant = bound > 0 && static_cast<GLuint>(bound) == this->getProgram();
            traceProgramBind(this->getProgram(), redundant);
            traceNoteWindowBind(redundant);
        }
#endif
        CCGLProgram::use();
    }
};

// Full suppression for off-screen particle systems: no simulation, no draws, zero work.
// Particle state freezes off screen; on re-entering the view the normal dt resumes, so there
// is no emission backlog burst and nothing is deleted mid-frame. Uses the same live-particle
// AABB test as the off-screen draw cull; Relative/Grouped only, Free systems simulate
// unchanged. Off by default.
struct ParticleSystemSuppress : Modify<ParticleSystemSuppress, CCParticleSystem> {
    void update(float dt) {
        // Fully gated by the per-frame snapshot (enabled + Optimized + setting + the
        // active scene's cull policy + margin). Pre-v2.5.0 this read config() directly
        // and froze simulation even in Engine mode, used margin 0 when the cull mode
        // was Off, and used the gameplay margin in the editor. particleOffScreen itself
        // keeps the Free/batched fail-opens.
        if (g_flags.particleSuppress && particleOffScreen(this, g_flags.suppressMargin)) {
            ++g_hot.particleSimsSuppressed;
            return;
        }
        CCParticleSystem::update(dt);
    }
};

// shader-trace CPU timings for the GD-side 2.2 paths. Each hook is one branch and a direct
// pass-through when the setting is off. When on, it records the wall time of the named
// function. These are CPU times, not GPU times, and no behavior depends on them.
struct TracePlayLayerVisibility : Modify<TracePlayLayerVisibility, PlayLayer> {
    void updateVisibility(float dt) {
        if (!g_flags.shaderTrace) {
            PlayLayer::updateVisibility(dt);
            return;
        }
        auto const start = std::chrono::steady_clock::now();
        PlayLayer::updateVisibility(dt);
        traceNoteTime(g_traceVisibility, std::chrono::steady_clock::now() - start);
    }
};

struct TraceEditorVisibility : Modify<TraceEditorVisibility, LevelEditorLayer> {
    void updateVisibility(float dt) {
        if (!g_flags.shaderTrace) {
            LevelEditorLayer::updateVisibility(dt);
            return;
        }
        auto const start = std::chrono::steady_clock::now();
        LevelEditorLayer::updateVisibility(dt);
        traceNoteTime(g_traceEditorVisibility, std::chrono::steady_clock::now() - start);
    }
};

struct TraceShaderLayerUpdate : Modify<TraceShaderLayerUpdate, GJBaseGameLayer> {
    void updateShaderLayer(float dt) {
        if (!g_flags.shaderTrace) {
            GJBaseGameLayer::updateShaderLayer(dt);
            return;
        }
        auto const start = std::chrono::steady_clock::now();
        GJBaseGameLayer::updateShaderLayer(dt);
        traceNoteTime(g_traceShaderLayer, std::chrono::steady_clock::now() - start);
    }
};

struct TraceShaderLayerVisit : Modify<TraceShaderLayerVisit, ShaderLayer> {
    void visit() {
        if (!g_flags.shaderTrace) {
            ShaderLayer::visit();
            return;
        }
        auto const start = std::chrono::steady_clock::now();
        ShaderLayer::visit();
        traceNoteTime(g_traceShaderVisit, std::chrono::steady_clock::now() - start);
    }
};

// ShaderLayer render-target cap (experimental, opt-in, v2.7.0). Design (verified against
// the 2.2081 bindings + shipped height precedent in Silicate/LevelShadersFix): call the
// original setupShader so every field is coherent, MEASURE the stock RT it created,
// then swap in a uniformly-scaled replacement (aspect preserved by construction) and
// fix exactly the fields stock derives from that size. m_screenSize is set equal to
// m_targetTextureSize so ShaderLayer::update's mismatch check doesn't recreate the RT
// every frame; m_scaleFactor = rtHeightPx / winHeight is the lever stock visit() uses
// to render children into the RT at matching content scale. The stock shader program,
// m_state and m_aspectRatio are untouched. Every failure path returns with the stock
// RT intact (replacement created BEFORE the old one is released). Applies at next
// setupShader (level load / resize); gameplay scenes only (snapshot gate).
struct ShaderRtCap : Modify<ShaderRtCap, ShaderLayer> {
    void setupShader(bool reset) {
        ShaderLayer::setupShader(reset);
        if (!g_flags.shaderRtCap) return;

        auto* director = CCDirector::get();
        if (!director || !m_renderTexture || !m_sprite) return;
        auto* oldSprite = m_renderTexture->getSprite();
        if (!oldSprite || !oldSprite->getTexture()) return;

        CCSize const stockPx = oldSprite->getTexture()->getContentSizeInPixels();
        float const k = g_flags.shaderRtScale;
        if (!(k > 0.f && k < 1.f)
            || !std::isfinite(stockPx.width) || !std::isfinite(stockPx.height)) {
            return;
        }

        int const w = static_cast<int>(std::floor(stockPx.width * k));
        int const h = static_cast<int>(std::floor(stockPx.height * k));
        if (w < 64 || h < 64
            || w >= static_cast<int>(stockPx.width) || h >= static_cast<int>(stockPx.height)) {
            return;  // shrink-only, sane minimum
        }

        float const winH = director->getWinSize().height;
        if (!(winH > 0.f)) return;

        float const oldCsf = director->getContentScaleFactor();
        director->setContentScaleFactor(1.f);
        auto* rt = CCRenderTexture::create(w, h, kCCTexture2DPixelFormat_RGBA8888);
        director->setContentScaleFactor(oldCsf);
        if (!rt) return;  // fail-open: stock RT untouched

        rt->retain();
        m_sprite->setTexture(rt->getSprite()->getTexture());
        m_renderTexture->release();
        m_renderTexture = rt;

        m_textureContentSize = m_sprite->getTexture()->getContentSize();
        m_targetTextureSize = CCSize{static_cast<float>(w), static_cast<float>(h)};
        m_screenSize = m_targetTextureSize;
        m_targetTextureSizeExtra = CCSize{0.f, 0.f};
        m_scaleFactor = static_cast<float>(h) / winH;
        m_sprite->setTextureRect(CCRect{-1.f, -1.f, static_cast<float>(w) + 2.f, static_cast<float>(h) + 2.f});
        log::info(
            "Minimum Reborn: shader RT capped {:.0f}x{:.0f} -> {}x{} (scale {:.2f}); "
            "shader post-process will look softer at this size",
            stockPx.width, stockPx.height, w, h, k
        );
    }
};
