# Assets and levels (asset agent)

Everything under `levels/`, `assets/` and `tools/` is produced by the scripts in `tools/`.
Coordinates, units and file names follow `docs/CONTRACT.md`: metres, origin at the screen
centre, +x right, +y up, +z out of the screen, glass at z = 0.

## Files

| Path | What it is |
|---|---|
| `levels/first_drop.json` | Board 1, tutorial: the drop and the peek |
| `levels/second_floor.json` | Board 2: an upper-deck U route, 1.5-ball lanes, 4 gems |
| `levels/long_way_down.json` | Board 3: open field with trap holes, 1.36-ball lanes, 7 gems |
| `assets/textures/<m>_albedo.png` | sRGB base colour. `m` = walnut, oak, brass_floor (1024 px), brass (512 px) |
| `assets/textures/<m>_normal.png` | Tangent-space normal, **OpenGL convention (+Y / green up)**, linear |
| `assets/textures/<m>_orm.png` | Linear. R occlusion, G roughness, B metallic. Wood: driven by the height map (oiled open-pore finish, see "Wood relief") |
| `assets/textures/<m>_height.png` | **16-bit greyscale, linear**, 1024 px. `m` = walnut, oak, brass_floor. 0.5 (32768) = mean surface, 1 = highest ridge. Registers exactly with the albedo (same crop, tile, seamless blend). Relief amplitude per material: see "Wood relief" |
| `assets/textures/<m>_grain.png` | Linear RGB, 1024 px, `m` = walnut, oak. Local grain direction in texture space: RG = (cos a, sin a) * 0.5 + 0.5, a = angle from +U toward +V; B = coherence 0..1 (how strongly directional; use it to scale anisotropy). Grain runs along U everywhere within about 10 degrees |
| `assets/textures/ball_scuff.png` | 512 px greyscale, linear. Ball roughness/scuff: 0 = mirror, mostly about 0.06, micro-scratches up to about 0.4, a faint seam on the equator (v = 0.5). Equirectangular sphere UVs. Suggested use: roughness = 0.03 + 0.57 * value |
| `assets/env/studio.hdr` | 1024x512 equirectangular Radiance HDR, warm bright studio, soft window light, max/median luminance about 10 |
| `assets/meshes/{first_drop,second_floor,long_way_down}.glb` | Beauty mesh of each board (see below) |
| `assets/lightmaps/{first_drop,second_floor,long_way_down}.png` | Their baked diffuse lightmaps, 1024 px RGBM (see below) |
| `assets/concept/first_drop_{hero,player,peek}.png` | 1600x900 Cycles stills of the target look (true displacement, raking light) |
| `assets/CREDITS.md` | Sources (all Poly Haven, CC0), URLs, what was changed |
| `tools/check_level.py` | Level validator (stdlib only) |
| `tools/make_textures.py` | Downloads the Poly Haven sources, builds every texture (Pillow + numpy) |
| `tools/make_env.py` | Builds `studio.hdr` (Blender) |
| `tools/build_level.py` | Builds the level mesh, lightmap UVs, bakes, exports GLB (Blender) |
| `tools/render_concept.py` | Concept stills (Blender) |
| `tools/.blend/<level>.blend` | Intermediate scene written by `build_level.py`, read by `render_concept.py` (regenerable, not needed by the app) |

## Regenerating everything

```bash
B=/Applications/Blender.app/Contents/MacOS/Blender      # Blender 4.5
python3 tools/check_level.py levels/*.json               # validate (add --map for ASCII maps)
python3 tools/make_textures.py                           # textures; cache in ~/.cache/displayxr-marble-textures
$B -b --python tools/make_env.py                         # assets/env/studio.hdr
$B -b --python tools/build_level.py -- levels/first_drop.json --samples 256 --lm-size 1024
$B -b --python tools/render_concept.py -- first_drop --views hero --samples 128   # one view per process
```

`build_level.py` options: `--no-bake` (mesh + GLB only, a few seconds), `--samples N`,
`--lm-size PX`, `--blend PATH`. A 1024 px, 256-sample bake takes about one minute on an
M1 Pro GPU (Metal). The concept stills use true displacement from the height maps on the
board mesh only (Cycles adaptive subdivision, dicing 6 px, max 6 levels, persistent data
off); the outer case uses the normal map. A low raking light is added.

**Memory: always render under the watchdog, one view per process, one Blender at a time.**

```bash
tools/guard_blender.sh --log /tmp/guard.log -- \
  $B -b --python tools/render_concept.py -- first_drop --views peek --samples 128
```

`guard_blender.sh` measures the child with `footprint -p` (phys_footprint). It falls back
to `vmmap --summary`, then to `top -stats mem`. It aborts the child by PID when the
footprint passes 6 GB (`--limit-mb`), or when `memory_pressure` reports system-wide free
memory below 15 % (`--min-free`). It logs every 10 s (`--interval`) and prints the peak.
**Do not use `ps` RSS:** on macOS it leaves out compressed and swapped memory. One render
showed 1.5 GB RSS while really holding 26.9 GB, and that run exhausted the machine.

Footprints measured at 1600x900, 64 samples, peek view, with the denoiser:
- No displacement: 0.6 GB.
- Board only at dicing 6 px (the default): 2.4 GB, 68 s.
- Board plus case at dicing 4 px: passed 6 GB within 21 s, still before the first
  sample, and was aborted.
- The 1-2 px dicing used for the stills from the earlier session reached about 27 GB.
  Never go back to it.

Options: `--dicing PX`, `--disp-case` (also displace the case, which costs much more
memory), `--no-disp`, `--no-rake`.

## Beauty mesh (`assets/meshes/<level>.glb`)

- **Same coordinates as the contract**: exported with glTF `export_yup = False`, so the
  file is NOT rotated to glTF's Y-up convention. Vertex (x, y, z) is the contract position
  in metres. A loader that assumes Y-up must not re-rotate it.
- One mesh, `level`, four primitives/materials named exactly `walnut`, `oak`, `brass`,
  `brass_floor`. Material factors are exported; **no images are embedded** (the app loads
  `assets/textures/` by material name).
- `TEXCOORD_0`: material UVs, box-projected per piece, wood grain (texture U) along each
  piece's long horizontal axis, random offset per piece. `TEXCOORD_1`: lightmap UVs (smart
  projected, packed, non-overlapping, 0..1). `NORMAL` (face-area weighted, hard bevels), `TANGENT`.
- Contents: the deck(s) with holes cut and a 0.6 mm 3-segment bevel on every edge, walls
  with 1.2 mm 4-segment rounded tops, the implied lower floor (brass_floor, a 3 mm slab under
  `floor_z`), the brass frame (6 mm rim outside the interior, from 3 mm below the floor up to
  **z = 0, flush with the glass**), and brass pillars (2.8 mm) standing on lower walls under
  solid deck, away from holes, so they never block play. Hairline board joints on the deck
  tops and brass pin heads on the upper walls (see "Geometry details added"); both are
  visual only and are not in the level JSON.
- Not included: the ball, gems, the exit marker, the glass lid (the app draws them).

| Level | Triangles | Vertices (Blender) | Pillars | GLB size |
|---|---|---|---|---|
| first_drop | 4,782 | 2,424 | 5 | 270 KB |
| second_floor | 8,702 | 4,432 | 15 | 475 KB |
| long_way_down | 9,950 | 5,048 | 11 | 510 KB |

All well under the 40k budget. Downward faces that rest on a deck or the floor (wall
bottoms, slab undersides) are deleted before the lightmap unwrap.

## Lightmap (`assets/lightmaps/<level>.png`)

- Cycles `DIFFUSE` bake, direct + indirect, **no colour**: the light arriving at the
  surface as a white diffuse surface would reflect it. Shade with
  `diffuse = albedo * L * exposure`.
- **RGBM, linear light, range 8**: `L = RGB * A * 8`, with RGB and A read as linear
  0..1 values (the PNG is not sRGB; do not let the sampler apply sRGB decode). Encoding
  rounds A up to the next 1/255 step, so `RGB <= 1`.
- Values are in the bake rig's units: on first_drop the upper deck top is about 4.2
  (median), the lower floor about 1.4, lower wall sides about 1.1, maximum 5.8. A display
  exposure of about 0.2 puts the upper deck near 0.85 and keeps the lower deck clearly lit.
- Bake rig (in `build_level.py`, also lights the concept stills): HDRI `studio.hdr` at 0.32,
  a warm 35 x 25 cm area key from the upper left (placed so its mirror reflection falls
  outside the box from the player and peek eye positions), a warm disc fill from the lower
  right, and an art-directed dim warm panel just under the deck facing the floor (invisible
  to camera and reflections) so the lower deck is never a dark void. Metals are baked as
  diffuse proxies with their albedo so brass surfaces get irradiance too.
- 1024 px for a 150 x 68 mm board; 72-85 % of the atlas is covered (islands plus 8 px
  extend-margin dilation). Texels on faces nobody sees (inside the frame overlap, under
  pillars) can be near 0; that is expected.

## Texel densities

| Material | Texture | Tile on the model | Density |
|---|---|---|---|
| walnut, oak | 1024 px | 128 mm | 8 texels/mm (the veneer itself is 8.19 px/mm in the source, so the grain shows 2 % larger than life) |
| brass_floor | 1024 px | 128 mm | 8 texels/mm |
| brass (frame, pillars) | 512 px | 64 mm | 8 texels/mm |
| lightmap | 1024 px | whole board | about 3.2 texels/mm, uniform (smart project keeps relative scale) |

All tiling textures are seamless in both directions.

## Materials (art direction)

- Warm mid-tones only (the display ghosts high-contrast edges at depth). Walnut albedo
  averages about sRGB (90, 60, 43) with a floor at about (62, 40, 28): no near-black grain.
  Oak (walls) is a smoked, greyer amber, about (112, 86, 60), so the oak walls separate from the walnut deck by hue more than by value. Brass about (200, 160, 90).
- Wood finish: oiled, open pore, satin (see "Wood relief"). In the stills a thin clear
  coat (weight 0.12, roughness 0.3) and specular level 0.4 are added.
- Brass floor: roughness about 0.37 with fine, short random scratches and light patina.
  Frame brass: brushed along U, roughness about 0.30.

## Wood relief: height, normal, grain, finish

The owner asked for wood whose structure catches light. Each wood now ships a height map,
a normal map rebuilt from it, a grain-direction map and an ORM driven by the height.

### Where the height comes from

Poly Haven's `Displacement` map of the same scan (`<id>_disp_8k.png`, 16-bit), cropped,
made seamless and tiled exactly like the albedo. The raw map is mostly a low-frequency
undulation of the scanned veneer sheet (clouds 5-30 mm across), not wood structure, so it
is high-passed (Gaussian sigma 3 mm along the grain, 0.75 mm across). The result is
smoothed along the grain, so pores read as streaks rather than dots, and mixed 55-60 % with
a band-passed copy of the albedo's luminance. That gives the dark latewood lines a slight
groove, as on oiled open-pore wood. Last, a 1-texel blur is applied so no single-texel pore
can sparkle. The map is normalised so that mean = 0.5 and the 0.5 / 99.5 percentiles sit
near 0 and 1, with a soft clip.

### Amplitudes (ridge-to-pore range of the 0..1 height)

| Material | Implied by the source | Proposed (used for the normals and the stills) | rms |
|---|---|---|---|
| walnut | 0.23 mm peak-to-peak across our crop, but that is the sheet undulation; the pore/grain band alone is about 0.006 mm rms (about 0.03 mm p-p) | **0.18 mm** | 0.035 mm |
| oak | 0.15 mm p-p across the crop; pore/grain band about 0.0045 mm rms | **0.22 mm** | 0.047 mm |
| brass_floor | the floor is derived from `blue_metal_plate` roughness, not its displacement; height is the procedural scratches + patina | **0.03 mm** (normal map only; not worth POM) | — |

"Implied by the source" uses the scale in Poly Haven's own `.blend` for these assets: a
Displacement node with scale 0.005 m and midlevel 0.5 on a 1 m plane, where 1 m is the
whole 8k map (8.19 px/mm). That scale is Poly Haven's artistic choice, not a measurement.
The proposed values exaggerate the structure about 6x. They were set by eye on Cycles
renders at 8 texels/mm, under raking light. At 0.25-0.30 mm the deck read as rough-sawn
or limed, and the pore walls glinted. At about 0.1 mm the relief is invisible beyond 20 cm.
The app can scale them; 0.12-0.25 mm still reads as finished wood.

### Normal maps

The normal map is computed from the height at 0.6 x the proposed amplitude, with the
slope capped at 0.35 (about 19 degrees) so the pores cannot sparkle. It is then
Whiteout-blended with the source normal at reduced strength, which keeps the scanned
figure. Convention unchanged: tangent space, OpenGL (+V / green up), linear. It is
consistent with the height: if POM is not used, the normal map alone gives most of the
look.

### Grain direction

Texture U is along the grain on every wood piece: the box UVs in the GLB put U along each
piece's long horizontal axis, and the veneers are horizontal-grain. So the glTF `TANGENT`
(+U) is the grain direction. `<m>_grain.png` refines that locally from the albedo's
structure tensor (8 px window): the angle stays within about +-10 degrees of U, with a few
swirls where the figure curves. Coherence (B) is about 0.6-0.8 on average and drops at
knots and swirls.

### Finish: oiled, open pore, satin

The wood is oiled, not lacquered: the oil soaks in and leaves the pores open. Ridges are
smoother because they were sanded and burnished. Pores are rougher and collect shadow.
In `<m>_orm.png`:
- Roughness (G) = 0.42 + 0.14 * cavity^0.8 - 0.05 * ridge, with a +-0.03 trace of the
  scan's own roughness, clipped to 0.35..0.60 (5th / 99th percentile: 0.37 / 0.57).
- Occlusion (R) = 1 - 0.45 * cavity^1.1, from 0.55 in the deepest pores to 1.0 on the
  ridges (mean 0.93-0.94).
- Metallic (B) = 0.
- Here cavity = max(0, 0.5 - h) * 2 and ridge = max(0, h - 0.5) * 2.

The earlier, glossier pores (roughness up to 0.7, ridges at 0.28) looked frosty and grey
under the key light, so the range was compressed.

### What the app shader should do

Sample `height`, `grain` and `orm` with **linear, non-sRGB** samplers and the same
`TEXCOORD_0` as the albedo. `height` is R16_UNORM.

1. **Parallax occlusion mapping (walnut, oak).**
   - Depth below the geometric surface = (1 - h) * A. A is 0.18 mm for walnut and
     0.22 mm for oak. In UV units: A_uv = A / 128 mm, because one wood tile is 128 mm.
   - The geometry represents the mean surface, so shifting the start of the ray by A/2
     (0.1 mm) is optional and invisible.
   - Use 8 to 16 linear steps (more at grazing angles), then one secant refinement.
   - Run it only on faces whose geometric normal is close to an axis. Fade it out on the
     bevels: weight = max(|n.x|, |n.y|, |n.z|)^24, the same mask the stills use. The UV
     projection jumps at every bevel, and unmasked relief there showed as blobs.
   - Optional: a soft self-shadow (march toward the key light, 4-6 steps) is what makes
     the grain read under raking light. It is worth it on the deck tops.
2. **Normal.** Use the normal map at the displaced UV, with the TBN from `TANGENT` (w =
   bitangent sign). With POM on, the normal map is still needed: POM only moves texels.
3. **Anisotropic specular along the grain.**
   - Grain direction in texture space is g = grain.rg * 2 - 1. The world-space fibre
     axis is t = normalize(g.x * T + g.y * B), with B = cross(N, T) * T.w. Fall back to
     t = T where coherence is low.
   - Wood fibres are cylinders along t, so microfacet normals spread **across** the
     grain. In anisotropic GGX, set alpha_t = a * (1 - k) along the grain and
     alpha_b = a * (1 + k) across it, with a = roughness^2 and k = 0.35 * grain.b.
     The highlight then stretches across the grain and shimmers as the head moves
     (chatoyance).
   - The same model with t = T and k about 0.5 suits the brushed brass frame, which is
     brushed along U.
4. **Finish layer.**
   - A clear oil film over the base lobe: dielectric F0 0.04 (IOR 1.5), roughness about
     0.30, weight 0.12-0.2.
   - Attenuate the base diffuse and specular by (1 - weight * F_coat).
   - The coat's normal is the geometric normal blended about 50 % toward the
     normal-mapped normal, because the oil only partly levels the pores.
   - Multiply the coat by (0.6 + 0.4 * occlusion) so the pores stay matte.
5. **Occlusion.** ORM.R multiplies the ambient term and the lightmap, not direct light. It
   is cavity occlusion at texel scale; the lightmap carries the large-scale shadowing.

### Geometry details added

- Deck boards: hairline joints (0.35 mm wide, 0.2 mm deep) along x divide each deck into
  boards about 22.7 mm wide (three across the 68 mm board), like a glued-up panel.
- Brass pin heads: domed pins, 1.6 mm across and 0.22 mm proud, on top of every upper
  wall, about every 34 mm.
- Edges were already eased (0.6 mm on decks, 1.2 mm rounded wall tops, 0.8 mm frame).
  "Worn" edges are not modelled separately.

## Level design intent

### first_drop (tutorial)
- Ball starts top-left in a walled 25 mm column on the upper deck. Tilting toward you rolls
  it 48 mm straight down, through the upper gem, into a 13 mm round hole: the **drop**
  happens in the first seconds and is the only thing the ball can do.
- The rest of the upper deck is a walnut lid with four large windows over the lower deck
  (about 40 % of the lower floor visible), so the player sees the whole route before dropping.
- Lower deck: a three-lane serpentine (20-22 mm lanes, 23 mm turns) under the lid.
- The **peek** gem sits on the top lane under the 8 mm deck strip above the top edge of the
  middle-right window. From straight on, about 1 mm of it shows at the window edge (a glint);
  leaning the head down (and a little to the side) reveals it.
- The exit is at the end of the top lane, under the small top-right window.
- Narrowest passage on the route: 18.5 mm = 2.05 ball diameters.

### second_floor
- Upper deck: a U route (bottom lane, right tower, top lane), 13.5 mm = 1.5-ball lanes, a gem
  on the bottom lane and one in the tower, drop hole at the end of the top lane. The middle of
  the upper deck is a fenced island of four windows.
- Lower deck: landing lane hidden under the top lane, then a serpentine of three baffles
  under the window strips; one gem in plain view, one peek gem under the top edge of a
  window; exit in the far right window.

### long_way_down
- Upper deck right half: an open field with three trap holes on the obvious straight lines
  between the start and its two gems (a fall forfeits the remaining upper gems: restart).
  Gaps between traps are about 7-10 mm for the ball centre.
- Upper deck left half: 12.2 mm = 1.36-ball lanes around a fenced window island, a gem in the
  left column and one on the top lane, drop hole at the top lane's end.
- Lower deck: a four-baffle serpentine; one peek gem, a lure gem visible through a trap hole,
  and a gem under another trap hole; exit under the left window. 7 gems in total.

## Validator (`tools/check_level.py`)

Checks schema, solids inside the interior and below the lid, holes inside their solid and
large enough to pass the ball, gem and exit heights, the ball start resting on a support and
clear of solids, then flood-fills ball-centre positions on every support level (0.5 mm grid)
with drops through holes. Drops are one-way, so it finds the best chain of regions that
collects every gem and ends at the exit, reports regions off that route (traps), and
binary-searches the widest ball that still solves the level to report the narrowest required
passage (warning below `--min-corridor`, default 1.6 diameters). `--map` prints a 2 mm/char
ASCII map of each level. Limitations: it treats the ball as a point-supported disc (it falls
when its centre is over a hole), ignores momentum (no jumps, no rolling over small holes at
speed), and assumes everything in a connected region can be collected before dropping.
