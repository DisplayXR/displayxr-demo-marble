// DisplayXR Marble core: level loading, ball physics, tilt input model, game state.
// Pure C++17, standard library only. See docs/CONTRACT.md and docs/core.md.
//
// Frame: metres, origin at the screen centre, +x right, +y up (on the screen),
// +z out of the screen toward the viewer. The glass is z = 0; the box is at z < 0.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace marble {

struct Vec3 { float x, y, z; };
struct Quat { float x, y, z, w; };      // unit quaternion, rotates ball-local to world
struct Vec2 { float x, y; };

// ---------------------------------------------------------------------------
// Level
// ---------------------------------------------------------------------------
enum class SolidKind { Deck, Wall, Floor, Frame };
enum class Material { Walnut, Oak, Brass, BrassFloor };
enum class HoleShape { Circle, Rect };

struct Solid {
    std::string id;
    SolidKind kind;
    Material material;
    Vec3 min, max;            // axis-aligned box
};

struct Hole {
    int solid;                // index into Level::solids()
    HoleShape shape;
    Vec2 center;              // Circle: centre
    float radius;             // Circle: radius
    Vec2 min, max;            // Rect: extent (for Circle: the circle's bounding square)
};

struct Gem {
    std::string id;
    Vec3 pos;                 // gem centre
    float radius;
};

struct Exit {
    Vec3 pos;                 // centre of the exit disc (usually on a floor)
    float radius;
};

// Lift pad (optional `lifts` in the level): a disc on the lower floor under a hole. A board-normal
// jolt while the ball rests on it launches the ball on a ballistic arc that lands on a deck at `to`.
struct Lift {
    std::string id;
    Vec2 pos;                 // pad centre on the floor (z = Level::floor_z())
    float radius;             // the ball's centre must be within this distance of `pos`
    Vec2 to;                  // landing point (x, y) on a deck top
    float to_z;               // z of that deck top (resolved by load_level)
    int to_solid;             // index into Level::solids() of the landing solid
    float capture_radius;     // detent zone radius on the floor (resolved: JSON `capture_radius` or
                              // Tuning::lift_capture_radius, clamped so it cannot reach past a floor wall)
};

const char *to_string(SolidKind k);   // "deck", "wall", "floor", "frame"
const char *to_string(Material m);    // "walnut", "oak", "brass", "brass_floor"

// Loaded, validated level. Default-constructed = empty (not loadable into a Sim).
class Level {
public:
    const std::string &name() const { return name_; }
    float interior_width() const { return width_; }
    float interior_height() const { return height_; }
    float floor_z() const { return floor_z_; }
    float lid_z() const { return lid_z_; }
    float ball_radius() const { return ball_radius_; }
    Vec3 ball_start() const { return ball_start_; }        // the ball's LOWEST point (contact point)
    Vec3 ball_start_center() const { return {ball_start_.x, ball_start_.y, ball_start_.z + ball_radius_}; }
    const std::vector<Solid> &solids() const { return solids_; }
    const std::vector<Hole> &holes() const { return holes_; }
    const std::vector<Gem> &gems() const { return gems_; }
    const Exit &exit() const { return exit_; }
    const std::vector<Lift> &lifts() const { return lifts_; }
    bool has_exit() const { return has_exit_; }
    bool valid() const { return valid_; }

private:
    friend bool load_level(const char *json, size_t len, Level &out, std::string &err);
    std::string name_;
    float width_ = 0, height_ = 0, floor_z_ = 0, lid_z_ = 0, ball_radius_ = 0;
    Vec3 ball_start_{0, 0, 0};
    std::vector<Solid> solids_;
    std::vector<Hole> holes_;
    std::vector<Gem> gems_;
    Exit exit_{{0, 0, 0}, 0};
    bool has_exit_ = false;
    bool valid_ = false;
    std::vector<Lift> lifts_;
};

// Parses and validates a level JSON document. On failure returns false, leaves `out`
// untouched and puts a human-readable message in `err` (with line:column for syntax errors).
bool load_level(const char *json, size_t len, Level &out, std::string &err);

// Serialises a level back to JSON (round-trips through load_level).
std::string save_level(const Level &level);

// ---------------------------------------------------------------------------
// Input, events, tuning
// ---------------------------------------------------------------------------
struct Input {
    Vec3 gravity;        // m/s^2 in the contract frame (device at rest, flat, screen up: {0,0,-9.81})
    Vec3 linear_accel;   // m/s^2, same frame, device acceleration without gravity
};

enum class EventType { WallHit, FloorHit, LidHit, Drop, Land, GemCollected, ExitReached, RollTick, LiftLaunch };

// Event::id meaning per type:
//   WallHit / FloorHit / LidHit / Land / RollTick: index into Level::solids() of the surface,
//       or kIdFrameWall / kIdFloor / kIdLid for the implied frame walls, lower floor and lid.
//   Drop: index into Level::holes(), or -1 if the ball rolled off a deck's edge rather than a hole.
//   GemCollected: index into Level::gems().   ExitReached: 0.   LiftLaunch: index into Level::lifts().
// Classification: LidHit = the lid; FloorHit = an up-facing surface (normal z > 0.7); WallHit =
//   everything else (walls, frame, hole walls, a deck's underside). The first impact on an
//   up-facing surface after a Drop is reported as Land INSTEAD of FloorHit.
// Event::impulse: hits and Land = normal impulse in N*s (ball mass ~3 g, so a hard hit is ~0.005);
//   RollTick = current speed in m/s; Drop / GemCollected / ExitReached = ball speed in m/s;
//   LiftLaunch = launch speed in m/s.
// Event::pos: contact point for hits and Land; pad centre (on the floor) for LiftLaunch; ball centre otherwise.
struct Event { EventType type; Vec3 pos; float impulse; int id; };

constexpr int kIdFrameWall = -1;
constexpr int kIdFloor = -2;
constexpr int kIdLid = -3;

constexpr float kStepHz = 480.0f;     // fixed internal physics rate

// Every tunable constant. Defaults are the shipped feel. See docs/core.md.
struct Tuning {
    // gravity
    float gravity = 9.81f;               // m/s^2, magnitude of the effective gravity
    float gravity_scale = 1.0f;          // multiplies `gravity` (1.0 = real scale)

    // tilt model
    float tilt_saturation_deg = 18.0f;   // effective tilt approaches this asymptotically
    float tilt_saturation_sharpness = 4.0f; // n in  t / (1 + (t/sat)^n)^(1/n): higher = more linear, harder knee
    bool  true_gravity_when_flat = true; // if the first pose is near flat, use real gravity, no tare
    float flat_threshold_deg = 8.0f;     // "near flat" for the above
    float true_gravity_exit_deg = 30.0f; // in true-gravity mode, a raw tilt above this...
    float true_gravity_exit_s = 2.0f;    // ...held this long re-tares at the new pose
    float recentre_tau_s = 10.0f;        // time constant of the slow tare re-centre
    float recentre_max_tilt_deg = 6.0f;  // re-centre only while effective tilt is below this
    float retare_tilt_deg = 25.0f;       // tared mode: a tilt from the level pose above this (past saturation)...
    float retare_s = 2.0f;               // ...held this long takes the current pose as level (0 = never)
    float steady_retare_deg = 12.0f;     // a pose this far from level, in either mode...
    float steady_window_deg = 3.0f;      // ...held still within this angle...
    float steady_retare_s = 1.5f;        // ...for this long becomes the level pose (0 = never)
    float rest_speed = 0.004f;           // m/s: ball counts as resting below this speed...
    float rest_time_s = 0.5f;            // ...on a surface for this long

    // gravity low-pass (One-Euro filter; one shared cutoff for x, y, z)
    float filter_min_cutoff_hz = 1.5f;
    float filter_beta = 0.5f;            // cutoff grows by beta * |d gravity/dt| (m/s^3)
    float filter_dcutoff_hz = 1.0f;

    // linear acceleration pseudo-force
    float accel_gain = 1.0f;             // JOLT GAIN: 1.0 = real physics; >1 exaggerates hops and skids
    float accel_deadzone = 0.25f;        // m/s^2: |accel| below this is ignored; above 2x it passes at full strength
    float accel_clamp_g = 3.0f;          // magnitude clamp, in units of `gravity`
    float accel_cutoff_hz = 0.0f;        // optional low-pass on linear_accel; 0 = off (a jolt lasts 20-60 ms:
                                         // any cutoff below ~30 Hz erases part of it)

    // ball and contact
    float ball_density = 7800.0f;        // kg/m^3 (chrome steel)
    float friction = 0.35f;              // Coulomb coefficient at the contact
    float rolling_resistance = 0.004f;   // dimensionless; resisting torque = c * r * N
    float spin_resistance = 0.002f;      // m; torque about the contact normal = k * N
    float restitution_walnut = 0.30f;
    float restitution_oak = 0.40f;
    float restitution_brass = 0.45f;     // also the implied frame walls
    float restitution_brass_floor = 0.30f; // also the implied lower floor
    float restitution_lid = 0.40f;
    float restitution_threshold = 0.06f; // m/s (+ a*dt): slower impacts do not bounce (no buzz)
    float hit_event_min_speed = 0.03f;   // m/s: slower impacts emit no hit event
    float roll_tick_distance = 0.003f;   // m rolled per RollTick
    float land_min_rise = 0.002f;        // m: a flight that rose at least this high ends in Land, not FloorHit

    // lift pads (appended 2026-12-13). load_level validates arcs with these DEFAULTS.
    float lift_trigger_g = 0.8f;         // |board-normal linear_accel| that fires a pad, in units of `gravity`
    float lift_lid_margin = 0.001f;      // m: arc apex (ball centre) <= lid_z - ball diameter - this
    float lift_clearance = 0.001f;       // m: the arc keeps this clear of hole rims and walls (load check)
    float lift_landing_margin = 0.002f;  // m: `to` is at least ball radius + this from a hole or edge (load check)
    float lift_max_speed = 0.15f;        // m/s: the ball must be (nearly) at rest on the pad
    // lift-pad detent (appended): a shallow dimple around each pad so a slow ball parks on it
    float lift_capture_radius = 0.006f;  // m: default detent radius (per-lift JSON `capture_radius` overrides)
    float lift_detent_accel = 0.7f;      // m/s^2: peak centring accel, a(rho) = A sin(pi rho / R_capture); holds up to asin(A/g) = 4.1 deg
    float lift_detent_damping = 20.0f;   // 1/s: extra rolling damping inside the capture zone
    float lift_detent_knee_speed = 0.05f; // m/s: below this the damping fades (quadratic), so it never holds statically
    float lift_detent_cap_speed = 0.10f; // m/s: above this the damping stops growing, so fast balls pass through
    float max_frame_dt = 0.1f;           // s: step() clamps larger dt (no spiral of death)
};

// ---------------------------------------------------------------------------
// Simulation
// ---------------------------------------------------------------------------
class Sim {
public:
    explicit Sim(const Level &level);   // copies the level
    void reset();                       // ball back to start, gems uncollected, tare kept
    void step(const Input &in, float dt_seconds);      // any dt; steps internally at a fixed 480 Hz
    Vec3 ball_center() const;                           // interpolated for rendering
    Quat ball_rotation() const;                         // interpolated for rendering
    Vec3 ball_velocity() const;
    bool on_surface() const;
    size_t poll_events(Event *out, size_t max);         // drained by the app for sound and haptics
    void recalibrate(const Vec3 &gravity_now);          // take the current pose as "level"

    // --- additions beyond the contract (read-only state + tuning) ---
    const Level &level() const { return level_; }
    void set_tuning(const Tuning &t);
    const Tuning &tuning() const { return tuning_; }
    bool gem_collected(size_t gem_index) const;
    size_t gems_collected() const;
    bool all_gems_collected() const;
    bool exit_reached() const { return exit_reached_; }
    float ball_radius() const { return level_.ball_radius(); }
    float ball_mass() const { return float(mass_); }
    Vec3 ball_angular_velocity() const { return {float(cur_.w[0]), float(cur_.w[1]), float(cur_.w[2])}; }  // rad/s, world
    Vec3 effective_gravity() const { return g_eff_; }   // after tare + saturation + scale (debug HUD)
    float effective_tilt_deg() const;                   // angle of effective gravity from -z
    bool true_gravity_mode() const { return true_gravity_; }
    size_t pending_events() const { return events_.size(); }
    bool lift_armed(size_t lift_index) const { return lift_index < lift_armed_.size() && lift_armed_[lift_index]; }
    bool lift_in_flight() const { return lift_flight_; }   // launched, not yet landed (jolts ignored)

    // Test/debug hook: place the ball (centre) with a velocity; resets interpolation.
    void set_ball_state(const Vec3 &center, const Vec3 &velocity);

private:
    struct State { double p[3], v[3], w[3], q[4]; };   // centre, velocity, angular velocity, orientation
    struct Contact;
    void substep(double h);
    void update_input(const Input &in, float dt);
    void gather(const double p[3], double query, bool all, std::vector<Contact> &out) const;
    void project_out(double p[3]) const;
    bool covered(double x, double y, double z, size_t self) const;
    void emit(EventType t, const Vec3 &pos, float impulse, int id);
    void check_triggers();
    void do_tare(const Vec3 &g);
    double restitution_for(int id) const;

    Level level_;
    Tuning tuning_;
    double mass_ = 0, inertia_ = 0;
    State cur_{}, prev_{};
    double accum_ = 0;
    std::vector<Event> events_;
    std::vector<uint8_t> gem_got_;
    std::vector<std::vector<int>> holes_by_solid_;
    bool exit_reached_ = false;

    // contact bookkeeping
    bool on_surface_ = false;
    int support_id_ = kIdFloor;
    double support_top_ = 0;          // z of the last supporting surface (for Drop)
    double rest_timer_ = 0;
    double roll_accum_ = 0;
    bool falling_ = false;            // a Land is pending: set by Drop or by a hop that rose land_min_rise
    bool dropped_ = false;            // Drop already emitted in this flight
    bool was_support_ = false;
    double leave_z_ = 0, flight_max_ = 0;
    Vec3 acc_frame_prev_{0, 0, -9.81f};   // total acceleration of the previous frame's input
    double sub_acc_[3] = {0, 0, -9.81};   // acceleration used by the current substep
    std::vector<uint8_t> lift_armed_;
    bool lift_flight_ = false, lift_airborne_ = false;
    void check_lifts(const Input &in);

    // tilt model
    bool tared_ = false;
    bool true_gravity_ = false;
    float tare_pitch_ = 0, tare_roll_ = 0;   // radians: the device pose that reads as "level"
    float exit_timer_ = 0;
    Vec3 steady_anchor_{0, 0, -1};
    float steady_timer_ = 0;
    bool filt_init_ = false;
    Vec3 g_filt_{0, 0, -9.81f}, g_raw_prev_{0, 0, -9.81f};
    float g_dfilt_ = 0;               // filtered |d gravity / dt|
    Vec3 a_filt_{0, 0, 0};
    Vec3 g_eff_{0, 0, -9.81f};
    Vec3 pseudo_{0, 0, 0};
};

}  // namespace marble
