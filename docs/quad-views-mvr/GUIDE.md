# Eye-tracked quad views with NVIDIA Multi-View Rendering: build guide

For an agent (or person) adding this to another VR mod or engine. It was built and
played in KF2VR: Unreal Engine 3, Direct3D 11, no engine source, everything through hooks.
Written 2026-12-22 from KF2VR branch `october-vrs`, commit `e524cca`.

How far each claim can be trusted is marked:
**[proven]** ran in our game or tests on an RTX 4090 · **[documented]** NVIDIA or Khronos says so, we did not run it ·
**[reported]** someone else's result · **[general]** background knowledge; check it before relying on it.

## 1. The short version

1. **Quad views** draws each eye twice: the whole field at low density, and a small window
   around the gaze at full density. The two are blended. At 50% of each axis that is **half
   the pixels** of two full eyes. This saves **GPU** time.
2. It costs **CPU** time: four views to cull and draw instead of two. Done carelessly it loses frames.
3. **MVR** (Multi-View Rendering, NVIDIA GTX 16 / RTX) makes one draw call land in all four
   views. This saves **CPU** time, and vertex work. It does not reduce pixel work.
4. **Fix visibility first.** Our largest CPU gain was not MVR. It was finding that the right
   eye drew everything hidden behind walls. Count draws per view before optimising anything.

What happened to frame rate (90 Hz headset, so 90 is the ceiling; different play sessions,
so treat small differences as noise):

| Build | Average fps | Static meshes drawn separately per view, per frame |
|---|---|---|
| Ordinary single-pass stereo | 90 | |
| Quad views as two separate two-view submissions | 84-89 | |
| Four views in one submission, MVR for the static depth prepass | 85-86 | 3,794 |
| The same, plus occlusion culling for the right eye | **89.8-90** | **153** |
| Final build (`e524cca`), at 40% instead of 50% | **90** | 153 |

MVR sharing was the same in the two rows before the last (about 230 meshes for all four views and 90 for
two). MVR's own share of the gain was never measured separately.

## 2. The links, and what each one taught

| Link | What it gave us |
|---|---|
| [Quad-Views-Foveated](https://github.com/mbucchia/Quad-Views-Foveated) (sent by the owner) | The idea, and its limit. It is an OpenXR layer that turns a **game's own** four views (`XR_VARJO_quad_views`, or OpenXR 1.1 `PRIMARY_STEREO_WITH_FOVEATED_INSET`) into stereo and makes the inner ones follow the gaze. It cannot add quad views to a game that draws two. D3D11, D3D12, Vulkan; not OpenGL. |
| [VRWorks Single Pass Stereo](https://developer.nvidia.com/vrworks/graphics/singlepassstereo) (sent by the owner) | SPS: Pascal (GTX 10) and later, **two** views, one geometry pass. In its original form the views may differ **only in X**, so it cannot serve an inner view with another field of view. |
| [VRWorks overview](https://developer.nvidia.com/topics/ai/xr/vrworks) (sent by the owner) | Index of the features and samples. The D3D11 sample is in the VRWorks Graphics SDK zip (about 349 MB, may need an NVIDIA login). We did not download it and did not need it. |
| [VRWorks Multi-View Rendering](https://developer.nvidia.com/vrworks/graphics/multiview) | MVR: Turing and later, **four** views, each with its own full position. DX11, DX12, OpenGL, Vulkan. This is the one quad views needs. |
| [Turing Multi-View Rendering in VRWorks](https://developer.nvidia.com/blog/turing-multi-view-rendering-vrworks/) | **The most useful page.** The HLSL semantics (`NV_POSITION_VIEW_1_SEMANTIC` ...), custom semantics at shader creation, per-view attributes, driver R410+. Its sample calls `NvAPI_D3D11_SetNViewMode`; the real function is `NvAPI_D3D_SetMultiViewMode`. It does not show the viewport masks. |
| [gl_multi_view_rendering](https://github.com/nvpro-samples/gl_multi_view_rendering) (sent by the owner) | The OpenGL route (`OVR_multiview`, `OVR_multiview2`). States that GTX 16 has MVR, that it cuts draw calls and vertex work, and the key limit: **MVR with geometry or tessellation shaders needs a professional RTX card**. |
| [NVAPI header](https://raw.githubusercontent.com/NVIDIA/nvapi/main/nvapi.h) and [function ids](https://raw.githubusercontent.com/NVIDIA/nvapi/main/nvapi_interface.h) | Struct layouts, semantic numbers, ids. Warns that `SetMultiViewMode` returning OK does **not** mean MVR is supported or on. |
| [AMD-MVR-Adapter](https://github.com/mbucchia/AMD-MVR-Adapter) and [its PR #2](https://github.com/mbucchia/AMD-MVR-Adapter/pull/2) | Bundles NVIDIA's D3D11 sample sources (`deps/VRWorks/multiprojection_dx/demo/dx11`), which show the correct call order. Shows iRacing really ships with four-view MVR and **viewport masks to switch a view off**. Measured **29% less CPU time per frame** for three projections, on an AMD card through the adapter [reported]. |
| [NVIDIA forum thread](https://forums.developer.nvidia.com/t/multi-view-rendering-custom-semantic/238228) | The mask semantic names in use. The poster's GPU hung when the mask and attribute semantics were declared for shaders that did not own them. |
| [DCS quad views post](https://www.reddit.com/r/dcsworld/comments/16lzk0p/quad_views_eye_tracked_vr_headset_is_a_game/) (sent by the owner) | **Not read:** the site refused our browser. Nothing here comes from it. |

## 3. Decide before building

| Question | If yes | If no |
|---|---|---|
| Is the game limited by the GPU at the target refresh rate? | Quad views can help | It will probably make things worse |
| Is there CPU time to spare, or single-pass stereo already? | Go on | Build single-pass stereo first |
| Does the headset give eye gaze through OpenXR (`XR_EXT_eye_gaze_interaction`)? | Go on | A fixed centre window works, but must be larger |
| Can you submit or loop over N views, not a hard-coded two? | Section 4 | Find every "2" first; this was most of our engine work |
| D3D11, on NVIDIA GTX 16 / RTX? | Section 5 | Section 9 |

**Owner's rule: quad views must not run without MVR**, because the extra CPU work may cost
more than the views save. Gate it (section 5.4), fall back to ordinary rendering, and say
"NVIDIA GTX 16 or RTX only" in the settings UI.

Eye-tracked variable rate shading is simpler, but only cuts pixel-shader work. Quad views cuts
every per-pixel cost, including post-processing and DLSS. Use one or the other.

Build in this order, and play each step before the next:
1. Gaze, window placement and compositing, with the two pairs submitted separately. Proves the picture.
2. All four views in one submission. Shadow maps and scene setup then run once.
3. Per-view draw counters. **Fix culling.**
4. MVR probe outside the game, then MVR for the static depth prepass.
5. MVR for more passes, only if CPU time still needs it.

## 4. Quad views

View order everywhere: `0 outer left, 1 outer right, 2 inner left, 3 inner right`.
Layout: one target, 2x2 grid, eyes on top and their inner views below, all four the same size.

```
size   = round(output * percent / 16) * 16        percent 35-70, default 50
target = 2*size wide, 2*size high                 pixels vs two full eyes = 2 * percent^2
```
50% → 50% of the pixels, 45% → 41%, 40% → 32%, 35% → 25%. One slider sets both the inner
window's size and the outer view's density. Separate settings would be better: a small sharp
window without a blurrier surround.

### 4.1 Gaze [proven]
- Enable `XR_EXT_eye_gaze_interaction` when the runtime offers it. Create a pose action, bind
  `/user/eyes_ext/input/gaze_ext/pose` for `/interaction_profiles/ext/eye_gaze_interaction`,
  and create an action space.
- Each frame, `xrLocateSpace(gazeSpace, viewSpace, predictedDisplayTime)`. Accept it only when the
  action is active and the orientation is both **VALID and TRACKED**.
- Do not trust `supportsEyeGazeInteraction` alone: SteamVR said false while the tracker's add-on was
  still loading. Let the action's own state decide each frame.
- Smooth it (50 ms time constant). Through a blink, hold for 180 ms, then glide to the centre over 250 ms.
- Rotate the head-frame gaze into **each eye's own frame**; headsets can cant their displays.
  Work in tangents, not angles, and clamp to the eye's field.

### 4.2 The window and its projection [proven]
- Turn the gaze tangent into an output pixel and centre a `size x size` window on it.
- Snap to a 16-pixel grid, with a one-step dead zone, so tracker noise does not move it. Keep it inside the picture.
- The inner view keeps the **same eye position and orientation**. Only its field of view changes. For window `(x, y, w, h)`:

```
perX = (tanRight - tanLeft) / outW          perY = (tanUp - tanDown) / outH
inner.tanLeft = tanLeft + perX * x          inner.tanRight = tanLeft + perX * (x + w)
inner.tanUp   = tanUp   - perY * y          inner.tanDown  = tanUp   - perY * (y + h)
```
- OpenXR wants angles: `atan` of those. The result is off-centre; never force it symmetrical.
- Keep the exact window with the frame's packet. The compositor must use the window that frame was drawn with.

### 4.3 Submit four views at once [proven]
Things that were per view in our engine, and probably are in yours:
- **View state / history object:** one per view. Sharing one mixes up occlusion results and temporal history.
- **Full-screen passes** (AO, reflections, subsurface, bloom): check they use the view's rectangle and not
  the whole target or "view 0". Every two-view fix needs to become an N-view fix.
- **GPU occlusion (HiZ) built from view 0** and tested against a multi-view depth buffer removes objects at random. We turned it off.
- **Shadow maps and scene-wide setup** should run once. That is the point of one submission.

### 4.4 Upscaling and compositing [proven]
- DLSS/DLAA: **four separate histories**, one per view. Compute camera motion from each view's own
  current and previous view-projection. The window's movement is then already in the motion vectors.
- Compose each eye in a compute shader: sample the outer view across the whole eye, the inner view inside
  its window, and blend over a soft band (20% of half the window) just inside the edge. No band where the
  window touches the edge of the picture.
- No inner image this frame: show the outer alone. Never blend last frame's inner image.
- Restore the game's D3D11 state exactly. `SwapDeviceContextState` does this cleanly.
- Turn off VRS and any foveated upscale while quad views is on. A lens mask goes on the outer views only.

## 5. MVR in Direct3D 11

### 5.1 Run the probe first
`mvr_probe.cpp` beside this file needs no SDK. It draws once, reads the pixels back and checks that each view
landed in its own viewport. Run it before writing any engine code. Ours prints `views 0xf: ok`, `views 0x3: ok`, exit 0.

> **Danger.** Drawing in multi-view mode with a vertex shader that lacks exactly the right outputs
> **hangs the GPU** (device removed `0x887a0006`, driver reset, can take the desktop with it). Our first attempt
> guessed at 12 variations and did exactly that. Use the recipe below, change one thing at a time, and work in a separate process.

### 5.2 The recipe [proven]
Load `nvapi64.dll` from System32, get `nvapi_QueryInterface`, and ask for:

| Function | Id |
|---|---|
| `NvAPI_Initialize` | `0x0150e828` |
| `NvAPI_D3D_QueryMultiViewSupport` | `0xb6e0a41c` |
| `NvAPI_D3D11_CreateVertexShaderEx` | `0x0beaa0b2` |
| `NvAPI_D3D_SetMultiViewMode` | `0x8285c8da` |

The vertex shader outputs one position per view, and which viewports each view goes to:

```hlsl
float4 p0 : SV_Position;                       // view 0
float4 p1 : NV_POSITION_VIEW_1_SEMANTIC;
float4 p2 : NV_POSITION_VIEW_2_SEMANTIC;
float4 p3 : NV_POSITION_VIEW_3_SEMANTIC;
uint4  maskA : NV_VIEWPORT_MASK;               // view 0 | view 1 << 16
uint4  maskB : NV_VIEWPORT_MASK_2_SEMANTIC;    // view 2 | view 3 << 16
```
All four components of a mask hold the same value. View *n* to viewport *n* is
`maskA = 0x00020001`, `maskB = 0x00080004`. A zero half switches that view off, so one shader serves
"all four views" and "both eyes only".

Create it with three custom semantics (args version 3, semantic version 1; `version = v<<16 | sizeof`):

| Type | Name string |
|---|---|
| 5 | `NV_POSITION` |
| 2 | `NV_VIEWPORT_MASK` |
| 4 | `NV_VIEWPORT_MASK_2_SEMANTIC` |

Then draw:
```
RSSetViewports(4), and RSSetScissorRects(4)   // one scissor rect leaves the other views empty
SetMultiViewMode(context, views=4, independentViewportMasks=1)
Draw...                                       // one call
SetMultiViewMode(context, views=1, independentViewportMasks=0)   // before ANY other shader draws
```
The pixel shader is an ordinary one.

### 5.3 What can share a draw
Yes: the only per-view result is the position, and the pixel shader is absent or reads nothing per view.
That is the **depth prepass**, where we started, and shadow-like passes.

No, repeat the draw per view instead (one engine draw, up to four D3D calls, swapping only viewport and view constants):
- hull, domain or geometry shaders are bound (professional cards only)
- the position depends on the eye position, or view-dependent flow control decides it
- the pixel shader reads per-view constants

**Colour pass [documented, not built by us]:** give every view-dependent output its own versions,
`NV_<NAME>_VIEW_0_SEMANTIC` to `_VIEW_3_SEMANTIC`, declared as type 10 (`NV_GENERIC_ATTRIBUTE_SEMANTIC`) with name
`NV_<NAME>`. The pixel shader reads only the VIEW_0 one and the hardware supplies the right view's. Anything the
pixel shader takes from a per-view constant buffer (eye position, screen scale) must become such an attribute.
Prove it in the probe first; the forum thread above hung a GPU in this area.

### 5.4 The support check, and a trap [proven]
- `QueryMultiViewSupport`, bit 0, is the **only** gate. `SetMultiViewMode` returns OK on unsupported cards.
- Ask about a **real hardware device**. Mods often create a throwaway WARP (software) device to find vtable
  addresses, and WARP always answers no. Our first version checked that device, which would have disabled quad views
  on every PC **while every test passed**. We now check the NVIDIA adapters at startup and the game's own device again when it appears.
- If sharing fails at any time, or views cannot share for 90 frames in a row, turn quad views off for the session.
- If quad views is refused at startup, let the user's VRS and foveated DLSS settings apply.

## 6. Adding MVR to a game whose shaders you do not have [proven]
With engine source, write the HLSL above and skip to 6.2.

### 6.1 Patch the vertex shader bytecode
`PatchViewShader` in `SharedDraws.cpp` does this for vs_5_0 (DXBC):
1. Hook `CreateVertexShader` early and keep the bytecode as private data on the shader object.
2. Parse the container: `SHEX` (code) and `OSGN` (outputs).
3. Walk backwards from `SV_Position` to find the instructions it depends on.
4. Of those, **repeat for views 1-3** only the ones that read the view-projection matrix, on fresh temporary registers,
   reading the other views' matrices from an unused constant slot. We used b13: registers 0-11 hold three matrices, 12-13 the two masks.
5. Add the five outputs to the declarations and `OSGN`, raise the temp count, and recompute the DXBC checksum (a modified MD5).
6. **Refuse anything not fully understood** (relative indexing, other view constants, early return, view-dependent branches,
   unknown opcodes) and use the per-view repeat. In KF2, 11-13 shaders patched per session and 3 were refused.

Repeating the shader's *own* instructions, rather than writing a new transform, keeps depth **bit-identical**. That matters:
later passes test against this depth, and a last-bit difference shows as flickering holes.

### 6.2 One draw needs one set of object constants
Engines often make object matrices relative to the camera, per view, to keep precision. Then each view needs different object
constants and nothing can be shared. **Give all four views the same origin** (we use the left eye's) and fold the difference
into each view's matrix. In UE3 that is `PreViewTranslation`. Do this for every pass, or the prepass and colour pass disagree.

### 6.3 Split the visible lists into sets
```
all  = v0 & v1 & v2 & v3        one draw, mask 0b1111
eyes = v0 & v1 & ~all           one draw, mask 0b0011
own  = whatever is left, per view
```
The shared draws are issued during **one** view's turn (view 0). Engines often clear each view's depth at the start of its turn,
so **run that view last**; otherwise the later clears wipe the shared draws. Our order: 1, 2, 3, 0.

Put back the constant buffer, viewports, scissors and vertex shader afterwards. The engine caches state and will not know you changed it.

## 7. Culling: where the CPU time really was [proven]
- Log, per view, the objects kept after culling. The two eyes should be within a few percent (ours: 265 and 269).
- Our right eye did frustum culling only, because sharing the left eye's occlusion history had made it flicker. The proper fix was
  **its own persistent view state with its own occlusion queries**.
- An inner view needs no queries. It has the same eye point and lies inside its eye's field, so
  `inner &= outer`. This removed about 2,700 objects per frame.
- Engines may assume one view while culling. We present each eye to the engine as the only view during its turn, then restore the list.
- Check that the right eye's queries are drawn with the **right eye's constants**. UE3 kept a shadow copy that had not been uploaded
  yet, so boxes were tested from the wrong eye and walls popped out.

## 8. Tests and counters worth copying
| Check | How |
|---|---|
| MVR works here | `mvr_probe.cpp` |
| Shared draw = four separate draws | Render both ways and compare every depth value **exactly** (`SharedDrawsTest.cpp`, 144 checks) |
| Unsupported card is refused | Ask with a WARP device: must say no. Ask with the real card: startup check and card must agree |
| Window, weight and blend maths | Pure functions, tested without a GPU (`FoveationTest.cpp`, `QuadViewsTest.cpp`) |
| State restored | Compare the bound shader, viewport and buffers before and after |

Log at start and every 2,700 frames: view sizes, window positions, gaze valid, frames composed, draws merged and repeated, shaders
patched and refused (with the reason), and meshes in `all`, `eyes` and each view's `own`. Those counters found the real
problem, and frames per log interval gives the frame rate for free.

In the headset, look for: a visible box around the gaze, brightness changes inside it, popping in one eye, flickering holes on
static walls (depth mismatch), and shadows or effects missing in one view.

## 9. Other graphics APIs [general; none of this was built or tested by us]
| API | Route |
|---|---|
| D3D12 | View instancing (`SV_ViewID`, up to 4 views), standard and not NVIDIA-only; check `ViewInstancingTier`. NVAPI also has D3D12 calls. |
| Vulkan | `VK_KHR_multiview` (core in 1.1) draws to array **layers**, so use a 4-layer target instead of a 2x2 grid |
| OpenGL | `GL_OVR_multiview2`, also to array layers; see the `gl_multi_view_rendering` sample |
| D3D11 on AMD | AMD-MVR-Adapter translates the NVAPI calls through AMD's own library |
| D3D9, or D3D11 without MVR | Instanced stereo, or nothing. By the owner's rule, leave quad views off |

If you own the renderer, also consider submitting real quad views to OpenXR (`PRIMARY_STEREO_WITH_FOVEATED_INSET`) and letting
the runtime or Quad-Views-Foveated composite. We composite ourselves so the user installs nothing else.

## 10. Where the code is
Repository `C:\Games\KF2VR-octvrs`, branch `october-vrs` (local). Paths under `native/`.

| File | Reuse |
|---|---|
| `adapter/Foveation.h` | **Copy.** Gaze policy, window placement, projection and blend maths. No engine or D3D |
| `adapter/QuadViews.h/.cpp` | **Copy.** View textures and the compositor |
| `adapter/SharedDraws.h/.cpp` | **Adapt.** Patcher, NVAPI, merged and repeated draws. Change the engine slots: VS b1 (matrix in registers 0-3, origin in 5), PS b2, HS b4, DS b5, and spare b13 |
| `adapter/Dlss.cpp` | Four histories, motion from matrices |
| `xr/src/OpenXrD3D11Backend.cpp` | `CreateGazeAction`, `LocateGaze`, `VisibilityMask` |
| `adapter/StereoViews.cpp` | **Reference.** Four views in one UE3 scene; `ReuseViewOrigin` |
| `adapter/Adapter.cpp` | **Reference.** `PrepareQuad`, `QuadStore`, `QuadFinish`, `HookInitViews`, `HookOcclusionCull`, `HookBeginOcclusionTests`, `PreparePrePass`, `DrawStaticList`. The addresses fit one KF2 build only |
| `adapter/tests/` | `SharedDrawsTest.cpp`, `QuadViewsTest.cpp`, `FoveationTest.cpp` |
| `../docs/SINGLE_PASS.md` | Every two-view problem and its fix |

Commits, in order: `5c3cb60` quad views as two submissions · `4854151` four views in one · `30a6a31` MVR prepass ·
`7b57c84` right-eye culling · `82d726f` the same without quad views · `e524cca` MVR required.

## 11. Brief to give an agent
> Add eye-tracked quad views with NVIDIA MVR to `<project path>`. Read
> `C:\Games\KF2VR-octvrs\docs\quad-views-mvr\GUIDE.md` first and follow the order in section 3.
> Start by reporting: the graphics API, how stereo is drawn today, whether the game is CPU- or GPU-limited, every place that assumes
> two views, and which files from section 10 fit. Build and run `mvr_probe.cpp` before touching MVR. Never draw in multi-view mode with
> a shader that has not been given the exact outputs in 5.2. Quad views stays off by default and must not run without MVR.
> Add the per-view counters from section 8 before optimising. Work on a new local branch; do not push or publish.

## 12. Not done yet
- MVR covers only static meshes in the depth prepass. The colour pass and moving objects are still drawn per view.
- Tested on one card (RTX 4090) and one headset (Bigscreen Beyond 2, SteamVR). Other NVIDIA cards are untested.
- The refusal path (a card without MVR) is tested with a software device only, never on a real card without it.
- Inner size and outer density share one slider.
