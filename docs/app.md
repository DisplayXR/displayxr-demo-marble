# DXR Marble: the Android app (as built: milestones 0 to 2, performance pass, owner feedback rounds 1 to 3)

Owner: app workstream. Code under `android/`. Build and pin rules: `CLAUDE.md`.

## OpenXR

- Handle-class extension app on the in-process native Vulkan compositor. Enables
  `XR_KHR_vulkan_enable2`, `XR_DXR_display_info`, `XR_DXR_view_rig`,
  `XR_DXR_android_surface_binding` (each only when advertised).
- The app owns its Surface: NativeActivity's `ANativeWindow` is chained on
  `xrCreateSession` and republished with `xrSetAndroidSurfaceDXR` on every
  `APP_CMD_INIT_WINDOW` / `APP_CMD_TERM_WINDOW`. `MainActivity` samples the window
  rect on every Choreographer frame; the render loop forwards changes with
  `xrSetAndroidWindowGeometryDXR`. The #1396 mini-window layout hint is honoured.
- Session begins `PRIMARY_MULTIVIEW_DXR` when enumerated (`DxrSelectViewConfigType`).
  One atlas swapchain, sized worst case over all rendering modes and both orientations;
  the per-frame tile is window size x mode view scale (`active_tile_dims`). The layer
  carries the located view count with the inactive tail aliased (`DxrAliasInactiveViews`).
- On the first running frame the app asks for the first requestable hardware-3D mode
  with two or more views, through `dxr::ModeSwitch` (INV-2.9). On the NP02J the runtime
  already starts in `LeiaSR`, so no request is sent.
- View rig: `XrDisplayRigDXR` every frame with pose = identity, `virtualDisplayHeight` =
  the canvas's physical height (from the previous frame's `XrViewDisplayRawDXR`,
  falling back to the panel size in the held orientation), ipd and parallax factors from
  `ModeSwitch` (1.0 at rest), perspective 1.0. So metres-to-virtual is 1, scene units are
  metres, and the rig plane is the glass. The app consumes the runtime's per-eye pose
  and FOV as is: the projection is built straight from `XrFovf`, the view matrix from the
  pose. `xrLocateViews` is called exactly once per frame, right after `xrBeginFrame`.
- Frame order: `xrWaitFrame` -> sim step (dt from `predictedDisplayTime` deltas, clamped
  to 0.1 s) -> `xrBeginFrame` -> `xrLocateViews` -> acquire / wait -> record + ONE
  submit (`dxr::VkFrameRing`, 3 frames in flight) -> release -> `xrEndFrame`.

## Renderer

One command buffer and one submit per frame (`dxr::VkFrameRing`, 3 in flight):

1. The ball's dynamic cubemap (see below).
2. The main render pass over the used part of the atlas, viewport + scissor per eye tile.
   - Attachments: MSAA HDR colour (default **2x**, launch option `msaa` 1/2/4;
     `B10G11R11_UFLOAT`, else `RGBA16F`) and depth, both transient and lazily allocated
     where the GPU offers it; a 1x HDR resolve target (transient, input attachment); the
     runtime's swapchain image. Every attachment is CLEAR or DONT_CARE on load; nothing
     is LOADed and there is no mid-frame split.
   - Opaque draw order is nearest-first (frame + bezel, ball, gems, exit, then the level
     per material), launch option `order 0` for the authored order.
   - Subpass 0 draws the opaque scene for every view, then the glass lid for every view
     (blended), and resolves on tile. Subpass 1 reads the resolved pixel as an input
     attachment and applies the Khronos PBR Neutral tone map at a fixed exposure, writing
     the `_SRGB` swapchain. A specialisation constant encodes in the shader if the runtime
     only offers UNORM. Only the swapchain image is stored to memory.
   - Transient targets are sized to the used atlas extent and rebuilt (after
     `ring.waitAll()`) when it changes, i.e. on rotation.
   - Render scale (`scale` < 1, an option, not the default): the scene renders into
     scaled tiles of a stored 1x HDR image, and a second pass upscales per eye tile
     (clamped to each tile, so the eyes never bleed) and tone maps into the swapchain:
     `upscale 1` Catmull-Rom (5 bilinear taps), `upscale 0` bilinear.

### Performance options (intent extras, read once at start)

`adb -s <serial> shell am start -n com.displayxr.demo.marble/.MainActivity --ei msaa 4 --ef scale 0.85`

| option | default | values | measured cost on the NP02J (GPU ms per frame, both eyes) |
|---|---|---|---|
| `msaa` | 2 | 1, 2, 4 | 4x 9.6 to 11.0; 2x 9.3 to 9.6; 1x 9.0 |
| `scale` | **1** (tablet), **0.85** (Lume Pad phone, model `LPD-20W`) | 0.5 to 1 | per-device default chosen from `ro.product.model`, logged as `render scale:`; the option overrides it. 0.85 + bilinear: 8.0 (main 6.3 + upscale 0.9); 0.75 + Catmull-Rom at 4x: 8.7 (6.1 + 1.75) |
| `upscale` | 0 | 0 bilinear, 1 Catmull-Rom | Catmull-Rom pass 1.75 ms, bilinear 0.9 ms |
| `cube` | auto (6, falls to 2 above 1 ms) | 0, 1, 2, 3, 6 faces per frame | 6 faces 0.82 to 0.88; 3 faces 0.47 to 0.53; 2 faces 0.36 to 0.38 |
| `lid` | 1 | 0 / 1 | the glass lid pass costs about 1.1 ms at 2x, 1.6 ms at 4x |
| `scene` | 1 | 0 / 1 | 0 = clear + resolve + tone map only: 1.7 ms (the fixed floor) |
| `order` | 1 | 0 authored, 1 nearest-first | about 0.1 ms; it removed the start-up AIM/THROUGHPUT flip in one A/B |
| `lite` | 0 | bits 1 no normal map, 2 no ORM, 4 no ball shadow, 8 no key specular | -1.1, -0.5, -1.0, -0.9 ms (4x); all four -1.4 ms |
| `aniso` | 8 | 1 to 16 | 8x to 4x: no measurable change |
| `wood` | 7 | bits 1 relief (POM), 2 specular AA, 4 grain anisotropy, 8 finish layer, 16 relief self-shadow | relief +1.1 (first version, before the step cut and brass_floor exclusion); relief + self-shadow +1.75; spec AA and grain within noise; finish +1.0; all five +3.3 (round 4, at scale 1, 2x) |
| `relief_gain` | 1.0 | 0 to 8 | x the real relief height |
| `wood_spec` | 0.4 | 0 to 2 | key-light specular on the wood base layer x this (brass and ball unchanged); 1 = the previous look. Head-on lift on walnut about 10 % (25 % at 1), oak about 6 % (14 %). For the owner to judge |
| `rustic` | 1 | 0 or 1 | rustic oak walls (see "Rustic wood"); 0 = the previous oiled look, for A/B |
| `rustic_oak`, `rustic_walnut` | 1, 0 | 0 to 1 | rustic strength per wood: oak = the walls, walnut = the upper deck play surface (try 0.5 for a milder deck) |
| `rustic_brass` | 1 | 0 to 1 | the same matte treatment on the brushed-brass frame and bezel (the outermost surround, which reads as pale wood on the panel); on by default since 2026-12-13, 0 restores the polished look |
| `lift_start` | -1 | pad index | test hook: start the ball at rest on lift pad N (also after a restart); for checking pads |
| `xray` | 0 | 0 or 1 | 1 forces the see-through upper deck on (screenshots, tests); see "See-through upper deck" |
| `tilt_src` | imu | `--es tilt_src touch` (or `--ei tilt_src 1`) | touch tilt test mode (see "Touch tilt test mode"); never persisted |
| `thump_g`, `thump_ms` | 2.0, 40 | 0.5 to 3 g, 10 to 100 ms | the touch-mode thump's board-normal pseudo-force and length |
| `autothump_s` | 0 | s | test hook: in touch mode, a thump every N s (adb cannot inject a second finger) |
| `fif` | 3 | 2 to 4 | GPU frames in flight (the `VkFrameRing` depth); a pacing A/B knob |
| `adpf` | 1 | 0 / 1 | performance-hint session for the render thread (see "Performance hint (ADPF)") |
| `crystal` | 255 | bits 1 refraction, 2 dispersion, 4 glints, 8 twinkle, 16 caustic patches, 32 halo, 64 pickup burst, 128 brilliant 12-sided cut | first set (1-4) about 1.0 ms (round 4: crystal 0 vs default); the full set not measured on a cool device (see below) |
| `gem_scale` | 1.7 | 0.5 to 3 | render-only crystal scale, clamped per crystal |
| `exit` | 15 | bits 1 socket, 2 state (marks, glint, open glow, light pool, tone), 4 arrival, 8 locked feedback | not measured on a cool device |
| `frame_mm` | 10 | mm | brass frame + rim height above the upper deck; 0 = the old tall frame to `lid_z` with the glass lid |
| `lid_ripple` | 1 | 0 / 1 | the glint ripple at a lid hit |
| `depth_mm` | saved | -5 to 20 | level units in front of the glass (overrides the saved value, not persisted) |
| `head_x_mm`, `head_y_mm`, `view_mm` | 100, 60, 350 | mm | head range the frame inset is designed for |
| `jolt_src` | 1 | 0 raw accelerometer - gravity, 1 `TYPE_LINEAR_ACCELERATION` | |
| `jolt_log` | 0 | 0 / 1 | logs both motion streams around every jolt |

**Current default (clean session 2026-12-13): 2x MSAA, render scale 1 (on tile), wood 7,
every crystal and exit bit, frame_mm 10.**

How to measure on this tablet (learned this session): **GPU milliseconds depend on the
GPU clock the governor picks, so a 20 to 30 s take measures the clock ramp, not the
cost.** The clock starts at 220 MHz and takes about 40 s to settle (read-only
`/sys/class/kgsl/kgsl-3d0/gpuclk`, max 680 MHz). Measure 5 min continuous, or compare
clock-normalised cycles (GPU ms x MHz). Battery temperature does not predict the clock.

Two 5-minute runs at scale 1 (battery 23 and 26 C at the start):
- the clock settled at 615 MHz after 40 s and stayed there (one sample at 680);
- GPU 12.6 to 12.8 ms per frame (main pass 12.2 to 12.4, cube 0.39), steady from the
  first settled window to 5 min, no throttling (kgsl `thermal_pwrlevel` 0);
- 56.4 to 58.3 fps, 0 to 8 intervals over 25 ms per 5 s window;
- heating: GPU temperature (kgsl) about 54.5 C after 1 min, 57.7 C after 3 min, 58.5 C
  after 5 min; battery 27, 30, 31 C. It rises about 1 C per 2 min after the first minute,
  flattening.

Scale 0.85 (bilinear upscale) costs about 20 % fewer GPU cycles (11.4 ms at 550 MHz vs
12.75 ms at 615 MHz), but in its 5-minute run the governor stayed at 348 MHz for 2 min
(41 fps) and then 401 MHz (46.5 fps), never ramping: the frame misses vblanks, busy stays
at about 83 %, and the clock does not step up. `wood 6` (no relief) fell into the same
state in an 80 s take (401 MHz, 42 fps). An 80 s take of 0.85 reached 550 MHz and 58 fps,
so the stall is intermittent; it was seen in 2 of 3 lighter runs and 0 of 3 scale-1 runs
of 80 s or more. That is why the default is scale 1. Scale 1 is over the ~10 ms target at
615 MHz (about 11.5 ms at 680), so the runtime's pacing holds about 57.5 fps, not 59.6.

Round 2 of the clean session (5-minute runs, ADPF build, wood_spec 0.4):

| config | steady clock | GPU after 45 s | fps after 45 s (worst 5 s window) |
|---|---|---|---|
| default | 616 MHz | 12.85 ms | 57.1 (50.3) |
| `cube 3` | 584 MHz (475 MHz until about 2 min) | 13.58 ms | 54.2 (44.8) |
| `crystal 223` (halo off) | 595 MHz (475 MHz until about 2 min) | 13.44 ms | 55.2 (42.9) |

The lighter configurations did worse: the clock sat at 475 MHz longer, and their GPU
time ended up higher, not lower. What the data fits: this governor holds the GPU at
about 83 % busy, so taking work away lowers the clock rather than opening slack before
vblank, and a lighter frame ramps up more slowly. Every run, light or heavy, settled at
82 to 83 % busy. So small cuts cannot put scale 1 "just under the line", and the
performance-hint session cannot be created on this device (below). The default stays
at scale 1 with every feature on: 57 to 58 fps after warm-up, 615 MHz. Holding 59.5 fps
here needs a clock floor the platform does not offer (OEM requirements S4: only a root
`min_freq` write works, which this app must not do).

Pacing A/B at scale 0.85 (frames in flight, 1 s clock sampling; stopped early because the
owner needed the tablet): `fif 3` held 550 MHz from about 45 s, 79 % busy, GPU 11.52 ms,
58.5 fps (worst 5 s window 57.7). `fif 2` sat at 401 MHz and 47 % busy until 64 s, then
550 MHz, 56.9 fps; the app was paused at 2 min 15 s, so the run is incomplete. `fif 4`
was aborted. The stuck 348 to 401 MHz state did not occur in either run, so this A/B
neither confirms nor rules out the missed-vblank feedback loop.

Clock-normalised option costs from short takes (scaled by the fixed-work cube pass, so
approximate, about +-10 %), relative to the default: `crystal 0` about -1 ms; `exit 0`
about -0.1 ms; finish layer (`wood 15`) about +0.6 ms; self-shadow (`wood 23`) about
+1 ms; no relief (`wood 6`) about -1.5 ms.

### Launcher icon

From `assets/logo/kit/` (copy table `kit/MAPPING.md`, copied unchanged, not resized):
`res/drawable-*dpi/ic_launcher_{background,foreground,monochrome}.png`,
`res/mipmap-anydpi-v26/ic_launcher{,_round}.xml` (adaptive icon with a monochrome
layer) and `res/mipmap-*dpi/ic_launcher{,_round}.png` (legacy). The old vector
foreground and the `ic_launcher_background` colour were deleted. `aapt dump badging`:
label `DXR Marble`, icon `res/mipmap-anydpi-v26/ic_launcher.xml` at every density;
`roundIcon` resolves to `mipmap-anydpi-v26/ic_launcher_round.xml`. The app has no
DisplayXR workspace manifest (Android in-process app; lint INV-9.1 warning); if it gets
one, the icons are `kit/displayxr/icon.png` (2D) and `kit/displayxr/icon_sbs.png`
(`icon_3d_layout: "sbs-lr"`).

### Geometry (`level_mesh.cpp`, `gltf_mesh.cpp`), level units

- **Beauty mesh** when BOTH `assets/meshes/<level>.glb` and `assets/lightmaps/<level>.png`
  are in the APK: the glb from `tools/build_level.py` (one mesh, a primitive per
  material, `TEXCOORD_0` material UVs, `TEXCOORD_1` lightmap UVs, tangents, contract
  coordinates with no Y-up rotation), read with cgltf v1.15 (FetchContent). It carries
  the brass frame rim from below the floor up to the glass. The glb's material factors
  are ignored (no images are embedded; the textures come from `assets/textures/`).
- **Grey-box** otherwise (or if the glb does not parse): every solid as a box, deck tops
  and bottoms triangulated with holes cut by earcut, inner hole walls, the implied lower
  floor and frame walls from the floor to the glass. UVs are box-projected at the
  textures' texel density (8 texels/mm: 128 mm per UV unit, brass 64 mm), with grain
  (texture U) along a solid's long horizontal axis, plus tangents.
- **Always generated** (brass, no lightmap): the box in front of the glass, i.e. the
  frame's inner walls from z = 0 up to `lid_z` (25 mm in all three levels), a 3 mm rim
  at `lid_z`, and the rim's outer face back down to z = 0. These move with the level's
  depth offset. Then the glass lid quad at `lid_z`, and unit meshes for the ball, the
  crystal gems and the exit.
- **Glass-anchored bezel** (`SceneMeshes::bezel`): an 8 mm chamfer from the level's
  frame edge (beauty 6 mm frame or grey-box rim) down and out to the screen plane, then
  the brass plate at z = 0 out to 0.4 m. The chamfer's top edge is authored at z = 1 and
  stretched in the vertex shader to the depth offset (push flag 2), so the screen
  border only ever touches the plate, at screen depth.
- **Crystal** (`SceneMeshes::gem`): a hexagonal prism (radius 0.58, faces to +-0.42)
  with pointed terminations at +-1 along z, one normal per facet.
- Indices are sorted per material so each draw binds one material's textures.

### Materials (`textures.cpp`)

- `assets/textures/<material>_{albedo,normal,orm}.png` for walnut, oak, brass,
  brass_floor: albedo as `R8G8B8A8_SRGB`, normal (OpenGL convention, green up) and ORM
  (R occlusion, G roughness, B metallic) as UNORM. Full mip chains by `vkCmdBlitImage`,
  sampled with repeat + trilinear + 8x anisotropic filtering (the `samplerAnisotropy`
  feature is enabled at device creation when offered).
- PNGs are decoded at load with stb_image on 4 threads. NP02J: 13 PNGs in 71 ms, upload
  with mips 27 ms (40 MB at level 0), 98 ms in total.
- A missing texture falls back to a 1x1 of the old flat material parameters.
- Relief: `<material>_height.png` (16-bit greyscale, linear, 0.5 = mean surface) is
  decoded with `stbi_load_16_from_memory` and reduced to 8 bits with a 4x4 ordered
  dither (one step = 1/255 of the range, 0.7 to 0.9 micrometres); the log line names the
  source bit depth (`relief 1024x1024 from a 16-bit height PNG`). With
  `<material>_grain.png` (RG = cos/sin of the grain angle from +U, B = coherence) it is
  packed into one RGBA8 texture per material (binding 3: R height, GB grain, A
  coherence), with mips. Full height ranges (docs/assets.md "Wood relief"): walnut
  0.18 mm, oak 0.22 mm; brass_floor and brass none (the floor is normal map only)
  (`material_relief_mm`). One wood tile is 128 mm. No height map = a flat relief texture
  and amplitude 0, so the shader takes exactly the old path.
- `ball_scuff.png` drives the ball's roughness: equirect over the ball's own unrotated
  sphere (so the scuffs roll with it), sampled with `textureGrad` from whichever u
  parametrisation has no seam at the pixel.

### Lighting (`scene.frag`)

- Beauty mesh: diffuse = albedo x the RGBM lightmap (`L = rgb * a * 8`, linear), with
  the live ball taken out of the bake: analytic sphere occlusion, and the ball's soft
  key-light shadow removing about half of the baked light where the key reaches. On top:
  per-eye specular IBL (split sum, prefiltered cube, analytic mobile BRDF, no LUT)
  times the ORM occlusion, and the key light's GGX specular (shadowed by the ball).
- Grey-box: SH9 irradiance + key light Lambert/GGX with the ball's soft shadow, sphere
  occlusion, ORM occlusion, and an ambient falloff toward the lower floor.
- Normal maps through the vertex tangent frame (glTF bitangent sign).
- Environment (`ibl.cpp`): built on the CPU at start-up (106 ms on the NP02J) from
  `assets/env/studio.hdr`, else a procedural studio. 128 px cube, 6 mips, RGBA16F, SH9.
  It is rotated by the inverse device orientation (`R_game_rotation *
  M_contract->device`), so reflections stay fixed in the room while the box turns.
- Ball: chrome, roughness from `ball_scuff.png`. Its specular is the environment mixed
  with the dynamic cubemap of the maze by the cubemap's coverage (alpha), less so as
  roughness grows (weight x (1 - 0.65 smoothstep(0.08, 0.6, rough))), sampled at a mip
  that follows roughness.
- Glass lid: premultiplied over, depth-tested, not written. Colour = Fresnel (Schlick,
  F0 = 0.04) x the environment at a low mip, plus a dim key-light glint; alpha = F.
- Wood (spec constant 1, launch option `wood`, all on by default):
  - relief: parallax occlusion mapping, 8 to 16 steps by view angle plus a secant
    refinement, at the real height (UV and geometry scale together, so the amplitude in
    UV units is the true height at any level scale; `relief_gain` multiplies it). It
    fades out at grazing angles (tangent-space view z 0.08 to 0.3) and under
    minification (2 to 6 texels per pixel), and on bevels by
    max(|n.x|, |n.y|, |n.z|)^24 of the geometric normal (the box UVs jump at every
    bevel, where unmasked relief showed as blobs). It is per pixel per eye, from each eye's own
    view vector, so both eyes see consistent relief;
  - self-shadow: 6 steps toward the key light from the POM hit, applied to the key's
    direct light and the baked key share;
  - specular AA: roughness widened by the filtered normal's shortening (Toksvig) plus
    the screen-space normal variance (Tokuyoshi-Kaplanyan, kernel capped at 0.18);
  - grain: anisotropic GGX (height-correlated Smith) along the grain map's direction,
    alpha_t = a (1 - k) along and alpha_b = a (1 + k) across, k = 0.35 x coherence
    (the ORM's roughness already makes the pores rougher). The brushed brass frame
    (push flag 8) uses the same model along U with k = 0.5;
  - finish (off by default, `wood` bit 8): a clear oil film, GGX at roughness 0.30,
    Schlick F0 0.04, its normal halfway between the geometric and the mapped normal,
    times (0.6 + 0.4 x occlusion) so the pores stay matte; weight walnut 0.18, oak 0.15
    (`material_finish_weight`); the base is attenuated by weight x F_coat. Environment
    and key light.
  - ORM occlusion multiplies the ambient terms and the lightmap only, never direct light.
  - Head-on wash check (computed, not captured): straight on, the key light's half
    vector is 17 degrees off the deck normal. With the albedo means (linear) and the ORM
    roughness, the key specular adds about 25 % to the walnut deck's diffuse and 14 % to
    oak's, near-neutral, so the walnut's saturation drops from 0.80 to 0.72 (paler and a
    little pinker). The finish layer (off by default) adds only 1 to 2 % head-on at
    roughness 0.30. So the key specular on the wood base layer is now x0.4 by default
    (`wood_spec`, flag 16 on the wood draws): head-on lift about 10 % on walnut, 6 % on
    oak; the brass and the ball keep the full key highlight. For the owner to judge
    (`--ef wood_spec 1` = the previous look).
- Gems: crystals (kind 4, spec constant 2, option `crystal`). Shading carries its own
  transmission: Fresnel reflection of the environment and the ball cubemap, refraction
  in at the facet and out through an approximate back facet (exit point 1.1 unit
  lengths along the refracted ray, normal snapped to the crystal's facet set, total
  internal reflection handled), sampling the environment and the ball cubemap; three
  indices (1.50 / 1.54 / 1.59) for dispersion; a faint aqua body tint and an ambient
  floor so the body never reads as black; per-facet key glints at roughness 0.05,
  clamped and scaled by 0.35 to stay mid-tone. **No screen-space refraction of the
  rendered scene**: on the on-tile path that needs the resolved HDR colour mid-pass (an
  extra resolve and store, or a split pass), which the budget does not allow; the
  crystals refract the environment and the ball cubemap only. They spin at 0.9 rad/s
  about z and vanish on `GemCollected`.
  Exit: an emissive amber disc on the floor. Backdrop: soft warm mid-tone clear colour.

### Owner feedback rounds 2 and 3 (frame, crystals, exit, haptics)

- **Low frame (default `frame_mm` 10):** the brass frame and rim rise 10 mm above the
  upper deck (about the ball's top), with a crafted edge: inner wall, a 1 mm chamfer, a
  1 mm flat, a 1 mm chamfer down the outside. `lid_z` (25 mm) stays the physics ceiling,
  invisible: no glass, no rim, no walls above the frame. LidHit keeps its sound and
  haptic, and draws a faint expanding specular ring at the contact point on the
  invisible lid for 150 ms (`lid_ripple`). The inset uses the frame top, plus the
  ball's highest reachable point at its outermost position (its top at `lid_z`, centre
  one radius in from the wall, and its edge at the wall one radius lower). Measured
  on the panel: scale 1.402 (96 % of the no-inset fit), margin at the rim 20.7 / 29.4 mm,
  deck 8.4 mm in front and floor 18.9 mm behind, against 1.317 for the tall-frame
  default (+6.5 % per axis, +13 % area).
- **Crystals:** 12-sided double-terminated cut with a bevel ring at each end (kite
  facets), render scale 1.7 by default, the bottom tip kept where the pickup sphere's
  bottom is. Per crystal the scale is shrunk in 5 % steps until the crystal (half width
  0.58 R, height 2 R) clears every solid but the one it stands on, the interior walls
  and `lid_z`; each crystal's scale is logged (`crystal N 'id': render scale ...`). All
  shipped crystals fit at 1.7 (5.1 mm render radius, 3 mm pickup radius). Shading:
  Fresnel F0 0.08, environment x1.4 and the ball cubemap x1.3 in the reflection, wider
  dispersion (1.47 / 1.55 / 1.65), key glints at roughness 0.07; twinkle = each facet
  has its own room-fixed "sun" direction and flares softly (tinted, capped) when its
  reflection sweeps across it, i.e. with head or device motion; a soft cap on the
  colour (no hard white points); ambient floor 2.2x under the upper deck. Caustics:
  four slowly moving soft blobs plus a core, tinted with a slight per-channel radius
  fringe, on any surface below each crystal, offset away from the key light (in the
  level shader, a distance-culled loop over at most 8 crystals). Halo: a small soft
  additive camera-facing glow. Pickup: the crystal is redrawn blended for 300 ms,
  brightening, scaling to 1.3x and fading, with a growing halo, alongside the chime.
- **Exit socket** (drawn after the opaque scene with the blended pipeline at alpha 1, on
  a disc on the floor; the physics floor stays flat): a ray-cast spherical dish (radius
  1.1 ball radii, 1.8 mm deep; real per-eye ray-cast, so both eyes agree), a polished
  raised lip, three engraved rings, a pale enamel / mother-of-pearl inlay band with a
  soft view-angle hue shift, and one engraved mark per crystal. State: marks unlit and
  inlay dull while locked; each pickup lights its mark and sends a soft warm glint from
  the crystal along an arc to the exit (0.7 s). All collected: the inlay glows warm
  with a 0.45 Hz pulse, a soft warm light pool falls on the floor and nearby walls (in
  the level shader), and a low brass-bowl tone (110 Hz + partials, slow swell) starts,
  louder as the ball nears (`audio_set_exit_tone`). Arrival (ExitReached): the rendered
  ball eases into the cup centre over 0.32 s on a decaying orbit with a spin-down, then
  a brass thunk + the land voice, the strongest haptic, and a ring of light running out
  along the rings. Rolling over while locked: a dull wood tick and a flicker of the
  unlit marks (logged). The physics ball is frozen during the win pause, so the
  takeover is render-only.
- **Exit visibility straight on** (upper deck minus its holes, walls ignored): the cup
  is 100 % visible in all three levels; the whole socket disc (13.4 mm radius) is 62 %
  (first_drop), 81 % (second_floor) and 52 % (long_way_down) visible, so some marks sit
  under the deck. The light pool and the tone carry the cue there.
- **Haptics:** one pulse per frame, the strongest contact of that frame (it was
  first-come, and the 30 ms limiter then dropped a wall hit that followed a rolling
  floor tick); a clearly stronger hit inside the limiter window still fires. Per-type
  mapping s = i / (i + i_ref) re-derived for the 3.0 g ball: wall i_ref 0.0015 N*s
  (cut-off s 0.12), floor 0.0020 (cut-off 0.22, so rolling ticks stay out), lid 0.0015,
  land 0.0020 with a 0.35 minimum, arrival thunk 1.0. On a motor without amplitude
  control strength becomes duration, 14 + 30 s ms (was 8 + 12 s): a wall hit at
  0.15 m/s (about 0.0007 N*s) went from about 10 ms to about 23 ms. With composition
  primitives: CLICK, and THUD for landings and the thunk when supported. Each pulse is
  logged at INFO (`haptic: <type> impulse ... -> strength ... (N ms ...)`, at most 4 per
  second) and the stats line counts pulses per window.

### Ball cubemap

- 64 px RGBA16F faces, 5 mips (64 to 4) by blits, rendered from the ball centre every
  frame and shared by both eyes. Proxy: the level (beauty or grey-box), the brass frame,
  gems and exit with a diffuse-only shader (`cube.frag`: albedo at a coarse mip x the
  lightmap, or SH + key for the grey-box; metals keep 45 % of their albedo as a stand-in
  for diffuse). Cleared to alpha 0 so the ball falls back to the environment where the
  proxy has nothing (the open side, toward the viewer).
- Budget: after 240 timed frames the renderer compares the cube part with 1 ms. Above
  it, it switches to 2 faces per frame (round robin) and logs it. NP02J (Adreno 740):
  0.87 ms for 6 faces, so all faces every frame.

### Depth offset, frame inset, fit and portrait

- **Depth offset**: the whole level is drawn `depth` level-mm in front of the glass (a z
  translation in `level_to_scene`; no z scaling; physics untouched, the shadows' depth
  references move with it). Default 6.5 mm: the upper deck (z = -0.5 mm) sits 6 mm in
  front, the lower floor 13.5 mm behind, in level units (x the level scale on the
  panel). A two-finger vertical drag changes it live between -5 and +20 mm (up = out,
  0.016 mm per px); when the fingers lift it is logged at INFO and saved to
  `<internal data>/depth_offset_mm.txt`, read back at start. No on-screen readout (the
  app has no text path). `depth_mm` overrides it for one launch.
- **Frame inset**: a point at lateral a and height z in front of the screen, seen from
  an eye offset e at distance D, lands at a + (a + e) z / (D - z), so everything in front
  must sit inside the screen half extent W by (W + e) z / D (the conservative form). The
  checked points are the rim's outer edge at `lid_z` + offset and the frame edge at the
  offset, on both axes, plus the chamfer's foot inside the screen. Head range
  +-100 mm x, +-60 mm y at 350 mm (options `head_x_mm`, `head_y_mm`, `view_mm`), mapped
  onto the level's axes when it is rotated. The level scale is the largest that passes,
  recomputed every frame from the canvas (so it follows the device, the orientation and
  the live offset). If the offset would shrink the board below 80 % of its no-inset fit,
  the offset is clamped (binary search) and the log says `CLAMPED`.
- Computed for the shipped levels (150 x 68 mm interior, landscape canvas 260 x 162.5 mm):
  offset 0: scale 1.377, rim margin 22.6 / 30.3 mm (x / y); default 6.5 mm: scale 1.317
  (90 % of the no-inset fit 1.461), margin 27.3 / 32.5 mm, deck 7.9 mm in front and floor
  17.8 mm behind on the panel; 20 mm: scale 1.208 (83 %), margin 35.7 / 36.5 mm. The old
  fit (interior + 3 mm, no lid allowance) was 1.667; most of the drop comes from the
  25 mm lid's rim having to stay inside.

The level is scaled uniformly as above. When the canvas is
portrait (and the level landscape, as all levels are), the level is rotated 90 degrees
about z, so its long axis stays on the panel's long axis and it is not shrunk. The
rotation is applied to the render (`FrameInputs.level_to_scene`) and to the sensor input
(gravity and linear acceleration are rotated from the contract frame into the level
frame before `Sim::step`), so the simulation stays in level coordinates.

### See-through upper deck ("x-ray")

For finding the lower maze under a mostly closed deck (long_way_down's right half).
- **Trigger, IMU mode:** one finger held still (under 12 px of movement) for 350 ms.
  It stays faded while the finger is down and fades back on release. A hold is never
  a tap (an UP 350 ms or more after the DOWN does not count toward the double tap);
  any second finger cancels it, so the two-finger depth drag and the three-/four-
  finger taps are untouched.
- **Trigger, touch-tilt mode** (one finger is the tilt there): two fingers put down
  together (the second within 200 ms of the first, so it is not a thump) and held
  still for 350 ms. Moving them turns it into the depth drag and cancels the x-ray.
- **Launch option** `--ei xray 1` forces it on (screenshots, tests); never persisted.
- **What fades:** the wood above the deck's underside (the walnut deck slab and the
  oak walls standing on it), 150 ms each way (smoothstep). Deck top about 22 %
  opaque, wall tops 36 %, every vertical face (hole rims, deck edges, wall sides)
  72 %, so the openings and walls stay outlined. The ball, crystals, exit, brass frame,
  pillars, lower floor and lower walls stay opaque. While faded the lower level's
  baked light is lifted by up to 30 % (it fades with the deck, no pop); the ball's
  live shadow is unchanged.
- **How:** three pipeline variants of the scene shader, selected by a specialisation
  constant so the default pipeline has no `discard` and keeps early-Z: (1) the
  opaque pass draws the wood with its upper part discarded, (2) a depth-only pre-pass
  of the upper wood, (3) its colour, premultiplied "over", depth-tested against the
  pre-pass, so only the nearest translucent surface shows (no sorting, no stipple or
  dither, which ghosts and moires on the lenticular panel). Cost only while held:
  the wood draws twice more. Logged as `x-ray: ON|off (long press|two-finger hold|
  launch option)`.

### Lift pads

Drawn from `Level::lifts()` (core; levels' `lifts`). On the lower floor each pad is an
inlay whose outer edge is the core's capture (detent) zone, `Lift::capture_radius`
(6 mm by default), so the drawn plate is the real "it will hold you here" area: an
ebony ring at the capture radius, a polished brass plate, a dark groove
at the physics radius and a brass centre (the active spot). Around it a soft lime glow
ring (kind 8, additive; lime so it is unlike the orange exit or the aqua crystals):
faint (0.10) at idle, a slow 0.7 Hz pulse when the pad is armed and the ball is on
the lower floor within 30 mm, steady and bright while the ball is on the pad slow
enough to fire. While the ball is on the pad the landing point `to` gets a matching
lime ring on the deck and a dotted arc (14 soft dots along the ballistic path, apex
under the lid as core computes it) links the two. No text hint.
On `LiftLaunch`: a spring "thunk" (low body + ringing brass) with a rising noise
whoosh, the strongest haptic (Thunk, full strength), an expanding lime ring + flash at
the pad and a lime streak behind the ball for the flight. On the next `Land`: a clean
wood-block "tock" and a small landing ring. Pads and markers stay visible through the
see-through deck (they are not wood). Logged: `lift pad '<id>' ...` at load,
`event LiftLaunch: pad N at v m/s (touch|IMU mode)`, `lift landing: on solid S at ...`.
Test hook `--ei lift_start N` puts the ball on pad N.

### Rustic wood

The oak walls (default) lose the oiled, clear-coated look: no oil coat, roughness
pushed toward 1 (`1 - 0.45 (1 - r)`), key specular x0.4 and specular ambient x0.5,
up to a further 50 % less specular on the bevels (softer edge highlights), relief
depth x1.6, grain anisotropy halved, albedo 30 % toward a warm grey
(`lum x (1.10, 0.98, 0.84)`). Parameters only; no new textures. `--ei rustic 0` is
the previous look. The walnut deck is unchanged by default; `--ef rustic_walnut 0.5`
gives it a milder version of the same treatment.

### Touch tilt test mode

For judging whether a desktop (mouse / gamepad) version would be fun. `tilt_src touch`
at launch, or a **four-finger tap** at any time (toggles; short haptic and a
`tilt source: TOUCH|IMU` log line). Every cold launch starts in IMU mode.

- **Tilt:** a one-finger drag. The finger's offset from the window centre, divided by
  the short side, sets a target tilt with the downhill side toward the finger: soft knee
  `12 deg x r / (1 + r^4)^(1/4)`, r = offset / 40 % of the short side (about 10 deg at
  40 %, 12 deg beyond). Lifting the finger sends the target to level. The tilt follows
  the target through a critically damped spring (omega 40 rad/s, settles in about
  150 ms), so it never steps. Logged as `touch tilt: X deg toward (dx, dy)` at each
  1 deg change.
- **What tilts:** everything board-attached (level mesh, frame, rim, ball, crystals,
  exit and its effects, ripple, glints, the ball's shadow) rotates about the screen
  centre on the glass plane: `level_to_scene` and `level_rot` are pre-multiplied by
  the tilt rotation. The glass-anchored bezel plate and skirt stay on the glass, and
  the key light and environment stay fixed in the room. At full tilt the rim lifts
  away from (or sinks below) the skirt's top edge, which is drawn at the untilted
  board depth.
- **Physics:** the IMU is ignored. The core gets world gravity (into the screen) in
  the tilted board frame, `R^T (0, 0, -9.81)`, mapped to level axes; on entering touch
  mode the sim is recalibrated flat (true-gravity mode, no tare), and on returning to
  IMU the device's current pose becomes level. The core API is unchanged.
- **Thump:** a second finger put down while the first is down, more than 200 ms after
  it. Fingers that land together (the two-finger depth drag, three- and four-finger
  taps) are unaffected, and a one-finger tap still counts toward the double tap (which
  is ignored in touch mode: there is no IMU pose to take). The thump feeds the core a
  board-normal pseudo-force of `thump_g` g (2.0) for `thump_ms` (40 ms), exactly as
  a jolt arrives (`linear_accel = (0, 0, -2 g)`), sub-stepped at 2 ms on the sim
  clock. Logged: `thump: ...`, `thump: ball left the surface`, and 1 s later
  `thump: ball rose X mm ...`.
- **Can a thump get the ball back up?** The lower floor is 19.5 mm below the upper
  deck on first_drop (the ball centre must rise 19.5 mm and travel sideways through a
  hole). Host sim (core library, 8,800 lower-floor starts per case: 6 mm grid, 8
  directions, 0.05 and 0.15 m/s, flat and 10 deg tilt toward the motion): **2.0 g x
  40 ms: 0 of 8,800 reach the upper deck** (a still ball rises 15.4 mm). 2.0 g x 50 ms:
  184; 2.2 g x 40 ms: 109; 2.5 g x 40 ms: 253; 2.0 g x 60 ms: 320; 3.0 g x 40 ms: 210
  (it hits the deck underside more often). So with the default thump there is no way
  back up; `--ef thump_g 2.5` or `--ef thump_ms 60` makes it possible but rare (about
  3 % of starts, all moving fast near a hole edge).
- **Inset:** in touch mode the frame-inset check (above) raises every corner by
  `rho sin(12 deg)` (rho = the corner's distance from the centre: rim, frame edge and
  the ball's reach), at the full lateral extent. The board is pushed back first
  (`touch_depth_for_inset`: the requested depth if the board keeps >= 80 % of its
  no-inset fit, else the largest depth down to -40 mm that does), then scaled by the
  fit. Logged once per mode change as `touch tilt inset: ...`. IMU mode is unchanged
  (lift 0, the same clamp).

### Performance hint (ADPF)

`perf_hint.cpp`: on the first frame the render thread creates an `APerformanceHint`
session for itself with target = the runtime's `predictedDisplayPeriod`, updates the
target when it changes, and reports every frame the CPU work (xrWaitFrame return to
xrEndFrame return) and, where API 35's `AWorkDuration` exists, the GPU time of the most
recently read-back frame. Everything is `dlsym`'d (minSdk 29), like the runtime's
`android_perf_hint.c`. Only the render thread: the sensor thread and the AAudio
callback have no frame deadline. The outcome is logged once (`ADPF: ...`).

On the NP02J (Android 13, API 33) it does nothing: `createSession` returns NULL with
preferred rate -1, and `dumpsys performance_hint` says `HAL Support: false`. The
runtime's own in-process attempt fails the same way in the same log, so there is no
runtime session to help or fight. This matches the runtime's
`docs/specs/vendor/oem-android-platform-requirements.md` S4: the Power HAL has no hint
sessions, and no app-reachable API raises the GPU clock on this device. The session
code stays for devices that support it.

### Android Game Mode

The manifest declares `android:appCategory="game"` (plus the legacy `isGame`) and the
`android.game_mode_config` meta-data (`res/xml/game_mode_config.xml`): performance and
battery modes supported; ANGLE, downscaling and FPS override not allowed, because the
weave needs the surface at 1:1 native pixels and the runtime owns pacing. The app never
switches the mode. On the NP02J, `dumpsys game com.displayxr.demo.marble` reports
`Modes: {}` after install: the platform offers no game modes for it, so this changes
nothing there today.

### GPU timing

Timestamp queries per ring slot: frame start, after the cube part, after the main pass,
frame end. Logged every 5 s as `gpu: frame X ms avg Y max (...): cube C (F faces/frame),
main pass M, upscale pass U ms avg`, and `cpu: xrWaitFrame ..., app work+submit ...,
xrEndFrame ...` (the runtime's late weave sleeps inside `xrEndFrame`, about 15.6 to 17 ms;
app work is about 0.9 to 1.3 ms).

## Sensors and the contract frame

`sensors.cpp`, own thread `marble-sensors`, NDK `ASensorEventQueue` on its own
`ALooper`: `TYPE_GRAVITY` and `TYPE_GAME_ROTATION_VECTOR` at 5000 us (200 Hz, measured
199 to 223 Hz), the raw accelerometer and `TYPE_LINEAR_ACCELERATION` at 1250 us asked
(clamped to the sensor's minDelay; `HIGH_SAMPLING_RATE_SENSORS` is in the manifest).
- Every motion sample goes into a lock-free ring with its own timestamp: kind 1
  `TYPE_LINEAR_ACCELERATION`, kind 0 raw accelerometer minus the latest `TYPE_GRAVITY`
  (no fusion filter). Each frame the render thread drains the ring and steps the sim
  through the samples in order, each value held for its own timestamp spacing, up to
  CLOCK_BOOTTIME "now" (the sensor clock); samples newer than now wait for the next
  frame. So a 20 to 60 ms jolt reaches core whole, at the sensor rate, unfiltered and
  not negated (docs/core.md). The source is `jolt_src` (default 1, the platform's linear
  acceleration, as docs/core.md asks); `jolt_log 1` logs both streams around each jolt
  over 3 m/s^2 plus a summary (peaks, threshold crossings, how far the fused stream lags
  the raw one), to choose between them on the device.
- Gravity and rotation: the latest value under a mutex once per frame; the render thread
  never waits on the sensor thread. Sensors stop on pause, restart on resume.

Device frame (Android natural orientation) to the contract frame (screen-aligned for
the current `Display.getRotation()`; z unchanged):

| rotation | contract x | contract y |
|---|---|---|
| ROTATION_0 | dx | dy |
| ROTATION_90 | -dy | dx |
| ROTATION_180 | -dx | -dy |
| ROTATION_270 | dy | -dx |

- `Input.gravity = -remap(TYPE_GRAVITY)`: Android's gravity vector points away from
  the ground, the contract wants the acceleration of gravity.
- `Input.linear_accel = remap(TYPE_LINEAR_ACCELERATION)` (no sign change).

Sign checks:
- Flat, screen up: Android reads about (0, 0, +9.81), so `Input.gravity` = (0, 0, -9.81). Matches the contract.
- Right edge down: world "up" has a negative component along the device's +x, so the
  gravity sensor's x is negative, `Input.gravity.x` is positive and the ball rolls
  right. Checked on the host against `marble_core` (a +x gravity component moves the
  ball to +x). On the NP02J log, a slight left-down tilt (`Input.gravity` = (-0.61, 0.01,
  -9.79)) left the ball resting against the left frame wall (x = -0.0705 =
  -0.075 + r). That is consistent, but it is one static reading, not a feel test.

Touch reaches native through `MainActivity.dispatchTouchEvent` -> `nativeOnTouch`
(action, raw x/y, pointer count, time) and the NativeActivity input queue.
- Double tap (two one-finger taps within 320 ms, under 40 px of travel):
  `Sim::recalibrate` with the current gravity (level frame).
- Two-finger vertical drag: the depth offset (above).
- Three-finger tap (three fingers down, all lifted within 600 ms of the first):
  restart the level (`Sim::reset`, gems back). A gesture that ever had more than one
  finger never counts as a tap.

## Events, haptics, audio

`Sim::poll_events` is drained every frame after `step`.
- Haptics: `WallHit`, `FloorHit`, `LidHit`, `Land` give a pulse via JNI
  (`MainActivity.onBallHit(strength)`), strength = s / (1 + s) with s = impulse / 0.005 N*s,
  below 0.04 ignored, rate-limited to one per 30 ms natively plus a 25 ms guard in
  Kotlin (`PRIMITIVE_CLICK` composition when supported, else a one-shot; the NP02J has
  neither primitives nor amplitude control). `GemCollected` and `ExitReached` pulse too.
  `Land` (which now also ends a hop that rose 2 mm, docs/core.md) always pulses, at
  least at the strength of a 0.006 N*s impulse, and plays the heavier land voice.
- Audio (`audio.cpp`): AAudio, stereo float, low-latency shared stream, usage GAME.
  Everything is synthesised in the data callback, no samples:
  - rolling: noise through a state-variable band-pass whose gain and centre follow the
    ball's speed (gain ~ (v / 0.25 m/s)^1.3); on walnut/oak darker (220 Hz + ...) with a
    low rumble, on brass brighter and resonant (1.1 kHz + ..., Q 3). The surface comes
    from the ball's contact point (lower floor = brass, else the solid under it).
    Silent while airborne;
  - impacts: modal voices (2 to 4 damped resonators + a short noise click) per material
    (wood around 210/560/1180 Hz, short; brass 0.87 to 6.2 kHz, ringing), scaled by the
    impulse strength^0.8. `Land` adds a heavier low voice (95/240/610 Hz + a thump);
  - `LidHit`: a short glass tick (4.2/6.9 kHz); `GemCollected`: a bell chime;
    `ExitReached`: a short rising arpeggio;
  - pan: equal power by the ball's (or contact point's) scene x over half the canvas
    width;
  - the game thread hands over parameters through atomics and impacts through a
    lock-free single-producer ring. The stream stops on pause and reopens on resume
    (and after a disconnect, from a helper thread).

## Game flow

- `ExitReached` starts a 2 s win pause (the sim stops stepping, the ball rests, rolling
  goes silent), then the next level loads: first_drop, second_floor, long_way_down,
  then first_drop again. The next level is parsed, meshed and its lightmap decoded on a
  worker thread during the win pause; at the switch the renderer stages new vertex and
  index buffers and a lightmap copy without waiting on the GPU (old resources are freed
  by the frame ring after the frames in flight retire). Measured: 1.0 to 4.0 ms on the
  render thread per switch (was 25 to 67 ms), and the switch windows ran 55.8 to 59.8 fps
  with frame interval max 22.7 to 33.5 ms (was 68 to 92 ms) after the first.
- Test hooks (intent extras, read once at start):
  `adb -s <serial> shell am start -n com.displayxr.demo.marble/.MainActivity --ei level 2
  --ef autowin_s 8`. `level` picks the first level; `autowin_s` > 0 fakes ExitReached
  that many seconds into every level, which exercises the win pause and the level
  switch without playing.

## Logging

Every ~5 s at INFO, tag `marble`: fps, frame interval avg/max, time from xrWaitFrame's
return to xrEndFrame's return, the mode, GPU frame and cubemap times, audio rate and
callback count, the level, gravity in the contract frame and per-sensor rates, ball
state and event counts, canvas size and tracking state. Lifecycle events, level loads
(with which assets were found and whether the beauty mesh is used) and texture load
times once each.

## Level

`levels/<level>.json` from the APK assets when present and valid, else the built-in
level in `android/src/main/cpp/fallback_level.h` (grey-box only). Gradle copies the
repo-root `levels/*.json` and `assets/` (minus `.blend`, `.md`, `concept/`) into the
APK at build time.

## Known gaps

- `virtualDisplayHeight` follows the previous frame's canvas readback, so the first
  frame after a rotation uses the old canvas size (and the old portrait decision) for
  one frame.
- Rotating between landscape and portrait rotates the level frame under the tilt tare
  taken in the other orientation. A double tap re-levels it.
- The lightmap's key-light share removed under the ball's shadow (55 %) is a guess, not
  derived from the bake.
- The cubemap proxy omits the ball itself, the lid and the bezel's far reach is drawn
  but only matters near the frame. It is rendered from the ball centre, so close
  geometry is not parallax-correct on the ball's surface.
- The glb's clearcoat factor is ignored; the finish layer weights are set per material
  in code (`material_finish_weight`).
- Gems spin about z in the render only. Crystals refract the environment and the ball
  cubemap, not the rendered maze behind them.
- The chamfer's normals are computed for the default offset; at other offsets the
  slope's shading is slightly off, and at a negative offset the chamfer faces inward.
- No direct late-weave count: the runtime's `#206` cadence line needs a system property,
  which this app's test rules do not allow; pacing is judged from fps, intervals over
  25 ms and the `#2629` pacing lines.
- The runtime's touch-input provider logs that it "claims the system". This app owns
  its Surface and does not forward touch with `xrSubmitAndroidInputEventDXR`, so the
  provider should never see a touch. Not verified with a finger on the panel.

## Verified vs not (device runs, NP02J, Adreno 740, runtime v2.76.1)

Verified from the log (milestone 2 run, 2026-12-13):
- bring-up as before (extensions, `PRIMARY_MULTIVIEW_DXR`, FOCUSED, mode `LeiaSR`
  2 views 2x1, tile 1920x1200);
- all 13 textures decoded (71 to 87 ms) and uploaded with 11-level mip chains, 8x
  anisotropy enabled;
- beauty mesh + lightmap found and used for all three levels (first_drop 3844 glb
  vertices, second_floor 6585, long_way_down 6992);
- the ball cubemap: 0.82 to 0.88 ms GPU for 6 faces, under the 1 ms budget, so every
  face every frame;
- GPU frame time 10.0 to 11.1 ms average (timestamps), 12 to 15 ms max per window;
- 57 to 59.6 fps on the runtime's 59.86 Hz grid once settled (first window 51 to 53 fps
  including start-up). Milestone 1 ran 59.3 to 59.7 fps; its GPU time was not measured;
- the win flow and level loop with the `autowin_s` test hook: first_drop ->
  second_floor -> long_way_down -> first_drop -> ..., two full loops, the geometry
  re-uploaded each time in 25 to 67 ms (frame interval max 68 to 92 ms in the window of
  a switch);
- AAudio stream open: 48 kHz, stereo, burst 192 frames, low-latency mode, callbacks
  running.

Owner feedback rounds 2 and 3 (2026-12-13): the frame_mm 10 scale and margins above are
from the device log; every crystal logged scale 1.70 unclamped. GPU numbers after the
first two runs of each session are INVALID: the tablet throttled (default build 12.2 ms
cool, then 16 to 19 ms for the same build in later runs; app CPU work rose from 0.95 to
1.5 ms with it), so the cost of the new crystal set, the exit socket and the 0.85 default
is not measured. Not verified at all: the look of the frame edge, crystals, caustics,
halo, twinkle, socket and ripple; the arrival animation and the locked feedback (no one
played); the exit tone; whether haptics feel stronger (no hit happened on the untouched
tablet, and the early builds had no haptic log to compare against).

Clean session (2026-12-13, later): verified from the log and sysfs: the 16-bit height
maps decode (`relief 1024x1024 from a 16-bit height PNG`, walnut 0.18 mm, oak 0.22 mm,
grain maps found), 13 textures decoded with 0 missing, the rebuilt first_drop glb +
lightmap load as the beauty mesh (4329 glb vertices); the 5-minute runs and clock data
in "Performance options". Not verified: whether the lightmaps line up with the new UV2
on the panel (only that they load), the bevel fade, the new grain anisotropy and the
brushed brass look, the head-on deck colour (computed only), and the launcher icon on
the home screen (aapt only). Only first_drop was loaded in these runs.

Performance pass (2026-12-13, same device): see the options table; the round-2 and
partial round-3 runs measured 2x MSAA at 9.3 to 9.6 ms GPU and 59.0 to 59.6 fps, the
level switch as above. Not run on the device yet (it was handed to another session):
the jolt feed and log, the depth offset and drag, the frame inset and chamfer, the wood
shading and its cost, the crystals and their cost.

Not verified: the image on the panel, the 3D look, the textures, lid and ball
reflection as seen, look-around with a tracked face (no viewer: tracking 0), the tilt
feel, whether the audio is audible or sounds right, haptics on a real hit, portrait
(device rotation is a setting this run must not change), the three-finger tap and the
double tap (no way to inject multi-touch here), a real ExitReached (needs playing).

## Table mode (the only IMU mode since v0.3.0)

The ball follows real gravity: the board is level when the device lies flat, in any screen
orientation. The app switches the core's re-level rules off (`steady_retare_s = 0`, `retare_s = 0`,
`true_gravity_exit_deg = 90`) and recalibrates flat after every level load and when touch-tilt mode
ends. A double tap does nothing. Earlier sections that describe the start pose or a held pose
becoming level, and the double tap, apply only with the test option `--ei table 0`. The log line
"viewer tracking LOCKED / lost" carries the device tilt from flat.
