#include "geom.h"

#include <algorithm>
#include <limits>

namespace marble {
namespace geom {

namespace {

struct Curve {
    bool circle;
    D2 a, b;      // segment endpoints, or (centre, unused)
    double r;     // circle radius
};

D2 closest_on_segment(D2 a, D2 b, D2 q) {
    D2 ab = b - a;
    double L2 = dot(ab, ab);
    double t = L2 > 0 ? dot(q - a, ab) / L2 : 0;
    t = std::clamp(t, 0.0, 1.0);
    return a + ab * t;
}

D2 closest_on_circle(D2 c, double r, D2 q) {
    D2 d = q - c;
    double l = len(d);
    if (l < 1e-15) return {c.x + r, c.y};
    return c + d * (r / l);
}

void seg_seg(const Curve &p, const Curve &q, std::vector<D2> &out) {
    D2 r = p.b - p.a, s = q.b - q.a;
    double den = r.x * s.y - r.y * s.x;
    if (std::fabs(den) < 1e-18) return;   // parallel: overlapping endpoints already candidates
    D2 qp = q.a - p.a;
    double t = (qp.x * s.y - qp.y * s.x) / den;
    double u = (qp.x * r.y - qp.y * r.x) / den;
    if (t >= -1e-9 && t <= 1 + 1e-9 && u >= -1e-9 && u <= 1 + 1e-9) out.push_back(p.a + r * t);
}

void seg_circle(const Curve &sg, const Curve &c, std::vector<D2> &out) {
    D2 d = sg.b - sg.a, f = sg.a - c.a;
    double A = dot(d, d), B = 2 * dot(f, d), C = dot(f, f) - c.r * c.r;
    if (A <= 0) return;
    double disc = B * B - 4 * A * C;
    if (disc < 0) return;
    double sq = std::sqrt(disc);
    for (double t : {(-B - sq) / (2 * A), (-B + sq) / (2 * A)})
        if (t >= -1e-9 && t <= 1 + 1e-9) out.push_back(sg.a + d * t);
}

void circle_circle(const Curve &p, const Curve &q, std::vector<D2> &out) {
    D2 d = q.a - p.a;
    double D = len(d);
    if (D < 1e-15 || D > p.r + q.r || D < std::fabs(p.r - q.r)) return;
    double a = (p.r * p.r - q.r * q.r + D * D) / (2 * D);
    double h2 = p.r * p.r - a * a;
    double h = h2 > 0 ? std::sqrt(h2) : 0;
    D2 m = p.a + d * (a / D);
    D2 perp{-d.y / D, d.x / D};
    out.push_back(m + perp * h);
    out.push_back(m - perp * h);
}

void build_curves(const Solid &s, const Hole *const *holes, int nh, std::vector<Curve> &cv) {
    D2 lo{s.min.x, s.min.y}, hi{s.max.x, s.max.y};
    auto rect = [&](D2 a, D2 b) {
        cv.push_back({false, {a.x, a.y}, {b.x, a.y}, 0});
        cv.push_back({false, {b.x, a.y}, {b.x, b.y}, 0});
        cv.push_back({false, {b.x, b.y}, {a.x, b.y}, 0});
        cv.push_back({false, {a.x, b.y}, {a.x, a.y}, 0});
    };
    rect(lo, hi);
    for (int k = 0; k < nh; ++k) {
        const Hole &h = *holes[k];
        if (h.shape == HoleShape::Circle) cv.push_back({true, {h.center.x, h.center.y}, {}, h.radius});
        else rect({h.min.x, h.min.y}, {h.max.x, h.max.y});
    }
}

}  // namespace

bool hole_contains(const Hole &h, D2 q, double eps) {
    if (h.shape == HoleShape::Circle) {
        D2 d = q - D2{h.center.x, h.center.y};
        double r = h.radius - eps;
        return r > 0 && dot(d, d) < r * r;
    }
    return q.x > h.min.x + eps && q.x < h.max.x - eps && q.y > h.min.y + eps && q.y < h.max.y - eps;
}

bool in_region(const Solid &s, const Hole *const *holes, int nh, D2 q, double eps) {
    if (q.x < s.min.x - eps || q.x > s.max.x + eps || q.y < s.min.y - eps || q.y > s.max.y + eps) return false;
    for (int k = 0; k < nh; ++k)
        if (hole_contains(*holes[k], q, eps)) return false;
    return true;
}

void boundary_candidates(const Solid &s, const Hole *const *holes, int nh, D2 q, std::vector<D2> &out) {
    std::vector<Curve> cv;
    cv.reserve(4 + 4 * size_t(nh));
    build_curves(s, holes, nh, cv);
    std::vector<D2> cand;
    cand.reserve(cv.size() * 4);
    for (const Curve &c : cv) {
        if (c.circle) {
            D2 near = closest_on_circle(c.a, c.r, q);
            cand.push_back(near);
            cand.push_back(c.a * 2.0 - near);   // antipode
        } else {
            cand.push_back(closest_on_segment(c.a, c.b, q));
            cand.push_back(c.a);
        }
    }
    // Clipped curve pieces end at intersections; the closest point of a clipped piece is either
    // the unclipped closest point (if it survives) or one of these intersection points.
    for (size_t i = 0; i < cv.size(); ++i)
        for (size_t j = i + 1; j < cv.size(); ++j) {
            const Curve &a = cv[i], &b = cv[j];
            if (!a.circle && !b.circle) seg_seg(a, b, cand);
            else if (!a.circle) seg_circle(a, b, cand);
            else if (!b.circle) seg_circle(b, a, cand);
            else circle_circle(a, b, cand);
        }
    const double eps = 1e-9;
    for (const D2 &c : cand) {
        if (!in_region(s, holes, nh, c, eps)) continue;
        bool dup = false;
        for (const D2 &o : out)
            if (dot(o - c, o - c) < 1e-14) { dup = true; break; }
        if (!dup) out.push_back(c);
    }
}

bool closest_boundary(const Solid &s, const Hole *const *holes, int nh, D2 q, D2 &out) {
    std::vector<D2> cand;
    boundary_candidates(s, holes, nh, q, cand);
    double best = std::numeric_limits<double>::max();
    bool found = false;
    for (const D2 &c : cand) {
        double d = dot(c - q, c - q);
        if (d < best) { best = d; out = c; found = true; }
    }
    return found;
}

bool holed_box_query(const Solid &s, const Hole *const *holes, int nh, D3 p, double query, SurfaceHit &hit,
                     std::vector<SurfaceHit> *all) {
    // Cheap reject on the expanded box.
    if (p.x < s.min.x - query || p.x > s.max.x + query || p.y < s.min.y - query || p.y > s.max.y + query ||
        p.z < s.min.z - query || p.z > s.max.z + query)
        return false;

    D2 q{p.x, p.y};
    double zmin = s.min.z, zmax = s.max.z;
    double zc = std::clamp(p.z, zmin, zmax);
    bool inside2d = in_region(s, holes, nh, q, 0);

    if (!inside2d) {
        std::vector<D2> cand;
        boundary_candidates(s, holes, nh, q, cand);
        bool found = false;
        size_t first = all ? all->size() : 0;
        for (const D2 &b : cand) {
            D3 cp{b.x, b.y, zc};
            D3 d = p - cp;
            double l = len(d);
            if (l >= query) continue;
            D3 n;
            if (l > 1e-12) n = d * (1.0 / l);
            else {
                // On the surface exactly: push horizontally away from the material.
                D2 o = q - b;
                n = len(o) > 1e-15 ? normalize(D3{o.x, o.y, 0}) : D3{0, 0, 1};
            }
            SurfaceHit h{cp, n, l};
            if (!found || l < hit.dist) hit = h;
            found = true;
            if (all) all->push_back(h);
        }
        if (all && found)
            std::sort(all->begin() + long(first), all->end(),
                      [](const SurfaceHit &a, const SurfaceHit &b) { return a.dist < b.dist; });
        return found;
    }
    if (p.z >= zmax) {
        double l = p.z - zmax;
        if (l >= query) return false;
        hit = {D3{p.x, p.y, zmax}, D3{0, 0, 1}, l};
        return true;
    }
    if (p.z <= zmin) {
        double l = zmin - p.z;
        if (l >= query) return false;
        hit = {D3{p.x, p.y, zmin}, D3{0, 0, -1}, l};
        return true;
    }
    // Centre inside the material: leave by the shortest way.
    double dtop = zmax - p.z, dbot = p.z - zmin;
    D2 b;
    double dlat = std::numeric_limits<double>::max();
    if (closest_boundary(s, holes, nh, q, b)) dlat = len(b - q);
    if (dtop <= dbot && dtop <= dlat) hit = {D3{p.x, p.y, zmax}, D3{0, 0, 1}, -dtop};
    else if (dbot <= dlat) hit = {D3{p.x, p.y, zmin}, D3{0, 0, -1}, -dbot};
    else {
        D2 dir = b - q;
        hit = {D3{b.x, b.y, p.z}, normalize(D3{dir.x, dir.y, 0}), -dlat};
    }
    return true;
}

}  // namespace geom
}  // namespace marble
