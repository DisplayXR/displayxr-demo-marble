// Internal geometry: double-precision vectors and the sphere-vs-holed-box query.
#pragma once

#include <cmath>
#include <vector>

#include "marble/marble.h"

namespace marble {
namespace geom {

struct D2 {
    double x = 0, y = 0;
    D2() = default;
    D2(double x_, double y_) : x(x_), y(y_) {}
};
inline D2 operator+(D2 a, D2 b) { return {a.x + b.x, a.y + b.y}; }
inline D2 operator-(D2 a, D2 b) { return {a.x - b.x, a.y - b.y}; }
inline D2 operator*(D2 a, double s) { return {a.x * s, a.y * s}; }
inline double dot(D2 a, D2 b) { return a.x * b.x + a.y * b.y; }
inline double len(D2 a) { return std::sqrt(dot(a, a)); }

struct D3 {
    double x = 0, y = 0, z = 0;
    D3() = default;
    D3(double x_, double y_, double z_) : x(x_), y(y_), z(z_) {}
    explicit D3(const Vec3 &v) : x(v.x), y(v.y), z(v.z) {}
    Vec3 f() const { return {float(x), float(y), float(z)}; }
};
inline D3 operator+(D3 a, D3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline D3 operator-(D3 a, D3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline D3 operator-(D3 a) { return {-a.x, -a.y, -a.z}; }
inline D3 operator*(D3 a, double s) { return {a.x * s, a.y * s, a.z * s}; }
inline D3 operator*(double s, D3 a) { return a * s; }
inline D3 &operator+=(D3 &a, D3 b) { a = a + b; return a; }
inline D3 &operator-=(D3 &a, D3 b) { a = a - b; return a; }
inline double dot(D3 a, D3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline D3 cross(D3 a, D3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
inline double len(D3 a) { return std::sqrt(dot(a, a)); }
inline D3 normalize(D3 a, D3 fallback = {0, 0, 1}) {
    double l = len(a);
    return l > 1e-15 ? a * (1.0 / l) : fallback;
}

// True if the 2D point lies in the closed region rect(solid) minus the open holes.
bool in_region(const Solid &s, const Hole *const *holes, int nh, D2 q, double eps);

// Closest point of the region's boundary (rect edges and hole outlines, clipped) to q.
// Returns false only if the region is empty.
bool closest_boundary(const Solid &s, const Hole *const *holes, int nh, D2 q, D2 &out);

// All locally-closest boundary points (deduplicated), including the antipodal rim point of
// each circle hole (so a ball centred over a small hole gets a symmetric pair of contacts).
void boundary_candidates(const Solid &s, const Hole *const *holes, int nh, D2 q, std::vector<D2> &out);

struct SurfaceHit {
    D3 point;      // closest surface point
    D3 normal;     // unit, from the surface toward the sphere centre (push-out direction)
    double dist;   // signed distance of the centre from the surface (< 0: centre inside)
};

// Distance query of a point against an axis-aligned box with vertical holes cut through it.
// `holes` should contain at least every hole of this solid within `query` of p (in xy).
// Returns true and fills `hit` if the signed distance is below `query`.
// If `all` is non-null and the centre is not over material, every boundary contact within
// `query` (closest first) is appended to it as well.
bool holed_box_query(const Solid &s, const Hole *const *holes, int nh, D3 p, double query, SurfaceHit &hit,
                     std::vector<SurfaceHit> *all = nullptr);

// True if a hole's 2D shape contains q (open interior).
bool hole_contains(const Hole &h, D2 q, double eps = 0);

// Ballistic arc under gravity g along -z from p0 to p1 whose apex (centre) is at apex_z.
// Returns false if apex_z is not above both ends. v0 = launch velocity, T = flight time.
//   vz0 = sqrt(2 g (apex - z0)),  T = vz0/g + sqrt(2 (apex - z1)/g),  v_xy = (p1 - p0)_xy / T
inline bool lift_arc(D3 p0, D3 p1, double apex_z, double g, D3 &v0, double &T) {
    if (!(g > 0) || !(apex_z > p0.z) || !(apex_z > p1.z)) return false;
    double vz = std::sqrt(2 * g * (apex_z - p0.z));
    T = vz / g + std::sqrt(2 * (apex_z - p1.z) / g);
    v0 = D3{(p1.x - p0.x) / T, (p1.y - p0.y) / T, vz};
    return true;
}
inline D3 arc_point(D3 p0, D3 v0, double g, double t) { return D3{p0.x + v0.x * t, p0.y + v0.y * t, p0.z + v0.z * t - 0.5 * g * t * t}; }

}  // namespace geom
}  // namespace marble
