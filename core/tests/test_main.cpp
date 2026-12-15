// Host tests for marble_core. Tiny self-written harness, no framework.
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <sstream>
#include <string>
#include <vector>

#include "marble/marble.h"

using namespace marble;

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(cond, ...)                                                        \
    do {                                                                        \
        ++g_checks;                                                             \
        if (!(cond)) {                                                          \
            ++g_failures;                                                       \
            std::printf("    FAIL %s:%d: %s\n      ", __FILE__, __LINE__, #cond); \
            std::printf(__VA_ARGS__);                                           \
            std::printf("\n");                                                  \
        }                                                                       \
    } while (0)

constexpr float kG = 9.81f;
constexpr double kPi = 3.14159265358979323846;

// Interior 150 x 68 mm, one walnut deck (top at z = -0.5 mm) spanning it, two circular holes:
// hole 0 is larger than the ball (r 6.2 mm), hole 1 smaller (r 3 mm). One gem, one exit on the floor.
const char *kLevel = R"({
  "name": "Test Deck",
  "interior": { "width": 0.150, "height": 0.068 },
  "floor_z": -0.020,
  "lid_z": 0.010,
  "ball": { "radius": 0.0045, "start": [-0.050, 0.0, -0.0005] },
  "solids": [
    { "id": "deck0", "kind": "deck", "material": "walnut",
      "min": [-0.075, -0.034, -0.0045], "max": [0.075, 0.034, -0.0005] }
  ],
  "holes": [
    { "solid": "deck0", "shape": "circle", "center": [0.040, 0.0], "radius": 0.0062 },
    { "solid": "deck0", "shape": "circle", "center": [-0.020, 0.015], "radius": 0.0030 },
    { "solid": "deck0", "shape": "rect", "min": [0.0, -0.030], "max": [0.020, -0.020] }
  ],
  "gems": [ { "id": "g0", "pos": [-0.030, -0.015, -0.0005], "radius": 0.003 } ],
  "exit": { "pos": [0.060, 0.020, -0.0005], "radius": 0.006 }
})";

// Flat floor deck plus a 3 mm thick oak wall across x = 0.
const char *kWallLevel = R"({
  "name": "Wall",
  "interior": { "width": 0.150, "height": 0.068 },
  "floor_z": -0.020,
  "lid_z": 0.010,
  "ball": { "radius": 0.0045, "start": [-0.040, 0.0, -0.0005] },
  "solids": [
    { "id": "deck0", "kind": "deck", "material": "walnut",
      "min": [-0.075, -0.034, -0.0045], "max": [0.075, 0.034, -0.0005] },
    { "id": "w", "kind": "wall", "material": "oak",
      "min": [-0.0015, -0.034, -0.0005], "max": [0.0015, 0.034, 0.0045] }
  ],
  "holes": [], "gems": []
})";

Level load_or_die(const char *json) {
    Level L;
    std::string err;
    if (!load_level(json, std::strlen(json), L, err)) {
        std::printf("    FATAL: test level failed to load: %s\n", err.c_str());
        std::exit(2);
    }
    return L;
}

Input flat() { return {{0, 0, -kG}, {0, 0, 0}}; }

// Gravity for a device tilted by `deg` about +y (positive tips the ball toward +x).
Input tilted_x(double deg) {
    double a = deg * kPi / 180.0;
    return {{float(kG * std::sin(a)), 0, float(-kG * std::cos(a))}, {0, 0, 0}};
}

void run(Sim &s, const Input &in, double seconds, double frame = 1.0 / 60.0,
         const std::function<void(Sim &)> &each = nullptr) {
    int n = int(std::lround(seconds / frame));
    for (int i = 0; i < n; ++i) {
        s.step(in, float(frame));
        if (each) each(s);
    }
}

std::vector<Event> drain(Sim &s) {
    std::vector<Event> out(256);
    std::vector<Event> all;
    size_t n;
    while ((n = s.poll_events(out.data(), out.size())) > 0) all.insert(all.end(), out.begin(), out.begin() + long(n));
    return all;
}

float len(Vec3 v) { return std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z); }

// ---------------------------------------------------------------------------

// A game started while the device is held steeply, then laid flat: the level pose must follow
// within a few seconds, or the board stays pinned at the saturation tilt (seen on a phone, 2026-12-14).
void test_retare_after_steep_start() {
    Sim s(load_or_die(kLevel));
    s.recalibrate(tilted_x(34).gravity);
    CHECK(!s.true_gravity_mode(), "a 34 degree start should tare, not use true gravity");
    run(s, tilted_x(34), 1.0);
    Vec3 g = s.effective_gravity();
    CHECK(std::fabs(g.x) < 0.3f, "tared pose should read level, g_eff.x %.2f", g.x);
    run(s, flat(), 1.0);
    g = s.effective_gravity();
    CHECK(std::fabs(g.x) > 2.0f, "1 s after laying flat the old level pose still holds, g_eff.x %.2f", g.x);
    run(s, flat(), 2.0);
    g = s.effective_gravity();
    CHECK(std::fabs(g.x) < 0.1f && std::fabs(g.y) < 0.1f, "3 s flat: level pose follows, g_eff (%.2f, %.2f)", g.x, g.y);
    run(s, tilted_x(5), 1.0);
    g = s.effective_gravity();
    CHECK(g.x > 0.5f, "a 5 degree tilt from flat moves the ball again, g_eff.x %.2f", g.x);
    // A brief steep tilt (under retare_s) must not move the level pose.
    Sim b(load_or_die(kLevel));
    b.recalibrate(tilted_x(20).gravity);
    run(b, tilted_x(50), 1.5);
    run(b, tilted_x(20), 1.0);
    g = b.effective_gravity();
    CHECK(std::fabs(g.x) < 0.5f, "a 1.5 s steep tilt must not re-tare, g_eff.x %.2f", g.x);
}

// Flat start on a table (true gravity), then picked up and held at a normal viewing angle:
// the held pose must become level (phone report, 2026-12-14).
void test_retare_after_pick_up() {
    Sim s(load_or_die(kLevel));
    s.recalibrate(flat().gravity);
    CHECK(s.true_gravity_mode(), "flat start uses true gravity");
    run(s, tilted_x(22), 1.0);
    Vec3 g = s.effective_gravity();
    CHECK(g.x > 2.0f, "1 s after pick-up the board still reads tilted, g_eff.x %.2f", g.x);
    run(s, tilted_x(22), 1.5);
    g = s.effective_gravity();
    CHECK(std::fabs(g.x) < 0.1f, "held 2.5 s at 22 degrees: that pose is level, g_eff.x %.2f", g.x);
    run(s, tilted_x(27), 0.5);
    g = s.effective_gravity();
    CHECK(g.x > 0.5f, "5 degrees more rolls the ball, g_eff.x %.2f", g.x);
    // Steering: tilts under 12 degrees held still, and larger tilts that keep moving, do not re-level.
    Sim b(load_or_die(kLevel));
    b.recalibrate(flat().gravity);
    run(b, tilted_x(9), 4.0);
    g = b.effective_gravity();
    CHECK(g.x > 1.2f, "a held 9 degree steering tilt must persist, g_eff.x %.2f", g.x);
    for (int i = 0; i < 8; ++i) { run(b, tilted_x(14), 0.5); run(b, tilted_x(20), 0.5); }
    g = b.effective_gravity();
    CHECK(g.x > 2.0f, "a moving 14 to 20 degree tilt must not re-level, g_eff.x %.2f", g.x);
}

void test_slope_acceleration() {
    for (double deg : {5.0, 10.0}) {
        Sim s(load_or_die(kLevel));
        Tuning t;
        t.tilt_saturation_deg = 10000;   // measure the physics, not the tilt curve
        t.rolling_resistance = 0;        // the 5/7 law is for an ideal rolling ball
        t.spin_resistance = 0;
        s.set_tuning(t);
        s.recalibrate(flat().gravity);   // flat -> true-gravity mode
        CHECK(s.true_gravity_mode(), "expected true-gravity mode after a flat recalibrate");
        s.set_ball_state({-0.060f, -0.010f, -0.0005f + 0.0045f}, {0, 0, 0});
        // let the filter settle on the tilted input while holding the ball
        Input in = tilted_x(deg);
        for (int i = 0; i < 120; ++i) { s.step(in, 1.0f / 120); s.set_ball_state({-0.060f, -0.010f, 0.004f}, {0, 0, 0}); }
        drain(s);
        double v0 = 0, v1 = 0;
        int n = 0;
        run(s, in, 0.30, 1.0 / 120, [&](Sim &sm) {
            ++n;
            if (n == 6) v0 = sm.ball_velocity().x;
            if (n == 36) v1 = sm.ball_velocity().x;
        });
        double a_meas = (v1 - v0) / (30.0 / 120.0);
        double a_exp = 5.0 / 7.0 * kG * std::sin(deg * kPi / 180.0);
        double rel = std::fabs(a_meas - a_exp) / a_exp;
        std::printf("    slope %.0f deg: a = %.4f m/s^2, expected %.4f (%.2f%%)\n", deg, a_meas, a_exp, rel * 100);
        CHECK(rel < 0.02, "slope %.0f: accel %.4f vs %.4f", deg, a_meas, a_exp);
        CHECK(s.on_surface(), "ball should stay on the deck while rolling");
    }
}

void test_rest_on_level_deck() {
    Sim s(load_or_die(kLevel));
    s.recalibrate(flat().gravity);
    Vec3 start = s.ball_center();
    float max_speed = 0, max_dz = 0;
    run(s, flat(), 10.0, 1.0 / 60, [&](Sim &sm) {
        max_speed = std::fmax(max_speed, len(sm.ball_velocity()));
        max_dz = std::fmax(max_dz, std::fabs(sm.ball_center().z - start.z));
    });
    Vec3 end = s.ball_center();
    float drift = len({end.x - start.x, end.y - start.y, end.z - start.z});
    std::printf("    rest 10 s: drift %.3g m, max speed %.3g m/s, max |dz| %.3g m\n", drift, max_speed, max_dz);
    CHECK(drift < 1e-6f, "drift %.3g m", drift);
    CHECK(max_speed < 1e-4f, "max speed %.3g m/s", max_speed);
    CHECK(s.on_surface(), "should be on surface");
    auto ev = drain(s);
    int hits = 0;
    for (auto &e : ev) if (e.type != EventType::RollTick) ++hits;
    CHECK(hits == 0, "resting ball emitted %d events", hits);
}

void test_no_tunnelling() {
    for (double speed : {0.5, 1.0, 1.5, 2.5}) {
        Sim s(load_or_die(kWallLevel));
        s.recalibrate(flat().gravity);
        s.set_ball_state({-0.020f, 0.0f, 0.004f}, {float(speed), 0, 0});
        float max_x = -1;
        bool hit = false;
        run(s, flat(), 0.5, 1.0 / 480, [&](Sim &sm) { max_x = std::fmax(max_x, sm.ball_center().x); });
        for (auto &e : drain(s)) if (e.type == EventType::WallHit && e.id == 1) hit = true;
        float limit = -0.0015f - 0.0045f;
        std::printf("    %.1f m/s into 3 mm wall: max centre x = %.5f (limit %.5f), final vx %.3f\n", speed, max_x, limit,
                    s.ball_velocity().x);
        CHECK(max_x <= limit + 2e-5f, "ball centre reached x = %.5f past %.5f", max_x, limit);
        CHECK(s.ball_center().x < 0, "ball tunnelled: x = %.5f", s.ball_center().x);
        CHECK(hit, "no WallHit event on the wall");
    }
    // diagonal, into the wall's top edge region at speed (edge/corner case)
    Sim s(load_or_die(kWallLevel));
    s.recalibrate(flat().gravity);
    s.set_ball_state({-0.020f, -0.010f, 0.004f}, {1.06f, 1.06f, 0});
    run(s, flat(), 0.5);
    CHECK(s.ball_center().x < 0, "diagonal 1.5 m/s tunnelled: x = %.5f", s.ball_center().x);
}

void test_fall_through_big_hole() {
    // (a) released at rest centred over the hole
    {
        Sim s(load_or_die(kLevel));
        s.recalibrate(flat().gravity);
        s.set_ball_state({0.040f, 0.0f, -0.0005f + 0.0045f}, {0, 0, 0});
        run(s, flat(), 1.0);
        auto ev = drain(s);
        int drop = -1, land = -1;
        for (size_t i = 0; i < ev.size(); ++i) {
            if (ev[i].type == EventType::Drop && drop < 0) { drop = int(i); CHECK(ev[i].id == 0, "Drop id %d, expected hole 0", ev[i].id); }
            if (ev[i].type == EventType::Land && land < 0) { land = int(i); CHECK(ev[i].id == kIdFloor, "Land id %d", ev[i].id); }
        }
        CHECK(drop >= 0, "no Drop event");
        CHECK(land > drop, "no Land after Drop (drop %d land %d)", drop, land);
        float z = s.ball_center().z;
        CHECK(std::fabs(z - (-0.020f + 0.0045f)) < 1e-4f, "ball should rest on the floor, z = %.5f", z);
        CHECK(s.on_surface(), "on floor");
    }
    // (b) rolled toward the hole with a gentle tilt: teeters over the rim and falls
    {
        Sim s(load_or_die(kLevel));
        s.recalibrate(flat().gravity);
        s.set_ball_state({0.020f, 0.0f, 0.004f}, {0, 0, 0});
        run(s, tilted_x(2.0), 2.0);
        auto ev = drain(s);
        bool drop = false, land = false, order_ok = false;
        for (auto &e : ev) {
            if (e.type == EventType::Drop) drop = true;
            if (e.type == EventType::Land && drop) { land = true; order_ok = true; }
        }
        CHECK(drop && land && order_ok, "rolling into the hole: drop %d land %d", drop, land);
        CHECK(s.ball_center().z < -0.010f, "ball should be on the lower floor, z = %.5f", s.ball_center().z);
    }
    // (c) a fast ball skims over the big hole (no assertion on outcome beyond sanity)
}

void test_small_hole_holds_ball() {
    const float top = -0.0005f, r = 0.0045f, R = 0.003f;
    const float rest_z = top + std::sqrt(r * r - R * R);
    {
        Sim s(load_or_die(kLevel));
        s.recalibrate(flat().gravity);
        s.set_ball_state({-0.020f, 0.015f, top + r}, {0, 0, 0});
        float min_z = 1, max_speed_late = 0;
        int frames = 0;
        run(s, flat(), 4.0, 1.0 / 60, [&](Sim &sm) {
            min_z = std::fmin(min_z, sm.ball_center().z);
            if (++frames > 60) max_speed_late = std::fmax(max_speed_late, len(sm.ball_velocity()));
        });
        auto ev = drain(s);
        bool drop = false;
        for (auto &e : ev) if (e.type == EventType::Drop) drop = true;
        Vec3 c = s.ball_center();
        std::printf("    small hole: rest z %.6f (expected %.6f), min z %.6f, late max speed %.3g\n", c.z, rest_z, min_z,
                    max_speed_late);
        CHECK(!drop, "ball dropped through a hole smaller than itself");
        CHECK(std::fabs(c.z - rest_z) < 5e-5f, "seated height %.6f vs %.6f", c.z, rest_z);
        CHECK(std::fabs(c.x + 0.020f) < 1e-4f && std::fabs(c.y - 0.015f) < 1e-4f, "ball wandered off the hole (%.5f, %.5f)", c.x, c.y);
        CHECK(max_speed_late < 1e-3f, "seated ball jitters: max speed %.3g", max_speed_late);
    }
    {
        // rolled across it with a tilt: may dip but never falls
        Sim s(load_or_die(kLevel));
        s.recalibrate(flat().gravity);
        s.set_ball_state({-0.045f, 0.015f, top + r}, {0, 0, 0});
        float min_z = 1;
        run(s, tilted_x(4.0), 1.5, 1.0 / 60, [&](Sim &sm) { min_z = std::fmin(min_z, sm.ball_center().z); });
        CHECK(min_z > top, "ball centre went below the deck top (%.5f) rolling over a small hole", min_z);
    }
    {
        // rect hole 20 x 10 mm is larger than the ball: it drops; at rest centred over a narrower one it would not.
        Sim s(load_or_die(kLevel));
        s.recalibrate(flat().gravity);
        s.set_ball_state({0.010f, -0.025f, top + r}, {0, 0, 0});
        run(s, flat(), 1.0);
        bool drop = false;
        for (auto &e : drain(s)) if (e.type == EventType::Drop) { drop = true; CHECK(e.id == 2, "rect Drop id %d", e.id); }
        CHECK(drop, "ball should fall through the 20x10 mm rect hole");
    }
}

void test_tare_holding_pose() {
    Sim s(load_or_die(kLevel));
    double a = 40.0 * kPi / 180.0;
    Input hold{{0, float(-kG * std::sin(a)), float(-kG * std::cos(a))}, {0, 0, 0}};
    Vec3 start = s.ball_center();
    run(s, hold, 3.0);
    Vec3 ge = s.effective_gravity();
    std::printf("    40 deg hold: effective tilt %.4f deg, g_eff (%.4f %.4f %.4f), true-gravity %d\n", s.effective_tilt_deg(),
                ge.x, ge.y, ge.z, s.true_gravity_mode());
    CHECK(!s.true_gravity_mode(), "40 degrees must not select true-gravity mode");
    CHECK(s.effective_tilt_deg() < 0.05f, "40-degree hold reads as %.3f deg", s.effective_tilt_deg());
    Vec3 end = s.ball_center();
    float drift = len({end.x - start.x, end.y - start.y, end.z - start.z});
    CHECK(drift < 1e-5f, "ball drifted %.3g m at the holding pose", drift);

    // roll the device 5 degrees about its own y axis from the holding pose
    double b = 5.0 * kPi / 180.0;
    Input rolled{{float(kG * std::sin(b) * std::cos(a)), float(-kG * std::sin(a)), float(-kG * std::cos(a) * std::cos(b))}, {0, 0, 0}};
    run(s, rolled, 1.0);
    std::printf("    +5 deg roll from hold: effective tilt %.3f deg, g_eff.x %.3f\n", s.effective_tilt_deg(), s.effective_gravity().x);
    CHECK(std::fabs(s.effective_tilt_deg() - 5.0f) < 0.3f, "5-degree roll reads as %.3f", s.effective_tilt_deg());
    CHECK(s.effective_gravity().x > 0, "roll toward +x should push the ball toward +x");

    // explicit recalibrate takes the new pose as level
    s.recalibrate(rolled.gravity);
    run(s, rolled, 0.2);
    CHECK(s.effective_tilt_deg() < 0.05f, "after recalibrate: %.3f deg", s.effective_tilt_deg());
}

void test_tilt_saturation() {
    Sim s(load_or_die(kLevel));
    s.recalibrate(flat().gravity);
    auto tilt_at = [&](double deg) {
        run(s, tilted_x(deg), 0.5);
        return s.effective_tilt_deg();
    };
    float t2 = tilt_at(2), t10 = tilt_at(10), t30 = tilt_at(30), t60 = tilt_at(60), t89 = tilt_at(89);
    std::printf("    tilt in -> out: 2->%.2f 10->%.2f 30->%.2f 60->%.2f 89->%.2f\n", t2, t10, t30, t60, t89);
    CHECK(std::fabs(t2 - 2.0f) < 0.1f, "small tilts pass through (2 -> %.3f)", t2);
    CHECK(t10 > 8.5f && t10 < 10.0f, "10 -> %.3f", t10);
    CHECK(t30 < 18.0f && t60 < 18.0f && t89 < 18.0f, "never exceeds 18 deg");
    CHECK(t60 - t30 < 0.75f, "extreme tilts gain little: 30 -> %.2f, 60 -> %.2f", t30, t60);
    CHECK(t10 < t30 && t30 <= t60, "monotonic");
    CHECK(std::fabs(len(s.effective_gravity()) - kG) < 1e-3f, "magnitude stays g");
}

void test_recentre_while_resting() {
    Sim s(load_or_die(kLevel));
    double a = 40.0 * kPi / 180.0;
    Input hold{{0, float(-kG * std::sin(a)), float(-kG * std::cos(a))}, {0, 0, 0}};
    run(s, hold, 1.0);
    // the hand drifts 2 degrees further back; the ball rolls to the wall and rests there
    double a2 = 42.0 * kPi / 180.0;
    Input drift{{0, float(-kG * std::sin(a2)), float(-kG * std::cos(a2))}, {0, 0, 0}};
    run(s, drift, 1.0);
    float t_early = s.effective_tilt_deg();
    run(s, drift, 40.0);
    float t_late = s.effective_tilt_deg();
    std::printf("    re-centre: tilt after 1 s %.3f deg, after 41 s %.3f deg\n", t_early, t_late);
    CHECK(t_early > 1.5f, "re-centre too fast (%.3f after 1 s)", t_early);
    CHECK(t_late < 0.2f, "re-centre did not converge (%.3f)", t_late);
}

void test_linear_accel_pseudo_force() {
    Sim s(load_or_die(kLevel));
    s.recalibrate(flat().gravity);
    s.set_ball_state({-0.040f, 0.0f, 0.004f}, {0, 0, 0});
    Input in = flat();
    in.linear_accel = {3.0f, 0, 0};   // device flicked toward +x
    run(s, in, 0.1, 1.0 / 120);
    CHECK(s.ball_velocity().x < -0.05f, "ball should lag (move -x), vx = %.3f", s.ball_velocity().x);
    // a hard pull away from the viewer (-z device accel) beyond 1 g lifts the ball
    Sim h(load_or_die(kLevel));
    h.recalibrate(flat().gravity);
    Input pull = flat();
    pull.linear_accel = {0, 0, -100.0f};   // clamped to 3 g
    float max_z = 0;
    run(h, pull, 0.05, 1.0 / 120, [&](Sim &sm) { max_z = std::fmax(max_z, sm.ball_center().z); });
    CHECK(max_z > -0.0005f + 0.0045f + 1e-4f, "pull-away should hop the ball, max z %.5f", max_z);
    // clamp: acceleration after hop ~ 3g - 1g = 2g upward
    Input none = flat();
    none.linear_accel = {0, 0, -100.0f};
    Sim c(load_or_die(kLevel));
    c.recalibrate(flat().gravity);
    for (int i = 0; i < 60; ++i) c.step(none, 1.0f / 120);   // let the accel filter settle (ball hits the lid)
    CHECK(c.ball_center().z <= 0.010f - 0.0045f + 1e-4f, "lid holds the ball, z %.5f", c.ball_center().z);
}

void test_gems_and_exit() {
    Sim s(load_or_die(kLevel));
    s.recalibrate(flat().gravity);
    const float cz = -0.0005f + 0.0045f;
    // exit first: does not count without the gem
    s.set_ball_state({0.060f, 0.020f, cz}, {0, 0, 0});
    run(s, flat(), 0.1);
    CHECK(!s.exit_reached(), "exit must not count before all gems are collected");
    s.set_ball_state({-0.030f, -0.015f, cz}, {0, 0, 0});
    run(s, flat(), 0.1);
    CHECK(s.gem_collected(0) && s.all_gems_collected(), "gem not collected");
    s.set_ball_state({0.060f, 0.020f, cz}, {0, 0, 0});
    run(s, flat(), 0.1);
    CHECK(s.exit_reached(), "exit should count after the gem");
    int gem = 0, ex = 0;
    for (auto &e : drain(s)) {
        if (e.type == EventType::GemCollected) { ++gem; CHECK(e.id == 0, "gem id"); }
        if (e.type == EventType::ExitReached) ++ex;
    }
    CHECK(gem == 1 && ex == 1, "events: gem %d exit %d", gem, ex);
    s.reset();
    CHECK(!s.gem_collected(0) && !s.exit_reached(), "reset clears game state");
}

void test_roll_ticks_and_rest() {
    Sim s(load_or_die(kLevel));
    s.recalibrate(flat().gravity);
    s.set_ball_state({-0.060f, -0.025f, 0.004f}, {0.15f, 0, 0});
    run(s, flat(), 10.0);
    int ticks = 0;
    for (auto &e : drain(s)) if (e.type == EventType::RollTick) ++ticks;
    float sp = len(s.ball_velocity());
    std::printf("    rolled from 0.15 m/s: %d RollTicks, final speed %.3g, x %.4f\n", ticks, sp, s.ball_center().x);
    CHECK(ticks > 5, "expected RollTick events, got %d", ticks);
    CHECK(sp < 1e-4f, "rolling resistance should stop the ball (speed %.3g)", sp);
    // spinning ball: rotation follows rolling (w x r = v)
    Quat q = s.ball_rotation();
    CHECK(std::fabs(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w - 1) < 1e-4f, "unit quaternion");
}

void test_bounce_and_rest_threshold() {
    Sim s(load_or_die(kWallLevel));
    s.recalibrate(flat().gravity);
    s.set_ball_state({-0.040f, 0.0f, 0.008f - 0.0045f + 0.004f}, {0, 0, 0});   // dropped from ~4 mm... lid at 10 mm
    s.set_ball_state({-0.040f, 0.0f, 0.0050f}, {0, 0, -0.8f});
    int floor_hits = 0;
    float first = 0;
    run(s, flat(), 2.0);
    for (auto &e : drain(s))
        if (e.type == EventType::FloorHit) { if (!floor_hits) first = e.impulse; ++floor_hits; }
    std::printf("    drop at 0.8 m/s: %d FloorHits, first impulse %.3g N*s, final vz %.3g\n", floor_hits, first, s.ball_velocity().z);
    CHECK(floor_hits >= 2 && floor_hits < 12, "bounces then settles (%d hits)", floor_hits);
    CHECK(std::fabs(s.ball_velocity().z) < 1e-4f, "settled, vz %.3g", s.ball_velocity().z);
}

void test_level_round_trip() {
    Level a = load_or_die(kLevel);
    std::string js = save_level(a);
    Level b;
    std::string err;
    CHECK(load_level(js.data(), js.size(), b, err), "re-load failed: %s", err.c_str());
    CHECK(a.name() == b.name(), "name");
    CHECK(a.interior_width() == b.interior_width() && a.interior_height() == b.interior_height(), "interior");
    CHECK(a.floor_z() == b.floor_z() && a.lid_z() == b.lid_z(), "z");
    CHECK(a.ball_radius() == b.ball_radius() && a.ball_start().x == b.ball_start().x, "ball");
    CHECK(a.solids().size() == b.solids().size() && a.holes().size() == b.holes().size() && a.gems().size() == b.gems().size(), "counts");
    for (size_t i = 0; i < a.solids().size() && i < b.solids().size(); ++i) {
        const Solid &x = a.solids()[i], &y = b.solids()[i];
        CHECK(x.id == y.id && x.kind == y.kind && x.material == y.material && x.min.x == y.min.x && x.max.z == y.max.z, "solid %zu", i);
    }
    for (size_t i = 0; i < a.holes().size() && i < b.holes().size(); ++i) {
        const Hole &x = a.holes()[i], &y = b.holes()[i];
        CHECK(x.solid == y.solid && x.shape == y.shape && x.center.x == y.center.x && x.radius == y.radius && x.max.y == y.max.y, "hole %zu", i);
    }
    CHECK(a.has_exit() == b.has_exit() && a.exit().radius == b.exit().radius, "exit");
    CHECK(save_level(b) == js, "second save identical");
}

void test_malformed() {
    struct Case { const char *what; std::string json; const char *expect; };
    std::string good = kLevel;
    auto replace = [&](const std::string &from, const std::string &to) {
        std::string s = good;
        size_t p = s.find(from);
        if (p == std::string::npos) { std::printf("    test bug: '%s' not found\n", from.c_str()); std::exit(2); }
        return s.replace(p, from.size(), to);
    };
    std::vector<Case> cases = {
        {"empty", "", "syntax"},
        {"truncated", good.substr(0, good.size() / 2), "syntax"},
        {"trailing comma", replace("\"radius\": 0.003 } ]", "\"radius\": 0.003 }, ]"), "syntax"},
        {"garbage", "{ name: 1 }", "syntax"},
        {"not object", "[1,2,3]", "object"},
        {"trailing junk", good + " x", "trailing"},
        {"bad number", replace("\"floor_z\": -0.020", "\"floor_z\": -.020"), "syntax"},
        {"missing interior", replace("\"interior\"", "\"interiour\""), "interior"},
        {"wrong type", replace("\"lid_z\": 0.010", "\"lid_z\": \"high\""), "lid_z"},
        {"short vector", replace("\"start\": [-0.050, 0.0, -0.0005]", "\"start\": [-0.050, 0.0]"), "start"},
        {"unknown solid ref", replace("{ \"solid\": \"deck0\", \"shape\": \"circle\", \"center\": [0.040", "{ \"solid\": \"deck9\", \"shape\": \"circle\", \"center\": [0.040"), "deck9"},
        {"unknown kind", replace("\"kind\": \"deck\"", "\"kind\": \"ramp\""), "kind"},
        {"unknown material", replace("\"material\": \"walnut\"", "\"material\": \"pine\""), "material"},
        {"inverted box", replace("\"max\": [0.075, 0.034, -0.0005]", "\"max\": [0.075, 0.034, -0.0050]"), "min must be"},
        {"ball inside deck", replace("\"start\": [-0.050, 0.0, -0.0005]", "\"start\": [-0.050, 0.0, -0.0030]"), "overlaps"},
        {"ball outside frame", replace("\"start\": [-0.050, 0.0, -0.0005]", "\"start\": [-0.074, 0.0, -0.0005]"), "fit"},
        {"lid below floor", replace("\"lid_z\": 0.010", "\"lid_z\": -0.030"), "lid_z"},
        {"hole off solid", replace("\"center\": [0.040, 0.0]", "\"center\": [0.200, 0.0]"), "overlap"},
        {"duplicate gem", replace("\"gems\": [ { \"id\": \"g0\", \"pos\": [-0.030, -0.015, -0.0005], \"radius\": 0.003 } ]",
                                  "\"gems\": [ { \"id\": \"g0\", \"pos\": [-0.030, -0.015, -0.0005], \"radius\": 0.003 }, { \"id\": \"g0\", \"pos\": [-0.030, -0.015, -0.0005], \"radius\": 0.003 } ]"), "duplicate"},
        {"deep nesting", std::string(200, '[') + std::string(200, ']'), "deep"},
        {"bad escape", "{\"name\": \"a\\q\"}", "escape"},
    };
    for (const Case &c : cases) {
        Level L;
        std::string err;
        bool ok = load_level(c.json.data(), c.json.size(), L, err);
        CHECK(!ok, "%s: should fail", c.what);
        CHECK(!err.empty() && err.find(c.expect) != std::string::npos, "%s: error '%s' lacks '%s'", c.what, err.c_str(), c.expect);
        CHECK(!L.valid(), "%s: out must stay untouched", c.what);
    }
    std::string err;
    Level L;
    CHECK(!load_level(nullptr, 0, L, err), "null input");
    std::printf("    e.g. %s\n", [&] { std::string e; Level l; std::string j = replace("\"kind\": \"deck\"", "\"kind\": \"ramp\""); load_level(j.data(), j.size(), l, e); return e; }().c_str());
}

void test_frame_rate_independence() {
    // Same scenario at 30 / 60 / 120 Hz frames lands at nearly the same place (fixed internal step).
    float xs[3];
    double frames[3] = {1.0 / 30, 1.0 / 60, 1.0 / 120};   // whole frames in 0.6 s
    for (int k = 0; k < 3; ++k) {
        Sim s(load_or_die(kLevel));
        s.recalibrate(flat().gravity);
        run(s, tilted_x(3.0), 1.0, frames[k], [](Sim &sm) { sm.set_ball_state({-0.060f, -0.025f, 0.004f}, {0, 0, 0}); });
        run(s, tilted_x(3.0), 0.6, frames[k]);
        xs[k] = s.ball_center().x;
    }
    CHECK(std::fabs(xs[0] - xs[1]) < 2e-4f && std::fabs(xs[1] - xs[2]) < 2e-4f, "x: %.5f %.5f %.5f", xs[0], xs[1], xs[2]);
}

// Two abutting deck boxes with a seam at x = 0, and a wall standing on the deck.
const char *kSeamLevel = R"({
  "name": "Seam",
  "interior": { "width": 0.150, "height": 0.068 },
  "floor_z": -0.020, "lid_z": 0.010,
  "ball": { "radius": 0.0045, "start": [-0.050, 0.0, -0.0005] },
  "solids": [
    { "id": "a", "kind": "deck", "material": "walnut", "min": [-0.075, -0.034, -0.0045], "max": [0.0, 0.034, -0.0005] },
    { "id": "b", "kind": "deck", "material": "walnut", "min": [0.0, -0.034, -0.0045], "max": [0.075, 0.034, -0.0005] },
    { "id": "w", "kind": "wall", "material": "oak", "min": [-0.040, 0.010, -0.0005], "max": [0.040, 0.013, 0.0045] }
  ]
})";

void test_seam_is_smooth() {
    float speeds[2];
    float max_z[2];
    const char *levels[2] = {kLevel, kSeamLevel};
    for (int k = 0; k < 2; ++k) {
        Sim s(load_or_die(levels[k]));
        s.recalibrate(flat().gravity);
        // roll at 0.3 m/s along y = -0.005 (clear of holes in kLevel) across x = 0
        s.set_ball_state({-0.030f, -0.005f, 0.004f}, {0.3f, 0, 0});
        s.step(flat(), 1.0f / 480);
        s.set_ball_state({-0.030f, -0.005f, 0.004f}, {0.3f, 0, 0});
        max_z[k] = 0;
        int hits = 0;
        run(s, flat(), 0.2, 1.0 / 480, [&](Sim &sm) { max_z[k] = std::fmax(max_z[k], sm.ball_center().z); });
        for (auto &e : drain(s)) if (e.type == EventType::WallHit || e.type == EventType::FloorHit) ++hits;
        speeds[k] = s.ball_velocity().x;
        CHECK(hits == 0, "level %d: %d hit events rolling across a flat deck", k, hits);
    }
    std::printf("    across seam: vx %.5f (single deck %.5f), max z %.6f (single %.6f)\n", speeds[1], speeds[0], max_z[1], max_z[0]);
    CHECK(std::fabs(speeds[1] - speeds[0]) < 1e-4f, "seam changed the speed: %.5f vs %.5f", speeds[1], speeds[0]);
    CHECK(max_z[1] < 0.004f + 1e-6f, "seam bumped the ball up to %.6f", max_z[1]);
    // rolling along the base of a wall that stands on the deck: no bumps, rests against it
    Sim s(load_or_die(kSeamLevel));
    s.recalibrate(flat().gravity);
    s.set_ball_state({-0.030f, 0.010f - 0.0045f, 0.004f}, {0.2f, 0, 0});
    float mz = 0;
    run(s, flat(), 0.3, 1.0 / 480, [&](Sim &sm) { mz = std::fmax(mz, sm.ball_center().z); });
    CHECK(mz < 0.004f + 1e-6f, "wall base bumped the ball to %.6f", mz);
}

void test_noisy_sensors_at_rest() {
    // Realistic phone noise at the holding pose: the ball must not creep or shiver.
    Sim s(load_or_die(kLevel));
    double a = 40.0 * kPi / 180.0;
    unsigned rng = 12345;
    auto noise = [&](float amp) {
        rng = rng * 1664525u + 1013904223u;
        return amp * (float((rng >> 8) & 0xFFFF) / 32768.0f - 1.0f);
    };
    Input in{{0, float(-kG * std::sin(a)), float(-kG * std::cos(a))}, {0, 0, 0}};
    run(s, in, 0.5);
    Vec3 start = s.ball_center();
    float max_speed = 0;
    for (int i = 0; i < 600; ++i) {
        Input n = in;
        n.gravity.x += noise(0.03f); n.gravity.y += noise(0.03f); n.gravity.z += noise(0.03f);
        n.linear_accel = {noise(0.12f), noise(0.12f), noise(0.12f)};
        s.step(n, 1.0f / 60);
        max_speed = std::fmax(max_speed, len(s.ball_velocity()));
    }
    Vec3 end = s.ball_center();
    float drift = len({end.x - start.x, end.y - start.y, end.z - start.z});
    std::printf("    noisy sensors 10 s: drift %.3g m, max speed %.3g m/s\n", drift, max_speed);
    CHECK(drift < 2e-4f, "ball crept %.3g m under sensor noise", drift);
}

const char *kContractLevel = R"({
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
})";

void test_contract_example_and_timing() {
    Level L = load_or_die(kContractLevel);
    Sim s(L);
    s.recalibrate(flat().gravity);
    // wander: slowly rotating 10-degree tilt for 20 s of game time
    auto t0 = std::chrono::steady_clock::now();
    float min_z = 1;
    for (int i = 0; i < 1200; ++i) {
        double ang = i * 0.01;
        double t = 10.0 * kPi / 180.0;
        Input in{{float(kG * std::sin(t) * std::cos(ang)), float(kG * std::sin(t) * std::sin(ang)), float(-kG * std::cos(t))}, {0, 0, 0}};
        s.step(in, 1.0f / 60);
        min_z = std::fmin(min_z, s.ball_center().z);
        Vec3 c = s.ball_center();
        CHECK(std::fabs(c.x) <= 0.075f && std::fabs(c.y) <= 0.034f && c.z >= -0.020f && c.z <= 0.010f, "escaped the box at frame %d", i);
        if (std::fabs(c.x) > 0.075f) break;
    }
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    int drops = 0, lands = 0;
    for (auto &e : drain(s)) { drops += e.type == EventType::Drop; lands += e.type == EventType::Land; }
    std::printf("    20 s of play on the contract level: %.1f ms host CPU (%.3f ms per 60 Hz frame), drops %d lands %d, min z %.4f\n",
                ms, ms / 1200, drops, lands, min_z);
    CHECK(ms < 2000, "too slow: %.1f ms", ms);
}

// Flat deck under a raised lid (25 mm, as the shipped levels will use).
std::string jolt_level(const char *lid) {
    std::string j = R"({ "interior": { "width": 0.150, "height": 0.068 }, "floor_z": -0.020, "lid_z": LID,
      "ball": { "radius": 0.0045, "start": [0.0, 0.0, -0.0005] },
      "solids": [ { "id": "deck0", "kind": "deck", "material": "walnut",
                    "min": [-0.075, -0.034, -0.0045], "max": [0.075, 0.034, -0.0005] } ] })";
    j.replace(j.find("LID"), 3, lid);
    return j;
}

struct JoltResult { double peak_rise; bool lifted; int land, floor_after_land, lid, floor_before_land; double land_impulse; };

// Device snapped away from the viewer: linear_accel = -A*g along z for T seconds. The app is
// assumed to feed each frame the AVERAGE of the sensor samples in that frame (box filter).
JoltResult jolt_z(const char *lid, double A, double T, double frame, Vec3 axis = {0, 0, -1}) {
    std::string j = jolt_level(lid);
    Sim s(load_or_die(j.c_str()));
    s.recalibrate(flat().gravity);
    run(s, flat(), 0.5, frame);
    drain(s);
    double z0 = s.ball_center().z;
    JoltResult r{0, false, 0, 0, 0, 0, 0};
    double t = 0;
    while (t < 1.0) {
        double overlap = std::fmax(0.0, std::fmin(t + frame, T) - std::fmax(t, 0.0));
        float a = float(A * kG * overlap / frame);
        Input in = flat();
        in.linear_accel = {axis.x * a, axis.y * a, axis.z * a};
        s.step(in, float(frame));
        t += frame;
        r.peak_rise = std::fmax(r.peak_rise, s.ball_center().z - z0);
        if (!s.on_surface() && s.ball_center().z - z0 > 1e-4) r.lifted = true;
        for (auto &e : drain(s)) {
            if (e.type == EventType::Land) { ++r.land; r.land_impulse = e.impulse; }
            if (e.type == EventType::LidHit) ++r.lid;
            if (e.type == EventType::FloorHit) (r.land ? r.floor_after_land : r.floor_before_land)++;
        }
    }
    return r;
}

void test_jolt_hop() {
    // Analytic: net upward accel (A-1)g during the pulse, then ballistic under g.
    // rise = (A-1)gT^2/2 + ((A-1)gT)^2/(2g) = A(A-1) g T^2 / 2.  A = 2, T = 40 ms -> 15.70 mm.
    const double A = 2.0, T = 0.040;
    const double analytic = A * (A - 1) * kG * T * T / 2;
    JoltResult fine = jolt_z("0.025", A, T, 1.0 / 1000);
    double err = std::fabs(fine.peak_rise - analytic) / analytic;
    std::printf("    2 g x 40 ms along -z, 1 kHz input: peak rise %.2f mm (analytic %.2f, %.1f%%), Land %d (impulse %.4f N*s), "
                "FloorHit after Land %d, LidHit %d\n",
                fine.peak_rise * 1000, analytic * 1000, err * 100, fine.land, fine.land_impulse, fine.floor_after_land, fine.lid);
    CHECK(fine.lifted, "no lift-off");
    CHECK(err < 0.05, "peak rise %.2f mm vs analytic %.2f mm", fine.peak_rise * 1000, analytic * 1000);
    CHECK(fine.land == 1, "expected one Land, got %d", fine.land);
    CHECK(fine.floor_before_land == 0, "FloorHit before the landing: %d", fine.floor_before_land);
    CHECK(fine.floor_after_land >= 1 && fine.floor_after_land <= 3, "landing should end in 1-3 small bounces, got %d",
          fine.floor_after_land);
    CHECK(fine.lid == 0, "the hop should not reach a 25 mm lid");

    // Same jolt delivered as 60 Hz frame averages (what the app sends): same impulse.
    JoltResult f60 = jolt_z("0.025", A, T, 1.0 / 60);
    double err60 = std::fabs(f60.peak_rise - analytic) / analytic;
    std::printf("    same jolt as 60 Hz frame averages: peak rise %.2f mm (%.1f%%), Land %d\n", f60.peak_rise * 1000,
                err60 * 100, f60.land);
    CHECK(err60 < 0.10, "60 Hz delivery: %.2f mm", f60.peak_rise * 1000);
    CHECK(f60.land == 1, "60 Hz: Land %d", f60.land);

    // Under a low lid the hop hits the lid.
    JoltResult low = jolt_z("0.015", A, T, 1.0 / 1000);
    std::printf("    15 mm lid: peak rise %.2f mm, LidHit %d, Land %d\n", low.peak_rise * 1000, low.lid, low.land);
    CHECK(low.lid >= 1, "no LidHit under a 15 mm lid");
    CHECK(low.land == 1, "lid bounce should still end in Land (%d)", low.land);

    // A jolt toward the viewer (+z) presses the ball down: no lift.
    JoltResult in = jolt_z("0.025", A, T, 1.0 / 1000, {0, 0, 1});
    CHECK(!in.lifted && in.peak_rise < 1e-5, "+z jolt must not lift the ball (rise %.3g)", in.peak_rise);
    // A sub-1 g snap cannot lift a ball resting under 1 g.
    JoltResult weak = jolt_z("0.025", 0.9, T, 1.0 / 1000);
    CHECK(!weak.lifted, "0.9 g jolt lifted the ball (rise %.3g)", weak.peak_rise);
}

void test_no_input_never_lifts() {
    std::string j = jolt_level("0.025");
    Sim s(load_or_die(j.c_str()));
    s.recalibrate(flat().gravity);
    run(s, flat(), 0.2);
    double z0 = s.ball_center().z;
    bool always_on = true;
    double max_rise = 0;
    run(s, flat(), 10.0, 1.0 / 60, [&](Sim &sm) {
        always_on = always_on && sm.on_surface();
        max_rise = std::fmax(max_rise, sm.ball_center().z - z0);
    });
    CHECK(always_on && max_rise == 0.0, "resting ball lifted (on_surface %d, rise %.3g)", always_on, max_rise);
}

void test_sideways_jolt_skids_then_rolls() {
    std::string j = jolt_level("0.025");
    Sim s(load_or_die(j.c_str()));
    s.recalibrate(flat().gravity);
    run(s, flat(), 0.2, 1.0 / 1000);
    const double r = 0.0045;
    auto slip = [&](Sim &sm) {
        Vec3 v = sm.ball_velocity(), w = sm.ball_angular_velocity();
        // contact point at -r z: v_c = v + w x (0,0,-r) = (v.x - r w.y, v.y + r w.x, v.z)
        return std::sqrt(std::pow(v.x - r * w.y, 2) + std::pow(v.y + r * w.x, 2));
    };
    double slip_end = 0, speed_end = 0;
    for (int i = 0; i < 40; ++i) {   // 2 g along +x for 40 ms: the ball is thrown toward -x
        Input in = flat();
        in.linear_accel = {float(2 * kG), 0, 0};
        s.step(in, 1.0f / 1000);
    }
    slip_end = slip(s);
    speed_end = len(s.ball_velocity());
    // Momentum about the contact point is conserved while skidding: v_roll = (5 v + 2 r w_y) / 7.
    double v_ideal = std::fabs((5 * s.ball_velocity().x + 2 * r * s.ball_angular_velocity().y) / 7);
    double t_roll = -1, t = 0;
    run(s, flat(), 0.1, 1.0 / 1000, [&](Sim &sm) {   // 0.1 s: well before it reaches the frame
        t += 0.001;
        if (t_roll < 0 && slip(sm) < 1e-3) t_roll = t;
    });
    double v_roll = len(s.ball_velocity());
    std::printf("    sideways 2 g x 40 ms: speed %.3f m/s, slip %.3f m/s at pulse end; rolling after %.0f ms at %.3f m/s "
                "(contact-momentum prediction %.3f)\n",
                speed_end, slip_end, t_roll * 1000, v_roll, v_ideal);
    CHECK(std::fabs(v_roll - v_ideal) < 0.03 * v_ideal, "rolling speed %.3f vs %.3f", v_roll, v_ideal);
    CHECK(s.ball_velocity().x < 0, "ball should be thrown toward -x");
    CHECK(slip_end > 0.1 * speed_end, "a 2 g snap exceeds friction: the ball must skid (slip %.3f)", slip_end);
    CHECK(t_roll > 0.0 && t_roll < 0.3, "skid should turn into rolling (t_roll %.3f)", t_roll);
    CHECK(slip(s) < 1e-3, "rolling at the end (slip %.3g)", slip(s));
}

// Lift test level: shipped geometry (lid 25 mm, floor -20 mm, r 4.5 mm), a 30 x 30 mm hole over a
// 3 mm pad, landing 20 mm past the hole's far edge.
const char *kLiftLevel = R"({ "name": "Lift test", "interior": { "width": 0.150, "height": 0.068 }, "floor_z": -0.020, "lid_z": 0.025,
  "ball": { "radius": 0.0045, "start": [0.0, 0.0, -0.020] },
  "solids": [ { "id": "deck0", "kind": "deck", "material": "walnut", "min": [-0.075, -0.034, -0.0045], "max": [0.075, 0.034, -0.0005] } ],
  "holes": [ { "solid": "deck0", "shape": "rect", "min": [-0.010, -0.015], "max": [0.020, 0.015] } ],
  "lifts": [ { "id": "lift0", "pos": [0.0, 0.0], "radius": 0.003, "to": [0.040, 0.0] } ] })";

std::string without_lifts(const char *json) {
    std::string j = json;
    size_t p = j.find(",\n  \"lifts\"");
    if (p == std::string::npos) { std::printf("    test bug: no lifts key\n"); std::exit(2); }
    return j.substr(0, p) + " }";
}

struct LiftRun { int launches = 0, lands = 0, floor_hits = 0; bool launch_before_land = false; Vec3 land_pos{0, 0, 0};
                 float launch_speed = 0, max_top = -1; };

// Rest on the pad, then one 60 Hz frame of board-normal linear acceleration `a_g` (in g), then 1.5 s.
LiftRun lift_run(Sim &s, float a_g, Input base, int jolt_frames = 1, bool hold_on_pad = true) {
    LiftRun r;
    const Vec3 pad{0.0f, 0.0f, -0.020f + 0.0045f};
    for (int i = 0; i < 60; ++i) {   // settle the filter, ball held on the pad
        s.step(base, 1.0f / 60);
        if (hold_on_pad) s.set_ball_state(pad, {0, 0, 0});
    }
    if (hold_on_pad) { s.step(base, 1.0f / 480); s.set_ball_state(pad, {0, 0, 0}); s.step(base, 1.0f / 480); }
    drain(s);
    for (int i = 0; i < 90; ++i) {
        Input in = base;
        if (i < jolt_frames) in.linear_accel.z = -a_g * kG;
        s.step(in, 1.0f / 60);
        r.max_top = std::fmax(r.max_top, s.ball_center().z + 0.0045f);
        for (auto &e : drain(s)) {
            if (e.type == EventType::LiftLaunch) { ++r.launches; r.launch_speed = e.impulse; CHECK(e.id == 0, "LiftLaunch id %d", e.id); }
            if (e.type == EventType::Land) { if (r.launches && !r.lands) { r.launch_before_land = true; r.land_pos = e.pos; } ++r.lands; }
            if (e.type == EventType::FloorHit) ++r.floor_hits;
        }
    }
    return r;
}

void test_lift_launch_lands_at_target() {
    Level L = load_or_die(kLiftLevel);
    CHECK(L.lifts().size() == 1, "lifts parsed");
    if (L.lifts().empty()) return;
    const Lift &lf = L.lifts()[0];
    CHECK(lf.to_solid == 0 && std::fabs(lf.to_z - (-0.0005f)) < 1e-7f, "landing resolved to deck0 top (%d, %.5f)", lf.to_solid, lf.to_z);
    Sim s(L);
    s.recalibrate(flat().gravity);
    LiftRun r = lift_run(s, 1.0f, flat());
    float dx = r.land_pos.x - 0.040f, dy = r.land_pos.y - 0.0f;
    float miss = std::sqrt(dx * dx + dy * dy);
    std::printf("    lift: launch %.3f m/s, landed at (%.4f, %.4f, %.4f), miss %.2f mm, ball top peak %.4f (lid 0.025), lands %d\n",
                r.launch_speed, r.land_pos.x, r.land_pos.y, r.land_pos.z, miss * 1000, r.max_top, r.lands);
    CHECK(r.launches == 1, "expected one LiftLaunch, got %d", r.launches);
    CHECK(r.launch_before_land, "LiftLaunch then Land");
    CHECK(miss < 0.002f, "landed %.2f mm from `to`", miss * 1000);
    CHECK(std::fabs(r.land_pos.z - (-0.0005f)) < 1e-4f, "landed on the deck top (z %.5f)", r.land_pos.z);
    CHECK(r.max_top <= 0.025f - 0.0045f - 0.001f + 1e-4f, "apex: ball top %.4f must stay <= lid - r - 1 mm", r.max_top);
    CHECK(s.ball_center().z > 0.0035f, "ball ends on the upper deck (z %.4f)", s.ball_center().z);
    CHECK(!s.lift_in_flight(), "flight state cleared after landing");
    // the launch is set directly: not limited by the 3 g pseudo-force clamp
    CHECK(r.launch_speed > 0.7f, "launch speed %.3f", r.launch_speed);
}

void test_lift_threshold() {
    Sim s(load_or_die(kLiftLevel));
    s.recalibrate(flat().gravity);
    LiftRun under = lift_run(s, 0.79f, flat());
    CHECK(under.launches == 0, "0.79 g fired the pad (threshold 0.8 g)");
    CHECK(s.ball_center().z < -0.015f, "ball stays on the floor (z %.4f)", s.ball_center().z);
    Sim t(load_or_die(kLiftLevel));
    t.recalibrate(flat().gravity);
    LiftRun over = lift_run(t, 0.81f, flat());
    CHECK(over.launches == 1, "0.81 g should fire the pad");
    // the other sign (a thump toward the viewer) fires it too
    Sim u(load_or_die(kLiftLevel));
    u.recalibrate(flat().gravity);
    LiftRun neg = lift_run(u, -1.0f, flat());
    CHECK(neg.launches == 1, "a +z jolt of 1 g should also fire the pad");
}

void test_lift_off_pad_unchanged() {
    // Identical trajectories with and without the `lifts` key when the ball is not on the pad:
    // on the floor 12 mm off the pad (outside the capture zone), and on the upper deck, under tilt and a 2 g jolt.
    std::string with = kLiftLevel, without = without_lifts(kLiftLevel);
    for (int scen = 0; scen < 2; ++scen) {
        std::string a = with, b = without;
        if (scen == 1)
            for (std::string *j : {&a, &b}) j->replace(j->find("[0.0, 0.0, -0.020]"), 18, "[-0.050, 0.0, -0.0005]");
        else
            for (std::string *j : {&a, &b}) j->replace(j->find("[0.0, 0.0, -0.020]"), 18, "[0.0, 0.012, -0.020]");   // outside the 6 mm capture zone
        Sim sa(load_or_die(a.c_str())), sb(load_or_die(b.c_str()));
        sa.recalibrate(flat().gravity);
        sb.recalibrate(flat().gravity);
        bool same = true;
        int ev_a = 0, ev_b = 0;
        for (int i = 0; i < 180; ++i) {
            Input in{{0.4f, 0.2f, -9.80f}, {0, 0, 0}};
            if (i >= 30 && i < 33) in.linear_accel.z = -2.0f * kG;
            sa.step(in, 1.0f / 60);
            sb.step(in, 1.0f / 60);
            Vec3 ca = sa.ball_center(), cb = sb.ball_center(), va = sa.ball_velocity(), vb = sb.ball_velocity();
            same = same && ca.x == cb.x && ca.y == cb.y && ca.z == cb.z && va.x == vb.x && va.y == vb.y && va.z == vb.z;
            ev_a += int(drain(sa).size());
            ev_b += int(drain(sb).size());
        }
        CHECK(same && ev_a == ev_b, "scenario %d: trajectory differs with lifts present (events %d vs %d)", scen, ev_a, ev_b);
    }
}

void test_lift_rearm() {
    Sim s(load_or_die(kLiftLevel));
    s.recalibrate(flat().gravity);
    // a jolt held for 6 frames (100 ms) fires once
    LiftRun r = lift_run(s, 1.5f, flat(), 6);
    CHECK(r.launches == 1, "a long jolt fired %d times", r.launches);
    CHECK(s.ball_center().z > 0.0035f, "landed on the deck");
    // back onto the pad: it has left, so the pad is armed again
    LiftRun again = lift_run(s, 1.0f, flat());
    CHECK(again.launches == 1, "re-armed pad should fire again (%d)", again.launches);
    // immediately after the launch step the pad is disarmed
    Sim t(load_or_die(kLiftLevel));
    t.recalibrate(flat().gravity);
    for (int i = 0; i < 30; ++i) t.step(flat(), 1.0f / 60);
    CHECK(t.lift_armed(0), "armed while resting");
    Input j = flat();
    j.linear_accel.z = -kG;
    t.step(j, 1.0f / 480);
    CHECK(!t.lift_armed(0) && t.lift_in_flight(), "disarmed and in flight right after the launch");
}

void test_lift_tilted_board() {
    struct Tilt { float gx, gy; const char *name; };
    const float s10 = float(kG * std::sin(10 * kPi / 180)), c10 = float(kG * std::cos(10 * kPi / 180));
    for (Tilt t : {Tilt{-s10, 0, "-x (toward the hole)"}, Tilt{s10, 0, "+x"}, Tilt{0, s10, "+y"}, Tilt{0, -s10, "-y"}}) {
        Sim s(load_or_die(kLiftLevel));
        s.recalibrate(flat().gravity);
        Input base{{t.gx, t.gy, -c10}, {0, 0, 0}};
        LiftRun r = lift_run(s, 1.0f, base);
        bool on_deck = r.lands >= 1 && std::fabs(r.land_pos.z - (-0.0005f)) < 1e-4f &&
                       !(r.land_pos.x > -0.010f && r.land_pos.x < 0.020f && std::fabs(r.land_pos.y) < 0.015f);
        std::printf("    lift tilted 10 deg %s: landed at (%.4f, %.4f, %.4f)\n", t.name, r.land_pos.x, r.land_pos.y, r.land_pos.z);
        CHECK(r.launches == 1 && on_deck, "tilted %s: did not land on the deck", t.name);
    }
}

void test_lift_malformed() {
    std::string good = kLiftLevel;
    auto lifts = [&](const std::string &arr) { return without_lifts(kLiftLevel).substr(0, without_lifts(kLiftLevel).size() - 2) + ",\n  \"lifts\": " + arr + " }"; };
    struct Case { const char *what; std::string json; const char *expect; };
    std::vector<Case> cases = {
        {"not an array", lifts("{}"), "lifts"},
        {"missing to", lifts(R"([{ "id": "a", "pos": [0, 0], "radius": 0.003 }])"), "missing \"to\""},
        {"zero radius", lifts(R"([{ "id": "a", "pos": [0, 0], "radius": 0, "to": [0.04, 0] }])"), "radius"},
        {"short pos", lifts(R"([{ "id": "a", "pos": [0], "radius": 0.003, "to": [0.04, 0] }])"), "pos"},
        {"duplicate id", lifts(R"([{ "id": "a", "pos": [0, 0], "radius": 0.003, "to": [0.04, 0] }, { "id": "a", "pos": [0, 0], "radius": 0.003, "to": [0.04, 0] }])"), "duplicate"},
        {"to over a hole", lifts(R"([{ "id": "a", "pos": [0, 0], "radius": 0.003, "to": [0.005, 0] }])"), "not on top of any solid"},
        {"to near the hole edge", lifts(R"([{ "id": "a", "pos": [0, 0], "radius": 0.003, "to": [0.025, 0] }])"), "from any hole or edge"},
        {"pad under solid deck", lifts(R"([{ "id": "under", "pos": [-0.050, 0], "radius": 0.003, "to": [0.04, 0] }])"), "\"under\""},
        {"pad too big for the hole", lifts(R"([{ "id": "big", "pos": [0, 0], "radius": 0.012, "to": [0.04, 0] }])"), "edge passes within"},
        {"pad outside frame", lifts(R"([{ "id": "a", "pos": [0.074, 0], "radius": 0.003, "to": [0.04, 0] }])"), "outside the frame"},
        {"lid too low", [&] { std::string j = lifts(R"([{ "id": "low", "pos": [0, 0], "radius": 0.003, "to": [0.04, 0] }])");
                              j.replace(j.find("\"lid_z\": 0.025"), 14, "\"lid_z\": 0.012"); return j; }(), "lid is too low"},
    };
    for (const Case &c : cases) {
        Level L;
        std::string err;
        bool ok = load_level(c.json.data(), c.json.size(), L, err);
        CHECK(!ok, "%s: should fail", c.what);
        CHECK(err.find(c.expect) != std::string::npos, "%s: error '%s' lacks '%s'", c.what, err.c_str(), c.expect);
    }
    // a valid lift round-trips through save_level
    Level a = load_or_die(kLiftLevel);
    std::string js = save_level(a);
    Level b;
    std::string err;
    CHECK(load_level(js.data(), js.size(), b, err) && b.lifts().size() == 1 && b.lifts()[0].to.x == a.lifts()[0].to.x &&
          save_level(b) == js, "lift round-trip: %s", err.c_str());
    // a level without lifts saves with no lifts key (unchanged output)
    CHECK(save_level(load_or_die(kLevel)).find("lifts") == std::string::npos, "no lifts key when there are none");
    std::printf("    e.g. %s\n", [&] { std::string e; Level l; std::string j = cases[8].json; load_level(j.data(), j.size(), l, e); return e; }().c_str());
}

// ---------------------------------------------------------------------------
// Lift-pad detent, on the shipped levels' pads
struct RealPad { std::string level; Level L; size_t idx; };

std::vector<RealPad> real_pads() {
    std::vector<RealPad> out;
#ifdef MARBLE_LEVELS_DIR
    for (const char *f : {"first_drop", "long_way_down", "second_floor"}) {
        std::ifstream in(std::string(MARBLE_LEVELS_DIR) + "/" + f + ".json");
        if (!in) { std::printf("    (skip: levels/%s.json not found)\n", f); continue; }
        std::stringstream ss;
        ss << in.rdbuf();
        std::string js = ss.str(), err;
        Level L;
        if (!load_level(js.data(), js.size(), L, err)) {
            ++g_failures;
            std::printf("    FAIL levels/%s.json does not load: %s\n", f, err.c_str());
            continue;
        }
        for (size_t i = 0; i < L.lifts().size(); ++i) out.push_back({f, L, i});
    }
#endif
    return out;
}

bool floor_start_ok(const Level &L, float x, float y) {
    float r = L.ball_radius(), z = L.floor_z() + r;
    if (std::fabs(x) > L.interior_width() / 2 - r || std::fabs(y) > L.interior_height() / 2 - r) return false;
    for (const Solid &s : L.solids()) {
        if (s.min.z > z + r || s.max.z < z - r) continue;
        float cx = std::fmax(s.min.x, std::fmin(x, s.max.x)), cy = std::fmax(s.min.y, std::fmin(y, s.max.y));
        if (std::hypot(x - cx, y - cy) < r + 1e-4f) return false;
    }
    return true;
}

Input tilt_dir(double deg, double az) {
    double t = deg * kPi / 180;
    return {{float(kG * std::sin(t) * std::cos(az)), float(kG * std::sin(t) * std::sin(az)), float(-kG * std::cos(t))}, {0, 0, 0}};
}

// Ball enters the capture zone at its edge, heading for the pad centre at `speed`.
bool capture_run(const RealPad &P, double dir, float speed, const Input &in, Tuning *t = nullptr, Vec3 *end = nullptr) {
    const Lift &lf = P.L.lifts()[P.idx];
    float z = P.L.floor_z() + P.L.ball_radius(), R = lf.capture_radius;
    float dx = float(std::cos(dir)), dy = float(std::sin(dir));
    float sx = lf.pos.x - R * dx, sy = lf.pos.y - R * dy;
    Sim s(P.L);
    if (t) s.set_tuning(*t);
    s.recalibrate(flat().gravity);
    for (int i = 0; i < 60; ++i) { s.step(in, 1.0f / 60); s.set_ball_state({sx, sy, z}, {0, 0, 0}); }
    s.set_ball_state({sx, sy, z}, {speed * dx, speed * dy, 0});
    run(s, in, 3.0);
    Vec3 c = s.ball_center(), v = s.ball_velocity();
    if (end) *end = c;
    return std::hypot(v.x, v.y) < 1e-3f && std::hypot(c.x - lf.pos.x, c.y - lf.pos.y) <= lf.radius;
}

void test_detent_capture_real_pads() {
    auto pads = real_pads();
    CHECK(pads.size() == 4, "expected the four shipped pads, found %zu", pads.size());
    for (const RealPad &P : pads) {
        const Lift &lf = P.L.lifts()[P.idx];
        int ok = 0, n = 0, blocked = 0;
        for (int di = 0; di < 8; ++di) {
            double dir = di * kPi / 4;
            float R = lf.capture_radius;
            if (!floor_start_ok(P.L, lf.pos.x - R * float(std::cos(dir)), lf.pos.y - R * float(std::sin(dir)))) { ++blocked; continue; }
            for (float sp : {0.06f, 0.15f}) {
                // level, 3 deg downhill along the entry, 3 deg across it
                for (int k = 0; k < 3; ++k) {
                    Input in = k == 0 ? flat() : tilt_dir(3.0, dir + (k == 1 ? 0.0 : kPi / 2));
                    bool good = capture_run(P, dir, sp, in);
                    ++n;
                    ok += good;
                    CHECK(good, "%s %s: entry %.0f deg at %.2f m/s, tilt case %d not captured", P.level.c_str(), lf.id.c_str(),
                          dir * 180 / kPi, sp, k);
                }
            }
        }
        std::printf("    %-13s %-9s pad r %.1f mm, capture R %.1f mm: captured %d/%d (%d of 8 entry directions blocked by walls)\n",
                    P.level.c_str(), lf.id.c_str(), lf.radius * 1000, lf.capture_radius * 1000, ok, n, blocked);
        CHECK(n > 0, "%s: no reachable entry direction", lf.id.c_str());
    }
}

void test_detent_release_and_tremor() {
    for (const RealPad &P : real_pads()) {
        const Lift &lf = P.L.lifts()[P.idx];
        float z = P.L.floor_z() + P.L.ball_radius();
        double worst = 0;
        int wall = 0;
        for (int di = 0; di < 8; ++di) {
            Sim s(P.L);
            s.recalibrate(flat().gravity);
            Input in = tilt_dir(6.0, di * kPi / 4);
            for (int i = 0; i < 60; ++i) { s.step(in, 1.0f / 60); s.set_ball_state({lf.pos.x, lf.pos.y, z}, {0, 0, 0}); }
            double t = 0;
            bool out = false, off_pad = false;
            while (t < 0.5 && !out) {
                s.step(in, 1.0f / 480);
                t += 1.0 / 480;
                Vec3 c = s.ball_center();
                double rho = std::hypot(c.x - lf.pos.x, c.y - lf.pos.y);
                off_pad = rho > lf.radius;
                if (rho > lf.capture_radius) out = true;
                else if (off_pad && t > 0.05 && std::hypot(s.ball_velocity().x, s.ball_velocity().y) < 1e-4f) { out = true; ++wall; }
            }
            worst = std::fmax(worst, t);
            CHECK(out && off_pad, "%s %s: 6 deg tilt toward %d deg did not roll the ball out within 0.5 s", P.level.c_str(),
                  lf.id.c_str(), di * 45);
        }
        // hand tremor: +-1 deg wobble at 4 Hz on top of a 2 deg hold, gravity noise, linear-accel noise
        Sim s(P.L);
        s.recalibrate(flat().gravity);
        unsigned rng = 777;
        auto noise = [&](float amp) { rng = rng * 1664525u + 1013904223u; return amp * (float((rng >> 8) & 0xFFFF) / 32768.0f - 1.0f); };
        float max_rho = 0;
        for (int i = 0; i < 600; ++i) {
            double t = i / 60.0;
            Input in = tilt_dir(2.0 + 1.0 * std::sin(2 * kPi * 4 * t), 0.7 + 0.3 * std::sin(2 * kPi * 1.3 * t));
            in.gravity.x += noise(0.05f); in.gravity.y += noise(0.05f);
            in.linear_accel = {noise(0.3f), noise(0.3f), noise(0.3f)};
            s.step(in, 1.0f / 60);
            if (i < 60) s.set_ball_state({lf.pos.x, lf.pos.y, z}, {0, 0, 0});
            else max_rho = std::fmax(max_rho, std::hypot(s.ball_center().x - lf.pos.x, s.ball_center().y - lf.pos.y));
        }
        std::printf("    %-13s %-9s release at 6 deg: worst %.0f ms (%d of 8 directions stop against a floor wall inside the zone); "
                    "tremor: max offset %.2f mm (pad r %.1f)\n",
                    P.level.c_str(), lf.id.c_str(), worst * 1000, wall, max_rho * 1000, lf.radius * 1000);
        CHECK(max_rho <= lf.radius, "%s: tremor shook the ball off the pad (%.2f mm)", lf.id.c_str(), max_rho * 1000);
    }
}

void test_detent_fast_crossing_and_isolation() {
    for (const RealPad &P : real_pads()) {
        const Lift &lf = P.L.lifts()[P.idx];
        float z = P.L.floor_z() + P.L.ball_radius(), R = lf.capture_radius;
        double worst_defl = 0;
        int n = 0;
        for (int di = 0; di < 8; ++di) {
            double dir = di * kPi / 4;
            float dx = float(std::cos(dir)), dy = float(std::sin(dir));
            for (float lat : {0.0f, 0.003f}) {
                float sx = lf.pos.x - R * dx - lat * dy, sy = lf.pos.y - R * dy + lat * dx;
                if (!floor_start_ok(P.L, sx, sy)) continue;
                Vec3 endp[2], endv[2];
                for (int on = 0; on < 2; ++on) {
                    Sim s(P.L);
                    Tuning t;
                    if (!on) { t.lift_detent_accel = 0; t.lift_detent_damping = 0; }
                    s.set_tuning(t);
                    s.recalibrate(flat().gravity);
                    for (int i = 0; i < 10; ++i) { s.step(flat(), 1.0f / 60); s.set_ball_state({sx, sy, z}, {0, 0, 0}); }
                    // a ball already rolling at 0.4 m/s (w = v / r)
                    s.set_ball_state({sx, sy, z}, {0.4f * dx, 0.4f * dy, 0});
                    double along = 0;
                    for (int i = 0; i < 480 && along < 2 * R + 0.001; ++i) {
                        s.step(flat(), 1.0f / 480);
                        along = (s.ball_center().x - sx) * dx + (s.ball_center().y - sy) * dy;
                    }
                    endp[on] = s.ball_center();
                    endv[on] = s.ball_velocity();
                }
                if (std::hypot(endv[0].x, endv[0].y) < 0.2) continue;   // path blocked by a wall even without the detent
                ++n;
                double defl = std::fabs(-(endp[1].x - endp[0].x) * dy + (endp[1].y - endp[0].y) * dx);
                worst_defl = std::fmax(worst_defl, defl);
                CHECK(std::hypot(endv[1].x, endv[1].y) > 0.1, "%s: 0.4 m/s crossing nearly captured (%.3f m/s)", lf.id.c_str(),
                      std::hypot(endv[1].x, endv[1].y));
            }
        }
        std::printf("    %-13s %-9s 0.4 m/s crossings: %d free paths, max lateral deflection %.2f mm\n", P.level.c_str(), lf.id.c_str(), n,
                    worst_defl * 1000);
        CHECK(worst_defl < 0.002, "%s: deflection %.2f mm", lf.id.c_str(), worst_defl * 1000);
    }
    // no effect off-pad: a level with lifts, ball rolling on the floor outside every capture zone, matches
    // the same level without lifts bit for bit (also covered by test_lift_off_pad_unchanged)
    std::string a = kLiftLevel, b = without_lifts(kLiftLevel);
    for (std::string *j : {&a, &b}) j->replace(j->find("[0.0, 0.0, -0.020]"), 18, "[-0.040, -0.020, -0.020]");
    Sim sa(load_or_die(a.c_str())), sb(load_or_die(b.c_str()));
    sa.recalibrate(flat().gravity);
    sb.recalibrate(flat().gravity);
    bool same = true;
    for (int i = 0; i < 240; ++i) {
        Input in = tilt_dir(2.0, kPi);   // rolls away from the pad
        sa.step(in, 1.0f / 60);
        sb.step(in, 1.0f / 60);
        same = same && sa.ball_center().x == sb.ball_center().x && sa.ball_center().y == sb.ball_center().y;
    }
    CHECK(same, "detent changed a trajectory outside every capture zone");
}

}  // namespace

int main() {
    struct T { const char *name; void (*fn)(); };
    T tests[] = {
        {"slope acceleration = 5/7 g sin(theta)", test_slope_acceleration},
        {"tilt: level pose follows after a steep start", test_retare_after_steep_start},
        {"tilt: level pose follows after a pick-up", test_retare_after_pick_up},
        {"rest on level deck, 10 s, zero drift", test_rest_on_level_deck},
        {"no tunnelling through a 3 mm wall", test_no_tunnelling},
        {"falls through a hole larger than the ball (Drop, Land)", test_fall_through_big_hole},
        {"held by a hole smaller than the ball", test_small_hole_holds_ball},
        {"tare: 40-degree holding pose reads level", test_tare_holding_pose},
        {"tilt saturates near 18 degrees", test_tilt_saturation},
        {"slow re-centre while resting", test_recentre_while_resting},
        {"linear acceleration pseudo-force", test_linear_accel_pseudo_force},
        {"gems then exit", test_gems_and_exit},
        {"roll ticks, rolling resistance stops the ball", test_roll_ticks_and_rest},
        {"bounce and rest threshold", test_bounce_and_rest_threshold},
        {"level round-trip", test_level_round_trip},
        {"malformed input gives errors", test_malformed},
        {"frame-rate independence", test_frame_rate_independence},
        {"noisy sensors at rest", test_noisy_sensors_at_rest},
        {"deck seams and wall bases are smooth", test_seam_is_smooth},
        {"contract example level + timing", test_contract_example_and_timing},
        {"jolt: 2 g x 40 ms hop, analytic peak, Land, bounces, lid", test_jolt_hop},
        {"jolt: no input never lifts", test_no_input_never_lifts},
        {"jolt: sideways snap skids then rolls", test_sideways_jolt_skids_then_rolls},
        {"lift: launch from the pad lands at `to` (LiftLaunch, Land)", test_lift_launch_lands_at_target},
        {"lift: trigger threshold", test_lift_threshold},
        {"lift: off-pad behaviour identical with and without lifts", test_lift_off_pad_unchanged},
        {"lift: re-arm", test_lift_rearm},
        {"lift: tilted board still lands on the deck", test_lift_tilted_board},
        {"lift: malformed lifts rejected, round-trip", test_lift_malformed},
        {"detent: capture on the four shipped pads", test_detent_capture_real_pads},
        {"detent: release at 6 deg, hold under tremor", test_detent_release_and_tremor},
        {"detent: fast crossing deflects < 2 mm, no effect off-pad", test_detent_fast_crossing_and_isolation},
    };
    for (const T &t : tests) {
        int before = g_failures;
        std::printf("[ RUN  ] %s\n", t.name);
        t.fn();
        std::printf("[ %s ] %s\n", g_failures == before ? " OK " : "FAIL", t.name);
    }
    std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
