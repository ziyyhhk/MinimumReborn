# Minimum Reborn — Development Report

Date: 2026-10-30 (phase 1, phase 2 and phase 3 reports below)
Target: Geometry Dash 2.2081 (Windows), Geode 5.11.2, C++20, CMake
Repository: https://github.com/ziyyhhk/MinimumReborn
Release package: `ziyyhhk.minimum-reborn.geode` (v1.2.1; v1.1.0 was the phase-2 build,
v1.0.0 the phase-1 build)

Phase 3 (§16–24) is the first in-game test. It corrects claims made in phases 1–2 where the
measurements disproved them; earlier sections are kept as history, with the key correction
inline and §23 listing what is still unverified.

## 1. Scope actually delivered

Minimum Reborn v1.0.0 is a real, compiling Geode mod that changes specific execution paths in
rendering. It is not a settings-only mod and not an FPS-cap tweak.

Implemented:

1. **Sprite draw fast-out** — `CCSprite::draw` hook. Returns before the original draw when the
   sprite cannot produce a pixel (opacity 0, zero scale on an axis, empty content size).
2. **Particle fast paths** — `CCParticleSystemQuad` hooks.
   * `draw`: skip idle systems (zero live particles) and relative-position systems whose
     worst-case reach is entirely outside the visible rectangle. Update still runs.
   * `initWithTotalParticles` / `setTotalParticles`: clamp the pool before the original
     allocates, so buffers are allocated for the capped size and cannot be overrun.
   * Optional spawn budget: after N systems in one frame, further systems get pool 4.
3. **Render gate** (opt-in, off by default) — `CCDirector::drawScene` hook. Draws at a fixed
   rate while the scheduler keeps its own schedule; unfocused window draws at Background FPS.
   Identical mechanism to Minimum's Draw Divide, reimplemented.
4. **Windows system tuning** — 1 ms timer resolution (`timeBeginPeriod` + `winmm`),
   `ProcessPowerThrottling` opt-out (EcoQoS) resolved via `GetProcAddress`, optional process
   priority. State is applied only when it differs and undone when switched off.
5. **Performance overlay** — one `CCLabelBMFont` in Geode's OverlayManager, 4 Hz, text updated
   only when it changes; rolling 240-frame window: FPS, average/p95 frame time, 1% low,
   scheduler updates/s, CPU time of the draw call, per-second skip/cap counters, and a clearly
   labeled bottleneck hint. No GPU timer.
6. **Settings, profiles, UI** — 26 settings in `mod.json`, five profiles (Custom, Default,
   Balanced, Performance, Extreme) that write through to individual settings, reset-to-default,
   plus an in-game panel on the pause menu with live numbers, profile buttons, quick toggles,
   Reset and a link to Geode's native settings page.

Deliberately not implemented (documented, not faked): object batching / custom renderer,
dynamic resolution, GPU timing, adaptive quality. (`glFinish` low-latency mode was also on this
phase-1 list; it is implemented later, in v1.6.0 - see §34.)

## 2. Rendering changes: original path vs. replacement

| Area | Original path | Minimum Reborn path | Visual risk | Recovery |
|---|---|---|---|---|
| Sprites | `draw()` always sets up quad, binds program/texture, submits | Early return for zero-pixel cases only | None: quad covers zero pixels | Toggle `sprite-fast-path` |
| Idle particles | `draw()` binds texture, uploads buffers, submits | Early return at particle count 0 | None: nothing to rasterize | Toggle `skip-idle-particles` |
| Off-screen particles | Always drawn | Culled when a conservative reach bound misses the viewport | Bound is conservative; free/grouped systems never culled; degenerate/NaN transforms answer "draw" | Toggle `cull-offscreen-particles` |
| Particle pools | Requested size allocated | Clamped before allocation | Loses particles in large bursts only | Toggle `cap-particles` |
| Frame draw cadence | Every main-loop frame | Optional gate; skipped frame still runs one scheduler update | Reduced smoothness above refresh rate | Toggle `render-gate` |

No global GL state, no render target, no shader and no texture is touched, so blending,
additive glow, clipping, z-order and atlases are exactly the original ones.

## 3. Input responsiveness

* Zero input-path code: no input hook, no queue, no buffer, no lock, no thread, no sleep, no
  disk access and no network call anywhere in the mod.
* Render gate never delays input processing: skipped frames still call the scheduler with the
  delta the main loop already computed, and never call `calculateDeltaTime()`.
* No physics, collision, timing or FPS-cap value is modified.
* Overlay and pause panel run on their own timers (0.25 s) and never inside the input path.

## 4. Build and verification

* Toolchain: GitHub Actions `windows-latest`, official `geode-sdk/build-geode-mod` action
  (pinned SHA), SDK 5.11.2, target Win64, Release, LTO.
* Runs: 41005991432 (failed: mod.json SDK version mismatch), 41006173398 (failed: one stray
  brace and one unqualified constant), **41006565096 (success, 2m21s)**.
* Artifact `MinimumReborn-Windows` downloaded and inspected:
  `mod.json`, `about.md`, `changelog.md`, `ziyyhhk.minimum-reborn.dll` (181,248 bytes),
  package 69,697 bytes.
* Tests performed: compile + link on MSVC/clang-cl via CI, mod.json schema validation by the
  Geode build action, package structure inspection. At the time of phase 1 no runtime test in
  Geometry Dash had been performed (the game was not installed then). **Phase 3 ran the mod
  in-game; see §16–24.**

## 5. Benchmarks

At the time of phase 1: none. Phase 3 measured four 10 s runs in Geometry Dash; the numbers and
their limits are in §18 and §23. They come from the same level, resolution, FPS cap and
background workload, reported as observed, and are not a claim of an FPS gain.

## 6. Known limitations and risks

* Phase 2: not yet loaded in-game. Phase 3 loaded it; startup, panel, overlay and benchmark
  were exercised. See §21 for the UI defects that were found and fixed, and §23 for what was
  not tested.
* Off-screen particle culling uses a conservative analytic bound. Exotic systems with unusual
  custom motion could be culled while still visible; the toggle exists for that case.
* Particle pool cap applies to systems created after the change; existing systems keep their
  pool until recreated.
* Render gate conflicts with other draw-cadence mods (`mat.draw-divide`).
* Overlay uses `chatFont.fnt`; a custom font/replacement could alter its look.
* No dynamic resolution, no batching, no GPU timings — future work.

## 7. First-launch checklist

1. Install the `.geode`, start the game, confirm the mod loads without a crash dialog.
2. Open a dense level (glow, particles, many objects) with the overlay on; confirm FPS and
   "particle skips/s" are non-zero.
3. Check glow/particles/portals/coins/trails look unchanged with all fast paths on.
4. Toggle each feature off and confirm no visual change compared to Geode-only.
5. Enable the render gate above 60 FPS and confirm movement, input and physics feel unchanged.
6. Restart a level and confirm no rendering corruption; alt-tab and confirm background throttle.

## 8. Files

Project: `MinimumReborn/` — `CMakeLists.txt`, `mod.json`, `about.md`, `changelog.md`,
`README.md`, `LICENSE`, `.github/workflows/build.yml`, `src/{config,rendering,frame_gate,
frame_stats,system_tuning,ui,main}.cpp` and headers.

Deliverables in the workspace: `MinimumReborn.geode`, `MinimumReborn-Source.zip`.

## 9. Licensing

MIT. GPL-licensed third-party renderers were read as a design reference only; no code, shader
or asset from them is used.
Minimum (MIT, same author) supplied behavioral reference for particle handling and the
render-gate scheduling idea; the code here was written for this project.

# Phase 2 (v1.1.0) — rendering path work

The second session extended the existing project rather than rebuilding it. Everything below
is in the source tree and in the v1.1.0 CI artifact; it has still not been run inside the game.

## 10. What changed

1. **Renderer mode.** `renderer-mode` is `Engine` or `Optimized`. Engine takes every original
   code path and exists as a control for measurement; Optimized enables the mod's draw path.
   All culling and fast-outs are gated on it, so an A/B test is one setting, not a reinstall.
2. **Scene object culling** (new, the main phase-2 feature). Every `CCSprite::draw` in
   Optimized mode is tested against the viewport. A sprite whose whole quad is outside is not
   drawn. Phase 2 described this as culling ordinary level objects; **phase 3 measured that
   claim and it is false for GD levels** — level objects are drawn through
   `CCSpriteBatchNode`, so 0 of 18,939 sprite visits were culled. See §16.
3. **Particle cull modes.** Off / Conservative / Aggressive, independent from the scene cull;
   the old boolean remains as the on/off master for particle culling.
4. **Emitter-inside shortcut.** If the emitter position is inside the view, the system is drawn
   without computing the reach bound, so visible systems cost one circle test.
5. **Opt-in adaptive particle cap** (`adaptive-cap`, default off): 25% steps down after two
   slow one-second windows, back up after six fast ones, floor 24, never above the configured
   cap. Only allocation size changes; the simulation is not touched.
6. **Honest telemetry.** `scene N of M/s` and `particles N of M/s` separate *tests performed*
   from *draws skipped*, plus invisible-sprite skips, capped pools, logic-only frames. A
   benchmark can therefore show whether culling removed work at all.
7. **In-game benchmark** (`src/benchmark.cpp`): fixed 16384-slot buffer, no allocation in the
   frame path, one sort at stop, reports average FPS, average/p50/p95 frame time, 1% low,
   variability and culling deltas; writes a one-line summary and a detailed log entry.
8. **Pause panel rebuilt** for the new modes: renderer/scene/particle cycle buttons, live
   2–3 line readout, Reset, Bench (3–60 s), native settings shortcut.

## 11. Scene culling: how the test works

Per frame (`renderFrameBegin`, called from the drawScene hook before anything is drawn):

* viewport snapshot from `CCDirector::getVisibleSize()` / `getVisibleOrigin()` in scene
  coordinates; if it is non-finite or empty, culling answers "draw" for the whole frame;
* the parent of each sprite is mapped once per frame: world basis `{origin, ux, uy}` from
  `convertToWorldSpace(0,0)`, `(1,0)`, `(0,1)`, cached in a fixed 256-slot direct-mapped table
  keyed by node pointer and frame id. Blocks share parents, so this is paid a few times per
  frame, not thousands.

Per sprite:

* `r = hypot(contentW, contentH) * max(|scaleX|, |scaleY|) * max(|ux|, |uy|)`;
* center `= origin + pos.x*ux + pos.y*uy`;
* reject only if `center + r` and `center - r` miss the viewport expanded by the margin.

The circle is centred on the node position and sized by the whole diagonal, so it covers the
quad for any anchor point, any rotation (cocos2d rotates about the anchor inside the quad) and
any uniform or non-uniform scale. The test is intentionally looser than a bounding box: it
keeps some sprites that a precise test would reject, but it cannot reject a visible one. A
rotated parent only makes `r` larger, never smaller. Margins: scene 160 (Conservative) / 16
(Aggressive) world units; particles 128 / 8. Missing parent, empty content size, non-finite
values or a degenerate basis answer "draw".

Only `draw()` is skipped. `visit()` still runs, so updates, animations, triggers, children,
collision and physics never see the culling code. Rendering never feeds back into gameplay.

## 12. What was deliberately not done

* **Batching / a replacement renderer.** Z-order, additive glow, clipping and blending make a
  partial batcher a visual-correctness risk, and the SDK exposes no safe replacement path.
  "Optimized" is documented as a cheaper draw path, not a new renderer. No third-party GPL code.
* **Glow-specific toggle.** GD glow is part of the batched level path (phase 3), so the
  per-sprite cull and fast-out do not see it. A separate switch would remove visuals without
  removing the batch submission.
* **Dynamic resolution, GPU timers, `glFinish`.** Same reasoning as phase 1: no safe or
  non-blocking path through this SDK, and a blocking query would cost frames. (`glFinish` was
  later added in v1.6.0 as an *opt-in* low-latency mode that accepts exactly that throughput
  cost - see §34; it stayed out of the phase-2 optimized draw path.)
* **Skipping particle simulation for off-screen systems.** Explicitly out of scope: an
  off-screen system still runs `update()` every frame, so emission timing, lifetimes and
  physics are unchanged. Only its draw is skipped.

## 13. Build and verification (phase 2)

* Run 41008194965 **failed**: `CCSprite::getBoundingBox` is not exposed by the bindings.
  Fixed by deriving the radius from `getContentSize()` and scale, anchored at the node
  position (also safer for rotation). Two unqualified `CullMode` references were qualified.
* Run 41008425934 (commit before telemetry) succeeded.
* Run [41008735369](https://github.com/ziyyhhk/MinimumReborn/actions/runs/41008735369)
  (commit `104d69d`) succeeded, 2m. Artifact `MinimumReborn-Windows`:
  `mod.json` v1.1.0, `about.md`, `changelog.md`, `.geode_cache`,
  `ziyyhhk.minimum-reborn.dll` 200,192 bytes, package 79,385 bytes.
* Run 41009157257 (documentation-only commit `21735f2`) also succeeded and produced the
  delivered package: same source, `about.md`/`changelog.md` regenerated from the final docs,
  DLL 200,192 bytes, package 82,232 bytes. CI builds from the two runs are not byte-identical
  (build metadata), so no binary hash equality is claimed; the source is identical.
* Verified by inspection only: compile/link on the CI Windows toolchain, Geode package
  structure, and a manual cross-check that every settings key read by `config.cpp` exists in
  `mod.json`. **Not verified at runtime** — Geometry Dash is not installed in this
  environment, so no launch, no FPS number, no visual check is claimed. All performance
  statements remain hypotheses for the user's benchmark to test.

## 14. Risks introduced in phase 2

* If a sprite's visible extent exceeded `contentSize × scale` (for example a custom shader
  that expands the quad), the scene cull could reject it while it still paints. Stock GD
  sprites do not do this; the Aggressive/Off switch and `renderer-mode = Engine` isolate it.
* Scene culling keeps fewer draws on screen as the camera moves fast; the 160-unit margin
  covers normal scroll speeds, and any doubt keeps the draw.
* The transform cache is direct-mapped and rebuilt each frame; a hash collision only causes a
  recompute, never a stale answer, because the frame id is part of the key.
* Benchmark buffer is 16384 frames (~4.5 min at 60 FPS); longer runs stop early at the cap.

## 15. Files touched in phase 2

`src/rendering.cpp` (rewritten: viewport snapshot, basis cache, sprite/particle culling, modes),
`src/rendering.hpp`, `src/config.{hpp,cpp}` (CullMode, ProfileValues, margins, adaptive cap,
counters), `src/frame_gate.cpp` (per-frame begin, per-second telemetry, benchmark feeding),
`src/benchmark.{hpp,cpp}` (new), `src/ui.cpp` (panel modes, live readout, Bench),
`CMakeLists.txt`, `mod.json`, `CHANGELOG.md`, `README.md`, this report.

# Phase 3 (v1.2.1) — first in-game test

The user provided the Geometry Dash install on this laptop
(`C:\Users\akira\Documents\Games\Geometry Dash`, GD 2.2081, Geode 5.11.2) and asked for a real
test. This section reports what was run, what was measured, what broke, and what changed as a
result. It supersedes any "not verified at runtime" statement above.

## 16. Procedure

1. Installed the v1.1.0 build into `geode/mods`, launched GD, confirmed the mod loaded. Moved
   the user's `minimum.optimization.geode` to `geode/mods_disabled_by_test/` so two
   optimization mods did not fight over the same hooks (restore instructions are in the final
   message; the file was not edited or deleted).
2. Built v1.2.0 through GitHub Actions (run 41011043806), installed it, relaunched. The log
   shows the new `CCSpriteBatchNode::draw` hook enabled for the mod.
3. Entered Stereo Madness (Normal). A user-installed auto-player mod was active, so the level
   played itself and restarted on death; no input was synthesized during a benchmark except
   Escape (pause), mouse clicks on the panel, and the resume button.
4. Opened the pause panel (MR button), selected a renderer, pressed Bench, closed the panel
   with Escape, resumed the level, waited for the 10 s window, and read the benchmark line from
   `geode/logs/Geode 2026-10-30 13.57.09.log`. Two runs per renderer, alternating.
5. Captured the screen with a window-scoped tool (`tools/gdwin.ps1`) that brings GD to the
   foreground and crops to its client area, so no other window contents were captured.

## 17. What the first run found: level objects are batched

The phase-2 model assumed every level object reaches `CCSprite::draw`. That is wrong. Game
level objects such as blocks, spikes, decorations and glow are submitted by
`CCSpriteBatchNode` layers (the bindings name them `m_gameLayerT4`, `m_gameGlowLayerT4`, ...).
`GameObject` does not override `draw`, and the batch node draws its whole atlas itself, so the
per-sprite hook never sees those objects.

Evidence from the v1.2.0 benchmark (Stereo Madness, 10 s, 601 frames):

```
scene culled 0/18939 | particles skipped 0/601 | batches 24671 (231543 quads)
scene culled 0/11891 | particles skipped 0/601 | batches 20898 (211759 quads)
```

That is 35–41 batch submissions and 352–385 quads per frame, versus 20–32 sprite visits per
frame — the per-sprite hook sees about 3% of the drawable content. GD's object manager also
keeps off-screen objects out of the draw, which is why the scene cull found nothing to skip.

Consequences, applied in v1.2.1:

* Scene culling defaulted **off** in Balanced. It remains available (Performance, Extreme,
  settings) for unbatched content, where its test is still valid, but the product no longer
  implies it culls level objects. `mod.json`, README and this report say what was measured.
* A batch telemetry hook was added in v1.2.0 to count batch draws/quads. It only reads the
  texture atlas and increments counters; it never edits atlas indices or reorders draws.
* Rebuilding batch indices per frame to cull individual quads was rejected: it would mean
  rewriting a GPU index buffer every frame and changing draw order for no measured gain on a
  60 FPS-capped scene. That would be a different renderer, not this mod.

## 18. Frame results and the 60 FPS cap

GD caps in-level rendering at 60 FPS on this setup. Four runs, 601 drawn frames each:

| Run | Version | Renderer | Avg | p50 | p95 | 1% low | Draw CPU | Scene | Particles | Sprite skips |
|---|---|---|---|---|---|---|---|---|---|---|
| A | 1.2.0 | Optimized | 16.67 ms | 16.34 | 17.36 | 39 fps | 3.10 ms | 0/18,939 | 0/601 | — |
| B | 1.2.0 | Engine | 16.67 ms | 16.33 | 17.36 | 46 fps | 2.79 ms | — | — | — |
| C | 1.2.0 | Engine | 16.67 ms | 16.33 | 17.36 | 44 fps | 2.88 ms | — | — | — |
| D | 1.2.0 | Optimized | 16.67 ms | 16.33 | 17.35 | 42 fps | 2.78 ms | 0/11,891 | 0/601 | — |
| E | 1.2.1 | Optimized | 16.67 ms | 16.33 | 17.36 | 38 fps | 2.66 ms | 0/0 (off) | 0/598 | 1,516 |

Average frame time is exactly the cap in every configuration, so **no FPS improvement is
possible or claimed on this scene**. Draw CPU (`CCDirector::drawScene`, traversal plus GL
submission) is 2.78–3.10 ms optimized vs 2.79–2.88 ms engine; the ranges overlap and the runs
cover different parts of the level, so this is a wash, not a win. The panel/overlay numbers
agree with the log because both read the same counters.

The 1% low column is a single-run statistic (601 frames, six slowest averaged) and varies
39–46 fps across runs; it is reported as observed, not as a stable property of either mode.
No claim of reduced stutter is made.

## 19. Particle and scene culling in practice

* Scene: the hook ran (18,939 examinations in run A) and skipped 0. This is expected after
  §17; run E had the scene cull off, hence 0/0. The fail-open test was never exercised with a
  non-zero cull in GD; that limitation is in the README.
* Sprite fast-out: run E skipped 1,516 sprite draws in 602 frames (~2.5 per frame) for
  zero-pixel/zero-scale/empty sprites. This is the only skip path with a measured non-zero
  effect on Stereo Madness; it is not an FPS claim.
* Particles: exactly one particle system per frame was examined and 0 were skipped, because
  Stereo Madness's system stays on screen. The idle/off-screen paths therefore did not fire in
  this level either. They remain enabled in Balanced because they cost one check per system
  and only skip work that produces no pixels, but the report does not claim a saving.
* No node updates, trigger logic or simulation were changed. The hooks only return before
  `draw()`; `visit()` and the scheduler are untouched.

## 20. Benchmark contamination found and fixed (v1.2.1)

The v1.2.0 benchmark counted every drawn frame after the button was pressed. Because the
button lives in the pause panel, the first ~1 s of each run was the pause screen; it still
draws at 60 FPS, so it was included in runs A–D. The window now starts on the first
**unpaused** frame and paused frames are skipped, and the log line gained invisible-sprite
skips. Run E confirms it: 602 frames in 10.0 s after resuming, plus 1,516 invisible-sprite
skips. The four v1.2.0 runs above were taken before the change.

## 21. UI problems observed and fixed

* The v1.0/v1.1 pause panel overflowed the 320-unit design height: the title and footer were
  cut off. v1.2.0 reduced the panel to 310 units and compressed the rows; the v1.2.0 screenshot
  shows the title, all toggles, Reset/Bench/All Settings and the footer line.
* The overlay default was Top Left, where GD's close button and attempt counter sit. It was
  clipped by the close button in the v1.2.0 screenshot. The default is now Top Right. An
  existing install keeps its stored `overlay-corner` value until Reset (or the setting) is
  used; that persistence is expected Geode behavior, not a bug.
* Escape pauses reliably when the window has foreground keyboard focus. Posting key messages
  without focus did not pause GD; the test tool now focuses the window, then sends the key.

## 22. Package size investigation

The user asked why the `.geode` is small. The v1.2.1 artifact from run 41012157311 measured
86,352 bytes packed / 241,101 bytes unpacked:

```
.geode_cache 30 B | about.md 17,365 B | changelog.md 4,247 B | mod.json 11,075 B
ziyyhhk.minimum-reborn.dll 208,384 B
```

The v1.2.0 artifact was 84,318 bytes packed (236,025 unpacked) with the same 208,384-byte DLL;
the difference is the regenerated `about.md`/`changelog.md`/`mod.json`. Doc-only rebuilds
change those text sizes by a few hundred bytes; the DLL is unchanged by documentation.

All seven sources listed in `CMakeLists.txt` (`main`, `config`, `rendering`, `frame_gate`,
`benchmark`, `system_tuning`, `ui`) are compiled into that DLL; there are no other object files
to miss. The binary is small because it contains only this mod: cocos2d-x, Geode and the C++
runtime are imported from the game install, not statically bundled. Nothing was added to
inflate the package; the `about.md`/`changelog.md`/`mod.json` text and the `.geode_cache`
marker are the only extras. A larger package would not mean more optimization.

## 23. Limits of this evidence

* One level (Stereo Madness), one laptop, one window size, 60 FPS cap, with an auto-player mod
  and many other mods installed. Other levels, especially effect-heavy ones, will exercise the
  particle paths differently.
* Culling's visual correctness was not A/B compared frame-by-frame; the argument rests on the
  fail-open test and on the fact that it skipped zero draws in the measured level. A run with a
  non-zero cull count has not been captured.
* No GPU timer, no uncapped test, no long session, no multiplayer/editor testing.
* Runs A–D are v1.2.0 and include ~1 s of pause screen each. Run E is v1.2.1 and excludes
  paused frames, so its draw time is not directly comparable with A–D; it is included to show
  the fixed recording window and a non-zero sprite-skip count, not as a faster result.

## 24. Files touched in phase 3

`src/rendering.cpp` (batch telemetry hook, `CCSpriteBatchNode` include), `src/benchmark.{hpp,cpp}`
(draw ms, batch deltas, invisible sprites, unpaused start), `src/frame_gate.cpp` (feed the
benchmark only when not paused), `src/config.cpp` (Balanced scene cull off, reset value),
`src/ui.cpp` (panel height/layout), `src/config.hpp` (batch counters), `mod.json` (version,
defaults, corrected descriptions), `CMakeLists.txt` (version), `README.md`, `CHANGELOG.md`,
this report.


---

# Phase 5 (v1.3.0 - v1.4.0): UI rebuild, draw-path accounting, measured A/B

## 25. What was wrong with the panel, in the order it was found

1. **Custom nine-slice assets were unusable.** The Geode packer downscales `resources/*.png`
   to a 1x base and generates `-hd`/`-uhd` variants, so hard-coded source rects and cap insets
   on mod-made sprites pointed at the wrong pixels. Those assets were deleted.
2. **The content card was about 55% transparent.** A dark navy sprite at alpha 190 multiplied
   by `setOpacity(190)` produced a see-through panel over the game. The card was removed.
3. **Geode's default popup background is brown.** `Popup::init` defaults to
   `GJ_square01.png`, the level-info brown panel; passing it produced the reported "ugly brown
   background". The panel now uses GD's own popup frame (`square01_001.png`).
4. **Trimmed atlas frames stretch badly.** Stretching `square02b_001.png` into a 20-unit row
   dragged its trimmed transparent margin into a sliver at one end of every pill; a
   `CCScale9Sprite` with hard-coded insets produced a rounded left end and a square right end.
5. **`CCLayerColor` does not follow the anchor point here,** and
   `setIgnoreAnchorPointForPosition` is not exposed in this binding. Pills rendered as ~90-unit
   squares offset from their row and the nav rule landed on the wrong side of the panel. That
   build is the "bug" screenshot.
6. **Menu items and layer children live in different coordinate spaces.** `m_mainLayer` has its
   origin in the panel's bottom-left corner while each `CCMenu` sits at the centre, so labels
   nested inside a menu item's holder were shifted by half the panel. The panel-centre offset is
   now applied only in the layer-placement helpers.

Resolution: every flat shape is a 16x16 solid white PNG owned by the mod (`makeRect`), scaled
and tinted, and every control is composed from it. Rounded corners were given up deliberately;
nothing depends on an atlas frame's internal layout any more.

## 26. Layout system

`kPopupWidth/kPopupHeight` 400x240, `kMargin` 18, `kHeaderH` 34, `kNavH` 26, `kFooterH` 28,
`kRowPitch` 21, `kButtonHeight` 20, `kGap` 5, `kContentWidth = width - 2*margin`,
`kTabWidth = kContentWidth / 6`. Rows are addressed by index (`rowY(i)`), so a page reads as a
list of rows and shares margins and baselines with every other page. Tabs have no background
plates; the selected tab is brighter, scaled from 0.33 to 0.35, and carries a 2-unit green
accent bar on the shared baseline. Stat rows are label-left / value-right pairs, which is what
made the diagnostics page readable.

## 27. Live measurement, quoted from the Geode log

    19:47:04 benchmark renderer optimized, scene off, particles con - 610 drawn frames in
      10.0 s, avg 16.67 ms (p50 16.33, p95 17.36), 1% low 25 fps, variability 1.03 ms,
      draw 2.42 ms | scene culled 0/0 | particles skipped 0/610 | invisible sprites 1830 |
      batches 32330 (364757 quads)
    19:47:31 benchmark renderer engine, scene off, particles con - 601 drawn frames in
      10.0 s, avg 16.67 ms (p50 16.33, p95 17.35), 1% low 53 fps, variability 1.02 ms,
      draw 2.35 ms | scene culled 0/0 | particles skipped 0/0 | invisible sprites 0 |
      batches 0 (0 quads)

Read plainly: at the 60 FPS cap in Stereo Madness the optimized path does not raise the frame
rate, and it costs +0.07 ms of CPU time per frame inside `drawScene` while removing 1,830
zero-pixel draw submissions per 10 s. The 1% low is worse in the optimized run; one 10 s
sample cannot explain that, so it is reported instead of smoothed over. No claim of "faster"
is made anywhere in the mod, the panel or these docs.

## 28. Instrumentation overhead removed

`++atomic` per sprite became an integer increment per sprite plus one publish pass per frame
(`renderFrameEnd()`), and the sprite visibility test compares squared distance against squared
radius instead of calling `hypot` per sprite. Both changes remove work inside the hottest path
in the mod rather than moving it somewhere else.

## 29. Honest limits after phase 5

* Windows only: `mod.json` declares `win`, CI builds Windows, and no Android/iOS binary was
  produced or tested. Windows-specific settings are guarded in code and hidden in the panel on
  other platforms, but that is a compile-time statement, not mobile support.
* No GPU timer. `draw ms` is CPU time inside `CCDirector::drawScene`.
* No uncapped or long-session measurement, and no particle-heavy or glow-heavy level test, so
  the cases where culling should pay off most are still unmeasured.
* Non-zero scene and particle cull counts have still not been captured in a live level.
* The game exits observed during testing were clean shutdowns (settings saved, logger shut
  down, no crash log, no Geode crash-handler output). They were not traced to this mod and are
  recorded as unexplained rather than as fixed.

## 30. Files touched in phase 5

`src/ui.cpp` (layout constants, `makeRect`/`Pill`, header, nav, six pages, metric rows),
`src/rendering.cpp` (hot counters, squared radius test, particle zero fast-out, shader-work
documentation), `src/rendering.hpp` (`renderFrameEnd`), `src/frame_gate.cpp` (publish once per
frame), `src/config.hpp` (`invisibleParticleDrawsSkipped`), `resources/reborn-pixel.png` (new),
`mod.json` + `CMakeLists.txt` (version), `CHANGELOG.md`, `README.md`, this report.


## 31. After the phase 5 report: editor reachability and what blocked it

Two more panel actions were exercised live and work: **Reset** opens GD's own confirmation
alert ("Restore every setting to the Balanced defaults?") and only writes settings after
Reset is pressed, and **All Settings** closes this panel before handing off to the native
Geode settings page, so the two never stack.

The panel was then given a second entry point on `EditorPauseLayer`, because the Editor page
counters can only be populated while the editor is the active scene and the gameplay pause
layer is not present there.

Opening the editor pause menu on this machine crashes - but not in this mod. The Geode crash
report for `2026-10-30_12-10-09` records:

    Faulty Module: .../geode/unzipped/hjfod.betteredit/hjfod.betteredit.dll
    Faulty Mod: BetterEdit v6.10.0-beta.6 (hjfod.betteredit)
    Exception Code: c0000005 (EXCEPTION_ACCESS_VIOLATION)
    Stack: hjfod.betteredit.dll+0x4534c ... undefined0.editormusic.dll+0x230d3
           GeometryDash.exe (EditorUI::onPause+0x396) ... EditorUI::keyDown+0x144e

No `ziyyhhk.minimum-reborn` frame appears anywhere in that trace; the faulting instruction is
inside BetterEdit's module, reached from `EditorUI::onPause`. So the editor-side counters
(editor sprites/particles tested and skipped) remain **unverified in a live editor session**,
and that is recorded as a gap rather than claimed as working. Everything else on the Editor
page is the same code path as the other pages, which were verified.


---

# Phase 6 (v1.5.0 - v1.6.0): the batched path walked back, and the GPU queue drained

These releases came from code review and from inspecting the original Minimum repository, not
from new in-game measurement: v1.5.x and v1.6.0 were built by CI and installed, but **not
launched or played here** (the owner asked for the code work and said they would test). Every
claim below was checked against `src/rendering.cpp`, `src/frame_gate.cpp`, `src/config.{hpp,cpp}`,
`src/ui.cpp`, `mod.json` and `CMakeLists.txt`.

## 32. v1.5.1 - whole-batch culling removed, plus two smaller hardenings

v1.5.0 had added a whole-batch visibility test to reach the batched level path (§17, §18). A
review of that code - not a play-test - found two failure modes that can hide an *entire* batch
permanently, and neither can be ruled out from inside a mod:

1. the scan covered `TextureAtlas::getTotalQuads()` slots, but the engine can submit more entries
   than that - children added through `addSpriteWithoutQuad`, and stale slots past the count left
   by removed objects - so a visible batch can fall outside the measured box;
2. in cocos2d-x 3 and later the batch node assembles its vertex buffer inside `draw()`, so
   skipping that `draw()` also skips the rebuild and the next frame measures a frozen buffer - a
   batch whose children later scrolled into view can stay culled indefinitely.

Settling which case applies depends on GD's exact fork and needs an in-game test on a level with
off-screen batches; an unmeasured gain did not justify shipping a possible invisible-level bug, so
the feature is gone. The `Batch culling` setting, its culled counter and its panel control were
removed. Verified in the tree: `BatchNodeTelemetry::draw` (`src/rendering.cpp`) now only counts
batch draws/quads and skips the genuinely empty case (`quads == 0`); `config.hpp` has no batch-cull
counter (only `batchDraws`, `batchQuads`, `emptyBatchDrawsSkipped`); `mod.json` has no batch setting;
the Culling page (`src/ui.cpp`) has no batch control - the batch stat row reports
`empty skipped / drawn`. `SHADER_CULLING.md` §8 keeps the full reasoning.

v1.5.1 also made two smaller changes:

* **Sprite zero-opacity skip narrowed** back to the node's own `getOpacity()`; the wider
  `getDisplayedOpacity()` case is unsafe for a program that reads only vertex rgb or a
  non-premultiplied additive blend (see §33 for how v1.5.2 brought the safe part back).
* **Transform-basis cache hardened against pointer reuse** (`src/rendering.cpp`): a node freed and
  reallocated at the same address within one frame would otherwise be handed the previous
  occupant's world basis, so each `Slot` now also stores the parent pointer and the node position,
  and the one-entry `Memo` stores the parent, before any cached basis is reused.

## 33. v1.5.2 - the inherited-opacity skip, reintroduced safely

v1.5.2 adds the inherited-opacity fast-out back, but only where it is provably correct: a sprite
whose `getDisplayedOpacity()` is 0 is skipped **only when `getBlendFunc().src == GL_SRC_ALPHA`**,
the case where the blend equation itself multiplies the source by its alpha, so a transparent node
contributes nothing. Premultiplied blends (`src == GL_ONE`) are drawn, since a program that ignores
vertex alpha could still paint. This is the second branch in `SpriteDrawFastPath::draw`
(`src/rendering.cpp`) and is documented in `SHADER_CULLING.md` §6. It is a correctness-preserving
draw skip only, inside the optimized renderer path and behind `renderer-mode` / `sprite-fast-path`;
the node's-own-opacity, zero-scale and empty-size skips are unchanged.

## 34. v1.6.0 - Low Latency (drain GPU queue)

New `low-latency` setting (bool, default false, Windows). After `CCDirector::drawScene()` returns
and the frame has been submitted, `src/frame_gate.cpp` calls `glFinish()` (inside
`#ifdef GEODE_IS_WINDOWS`) so the driver cannot keep several frames queued ahead of the display and
a click is not stuck behind them. It is counted in the `lowLatencyDrains` counter, shown on the
Input page (the "Frame order" row reports `deferred / scheduler / drains`) and in the Overview
pipeline row (which appends `low latency` when on). `CMakeLists.txt` now links `opengl32` on
Windows for the `glFinish` symbol.

Honest framing, matching the `mod.json` description: this **lowers input-to-screen delay but can
reduce average frame rate**, because the CPU now waits for the GPU every frame; it does **not**
touch physics, timing or the game's FPS cap. It is off by default. **No FPS or latency improvement
has been measured for it** - v1.6.0 was built and installed, not launched or played here.

## 35. Correction: the "No Additional Input Delay" premise about Minimum

The brief these releases were written against assumed Minimum Reborn's input-delay behaviour could
be checked against the original Minimum. Inspecting that repository (github.com/ziyyhhk/Minimum,
public, MIT, v3.2.2, geode 5.11.2, GD 2.2081, win/mac/android/ios) shows the premise is false, and
it is recorded here so no future doc repeats it:

* The original Minimum has **no "No Additional Input Delay" setting and no input hook at all.**
  That setting - moving mod bookkeeping after the game's scheduler update and after the scene draw
  (`src/frame_gate.cpp`, `RebornSchedulerTick` and `RebornFrameGate`) - is **Minimum Reborn's own
  design**. It is *not* mirrored, matched or inherited from Minimum, and it cannot be validated by
  reading Minimum. Any earlier wording that implied otherwise is corrected in the README (§13).
* What Minimum **actually** does for latency is a `low-latency` setting that calls `glFinish()`
  once per submitted frame to drain the driver queue (its own comment: "Input-to-screen latency is
  mostly queueing ... Calling glFinish() once the frame has been submitted makes the CPU wait until
  the GPU has caught up"). So the v1.6.0 feature in §34 is the **Reborn equivalent of Minimum's
  real approach** - same author, MIT-licensed, reimplemented, no code copied.
* Minimum does touch timing/priority directly (`timeBeginPeriod(1)`, `SetPriorityClass`, an EcoQoS
  opt-out, a sleep+spin frame wait, an animation-interval unlock). Minimum Reborn deliberately does
  **not** change the game's FPS cap or animation interval; those statements about Reborn remain
  accurate (the render gate and background throttle are separate opt-in draw-cadence controls, not
  FPS-cap changes).

## 36. What is still unverified (as of v1.6.0)

* v1.5.x and v1.6.0 were built by CI and installed, but **not launched or played by the assistant**
  - the owner asked for code work and said they would test themselves. The only in-game numbers in
  this report are the earlier v1.2.x/v1.4.0 runs (§18, §27).
* **No measured FPS or latency improvement exists for the new `glFinish` mode**; its cost/benefit is
  stated from its mechanism, not from a run.
* The **batched level-object path is untouched since v1.5.1** (the whole-batch cull was removed;
  only the empty-batch skip and count-only telemetry remain). Non-zero batch culling was never
  measured, and the feature that would have produced it no longer ships.
* The project **remains Windows-only in its metadata** (`mod.json` declares `gd.win` only, CI builds
  Windows) even though the original Minimum ships for mac/android/ios. The `low-latency` *behaviour*
  is Windows-only by construction (the `glFinish` call compiles only under `GEODE_IS_WINDOWS`),
  though the `low-latency` setting key is not itself tagged `win` in `mod.json` - a minor mismatch,
  harmless while the package is Windows-only.
* Licensing is unchanged and accurate: GPL-licensed third-party renderers are a **design reference
  only - no code, shaders or assets from them are used**; the low-latency idea is drawn from
  Minimum (MIT, same author) and reimplemented, not copied.

## 37. Build provenance, v1.4.0 to v1.6.0

Every artifact in this report comes from a GitHub Actions run on `ziyyhhk/MinimumReborn`,
Windows job, listed here so the binaries can be traced to a commit instead of to a claim.

| version | commit | run | result |
|---|---|---|---|
| v1.4.0 | `5a406a0` (docs) after `54d562c` | 41042372882, 41042840841, 41045350929, 41045657056 | four failures (missing `getDisplayedOpacity` on `CCParticleSystemQuad`, no `getOpacity` on `CCNode`, texture-cache signature, `ccColor3B` naming), then success |
| v1.4.1 | `c4a097f` | 41054230300 | success |
| v1.4.2 | `5a406a0` | 41055925389 | success |
| v1.5.0 | `91105a8` then `6a5ec15`, `35b8c9e`, `9cda21c` | 41057662650 failed (cocos vertex type names not exported); 41058343237, 41059054473, 41059516063 success | shipped, then the feature was removed |
| v1.5.1 | `745af6b` | 41064373740 | success |
| v1.5.2 | `0c12f41`, `8cd2878` | 41065148427, 41065901108 | success |
| v1.6.0 | `c260c5e` | 41068134413 | success |
| docs | `d10b24f` | 41070404905 | success |

The installed package and `MinimumReborn.geode` in the repository are byte-identical, and the
`changelog.md` embedded in the `.geode` is the one from the built commit, so what a user
installs and what this report describes cannot drift apart silently.

Failures are listed because they carry information: three of the four v1.4.0 failures were
bindings that do not exist in this Geode version (`CCNode::getOpacity`,
`CCParticleSystemQuad::getDisplayedOpacity`, `CCDirector::getTextureCache`, `CCLabelBMFont::setLimitWidth`,
`CCNode::setIgnoreAnchorPointForPosition`), and the v1.5.0 failure was the cocos quad vertex
types not being exported by name. Any future work on this codebase should assume those
bindings are unavailable and read the texture or vertex data through the object that already
hands it over.

---

## v2.3.1 report (2026-11-12)

Target: Geometry Dash 2.2081 (Windows), Geode 5.11.2, C++20. Repository:
https://github.com/ziyyhhk/MinimumReborn. v2.3.1 is the first release since v2.3.0; it ships
the v2.4.0/v2.4.1 work plus a new experimental GPU path. The 2.4.x line was never published or
run in-game; the version was deliberately reset to 2.3.1.

What was added in this phase:

1. **GPU Batch Filter** (gpu-batch-cull, off by default): the per-quad batch-filter scan
   moved onto the GPU. GL 4.3 compute shader, one invocation per quad, reading the atlas vertex
   VBO as an SSBO (zero-copy), emitting indices and the draw count into a glDrawElementsIndirect
   command. No readback. Batches > 1024 quads only. All CPU-side gates (updateTransform,
   grid, stock-or-verified-passthrough program, screen-space projection, 16,383-quad cap,
   65,536-quad per-frame budget) apply before the GPU path is considered. Any failure
   (pre-4.3 context, missing entry points - cocos's GLEW stops at 4.2, so 4.3 symbols come
   from wglGetProcAddress and the rest from glew32.dll __glew* exports - shader build
   error, non-screen-space projection) falls back to the CPU filter with nothing drawn twice.
   Failure latches for the session. New gpu batches / gpu quads counters on the Detailed
   overlay. The shader, the barrier usage and the index pipeline are written from scratch for
   this project; GPL-licensed third-party renderers were used as a design reference only. No
   code or shaders from them are included.
2. **Overlay**: the Detailed mode now reports gpu batches and gpu quads (submitted draws
   and scanned quads). It does not report culled/kept counts; getting them would need a
   readback, which this path deliberately never performs.
3. **Versioning**: mod.json and CMakeLists.txt report v2.3.1. The never-released 2.4.x
   changelog entries are marked as such and point at v2.3.1.

Verification performed:

* Source reviewed against the cocos2d-x 2.2 headers and the pinned Geode SDK 5.11.2 layout:
  vertex struct (ccV3F_C4B_T2F, 24 bytes/vertex, quad corners tl/bl/tr/br), atlas VBO binding
  points, m_pBuffersVBO layout, dirty-upload semantics, and the Windows code paths already
  present in this codebase (GL entry-point resolution via glew32.dll exports, as in
  gpu_timer.cpp).
* CI build (Windows, Geode 5.11.2) is the only compiler for this project; see the Actions run
  linked from the v2.3.1 release. No game launch has happened.
* **FPS impact: not measured. In-game correctness: unverified.** The v2.3.1 release notes and
  the gpu-batch-cull setting description both say so.

First-run checks (in priority order):

1. The level must look identical with gpu-batch-cull on and off (with atch-culling on).
   If it does not, turn gpu-batch-cull off immediately; the CPU filter is the fallback and
   is unaffected.
2. gpu batches and gpu quads on the Detailed overlay should move only on levels with
   >1024-quad batches - expect Stereo Madness to barely or never engage it (about 400
   quads/frame). It is aimed at shader-heavy levels.
3. No FPS gain is claimed for any configuration of this build.

---

## v2.3.2 report (2026-11-12)

Hotfix release. v2.3.1 shipped with a fatal bug in the GPU Batch Filter path, found by the
owner crashing into it in-game:

    Faulty Module: glew32.dll
    Exception Code: c0000005 (EXCEPTION_ACCESS_VIOLATION)
    Crashed thread: Main
    Stack: glew32.dll + 0x796f0 (_glewCreateShader + 0x0)
      -> ziyyhhk.minimum-reborn.dll + 0x168f2 / 0xe9fa
      -> CCSpriteBatchNode::visit (Minimum Reborn hook)

Root cause: cocos's GLEW exports its GL entry points as function-pointer table variables
(__glewCreateShader etc.). v2.3.1 resolved them with GetProcAddress and called the variable's
address as the function. The CPU jumped inside a data page; Windows DEP terminated the
process. It only triggers with GPU Batch Filter enabled (off by default), which is why the
stock v2.3.1 runs did not crash; it fired the first time a batch with more than 1024 quads
was drawn with the filter on. This was the first in-game evidence about the GPU path: it
crashed before it could do anything useful. It also proves the crash site was reached (the
flag being on and a >1024-quad batch existing), which the owner's log shows (ShaderTrace
counters, 700k+ quads/second scanned).

Fix (v2.3.2):

1. __glew* table entries are dereferenced to the actual function pointer, matching how the
   mod's GPU timer (gpu_timer.cpp) already resolves its queries. A missing export or an
   empty table slot is detected at load; the GPU path latches off for the session and the
   CPU filter takes over - the same fail-open pattern as every GL feature in this mod.
2. wglGetProcAddress failure markers (1, 2, 3, 0xFFFFFFFF) are treated as unavailable.
3. GL >= 4.3 is required before the compute shader is built; below 4.3 the GPU path does
   not engage at all.

Verification: CI (Windows, Geode 5.11.2) green required before release; the fix compiles and
the v2.3.1 failure mode (missing entry point / old driver => latch off) is now exercised by
construction, but nobody has watched the GPU path run a frame yet. v2.3.2 is the first build
in which the GPU Batch Filter can be tested safely; the failure mode it shipped in v2.3.1 was
a hard crash, not a wrong answer.

## v2.5.0 audit pass (2026-12-15) - summary

Method: 20 parallel read-only subagents over the v2.3.2 tree (per-file code audits,
cocos2d-x 2.2.1 upstream verification, Geode 5.11.2 header checks, GD 2.2081 bindings +
loader research for the renderer question, Geode mod-index/GitHub research for prior art).
Every finding below cites file:line in CHANGELOG.md/README section 17; this section is the
record, not a second copy of the changelog.

Confirmed root causes of "optimization does nothing":

1. **Profile clobber (P0, proven by trace).** `g_lastAppliedProfile` is per-process; first
   refresh each launch re-applied the profile over 11 user settings. No Custom-switch
   listener existed despite three docs claiming it. Fix: adopt-without-apply + real
   `listenForAllSettingChanges` listener (verified in SettingV3.hpp at SDK 5.11.2).
2. **Batch filter could reject everything invisibly (P0/P1).** Ten gates, one bool, zero
   counters. Prime suspect: program verification (pointer identity vs stock cache +
   byte-identical vertex source via driver-retained shader source). Also: over-strict
   VBO[1] requirement (filtered draw never uses it), 16383-quad cap excluding the dense
   batches that matter, order-dependent budget starvation. Fix: reason enum + counters +
   first-occurrence logs + gate corrections; `drawWholeBatch` now calls the original.
3. **Even when working, savings ≈ 0 on the measured level (arithmetic, not a bug).**
   60 FPS cap pins the headline number; draw CPU ≈15% of frame; scene/particle culls fired
   0×; sprite fast-out ≈2.5 draws/frame; batch filter saved 0 upload bytes and ~0 draws.
   v2.5.0 adds the compact-upload path (kept-only upload) as the first byte-level win and
   documents the cap math instead of implying FPS gains.
4. **Renderer forcing does not exist in GD 2.2081 Windows (verified).** OpenGL-only
   (GLFW 3.1 + GLEW; zero Vulkan/D3D hits in bindings; loader never touches context
   creation; mod index has no renderer mods; the one gd-vulkan proxy is stubs). Shipped
   as honest request+detect+gate (`force-backend`), never a fake switch.

Also confirmed and fixed: GPU timer pending-result discard (single query re-begun),
GPU cull `-1` wgl sentinel passing the old check, permanent failure latches on transients
(GPU cull + timer), GPU cull blend-order destruction via atomic append (→ fixed slots),
particle suppression bypassing Engine mode/editor policy, particle cull wrong-space for
batched systems and unreachable behind the emitter shortcut, sprite opacity skip missing
the blend guard its own comment required, frame-gate frozen-dt replay and
mixed-generation refresh frames, system-tuning failure latched as success.

Verification for v2.5.0: CI build required green (see run list); **not launched in-game**.
Next evidence needed from a real run: Detailed overlay `inelig` funnel + first-occurrence
warnings on a heavy level (names the firing gate), `draw ms` Engine-vs-Optimized delta on
the same segment uncapped, `compact` engagement/bytes-saved on a dense level, `gpu`
readings after the ring fix (previously discarded samples).