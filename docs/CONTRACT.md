# DisplayXR Marble: shared contract

Three workstreams build this repo in parallel. This file is what they agree on.
If you must change it, change this file and say so in your final report.

## The game
A two-deck tilt labyrinth for DisplayXR on Android (phone and tablet). A chrome ball
rolls in a brass-framed box that sits behind the screen. The phone's real gravity
moves the ball. Head tracking supplies the look-around; the box is rigid with the device.

- Upper deck: walnut, just behind the glass. The ball on it sits slightly in front of the screen.
- Lower deck: brass floor about 20 mm behind the glass. Falling through a hole is a route.
- Walls: smoked oak. Frame: brushed brass, flush with the glass.
- Gems to collect (some hidden under overhangs, found by leaning the head), then an exit.

## Coordinates and units
- Metres, real physical scale (1:1 with the panel).
- Origin at the centre of the screen. +x right, +y up (on the screen), +z out of the
  screen toward the viewer. The glass is z = 0. Behind the glass is negative z.
- The level is authored for landscape. Interior size is given by the level; the app
  scales the whole level uniformly to fit the device's physical panel.

## Ownership (do not write outside your own directories)
| Directory | Owner | Contents |
|---|---|---|
| `core/` | core agent | Pure C++17, no Android, no Vulkan: level loading, physics, tilt input model, game state. Host unit tests. |
| `android/`, `openxr_includes/`, Gradle files, `scripts/`, top-level build files, `CLAUDE.md`, `README.md` | app agent | The Android Vulkan app and renderer. Links `core/` as a static library. |
| `levels/`, `assets/`, `tools/` | asset agent | Level JSON files, Blender scripts, exported meshes, textures, environment maps. |
| `docs/` | each agent adds its own file; nobody edits another agent's file | |

Nobody runs `git add`, `git commit` or `git push`. The supervising session commits.

## Level format: `levels/<name>.json`
```json
{
  "name": "First Drop",
  "interior": { "width": 0.150, "height": 0.068 },
  "floor_z": -0.020,
  "lid_z": 0.010,
  "ball": { "radius": 0.0045, "start": [-0.014, -0.005, -0.0005] },
  "solids": [
    { "id": "deck0", "kind": "deck", "material": "walnut",
      "min": [-0.075, -0.034, -0.0045], "max": [0.075, 0.034, -0.0005] },
    { "id": "uw0", "kind": "wall", "material": "oak",
      "min": [-0.0615, -0.010, -0.0005], "max": [-0.0585, 0.020, 0.0045] }
  ],
  "holes": [
    { "solid": "deck0", "shape": "circle", "center": [-0.042, 0.012], "radius": 0.0062 },
    { "solid": "deck0", "shape": "rect", "min": [-0.025, 0.010], "max": [0.009, 0.030] }
  ],
  "gems": [ { "id": "g0", "pos": [0.030, 0.002, -0.0165], "radius": 0.003 } ],
  "exit": { "pos": [0.060, -0.020, -0.020], "radius": 0.006 }
}
```
- `solids` are axis-aligned boxes. `kind` is `deck`, `wall`, `floor` or `frame`.
  `material` is one of `walnut`, `oak`, `brass`, `brass_floor`.
- `holes` cut vertically (along z) through the named solid. `circle` or `rect`.
- The outer frame and the lower floor are implied by `interior`, `floor_z` and `lid_z`:
  walls at x = ±width/2 and y = ±height/2, a floor at `floor_z`, a transparent lid at `lid_z`.
- `ball.start` is the position of the ball's lowest point (its contact point).
- All arrays are `[x, y, z]` or `[x, y]` in metres.

### Lift pads (added 2026-12-13, optional key `lifts`)
```jsonc
"lifts": [
  { "id": "lift0", "pos": [0.020, 0.010], "radius": 0.007, "to": [0.046, 0.010] }
]
```
- A lift pad is a disc on the lower floor (`floor_z`) at `pos`, directly under a hole in the upper deck.
  `to` is a point on top of a deck solid where the ball must land.
- Trigger: the ball rests on the floor with its centre inside the pad, and the board-normal part of
  `Input::linear_accel` (a jolt or a thump) exceeds a tuning threshold (default 0.8 g). An ordinary jolt off
  the pad behaves as before.
- Effect: the core replaces the ball's velocity with a ballistic launch computed for nominal gravity
  (9.81 m/s² along -z) so that the ball rises through the hole, peaks below `lid_z` minus the ball diameter
  and a 1 mm margin, and comes down on the deck at `to`. Tilt during flight may move the landing point a
  little; that is accepted. The ordinary jolt pseudo-force is ignored for the whole flight, until the ball lands, so the two do not add.
  "Peaks below `lid_z` minus the ball diameter" is about the ball's centre (top 5.5 mm under the lid).
  The path drifts toward `to` while it rises through the deck, and the ball may start anywhere on the pad, so
  the hole must clear the whole pad swept along that drift plus ball radius + 1 mm; `load_level` is the
  authority (it tests the arc from the pad centre and 8 edge points).
- A pad re-arms once the ball has left it.
- Event: `EventType::LiftLaunch`, `id` = index into the level's lifts, `pos` = pad centre, `impulse` =
  launch speed. `Level` exposes the lifts so the app can draw them.
- `tools/check_level.py` must verify, for every pad: it lies on the floor inside the interior and clear of
  walls; a hole lies above it with at least ball radius + 1 mm clearance around the vertical path; `to` is on
  a deck top at least ball radius + 2 mm from any hole or edge; the arc clears the hole rim and stays under
  the lid.

## `core/` public API (header `core/include/marble/marble.h`)
```cpp
namespace marble {
struct Vec3 { float x, y, z; };
struct Quat { float x, y, z, w; };

struct Level;                                   // opaque outside core, plus accessors for rendering
bool load_level(const char *json, size_t len, Level &out, std::string &err);

struct Input {
    Vec3 gravity;        // m/s^2 in the contract frame above (device at rest, flat, screen up: {0,0,-9.81})
    Vec3 linear_accel;   // m/s^2, same frame, device acceleration without gravity
};

enum class EventType { WallHit, FloorHit, LidHit, Drop, Land, GemCollected, ExitReached, RollTick };
struct Event { EventType type; Vec3 pos; float impulse; int id; };

class Sim {
public:
    explicit Sim(const Level &level);
    void reset();
    void step(const Input &in, float dt_seconds);      // any dt; steps internally at a fixed 480 Hz
    Vec3 ball_center() const;                           // interpolated for rendering
    Quat ball_rotation() const;
    Vec3 ball_velocity() const;
    bool on_surface() const;
    size_t poll_events(Event *out, size_t max);         // drained by the app for sound and haptics
    void recalibrate(const Vec3 &gravity_now);          // take the current pose as "level"
};
}
```
The tilt model (tare at the holding pose, saturation near 18 degrees, slow re-centre while
the ball rests, linear acceleration as a pseudo-force clamped to 3 g) lives inside `core/`,
so the app passes raw sensor values already rotated into the contract frame.

The app renders the level from accessors on `Level` (list of solids, holes, gems, exit,
interior, floor and lid heights), so a grey-box render needs no exported mesh.

## Assets the app may load (asset agent produces, app agent consumes when present)
- `assets/env/studio.hdr`: equirectangular HDR environment, 1024x512, warm soft interior.
- `assets/textures/<material>_{albedo,normal,orm}.png`: 1024 px for walnut, oak, brass_floor; 512 px for brass.
  `orm` is occlusion (R), roughness (G), metallic (B).
- `assets/textures/ball_scuff.png`: 512 px roughness and scuff map for the ball.
- `assets/meshes/<level>.glb`: optional beauty mesh of the level, same coordinates, with a second
  UV set and `assets/lightmaps/<level>.png` (RGBM baked diffuse light).
The app must run with none of these present (flat colours and a procedural environment).
