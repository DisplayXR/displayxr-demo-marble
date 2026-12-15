#include <algorithm>
#include <cmath>

#include "geom.h"
#include "marble/marble.h"

namespace marble {

using geom::D2;
using geom::D3;

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kH = 1.0 / double(kStepHz);
constexpr double kSlop = 5e-5;          // m: contacts within this gap are "touching" (speculative)
constexpr int kSolverIters = 6;
constexpr int kIdUnknown = -100;     // no supporting surface seen yet

inline D3 ld(const double a[3]) { return {a[0], a[1], a[2]}; }
inline void st(double a[3], D3 v) { a[0] = v.x; a[1] = v.y; a[2] = v.z; }
inline double deg(double r) { return r * 180.0 / kPi; }
inline double rad(double d) { return d * kPi / 180.0; }

double wrap_pi(double a) {
    while (a > kPi) a -= 2 * kPi;
    while (a < -kPi) a += 2 * kPi;
    return a;
}

// Device pose from gravity: pitch about the device x axis (holding tilt), then roll about the
// device's own y axis. Roll is unobservable when the device is near vertical, so its weight
// fades out there (returned in `roll_w`).
void pose_from_gravity(D3 d, double &pitch, double &roll, double &roll_w) {
    double hz = std::sqrt(d.x * d.x + d.z * d.z);
    pitch = std::atan2(-d.y, hz);
    roll = std::atan2(d.x, -d.z);
    roll_w = std::min(1.0, (hz / 0.3) * (hz / 0.3));
}

// Exact exponential smoothing factor (frame-rate independent form of the One-Euro alpha).
double one_euro_alpha(double cutoff_hz, double dt) {
    double tau = 1.0 / (2 * kPi * std::max(cutoff_hz, 1e-3));
    return 1.0 - std::exp(-dt / tau);
}

}  // namespace

struct Sim::Contact {
    D3 n;          // unit normal, surface -> ball centre
    D3 point;      // surface point
    double dist;   // centre-to-surface distance
    int id;        // solid index or kId*
    double e;      // restitution
    double jn = 0, vn0 = 0;
    bool bounce = false;
};

Sim::Sim(const Level &level) : level_(level) {
    const double r = level_.ball_radius();
    holes_by_solid_.resize(level_.solids().size());
    for (size_t i = 0; i < level_.holes().size(); ++i) {
        int s = level_.holes()[i].solid;
        if (s >= 0 && size_t(s) < holes_by_solid_.size()) holes_by_solid_[size_t(s)].push_back(int(i));
    }
    set_tuning(tuning_);
    (void)r;
    reset();
}

void Sim::set_tuning(const Tuning &t) {
    tuning_ = t;
    const double r = level_.ball_radius();
    mass_ = tuning_.ball_density * (4.0 / 3.0) * kPi * r * r * r;
    if (!(mass_ > 0)) mass_ = 1e-3;
    inertia_ = 0.4 * mass_ * r * r;
    if (!(inertia_ > 0)) inertia_ = 1e-9;
}

void Sim::reset() {
    Vec3 c = level_.ball_start_center();
    State s{};
    s.p[0] = c.x; s.p[1] = c.y; s.p[2] = c.z;
    s.q[3] = 1;
    cur_ = prev_ = s;
    accum_ = 0;
    events_.clear();
    gem_got_.assign(level_.gems().size(), 0);
    lift_armed_.assign(level_.lifts().size(), 1);
    lift_flight_ = lift_airborne_ = false;
    exit_reached_ = false;
    on_surface_ = false;
    support_id_ = kIdUnknown;
    support_top_ = c.z - level_.ball_radius();
    rest_timer_ = 0;
    roll_accum_ = 0;
    falling_ = false;
    dropped_ = false;
    was_support_ = false;
    leave_z_ = flight_max_ = c.z;
}

void Sim::set_ball_state(const Vec3 &center, const Vec3 &velocity) {
    cur_.p[0] = center.x; cur_.p[1] = center.y; cur_.p[2] = center.z;
    cur_.v[0] = velocity.x; cur_.v[1] = velocity.y; cur_.v[2] = velocity.z;
    cur_.w[0] = cur_.w[1] = cur_.w[2] = 0;
    prev_ = cur_;
    accum_ = 0;
    falling_ = false;
    dropped_ = false;
    was_support_ = false;
    leave_z_ = flight_max_ = center.z;
    support_id_ = kIdUnknown;
    support_top_ = center.z - level_.ball_radius();
}

// ---------------------------------------------------------------------------
// Tilt input model
// ---------------------------------------------------------------------------
void Sim::do_tare(const Vec3 &g) {
    D3 d = geom::normalize(D3(g), D3{0, 0, -1});
    tared_ = true;
    exit_timer_ = 0;
    double tilt = std::acos(std::clamp(-d.z, -1.0, 1.0));
    true_gravity_ = tuning_.true_gravity_when_flat && deg(tilt) < tuning_.flat_threshold_deg;
    double p, r, w;
    pose_from_gravity(d, p, r, w);
    tare_pitch_ = true_gravity_ ? 0.0f : float(p);
    tare_roll_ = true_gravity_ ? 0.0f : float(r * w);
}

void Sim::recalibrate(const Vec3 &gravity_now) {
    D3 g(gravity_now);
    if (geom::len(g) < 1.0) return;   // no usable sample
    g_filt_ = gravity_now;
    g_raw_prev_ = gravity_now;
    g_dfilt_ = 0;
    filt_init_ = true;
    do_tare(gravity_now);
}

void Sim::update_input(const Input &in, float dt) {
    const Tuning &T = tuning_;
    D3 raw(in.gravity);
    bool have = geom::len(raw) >= 1.0 && std::isfinite(raw.x) && std::isfinite(raw.y) && std::isfinite(raw.z);
    if (have) {
        if (!filt_init_) {
            g_filt_ = in.gravity;
            g_raw_prev_ = in.gravity;
            g_dfilt_ = 0;
            filt_init_ = true;
        } else if (dt > 0) {
            // One-Euro filter with a shared cutoff for the 3 components (keeps direction coherent).
            D3 dx = (raw - D3(g_raw_prev_)) * (1.0 / dt);
            double ad = one_euro_alpha(T.filter_dcutoff_hz, dt);
            g_dfilt_ = float(g_dfilt_ + ad * (geom::len(dx) - g_dfilt_));
            double cutoff = T.filter_min_cutoff_hz + T.filter_beta * g_dfilt_;
            double a = one_euro_alpha(cutoff, dt);
            D3 f = D3(g_filt_) + (raw - D3(g_filt_)) * a;
            g_filt_ = f.f();
            g_raw_prev_ = in.gravity;
        }
        if (!tared_) do_tare(g_filt_);
    }

    D3 dir = geom::normalize(D3(g_filt_), D3{0, 0, -1});
    double raw_tilt = std::acos(std::clamp(-dir.z, -1.0, 1.0));

    if (true_gravity_ && dt > 0) {
        if (deg(raw_tilt) > T.true_gravity_exit_deg) {
            exit_timer_ += dt;
            if (exit_timer_ >= T.true_gravity_exit_s) {
                double p, r, w;
                pose_from_gravity(dir, p, r, w);
                true_gravity_ = false;
                tare_pitch_ = float(p);
                tare_roll_ = float(r * w);
                exit_timer_ = 0;
            }
        } else {
            exit_timer_ = 0;
        }
    }

    double pitch, roll, roll_w;
    pose_from_gravity(dir, pitch, roll, roll_w);
    auto virtual_dir = [&]() {
        if (true_gravity_) return dir;
        double pe = pitch - tare_pitch_;
        double re = wrap_pi(roll - tare_roll_) * roll_w;
        return D3{std::cos(pe) * std::sin(re), -std::sin(pe), -std::cos(pe) * std::cos(re)};
    };
    D3 v = virtual_dir();
    double theta = std::acos(std::clamp(-v.z, -1.0, 1.0));

    // A pose held still well away from level is how the player is holding the device, not a
    // steering tilt (a steady 12 degrees crosses the whole board in under half a second): make it level.
    // Covers a flat start followed by picking the device up.
    if (dt > 0 && T.steady_retare_s > 0) {
        double moved = std::acos(std::clamp(geom::dot(dir, D3(steady_anchor_)), -1.0, 1.0));
        if (deg(moved) > T.steady_window_deg) {
            steady_anchor_ = dir.f();
            steady_timer_ = 0;
        } else {
            steady_timer_ += dt;
        }
        if (deg(theta) > T.steady_retare_deg && steady_timer_ >= T.steady_retare_s) {
            do_tare(g_filt_);
            v = virtual_dir();
            theta = std::acos(std::clamp(-v.z, -1.0, 1.0));
        }
    }

    // Held far past saturation (for example the game started at a steep pose and the device was
    // then laid flat): more tilt changes nothing there, so take the held pose as level.
    if (!true_gravity_ && dt > 0 && T.retare_s > 0) {
        if (deg(theta) > T.retare_tilt_deg) {
            exit_timer_ += dt;
            if (exit_timer_ >= T.retare_s) {
                do_tare(g_filt_);
                v = virtual_dir();
                theta = std::acos(std::clamp(-v.z, -1.0, 1.0));
            }
        } else {
            exit_timer_ = 0;
        }
    }

    // Slow re-centre of the tare while the ball rests and the tilt is small.
    if (!true_gravity_ && dt > 0 && rest_timer_ >= T.rest_time_s && deg(theta) < T.recentre_max_tilt_deg &&
        T.recentre_tau_s > 0) {
        double k = 1.0 - std::exp(-double(dt) / T.recentre_tau_s);
        tare_pitch_ = float(tare_pitch_ + k * (pitch - tare_pitch_));
        tare_roll_ = float(wrap_pi(tare_roll_ + k * wrap_pi(roll - tare_roll_) * roll_w));
        v = virtual_dir();
        theta = std::acos(std::clamp(-v.z, -1.0, 1.0));
    }

    // Smooth saturation of the tilt angle; azimuth preserved.
    double sat = rad(std::max(T.tilt_saturation_deg, 0.1f));
    double nexp = std::max(1.0f, T.tilt_saturation_sharpness);
    double te = theta / std::pow(1.0 + std::pow(theta / sat, nexp), 1.0 / nexp);
    D2 hz{v.x, v.y};
    double hl = geom::len(hz);
    D2 hd = hl > 1e-12 ? hz * (1.0 / hl) : D2{0, 0};
    double G = double(T.gravity) * T.gravity_scale;
    g_eff_ = D3{G * std::sin(te) * hd.x, G * std::sin(te) * hd.y, -G * std::cos(te)}.f();

    // Linear acceleration -> pseudo-force (device frame). Unfiltered by default: a hand jolt is
    // 20-60 ms long and must reach the integrator whole. Dead zone, then clamp.
    D3 la(in.linear_accel);
    if (!(std::isfinite(la.x) && std::isfinite(la.y) && std::isfinite(la.z))) la = {0, 0, 0};
    if (T.accel_cutoff_hz > 0 && dt > 0) {
        double a = one_euro_alpha(T.accel_cutoff_hz, dt);
        a_filt_ = (D3(a_filt_) + (la - D3(a_filt_)) * a).f();
    } else {
        a_filt_ = la.f();
    }
    D3 af(a_filt_);
    double m = geom::len(af);
    // Dead zone that is continuous and returns to full strength: 0 below dz, linear ramp
    // (slope 2) from dz to 2dz, identity above 2dz. Noise is removed, a jolt is not attenuated.
    double dz = std::max(0.0, double(T.accel_deadzone));
    double m2 = m >= 2 * dz ? m : std::max(0.0, 2 * (m - dz));
    double clamp = double(T.accel_clamp_g) * T.gravity;
    m2 = std::min(m2 * T.accel_gain, clamp);
    D3 ps = m > 1e-9 ? af * (-m2 / m) : D3{0, 0, 0};
    pseudo_ = (ps * double(T.gravity_scale)).f();
}

float Sim::effective_tilt_deg() const {
    D3 g(g_eff_);
    double l = geom::len(g);
    if (l < 1e-9) return 0;
    return float(deg(std::acos(std::clamp(-g.z / l, -1.0, 1.0))));
}

// ---------------------------------------------------------------------------
// Contacts
// ---------------------------------------------------------------------------
double Sim::restitution_for(int id) const {
    const Tuning &T = tuning_;
    if (id == kIdFrameWall) return T.restitution_brass;
    if (id == kIdFloor) return T.restitution_brass_floor;
    if (id == kIdLid) return T.restitution_lid;
    switch (level_.solids()[size_t(id)].material) {
    case Material::Walnut: return T.restitution_walnut;
    case Material::Oak: return T.restitution_oak;
    case Material::Brass: return T.restitution_brass;
    case Material::BrassFloor: return T.restitution_brass_floor;
    }
    return 0.3;
}

void Sim::gather(const double pp[3], double query, bool all, std::vector<Contact> &out) const {
    D3 p = ld(pp);
    const double hw = level_.interior_width() * 0.5, hh = level_.interior_height() * 0.5;
    auto plane = [&](double dist, D3 n, int id) {
        if (dist < query) out.push_back({n, p - n * dist, dist, id, restitution_for(id)});
    };
    plane(p.x + hw, {1, 0, 0}, kIdFrameWall);
    plane(hw - p.x, {-1, 0, 0}, kIdFrameWall);
    plane(p.y + hh, {0, 1, 0}, kIdFrameWall);
    plane(hh - p.y, {0, -1, 0}, kIdFrameWall);
    plane(p.z - level_.floor_z(), {0, 0, 1}, kIdFloor);
    plane(level_.lid_z() - p.z, {0, 0, -1}, kIdLid);

    const Hole *local[64];
    std::vector<geom::SurfaceHit> hits;
    for (size_t si = 0; si < level_.solids().size(); ++si) {
        const Solid &s = level_.solids()[si];
        if (p.x < s.min.x - query || p.x > s.max.x + query || p.y < s.min.y - query || p.y > s.max.y + query ||
            p.z < s.min.z - query || p.z > s.max.z + query)
            continue;
        int nh = 0;
        for (int hi : holes_by_solid_[si]) {
            const Hole &h = level_.holes()[size_t(hi)];
            if (h.max.x < p.x - query || h.min.x > p.x + query || h.max.y < p.y - query || h.min.y > p.y + query)
                continue;
            if (nh < 64) local[nh++] = &h;
        }
        geom::SurfaceHit hit;
        hits.clear();
        if (!geom::holed_box_query(s, local, nh, p, query, hit, all ? &hits : nullptr)) continue;
        if (hits.empty()) hits.push_back(hit);
        double e = restitution_for(int(si));
        for (const auto &h : hits)
            if (!covered(h.point.x, h.point.y, h.point.z, si)) out.push_back({h.normal, h.point, h.dist, int(si), e});
    }
}

// A surface point that lies inside (or on) another solid is not exposed: it is an internal
// edge or face between abutting boxes (deck seams, a wall standing on a deck). Contacts there
// would be ghost bumps, so they are dropped.
bool Sim::covered(double x, double y, double z, size_t self) const {
    const D3 pt{x, y, z};
    const double eps = 1e-6;
    const Hole *local[64];
    for (size_t si = 0; si < level_.solids().size(); ++si) {
        if (si == self) continue;
        const Solid &s = level_.solids()[si];
        if (pt.x < s.min.x - eps || pt.x > s.max.x + eps || pt.y < s.min.y - eps || pt.y > s.max.y + eps ||
            pt.z < s.min.z - eps || pt.z > s.max.z + eps)
            continue;
        int nh = 0;
        for (int hi : holes_by_solid_[si])
            if (nh < 64) local[nh++] = &level_.holes()[size_t(hi)];
        if (geom::in_region(s, local, nh, {pt.x, pt.y}, eps)) return true;
    }
    return false;
}

void Sim::project_out(double pp[3]) const {
    const double r = level_.ball_radius();
    std::vector<Contact> cs;
    for (int it = 0; it < 4; ++it) {
        cs.clear();
        gather(pp, r, true, cs);
        if (cs.empty()) return;
        // deepest first
        std::sort(cs.begin(), cs.end(), [](const Contact &a, const Contact &b) { return a.dist < b.dist; });
        D3 p = ld(pp);
        for (const Contact &c : cs) {
            // re-evaluate along this normal after earlier pushes
            double pen = r - (c.dist + geom::dot(p - ld(pp), c.n));
            if (pen > 0) p += c.n * pen;
        }
        st(pp, p);
    }
}

void Sim::emit(EventType t, const Vec3 &pos, float impulse, int id) {
    if (events_.size() < 4096) events_.push_back({t, pos, impulse, id});
}

// ---------------------------------------------------------------------------
// Fixed step
// ---------------------------------------------------------------------------
void Sim::substep(double h) {
    const Tuning &T = tuning_;
    const double r = level_.ball_radius();
    const double m = mass_, I = inertia_;
    D3 p = ld(cur_.p), v = ld(cur_.v), w = ld(cur_.w);
    // During a lift flight the jolt pseudo-force is ignored (it would add to the launch).
    D3 acc = lift_flight_ ? D3(g_eff_) : ld(sub_acc_);

    // 1. external forces
    v += acc * h;

    // Lift-pad detent: centring acceleration while the ball rolls on the floor inside a capture zone.
    bool in_detent = false;
    if (!level_.lifts().empty() && !lift_flight_ && on_surface_ && std::fabs(support_top_ - level_.floor_z()) < 1e-3) {
        for (const Lift &lf : level_.lifts()) {
            double dx = p.x - lf.pos.x, dy = p.y - lf.pos.y, rho = std::sqrt(dx * dx + dy * dy), R = lf.capture_radius;
            if (!(rho < R) || !(R > 0)) continue;
            in_detent = true;
            if (rho < 1e-9) continue;
            double a = double(T.lift_detent_accel) * std::sin(kPi * rho / R);
            v += D3{-dx / rho, -dy / rho, 0} * (a * h);
        }
    }

    // 2. touching contacts (speculative within kSlop)
    std::vector<Contact> cs;
    gather(cur_.p, r + kSlop, true, cs);

    for (Contact &c : cs) {
        c.vn0 = geom::dot(v, c.n);
        double sep = c.dist - r;
        double an = std::max(0.0, -geom::dot(acc, c.n));   // accel pressing into this surface
        double thr = T.restitution_threshold + an * h;
        bool will_touch = sep <= 0 || c.vn0 * h < -sep;
        c.bounce = will_touch && c.vn0 < -thr;
    }

    // 3. sequential impulses: normal, rolling resistance, friction
    D3 jt_acc[16];
    size_t nc = std::min<size_t>(cs.size(), 16);
    for (size_t i = 0; i < nc; ++i) jt_acc[i] = {0, 0, 0};
    for (int it = 0; it < kSolverIters; ++it) {
        for (size_t i = 0; i < nc; ++i) {
            Contact &c = cs[i];
            double sep = c.dist - r;
            double target = c.bounce ? -c.e * c.vn0 : (sep > 0 ? -sep / h : 0.0);
            double vn = geom::dot(v, c.n);
            double dj = m * (target - vn);
            double nj = std::max(0.0, c.jn + dj);
            dj = nj - c.jn;
            c.jn = nj;
            v += c.n * (dj / m);

            // Coulomb friction on the contact-point slip (solid sphere: k = 7 / (2m)).
            D3 rc = c.n * (-r);
            D3 vc = v + geom::cross(w, rc);
            D3 vt = vc - c.n * geom::dot(vc, c.n);
            D3 jt = vt * (-2.0 * m / 7.0);
            D3 na = jt_acc[i] + jt;
            double lim = T.friction * c.jn;
            double nl = geom::len(na);
            if (nl > lim) na = na * (lim / nl);
            jt = na - jt_acc[i];
            jt_acc[i] = na;
            v += jt * (1.0 / m);
            w += geom::cross(rc, jt) * (1.0 / I);
        }
    }

    // Rolling and spin resistance (bounded impulses that cannot reverse the motion).
    bool support = false;
    int sup_id = kIdFloor;
    double sup_top = support_top_, sup_jn = 0;
    for (size_t i = 0; i < nc; ++i) {
        const Contact &c = cs[i];
        if (c.jn <= 0) continue;
        // rolling mode: centre tangential velocity, effective mass 7/5 m
        D3 vt = v - c.n * geom::dot(v, c.n);
        double u = geom::len(vt);
        if (u > 0) {
            double du = std::min(u, double(T.rolling_resistance) * c.jn / (1.4 * m));
            D3 dv = vt * (-du / u);
            v += dv;
            w += geom::cross(c.n, dv) * (1.0 / r);
        }
        if (in_detent && c.id == kIdFloor && u > 0) {
            // extra rolling damping, viscous above the knee speed and fading quadratically below it
            double ud = geom::len(v - c.n * geom::dot(v, c.n));
            // decel = c u (u/knee) below the knee, c u up to the cap speed, c cap above it
            double cd = T.lift_detent_damping, knee = std::max(1e-6, double(T.lift_detent_knee_speed));
            double decel = cd * std::min(ud, double(T.lift_detent_cap_speed)) * std::min(1.0, ud / knee);
            double du = std::min(ud, decel * h);
            if (ud > 0) {
                D3 vt2 = v - c.n * geom::dot(v, c.n);
                D3 dv = vt2 * (-du / ud);
                v += dv;
                w += geom::cross(c.n, dv) * (1.0 / r);
            }
        }
        double ws = geom::dot(w, c.n);
        double dws = std::min(std::fabs(ws), double(T.spin_resistance) * c.jn / I);
        w -= c.n * (ws > 0 ? dws : -dws);
        if (c.n.z > 0.5 && c.jn > sup_jn) {
            support = true;
            sup_jn = c.jn;
            sup_id = c.id;
            sup_top = c.point.z;
        }
    }
    // touching an up-facing surface counts as support even with zero impulse this step
    if (!support)
        for (size_t i = 0; i < nc; ++i)
            if (cs[i].n.z > 0.5 && cs[i].dist - r < kSlop * 0.5) {
                support = true;
                sup_id = cs[i].id;
                sup_top = cs[i].point.z;
                break;
            }

    // 4. events for impacts
    for (size_t i = 0; i < nc; ++i) {
        const Contact &c = cs[i];
        double an = std::max(0.0, -geom::dot(acc, c.n));
        double thr = T.hit_event_min_speed + an * h;
        if (!(c.vn0 < -thr) || c.jn <= 0) continue;
        bool will_touch = c.dist - r <= 0 || c.vn0 * h < -(c.dist - r);
        if (!will_touch) continue;
        EventType t;
        if (c.id == kIdLid) t = EventType::LidHit;
        else if (c.n.z > 0.7) t = falling_ ? EventType::Land : EventType::FloorHit;
        else t = EventType::WallHit;
        if (t == EventType::Land) { falling_ = false; dropped_ = false; }
        emit(t, c.point.f(), float(c.jn), c.id);
    }
    if (support && falling_) {
        // reached a lower surface gently (no impact above the event threshold)
        falling_ = false;
        dropped_ = false;
        D3 cp = p - D3{0, 0, r};
        emit(EventType::Land, cp.f(), float(sup_jn), sup_id);
    }

    // 5. integrate position (split so no sub-move exceeds 0.4 r) and orientation
    double dist = geom::len(v) * h;
    int n = std::max(1, int(std::ceil(dist / (0.4 * r))));
    double hs = h / n;
    double pp[3];
    st(pp, p);
    for (int k = 0; k < n; ++k) {
        D3 q = ld(pp) + v * hs;
        st(pp, q);
        project_out(pp);
    }
    p = ld(pp);

    // orientation: dq = 0.5 * (w, 0) * q
    {
        double qx = cur_.q[0], qy = cur_.q[1], qz = cur_.q[2], qw = cur_.q[3];
        double dx = 0.5 * h * (w.x * qw + w.y * qz - w.z * qy);
        double dy = 0.5 * h * (-w.x * qz + w.y * qw + w.z * qx);
        double dz = 0.5 * h * (w.x * qy - w.y * qx + w.z * qw);
        double dw = 0.5 * h * (-w.x * qx - w.y * qy - w.z * qz);
        qx += dx; qy += dy; qz += dz; qw += dw;
        double l = std::sqrt(qx * qx + qy * qy + qz * qz + qw * qw);
        if (l > 0) { qx /= l; qy /= l; qz /= l; qw /= l; }
        cur_.q[0] = qx; cur_.q[1] = qy; cur_.q[2] = qz; cur_.q[3] = qw;
    }

    st(cur_.p, p);
    st(cur_.v, v);
    st(cur_.w, w);

    // 6. support / rest / roll bookkeeping
    on_surface_ = support;
    if (support) {
        support_id_ = sup_id;
        support_top_ = sup_top;
        double speed = geom::len(v);
        rest_timer_ = speed < T.rest_speed ? rest_timer_ + h : 0;
        roll_accum_ += speed * h;
        if (T.roll_tick_distance > 0 && roll_accum_ >= T.roll_tick_distance) {
            roll_accum_ = std::fmod(roll_accum_, double(T.roll_tick_distance));
            emit(EventType::RollTick, p.f(), float(speed), sup_id);
        }
    } else {
        rest_timer_ = 0;
        // Flight tracking: a hop that rose land_min_rise above where it left ends in Land.
        if (was_support_) { leave_z_ = p.z; flight_max_ = p.z; }
        flight_max_ = std::max(flight_max_, p.z);
        if (!falling_ && flight_max_ - leave_z_ >= T.land_min_rise) falling_ = true;
        // Drop: the centre went below the surface that last supported it.
        if (!dropped_ && support_id_ != kIdFloor && p.z < support_top_ - 0.25 * r) {
            falling_ = true;
            dropped_ = true;
            int hole_id = -1;
            for (size_t hi = 0; hi < level_.holes().size() && hole_id < 0; ++hi) {
                const Hole &ho = level_.holes()[hi];
                const Solid &so = level_.solids()[size_t(ho.solid)];
                bool same_surface = support_id_ >= 0 ? ho.solid == support_id_ : std::fabs(so.max.z - support_top_) < 1e-3;
                if (same_surface && geom::hole_contains(ho, {p.x, p.y})) hole_id = int(hi);
            }
            emit(EventType::Drop, p.f(), float(geom::len(v)), hole_id);
        }
    }

    if (lift_flight_) {
        if (!support) lift_airborne_ = true;
        else if (lift_airborne_) lift_flight_ = lift_airborne_ = false;   // landed somewhere
    }
    was_support_ = support;
    if (support) dropped_ = false;
    check_triggers();
}

void Sim::check_triggers() {
    D3 p = ld(cur_.p);
    const double r = level_.ball_radius();
    double speed = geom::len(ld(cur_.v));
    for (size_t i = 0; i < level_.gems().size(); ++i) {
        if (gem_got_[i]) continue;
        const Gem &g = level_.gems()[i];
        double rr = r + g.radius;
        D3 d = p - D3(g.pos);
        if (geom::dot(d, d) < rr * rr) {
            gem_got_[i] = 1;
            emit(EventType::GemCollected, p.f(), float(speed), int(i));
        }
    }
    if (!exit_reached_ && level_.has_exit() && all_gems_collected()) {
        const Exit &e = level_.exit();
        double dx = p.x - e.pos.x, dy = p.y - e.pos.y;
        double low = p.z - r;   // ball's lowest point
        if (dx * dx + dy * dy < double(e.radius) * e.radius && low < e.pos.z + r && low > e.pos.z - r) {
            exit_reached_ = true;
            emit(EventType::ExitReached, p.f(), float(speed), 0);
        }
    }
}

// Lift pads: fire on a board-normal jolt while the ball rests on the pad; re-arm once it leaves.
void Sim::check_lifts(const Input &in) {
    const Tuning &T = tuning_;
    const double r = level_.ball_radius();
    D3 p = ld(cur_.p);
    bool on_floor = on_surface_ && std::fabs(p.z - (level_.floor_z() + r)) < 1e-3;
    double az = std::isfinite(in.linear_accel.z) ? std::fabs(double(in.linear_accel.z)) : 0.0;
    for (size_t i = 0; i < level_.lifts().size(); ++i) {
        const Lift &lf = level_.lifts()[i];
        double dx = p.x - lf.pos.x, dy = p.y - lf.pos.y;
        bool on_pad = on_floor && dx * dx + dy * dy <= double(lf.radius) * lf.radius;
        if (!on_pad) { lift_armed_[i] = 1; continue; }
        if (!lift_armed_[i] || lift_flight_) continue;
        if (az < double(T.lift_trigger_g) * T.gravity || geom::len(ld(cur_.v)) > T.lift_max_speed) continue;
        double g = double(T.gravity) * T.gravity_scale;
        double apex = level_.lid_z() - 2 * r - T.lift_lid_margin;
        D3 target{lf.to.x, lf.to.y, double(lf.to_z) + r};
        D3 v0;
        double Tf;
        if (!geom::lift_arc(p, target, apex, g, v0, Tf)) continue;
        st(cur_.v, v0);
        lift_armed_[i] = 0;
        lift_flight_ = true;
        lift_airborne_ = false;
        emit(EventType::LiftLaunch, Vec3{lf.pos.x, lf.pos.y, level_.floor_z()}, float(geom::len(v0)), int(i));
        break;
    }
}

void Sim::step(const Input &in, float dt_seconds) {
    if (!(dt_seconds > 0) || !std::isfinite(dt_seconds)) {
        update_input(in, 0);
        return;
    }
    float dt = std::min(dt_seconds, tuning_.max_frame_dt);
    // Time already in the accumulator was lived under the PREVIOUS frame's input; the first
    // substep of this frame blends the two by time so every input acts for exactly its dt
    // (a short jolt keeps its full impulse at any frame rate).
    double carry = accum_;
    update_input(in, dt);
    if (!level_.lifts().empty()) check_lifts(in);
    D3 acc_now = D3(g_eff_) + D3(pseudo_);
    D3 acc_old(acc_frame_prev_);
    accum_ += dt;
    bool first = true;
    while (accum_ >= kH) {
        D3 a = first ? (acc_old * carry + acc_now * (kH - carry)) * (1.0 / kH) : acc_now;
        first = false;
        st(sub_acc_, a);
        prev_ = cur_;
        substep(kH);
        accum_ -= kH;
    }
    acc_frame_prev_ = acc_now.f();
}

// ---------------------------------------------------------------------------
// Accessors
// ---------------------------------------------------------------------------
Vec3 Sim::ball_center() const {
    double a = std::clamp(accum_ / kH, 0.0, 1.0);
    return {float(prev_.p[0] + (cur_.p[0] - prev_.p[0]) * a), float(prev_.p[1] + (cur_.p[1] - prev_.p[1]) * a),
            float(prev_.p[2] + (cur_.p[2] - prev_.p[2]) * a)};
}

Quat Sim::ball_rotation() const {
    double a = std::clamp(accum_ / kH, 0.0, 1.0);
    const double *q0 = prev_.q, *q1 = cur_.q;
    double d = q0[0] * q1[0] + q0[1] * q1[1] + q0[2] * q1[2] + q0[3] * q1[3];
    double s = d < 0 ? -1.0 : 1.0;
    double q[4];
    for (int i = 0; i < 4; ++i) q[i] = q0[i] * (1 - a) + q1[i] * s * a;
    double l = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    if (l <= 0) return {0, 0, 0, 1};
    return {float(q[0] / l), float(q[1] / l), float(q[2] / l), float(q[3] / l)};
}

Vec3 Sim::ball_velocity() const { return {float(cur_.v[0]), float(cur_.v[1]), float(cur_.v[2])}; }

bool Sim::on_surface() const { return on_surface_; }

size_t Sim::poll_events(Event *out, size_t max) {
    size_t n = std::min(max, events_.size());
    if (out)
        for (size_t i = 0; i < n; ++i) out[i] = events_[i];
    else
        n = 0;
    events_.erase(events_.begin(), events_.begin() + long(n));
    return n;
}

bool Sim::gem_collected(size_t i) const { return i < gem_got_.size() && gem_got_[i]; }

size_t Sim::gems_collected() const {
    size_t n = 0;
    for (auto g : gem_got_) n += g ? 1 : 0;
    return n;
}

bool Sim::all_gems_collected() const { return gems_collected() == gem_got_.size(); }

}  // namespace marble
