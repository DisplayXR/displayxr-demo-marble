# DisplayXR Marble: `core/`

Pure C++17 game core: level loading and validation, ball physics, the tilt input model, and
game state (gems, exit, events). It uses only the standard library and includes no Android
or Vulkan headers. The public header is `core/include/marble/marble.h`. The JSON parser is
written for this project (`core/src/json.cpp`); there is no third-party code.

## Build

```bash
cmake -S core -B core/build-host -G Ninja && cmake --build core/build-host && ctest --test-dir core/build-host --output-on-failure
```

- Target `marble_core` is a static library. Its include directory is PUBLIC, so linking it gives
  `#include "marble/marble.h"`. Use it from the app with `add_subdirectory(core)` and then
  `target_link_libraries(app PRIVATE marble_core)`.
- Tests (`marble_core_tests`, registered with ctest) build by default only when `core/` is the
  top-level project. Under `add_subdirectory` they are off; turn them on with `-DMARBLE_CORE_TESTS=ON`.
- `-DMARBLE_CORE_WARNINGS=ON` builds with `-Wall -Wextra -Wpedantic -Werror`. The code is clean
  under it.

## API as built

Everything in the contract's API is present with exactly the contract's signatures. The
additions only add things; nothing in the contract was changed.

### Level

`bool load_level(const char *json, size_t len, Level &out, std::string &err)`: on failure it
returns false, leaves `out` untouched and puts a readable message in `err`. Syntax errors give a
line and column (`JSON syntax error at line 3, column 14: ...`). Schema errors give a path
(`level.holes[0]: references unknown solid "deck9"`, `level.ball.start: the ball overlaps solid
"deck0" by 2.5 mm`).

Validation checks:
- Interior width and height are > 0, and `lid_z > floor_z`.
- The ball radius is in (0, 0.05] m. The ball fits inside the frame at its start position, and it
  does not overlap any solid (holes are taken into account) by more than 0.2 mm.
- Every solid has a unique non-empty id and a known `kind` and `material`, has min < max on every
  axis, and lies inside the interior and between `floor_z` and `lid_z` (1 mm slack).
- Every hole references an existing solid, has a known shape with positive size, and overlaps
  that solid in x/y.
- Gem ids are unique, every radius is positive, and gems and the exit lie inside the interior.
- `name`, `solids`, `holes`, `gems` and `exit` are optional. Unknown keys are ignored, so the
  format can grow without breaking older builds.

Read accessors for a renderer (on `Level`): `name()`, `interior_width()`, `interior_height()`,
`floor_z()`, `lid_z()`, `ball_radius()`, `ball_start()` (the lowest point, as in the file),
`ball_start_center()`, `solids()` (each has `id`, `kind`, `material`, `min`, `max`), `holes()`
(`solid` is an index into `solids()`; then `shape`, `center`, `radius`, and `min`/`max`, where a
circle's `min`/`max` is its bounding square), `gems()`, `exit()`, `has_exit()`, `valid()`.
`to_string(SolidKind)` and `to_string(Material)` return the JSON names.

`std::string save_level(const Level&)` writes JSON that `load_level` reads back to the same
level (tested).

### Sim

| Call | Notes |
|---|---|
| `Sim(const Level&)` | Copies the level, so the `Level` need not outlive the `Sim`. |
| `step(in, dt)` | Any `dt`. It runs whole 480 Hz substeps from an accumulator. `dt` is clamped to `Tuning::max_frame_dt` (0.1 s). A `dt` of 0 or less only updates the input filter. |
| `ball_center()`, `ball_rotation()` | Interpolated between the last two substeps (lerp, and nlerp for the quaternion). The quaternion rotates ball-local to world. |
| `ball_velocity()`, `ball_angular_velocity()`, `on_surface()` | State after the latest substep. `on_surface` means an up-facing contact (normal z > 0.5) is supporting the ball. |
| `poll_events(out, max)` | Copies up to `max` events and removes them from the queue. Call it until it returns 0. The queue holds at most 4096 events; later ones are dropped. |
| `recalibrate(g)` | Takes this gravity sample as the "level" pose and resets the gravity filter to it. Samples with \|g\| < 1 m/s² are ignored. |
| `reset()` | Ball back to the start, at rest; gems and exit cleared; events cleared. The tare is kept. |

Additions: `set_tuning` / `tuning`, `gem_collected(i)`, `gems_collected()`,
`all_gems_collected()`, `exit_reached()`, `ball_radius()`, `ball_mass()`,
`effective_gravity()` and `effective_tilt_deg()` (useful for a debug HUD),
`true_gravity_mode()`, `pending_events()`, `level()`, and `set_ball_state(center, velocity)`, a
test and debug hook.

### Events

| Type | When | `id` | `impulse` | `pos` |
|---|---|---|---|---|
| `WallHit` | Impact on a wall, frame, hole wall or the underside of a deck | solid index, or `kIdFrameWall` (-1) | normal impulse, N·s | contact point |
| `FloorHit` | Impact on an up-facing surface (normal z > 0.7) | solid index, or `kIdFloor` (-2) | N·s | contact point |
| `LidHit` | Impact on the lid | `kIdLid` (-3) | N·s | contact point |
| `Drop` | The ball's centre went more than r/4 below the surface that last supported it | hole index, or -1 if it went off a deck's edge | speed, m/s | centre |
| `Land` | First contact with an up-facing surface after a real flight: a `Drop`, or a hop whose centre rose at least `land_min_rise` (2 mm). This replaces `FloorHit` for that impact. The small bounces after it are `FloorHit`. | solid index or `kIdFloor` | N·s (it can be ~0 if the landing was a soft roll-on) | contact point |
| `GemCollected` | The ball sphere overlaps the gem sphere | gem index | speed, m/s | centre |
| `ExitReached` | Over the exit disc **and all gems collected**. Fires once. | 0 | speed, m/s | centre |
| `RollTick` | Every `roll_tick_distance` (3 mm) travelled while supported | supporting solid index or `kIdFloor` | speed, m/s | centre |
| `LiftLaunch` | A lift pad fired (appended at the end of the enum; the other values keep their numbers) | index into `Level::lifts()` | launch speed, m/s | pad centre, at `floor_z` |

Impulse scale: the default ball weighs 3.0 g (4.5 mm radius, steel). Dropping it onto the deck at
0.8 m/s gives about 0.003 N·s. Hit events need an impact speed above about 0.03 m/s, so a resting
ball sends nothing. To get a sound volume that does not depend on the ball's size, divide the
impulse by `ball_mass()`; the result is the change in speed in m/s.

The exit counts only when every gem is collected. Before that, reaching the exit does nothing:
no event, and `exit_reached()` stays false.

Exit trigger: the ball's centre is within `exit.radius` of the exit position in x/y, and the
ball's lowest point is within one ball radius of `exit.pos.z`. So the exit is a disc lying on the
surface at `exit.pos`.

## Physics

- **Step:** a fixed 480 Hz step. Each substep applies gravity and the pseudo-force, solves
  contact impulses (6 iterations), applies rolling resistance and spin resistance, moves the
  ball, then pushes it out of anything it penetrates. The move is split so that no sub-move is
  longer than 0.4 r (1.8 mm). Because of that split the ball cannot tunnel at any speed; the
  tests cover up to 2.5 m/s into a 3 mm wall.
- **Collision shapes** are analytic. Each solid is a box with vertical holes, which is a 2D
  region (a rectangle minus circles and rectangles) extruded along z. The closest point of such a
  shape is the closest 2D boundary point combined with the clamped z. The 2D boundary search is
  exact: it considers the closest point on each outline, the rectangle and hole corners, and
  every crossing between outlines, keeping only points that lie on the real boundary. So holes
  that cut a deck's edge, or overlap each other, work too. Contacts therefore come from:
  - the top and bottom faces,
  - the circular rim edges at the top and bottom of a hole (the ball can teeter on a rim),
  - the cylindrical inner wall of a hole,
  - box edges and corners.

  The implied frame walls, the lower floor and the lid are planes.
- **Small holes:** a ball centred over a hole smaller than itself touches the whole rim. The
  solver also adds the rim point opposite the nearest one, so the ball sits still. Tested: it
  settles at the exact geometric height and moves at less than 1e-15 m/s.
- **Internal edges:** a contact point that lies inside or on another solid is dropped. This
  removes ghost bumps at seams between deck boxes that touch, and at the foot of a wall standing
  on a deck (tested, including a check that the test fails when this filter is turned off).
- **Contact model:** sequential impulses with an accumulated normal impulse.
  - Coulomb friction on the slip at the contact point, using the solid-sphere effective mass
    2m/7. A rolling ball therefore accelerates at 5/7 g sin θ (measured within 0.01%).
  - Restitution comes from the material when the impact speed is above
    `restitution_threshold` + a·dt, where a is the acceleration pressing the ball into that
    surface (so the threshold still works with `gravity_scale` or a pseudo-force). Slower
    impacts stop dead. A 16 mm hop lands at about 0.55 m/s on walnut, then bounces twice: about
    1.4 mm, then a sub-millimetre tick, then rest.
  - No contact rule holds the ball down. A contact can only push (the impulse is ≥ 0), and
    there is no sleep state. The moment the net acceleration along a contact normal points
    outward, the ball separates in that same substep.
  - Contacts up to 50 µm away count as touching, with a speculative velocity limit. Resting is
    exact: zero drift and zero velocity over 10 s.
- **Rolling resistance** is a bounded impulse on the rolling motion (effective mass 7/5 m)
  that can stop the ball but never reverse it. It also holds the ball still on slopes up to
  atan(c), about 0.23° with the default c = 0.004. That hold is what lets sensor noise leave the
  ball still (tested with noisy gravity and linear acceleration). From 0.15 m/s the ball rolls to
  rest in a few seconds.
- **Orientation:** the quaternion is integrated each substep from the world-space angular
  velocity, then renormalised.
- Internal state is double precision; the API uses float.

## Tilt input model

The input is the raw `gravity` and `linear_accel`, already rotated into the contract frame.

1. **Filter:** a One-Euro filter on the gravity vector. It uses one shared cutoff, so the
   direction stays coherent, and an exact exponential coefficient, so behaviour does not depend
   on the frame rate. At rest the cutoff is 1.5 Hz. During fast tilts it rises by 0.5 Hz per
   m/s³ of change, so a quick tilt reacts in about 30 ms.
2. **Tare:** the first valid sample, or `recalibrate()`, defines the level pose as a pitch
   (rotation about the device x axis, which is how a phone is held) and then a roll about the
   device's own y axis. The effective tilt is the pitch and roll relative to that pose. Rolling
   the device 5° from a 40° holding pose therefore reads as 5°, the same as pitching it 5°
   (tested). A shortest-arc tare would read only 3.8° there, because left-right tilts would be
   cos(40°) less sensitive than forward-back ones. Near vertical (pitch > ~72°) roll cannot be
   observed from gravity, so its weight fades to zero.
3. **True gravity:** if the tare pose is within `flat_threshold_deg` (8°) of flat and
   `true_gravity_when_flat` is set, the tare is skipped and real gravity is used. If the device
   is then held tilted more than 30° for 2 s, the model re-tares at that pose, so picking up a
   phone that started on a table still works.
4. **Saturation:** effective tilt = t / (1 + (t/18°)^4)^(1/4). Small tilts pass through almost
   unchanged (2° gives 1.99°, 10° gives 9.77°) and the curve bends smoothly toward 18° (30° gives
   17.46°, 60° gives 17.96°). The azimuth is kept, and the magnitude is always `gravity` ×
   `gravity_scale`.
5. **Re-centre:** while the ball has rested for 0.5 s (speed < 4 mm/s on a surface) and the
   effective tilt is below 6°, the tare moves toward the current pose with a 10 s time constant.
6. **Pseudo-force (jolts):** −`linear_accel` × `accel_gain`, applied in the device frame.
   - It is **not low-passed** by default (`accel_cutoff_hz` = 0). A hand jolt lasts 20 to 60 ms,
     and a filter below about 30 Hz smears it. While the ball is still on the surface, the part
     of a smeared pulse below 1 g is absorbed by the contact and lost. Before this change, a
     25 Hz filter cost about 25% of the hop height.
   - Dead zone: magnitudes below 0.25 m/s² are ignored. From 0.25 to 0.5 m/s² it ramps up, and
     above 0.5 m/s² it passes at full strength.
   - Clamped to 3 g and multiplied by `gravity_scale`.
   - Each frame's input acts for exactly that frame's dt: the first substep of a frame blends the
     previous and new input by time. So a pulse keeps its full impulse at any frame rate.
   - Effects: a sideways flick makes the ball lag. A snap away from the viewer along device −z
     (or the stop at the end of a jerk toward the viewer) of more than 1 g throws the ball off
     the deck in a ballistic arc. A jerk toward the viewer only presses it down (tested).

## Tuning constants (`marble::Tuning`, defaults)

| Field | Default | Effect |
|---|---|---|
| `gravity` | 9.81 | m/s², magnitude of the effective gravity |
| `gravity_scale` | 1.0 | Overall pace. Scales gravity and the pseudo-force. |
| `tilt_saturation_deg` | 18 | Asymptotic maximum effective tilt |
| `tilt_saturation_sharpness` | 4 | Knee of the saturation curve. Higher = more linear, then a harder stop. |
| `true_gravity_when_flat` | true | Use real gravity, with no tare, when the tare pose is near flat |
| `flat_threshold_deg` | 8 | What counts as "near flat" |
| `true_gravity_exit_deg`, `true_gravity_exit_s` | 30, 2 | Leave true-gravity mode (re-tare) after holding a tilt this steep for this long |
| `recentre_tau_s` | 10 | Time constant of the tare re-centre |
| `recentre_max_tilt_deg` | 6 | Re-centre only below this effective tilt |
| `retare_tilt_deg`, `retare_s` | 25, 2 | In tared mode, holding a tilt this far from the level pose (past saturation, where more tilt changes nothing) for this long takes the held pose as level. Covers a game started at a steep pose and then laid flat |
| `steady_retare_deg`, `steady_window_deg`, `steady_retare_s` | 12, 3, 1.5 | In either mode, a pose more than 12 degrees from level that is held still (within 3 degrees) for 1.5 s becomes the level pose. Covers a flat start followed by picking the device up. Steering tilts stay below this or keep moving |
| `rest_speed`, `rest_time_s` | 0.004, 0.5 | What counts as "the ball rests" for the re-centre |
| `filter_min_cutoff_hz`, `filter_beta`, `filter_dcutoff_hz` | 1.5, 0.5, 1.0 | One-Euro gravity filter |
| `accel_gain` | 1.0 | **Jolt gain.** 1.0 is real physics; above 1 exaggerates hops and skids. The hop height grows faster than the gain (see below). |
| `accel_deadzone` | 0.25 | m/s². \|linear_accel\| below this is ignored; above twice this it passes at full strength. |
| `accel_clamp_g` | 3 | Pseudo-force clamp, in g |
| `accel_cutoff_hz` | 0 | Optional low-pass on `linear_accel`; 0 = off. Leave it off. |
| `ball_density` | 7800 | kg/m³; with the radius it sets the mass (3.0 g) |
| `friction` | 0.35 | Coulomb coefficient. The ball rolls without slipping on slopes up to atan(3.5μ). |
| `rolling_resistance` | 0.004 | Stops the ball on a level deck; holds it on slopes up to about 0.23° |
| `spin_resistance` | 0.002 | m; damps spin about the contact normal |
| `restitution_walnut` / `_oak` / `_brass` / `_brass_floor` / `_lid` | 0.30 / 0.40 / 0.45 / 0.30 / 0.40 | Bounce per material. The frame uses brass, the implied floor uses brass_floor. |
| `restitution_threshold` | 0.06 | m/s (+ a·dt); slower impacts do not bounce (no buzz) |
| `hit_event_min_speed` | 0.03 | m/s; slower impacts send no hit event |
| `roll_tick_distance` | 0.003 | m rolled per `RollTick` |
| `land_min_rise` | 0.002 | m; a hop whose centre rose at least this much ends in `Land` |
| `max_frame_dt` | 0.1 | s; clamp on the `step()` dt |

## Lift pads (optional `lifts`, added 2026-12-13)

API additions (all appended; nothing existing moved):
- `struct Lift { std::string id; Vec2 pos; float radius; Vec2 to; float to_z; int to_solid; }`. `to_z`
  and `to_solid` are the deck top under `to`, resolved by `load_level`.
- `Level::lifts()`.
- `EventType::LiftLaunch`, at the end of the enum.
- `Tuning` fields:

  | Field | Default | Effect |
  |---|---|---|
  | `lift_trigger_g` | 0.8 | Board-normal \|linear_accel.z\| that fires a pad, in g |
  | `lift_lid_margin` | 0.001 | Apex of the ball's centre ≤ `lid_z` − ball diameter − this |
  | `lift_clearance` | 0.001 | Load check: the arc keeps this clear of hole rims and walls |
  | `lift_landing_margin` | 0.002 | Load check: `to` is at least r + this from a hole or deck edge |
  | `lift_max_speed` | 0.15 | m/s; the ball must be nearly at rest on the pad |

- `Sim` accessors: `lift_armed(i)`, `lift_in_flight()`.

**Trigger.** All of these must hold:
- The ball is supported on the floor (centre within 1 mm of `floor_z` + r) with its centre inside
  the pad disc.
- It moves at ≤ `lift_max_speed`.
- \|`linear_accel.z`\| ≥ `lift_trigger_g` × g, in either direction: a snap away or a thump toward
  the viewer. The raw input is used, before the dead zone and gain.

**Launch.** The velocity is replaced directly, so the 3 g pseudo-force clamp does not limit it.
From the ball's actual position p0 to p1 = (`to`, `to_z` + r), with apex z_a = `lid_z` − 2r −
`lift_lid_margin`:

  v_z = √(2g(z_a − z0)),  T = v_z/g + √(2(z_a − z1)/g),  v_xy = (p1 − p0)_xy / T

Here g = `gravity` × `gravity_scale` along −z, which is 9.81 by default. With the shipped geometry
(lid 25 mm, floor −20 mm, r 4.5 mm, deck top −0.5 mm), the apex of the centre is 15 mm and the
ball's top peaks at 19.5 mm, 5.5 mm under the lid. A launch 40 mm across goes at about 0.84 m/s.

**During the flight** (launch to the next supporting contact), the jolt pseudo-force is
ignored, so the rest of the jolt cannot add to the launch. Tilted gravity still acts: a 10° tilt
moves the landing point by about 13 mm (tested; it still lands on the deck in a level with room).

**Re-arm.** A pad disarms when it fires, and re-arms whenever the ball is not resting on it,
which is true as soon as the ball is airborne. A long jolt therefore fires once (tested with
100 ms), and a ball that comes back to the pad can fire again.

**Validation in `load_level`.** It uses the `Tuning{}` defaults; arc geometry does not depend
on g. A failure names the pad, e.g. `level.lifts[0] ("big"): the arc from the pad edge passes
within 0.94 mm of solid "deck0" at (0.0149, 0, -0.0063); it needs 1 mm ...`. The checks:
- id unique and non-empty; radius in (0, 0.05) m; `pos` and `to` are finite `[x, y]`.
- A ball resting anywhere on the pad (centre and 8 points on the pad's edge) fits in the frame
  and touches no solid.
- `to` lies on top of a solid. The highest such top under the lid is chosen, and every point at
  r + 2 mm around `to` is on a solid with that same top, so seams between abutting decks are
  fine. A ball at `to` overlaps nothing.
- The apex is above the landing height (otherwise: "the lid is too low").
- The arc from the pad centre and from each of the 8 edge points, sampled 400 times, stays in
  the frame and keeps `lift_clearance` from every solid. The one exception is the final descent
  onto the top face of the landing deck.

**Detent (added 2026-12-13).** Each pad sits in a capture zone that behaves like a shallow dimple in
the floor, so a slow ball parks on the pad. The FIRE rule is unchanged (centre inside the pad
`radius`), so the arc and the load-time checks do not change.
- **Zone radius:** the JSON `capture_radius` if given (optional, in (0, 0.05) m), else
  `lift_capture_radius` (6 mm). It is clamped to at least the pad radius and at most (distance from
  the pad centre to the nearest floor-layer solid + ball radius). A ball on the far side of a wall
  is always farther than that, so the dimple never pulls through a wall. The result is
  `Lift::capture_radius`, which was appended to the struct.
- **When it acts:** only while the ball is supported on the floor and no lift flight is under way.
- **Centring:** a(ρ) = `lift_detent_accel` × sin(πρ/R) toward the pad centre. It is zero at the
  centre and at the zone's edge, and peaks halfway. A = 0.7 m/s² holds the ball against tilts up to
  asin(A/g) = 4.1°. At 3° the ball settles 1.57 mm off centre, which is still on a 2 mm pad.
- **Damping:** extra rolling damping on the rolling motion, inside the zone only.
  - Deceleration = c·min(u, u_cap)·min(1, u/u_knee), with c = 20/s, u_knee = 0.05 m/s and
    u_cap = 0.10 m/s.
  - It fades quadratically near rest, so it never holds the ball statically and a 6° tilt still
    rolls it out.
  - It is capped above 0.1 m/s, so fast balls pass through.
  - These values come from a parameter sweep over the four shipped pads.
- **Results on the shipped pads** (scratch sweep, 7155 runs):

  | Entry speed at the zone edge | Level, or 3° downhill | 3° across the path | 3° uphill |
  |---|---|---|---|
  | ≥ 0.06 m/s | 100% | 100% | 100% |
  | 0.03 m/s | 100% | 68% | 0.5% |

  Without the detent, 81 of 5160 runs park (level, downhill and across combined).
- **Release:** a 6° tilt rolls the ball out of the zone within 356 ms. On three pads, one direction
  meets a floor wall inside the zone; the ball stops against it, off the pad (so it cannot fire),
  and returns when the board is levelled.
- **Hand tremor:** a 2° ± 1° wobble at 4 Hz plus sensor noise moves the ball at most 1.58 mm from
  the pad centre.
- **Fast crossings:** a ball rolling at 0.4 m/s is deflected at most 0.3 mm and leaves at about
  0.2 m/s; it is never captured.

  | Tuning | Default |
  |---|---|
  | `lift_capture_radius` | 0.006 m |
  | `lift_detent_accel` | 0.7 m/s² |
  | `lift_detent_damping` | 20 /s |
  | `lift_detent_knee_speed` | 0.05 m/s |
  | `lift_detent_cap_speed` | 0.10 m/s |

**Off-pad behaviour is unchanged.** A level without `lifts` runs exactly as before. With `lifts`
present, an off-pad trajectory matches the same level without the key bit for bit (host test).
A run against a frozen copy of the pre-change library also matched bit for bit.

## Jolts: what real physics gives

In the device frame the ball feels −(device acceleration). If a snap of A g along device −z
lasts T seconds, with A > 1 and the tared gravity of 1 g pointing into the screen, the ball
rises by:

  rise = (A − 1) g T² / 2  +  ((A − 1) g T)² / (2 g)  =  A (A − 1) g T² / 2

| Jolt | Rise of the ball's centre |
|---|---|
| 0.9 g, any duration | 0 (it cannot overcome 1 g) |
| 1.5 g × 40 ms | 5.9 mm |
| 2 g × 20 ms | 3.9 mm |
| **2 g × 40 ms** | **15.7 mm** (the sim gives 15.4 mm from 1 kHz input and 15.0 mm from 60 Hz frame averages) |
| 2 g × 60 ms | 35 mm |
| 3 g × 40 ms (the clamp) | 47 mm |

So a real hand jolt makes a hop larger than the ball (9 mm across). It is not subtle, as long
as the lid leaves room and the app delivers the jolt unfiltered. A lid at +10 mm leaves only
1.5 mm above a ball on the upper deck, which caps every hop at 1.5 mm; that was the main reason
no hop was visible. With the lid at 25 mm, the ball on the upper deck has 16.5 mm of room, so a
2 g × 40 ms snap just fits and a harder one hits the lid (`LidHit`, then a bounce down and
`Land`). Under `accel_gain` = k, a pulse of A g acts like k·A g, so the rise is
kA(kA − 1) g T²/2. A gain of 1.25 turns the 2 g × 40 ms hop into 29 mm, so small gains go a long
way.

The "1 g" here is the *virtual* level box's gravity (the tare makes the holding pose read as
flat). A real box held at 40° would only feel g·cos 40° = 0.77 g into its floor and would hop
somewhat higher. I kept the virtual box consistent rather than mixing the two frames.

A sideways snap of more than 3.5 μ g (1.2 g with μ = 0.35) exceeds friction. The ball skids,
then kinetic friction spins it up. It settles into rolling at (5v + 2rω)/7, which conserves
angular momentum about the contact point (tested: 2 g × 40 ms → 0.64 m/s skidding, rolling
after 25 ms at 0.55 m/s).

## How I read the contract

1. **The tare is pitch and roll, not shortest-arc.** The contract says only "tare at the
   holding pose"; the reason is item 2 of the tilt model above.
2. **The re-centre runs only below 6° of effective tilt.** The contract says to re-centre only
   while the ball rests. A ball held deliberately against a wall at 10° is also resting, and
   re-centring then would undo the player's tilt. So drift correction applies only to small
   tilts.
3. **True gravity is chosen once, at tare time.** It is used when the first pose, or a
   recalibrate pose, is within 8° of flat. It ends with an automatic re-tare once the device is
   held tilted more than 30° for 2 s.
4. **The pseudo-force is in the device frame**, not rotated by the tare: the box is rigid with
   the device, so a physical flick acts along the device axes. It is scaled by `gravity_scale`.
5. **Drop also covers rolling off a deck's edge** (`id` = -1), not only holes. `Land` also ends a
   hop that rose at least 2 mm. `Land` replaces `FloorHit` for that one impact, so the app does
   not play two sounds.
6. **Effective gravity has a constant magnitude.** The measured |g| is ignored and only its
   direction is used, so the game speed does not depend on sensor calibration.
7. **The underside of a deck is a `WallHit`.** `LidHit` is only the glass lid.
8. **Lift pads, where I read the contract differently:**
   - The jolt pseudo-force is ignored for the whole flight, not just one step. A jolt lasts 20 to
     60 ms, which spans several steps.
   - The trigger takes either sign of the board-normal jolt.
   - The launch uses `gravity` × `gravity_scale`, not a fixed 9.81.
   - "Rests on the pad" is read as speed ≤ 0.15 m/s.
   - The apex is read as the ball's *centre* ≤ `lid_z` − diameter − 1 mm.
9. **Level fields are partly optional.** `exit`, `gems`, `holes`, `solids` and `name` may be
   missing (`has_exit()` tells), and unknown keys are ignored.

## What the app must know

- Pass raw sensor values every frame, already rotated into the contract frame. On Android:
  - `TYPE_GRAVITY` (or a low-passed accelerometer) for `gravity`.
  - `TYPE_LINEAR_ACCELERATION` for `linear_accel`; pass zeros if it is unavailable.
  - Sensor axes for landscape need a remap. Android device axes are portrait-based; the contract
    frame is landscape, with +x right, +y up and +z out of the screen.
- **`linear_accel` must reach core unfiltered and with its full impulse.**
  - Register `TYPE_LINEAR_ACCELERATION` at `SENSOR_DELAY_GAME` or faster.
  - Do not low-pass it.
  - Do not pass only the latest sample. At 60 Hz, a 40 ms pulse sampled once per frame reads as
    33 or 50 ms (±25% in speed, more in height).
  - Either pass the **mean of all samples received since the last frame** with that frame's dt,
    or, better, call `step()` once per sensor sample with the time since the previous sample, then
    render. Both preserve the impulse.
  - Its sign is the device's real acceleration (pushing the phone toward the viewer gives +z), so
    rotate it to landscape but **do not negate it**.
  - If a phone's fused linear acceleration is laggy or smoothed, compute it as raw
    `TYPE_ACCELEROMETER` minus `TYPE_GRAVITY`, both in Android's convention, then rotate the
    result to landscape.
- **The lid needs headroom for hops.** `lid_z` about 25 mm gives 16.5 mm above a ball on the
  upper deck. Nothing in core assumes a particular lid height.
- Android's accelerometer reports +9.81 along the axis pointing *up*. The contract's `gravity`
  points *down*: flat and screen-up is `{0, 0, -9.81}`. **Negate** the reading if you take it
  from `TYPE_ACCELEROMETER` or `TYPE_GRAVITY`.
- The first `step()` with a valid gravity sample sets the tare automatically. Call
  `recalibrate(current_gravity)` for a "re-centre" button or after a long pause. If the sensor
  is unavailable, pass `{0,0,-9.81}`.
- Draw with `ball_center()` and `ball_rotation()` after `step()`. Drain `poll_events()` every
  frame.
- A level change means constructing a new `Sim`. `reset()` restarts the same level and keeps the
  player's tare.
- Cost: host timing is about 0.7 µs per substep, or about 6 µs per 60 Hz frame, on the contract
  example level. The phone has not been measured.

## Not done / not verified

- Not run on a device. Feel constants (saturation, filter, rolling resistance, restitution) are
  first estimates, checked in host tests and not by a person holding a phone.
- `recalibrate()` is not automatic on screen rotation. The level is landscape-only, and the app
  owns orientation.
- No bounce off the lid during a pull-away other than ordinary restitution, and no sound
  material per contact beyond the solid index in `Event::id`. The app looks up
  `level.solids()[id].material` to choose a sound.
