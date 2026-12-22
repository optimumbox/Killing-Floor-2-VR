# Single-pass stereo

**Single-pass stereo** (launcher, VR, Steam build only) renders both eyes from
one viewport draw: one scene submission with two views side by side in a
double-width target, instead of two complete sequential eye passes. Most of the
render thread's per-frame work (visibility, lighting setup, draw submission
overhead) is then paid once instead of twice, which is where a CPU-bound
headset gains its frame time. DLSS upscales each eye from its half of that
target.

KF2 replaces several stock Unreal Engine 3 renderer paths with its own
single-view code, so two views in one scene needed the following fixes.

## Render changes

- **Visibility for both eyes.** With one view KF2 uses its own visibility path
  (`InitViews`); with two it fell back to stock UE3 code it never otherwise
  runs, which dropped unlit surfaces (HUD panels, the interaction wheel, laser,
  pop-up text) and flickered the right eye. Both views now run KF2's own
  per-view visibility, setup and translucency sorting, with the family-wide
  steps (including shadow setup for both views) once per frame.
- **Occlusion culling in each eye.** UE3 keeps one pending occlusion
  query per object in the player's view state, so two views in one frame
  overwrote each other's queries. The left eye keeps the player's state; the
  right eye has one of its own (rightEyeLateState), and each runs visibility
  and queries as the renderer's only view. `-kf2vr-sp-no-right-culling` returns
  the right eye to frustum culling, as in the October releases, where it drew
  everything behind walls. native.log: `EyeCulling` counts what each eye keeps.
  KF2's GPU HiZ culling, which used views[0] against the whole two-eye depth
  buffer, is off with it. The left eye's queries were drawn with the right
  eye's view constants still in the GPU buffer (the RHI fills a shadow copy and
  did not upload it before the queries), so every box was tested from the
  wrong projection and walls, doors and objects popped out; the left eye's
  constants are now written before its first query. `-kf2vr-sp-no-occlusion`
  returns to frustum culling only.
- **The game's own two-view lighting.** Lighting is no longer split per eye,
  which had darkened the right eye's shadows. A per-eye split remains as a
  diagnostic (`-kf2vr-sp-split-lighting`).
- **Right-eye full-screen passes.** Some KF2 passes set the viewport to the eye
  but also offset their full-screen quad by the eye's position, which only
  works for a view at x = 0, so the right eye's quad fell outside its viewport.
  Such quads are moved back into the right eye. This brings the SPH fluid gore
  to both eyes.
- **Whole-scene shadows in both eyes.** KF2 fits whole-scene shadows (such as
  moonlight) to one dependent view, sizes their per-view fade for that view
  alone and marks them relevant only there, so the right eye had none. While
  shadows are projected, the left eye's shadow is also projected into the right
  eye (the eyes are 6 cm apart, so it covers both).
- **HBAO+ per eye.** KF2 passes NVIDIA HBAO+ the whole two-eye depth buffer with
  its input viewport disabled. Each eye's call now gets that eye's rectangle.
- **DLSS world depth.** KF2 clears depth before the first-person foreground;
  the adapter keeps world depth for DLSS motion vectors. Single-pass clears per
  eye rectangle through RHIClear's clear-quad path (the viewport does not cover
  the whole target), which never reached the ClearDepthStencilView guard, so
  DLSS motion vectors treated the world as infinitely far away: right for head
  rotation only, and the image softened while moving. RHIClear is hooked and
  eye clears go through the guard, which matches the depth buffer by resource
  and accepts depth-only eye clears.
- **Lens flares in both eyes.** Lens flare components (such as headlight
  rings) fade by the occlusion coverage of their primitive, read through a
  per-state cache. The right eye's late state has no flare history, so it evaluates
  the flare occlusion parameter with the left eye's state.
- **HBAO+ in single-pass.** KF2 uses HBAO+ 2.x, whose output covers the whole
  render target and is only correct for a viewport at the origin. Each eye
  renders into a scratch copy (the right eye as its own eye-sized frame: depth
  copied to the origin of an eye-sized texture) and only its rectangle is
  copied back, in a private D3D11 context state. KF2 reads the AO target
  between the two eyes' calls, so both eyes are rendered at the left eye's
  call; without that the right eye lost its lighting.
- **Screen-space reflections per eye.** KF2's reflection compute shader
  (0x3605d0, the DX11 path) treats the whole scene buffer as one view with
  views[0]'s camera, so both eyes were traced as one wide image with the left
  eye's camera. The pass now runs once per eye with that eye as views[0], and
  its dispatch is replaced by the same shader limited to the eye's rectangle
  (`StereoReflections.h`, translated from the game's bytecode; hit UVs map back
  into the two-eye buffer). `kf2vr_stereo_reflections_test` checks each eye
  against the eye traced alone, and against KF2's own shader when
  `KF2VR_GLOBAL_SHADER_CACHE` names `GlobalShaderCache-PC-D3D-SM5.bin`.

## Screen effects

The launcher's VR options **HBAO+ ambient occlusion** and **Screen-space
reflections** (saved, initially off) turn those effects on and let the VR
script keep them; lens flares and film grain stay off. The options apply in
either mode, but they were verified with single-pass stereo; with sequential eye
passes, screen-space effects can resolve differently per eye.

## Diagnostics

Launch arguments, all off by default: `-kf2vr-sp-split` (each eye as its own
submission), `-kf2vr-sp-split-lighting`, `-kf2vr-sp-separate-state` (a second
view state for the right eye), `-kf2vr-sp-left-occlusion`,
`-kf2vr-sp-right-occlusion`, and `-kf2vr-eye-capture` (saves both raw eyes and
the headset atlas as PNGs beside `native.log` every 10 seconds).

## Quad views (experimental, off by default)

Adding this to another project: [quad-views-mvr/GUIDE.md](quad-views-mvr/GUIDE.md), with a standalone MVR test program.

`KF2VR_QUAD_VIEWS=1` (launcher: Quad views) submits four views in one family:
the two eyes' whole fields at low density and, for each eye, a window around the
smoothed gaze at full density. All four are `KF2VR_QUAD_VIEWS_SIZE` percent
(35-70) of each axis of the eye's output, in a 2x2 grid (eyes on top, inner
views below). `QuadViews.cpp` blends each eye's two into the headset atlas; DLSS
keeps four histories. VRS and foveated DLSS are off, and the eye mask fills the
outer views only. A failure returns to ordinary rendering for the session
(`QuadViews failed` in native.log).

Every two-view fix above runs over all the views. Shadow maps and the family's
setup run once. Each eye runs occlusion queries on its whole view, the right eye
in a state of its own (rightEyeLateState), and the renderer reports only that
view meanwhile. Each inner view, from the same eye point and inside its field,
takes its eye's culling results (`HookOcclusionCull`). Without the right eye's
queries it drew about 3,800 static meshes a frame beyond the 330 both eyes
shared (2026-12-22); `-kf2vr-sp-no-right-culling` returns to that. Exposure, bloom and
vignette are computed per view.

### Shared draws

The static part of the world depth prepass is drawn once for all the views that
see a mesh (`SharedDraws.cpp`): one set for all four, one for the two whole
fields, and what is left per view. On NVIDIA (Turing and later) this uses
Multi-View Rendering: `PatchViewShader` rewrites KF2's vs_5_0 bytecode to output
`NV_POSITION_VIEW_1..3_SEMANTIC`, `NV_VIEWPORT_MASK` and
`NV_VIEWPORT_MASK_2_SEMANTIC`, repeating the instructions between the
view-projection rows (slot 1, registers 0-3) and SV_Position. **Those outputs
must be exact: multi-view mode without them hangs the GPU.** Draws it cannot
serve (tessellation, a position that uses the eye position, a pixel shader that
reads the view constants) repeat the Direct3D call per view.

Quad views require Multi-View Rendering. Without it (another GPU, an older
NVIDIA card, `-kf2vr-no-shared-draws`) they do not start and the VRS and
foveated DLSS settings apply; if it stops during play, ordinary rendering
returns for the session (`QuadViews need` / `QuadViews failed` in native.log).

The colour pass tests against this depth, so both must compute identical
positions. KF2 moves object transforms to each view's origin before the shader;
with four views every view therefore uses the left eye's origin
(`ReuseViewOrigin`, KF2's own `PreViewTranslation` variable). Steam build only;
`-kf2vr-no-shared-draws` turns it, and so quad views, off. native.log: `SharedDraws frames=`.
