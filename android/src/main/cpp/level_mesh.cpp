// SPDX-License-Identifier: Apache-2.0

#include "level_mesh.h"
#include "math3d.h"
#include "gltf_mesh.h"
#include "textures.h"

#include <marble/marble.h>
#include <mapbox/earcut.hpp>

#include <android/log.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <string>

#define LOG_TAG "marble"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)

using namespace mx;

namespace {

constexpr float kPi = 3.14159265358979f;
constexpr int kCircleSegments = 48;
constexpr float kHoleInset = 0.0002f; // holes must stay strictly inside a face for earcut

// Buckets the static geometry is sorted into (then concatenated).
enum Bucket { kBWalnut = 0, kBOak, kBBrass, kBBrassFloor, kBFrameExt, kBLid, kBucketCount };

class Builder
{
public:
	explicit Builder(SceneMeshes &o) : out(o) {}

	// Box-projected material UVs at the texture's texel density; the tangent
	// follows +u and w is the glTF bitangent sign (bitangent = texture "up").
	uint32_t vert(V3 p, V3 n, float tile, int long_axis)
	{
		V3 U, up;
		if (std::fabs(n.z) > 0.7f) {
			U = long_axis == 1 ? V3{0, 1, 0} : V3{1, 0, 0};
			up = long_axis == 1 ? V3{-1, 0, 0} : V3{0, 1, 0};
		} else {
			U = normalize(V3{-n.y, n.x, 0});
			up = V3{0, 0, 1};
		}
		MeshVertex v{};
		v.pos[0] = p.x; v.pos[1] = p.y; v.pos[2] = p.z;
		v.nrm[0] = n.x; v.nrm[1] = n.y; v.nrm[2] = n.z;
		v.tan[0] = U.x; v.tan[1] = U.y; v.tan[2] = U.z;
		v.tan[3] = dot(cross(n, U), up) >= 0 ? 1.0f : -1.0f;
		v.uv0[0] = dot(p, U) / tile;
		v.uv0[1] = -dot(p, up) / tile;
		out.vertices.push_back(v);
		return (uint32_t)out.vertices.size() - 1;
	}

	// Triangle wound counter-clockwise when seen from the side `n` points to.
	void tri(int bucket, V3 a, V3 b, V3 c, V3 n, int long_axis = 0)
	{
		if (dot(cross(b - a, c - a), n) < 0) {
			std::swap(b, c);
		}
		const float tile = bucket < 4 ? material_tile_m(bucket) : material_tile_m(2);
		uint32_t i0 = vert(a, n, tile, long_axis), i1 = vert(b, n, tile, long_axis), i2 = vert(c, n, tile, long_axis);
		bucket_idx[bucket].insert(bucket_idx[bucket].end(), {i0, i1, i2});
	}

	void quad(int bucket, V3 a, V3 b, V3 c, V3 d, V3 n, int long_axis = 0)
	{
		tri(bucket, a, b, c, n, long_axis);
		tri(bucket, a, c, d, n, long_axis);
	}

	// Axis-aligned rectangle in the plane z = z, facing +z (up) or -z.
	void zrect(int bucket, float x0, float y0, float x1, float y1, float z, bool up, int long_axis = 0)
	{
		if (x1 - x0 <= 0 || y1 - y0 <= 0) {
			return;
		}
		quad(bucket, {x0, y0, z}, {x1, y0, z}, {x1, y1, z}, {x0, y1, z}, {0, 0, up ? 1.0f : -1.0f}, long_axis);
	}

	MeshRange flush(int bucket)
	{
		MeshRange r{(uint32_t)out.indices.size(), (uint32_t)bucket_idx[bucket].size()};
		out.indices.insert(out.indices.end(), bucket_idx[bucket].begin(), bucket_idx[bucket].end());
		bucket_idx[bucket].clear();
		return r;
	}

	SceneMeshes &out;
	std::vector<uint32_t> bucket_idx[kBucketCount];
};

struct Hole2D
{
	bool circle;
	float cx, cy, r;
	float x0, y0, x1, y1;
};

void
add_solid(Builder &b, const marble::Solid &s, const std::vector<Hole2D> &holes)
{
	const int m = (int)s.material;
	const int la = (s.max.x - s.min.x) >= (s.max.y - s.min.y) ? 0 : 1; // grain along the long axis
	const float x0 = s.min.x, y0 = s.min.y, z0 = s.min.z;
	const float x1 = s.max.x, y1 = s.max.y, z1 = s.max.z;

	// Outer side walls.
	b.quad(m, {x0, y0, z0}, {x1, y0, z0}, {x1, y0, z1}, {x0, y0, z1}, {0, -1, 0}, la);
	b.quad(m, {x1, y1, z0}, {x0, y1, z0}, {x0, y1, z1}, {x1, y1, z1}, {0, 1, 0}, la);
	b.quad(m, {x0, y1, z0}, {x0, y0, z0}, {x0, y0, z1}, {x0, y1, z1}, {-1, 0, 0}, la);
	b.quad(m, {x1, y0, z0}, {x1, y1, z0}, {x1, y1, z1}, {x1, y0, z1}, {1, 0, 0}, la);

	if (holes.empty()) {
		b.zrect(m, x0, y0, x1, y1, z1, true, la);
		b.zrect(m, x0, y0, x1, y1, z0, false, la);
		return;
	}

	// Top and bottom faces: rectangle outline with holes, triangulated by earcut.
	using P = std::array<float, 2>;
	std::vector<std::vector<P>> poly;
	poly.push_back({P{x0, y0}, P{x1, y0}, P{x1, y1}, P{x0, y1}});
	for (const Hole2D &h : holes) {
		std::vector<P> ring;
		if (h.circle) {
			for (int i = 0; i < kCircleSegments; ++i) {
				float a = 2 * kPi * i / kCircleSegments;
				ring.push_back(P{h.cx + h.r * std::cos(a), h.cy + h.r * std::sin(a)});
			}
		} else {
			ring = {P{h.x0, h.y0}, P{h.x1, h.y0}, P{h.x1, h.y1}, P{h.x0, h.y1}};
		}
		poly.push_back(ring);
	}
	std::vector<P> flat;
	for (auto &r : poly) flat.insert(flat.end(), r.begin(), r.end());
	std::vector<uint32_t> tris = mapbox::earcut<uint32_t>(poly);
	for (size_t i = 0; i + 2 < tris.size(); i += 3) {
		const P &a = flat[tris[i]], &c1 = flat[tris[i + 1]], &c2 = flat[tris[i + 2]];
		b.tri(m, {a[0], a[1], z1}, {c1[0], c1[1], z1}, {c2[0], c2[1], z1}, {0, 0, 1}, la);
		b.tri(m, {a[0], a[1], z0}, {c1[0], c1[1], z0}, {c2[0], c2[1], z0}, {0, 0, -1}, la);
	}

	// Inner hole walls, facing into the hole.
	for (const Hole2D &h : holes) {
		if (h.circle) {
			for (int i = 0; i < kCircleSegments; ++i) {
				float a0 = 2 * kPi * i / kCircleSegments, a1 = 2 * kPi * (i + 1) / kCircleSegments;
				V3 p0{h.cx + h.r * std::cos(a0), h.cy + h.r * std::sin(a0), 0};
				V3 p1{h.cx + h.r * std::cos(a1), h.cy + h.r * std::sin(a1), 0};
				float am = 0.5f * (a0 + a1);
				V3 n{-std::cos(am), -std::sin(am), 0};
				b.quad(m, {p0.x, p0.y, z0}, {p1.x, p1.y, z0}, {p1.x, p1.y, z1}, {p0.x, p0.y, z1}, n);
			}
		} else {
			b.quad(m, {h.x0, h.y0, z0}, {h.x1, h.y0, z0}, {h.x1, h.y0, z1}, {h.x0, h.y0, z1}, {0, 1, 0});
			b.quad(m, {h.x1, h.y1, z0}, {h.x0, h.y1, z0}, {h.x0, h.y1, z1}, {h.x1, h.y1, z1}, {0, -1, 0});
			b.quad(m, {h.x0, h.y1, z0}, {h.x0, h.y0, z0}, {h.x0, h.y0, z1}, {h.x0, h.y1, z1}, {1, 0, 0});
			b.quad(m, {h.x1, h.y0, z0}, {h.x1, h.y1, z0}, {h.x1, h.y1, z1}, {h.x1, h.y0, z1}, {-1, 0, 0});
		}
	}
}

// Four walls of the interior rectangle (|x| = hw, |y| = hh) between z0 and z1,
// facing inward (sign = +1) or outward (sign = -1, at the offset rectangle).
void
ring_walls(Builder &b, int bucket, float hw, float hh, float z0, float z1, float sign)
{
	const float s = sign;
	b.quad(bucket, {-hw, -hh, z0}, {hw, -hh, z0}, {hw, -hh, z1}, {-hw, -hh, z1}, {0, s, 0}, 0);
	b.quad(bucket, {hw, hh, z0}, {-hw, hh, z0}, {-hw, hh, z1}, {hw, hh, z1}, {0, -s, 0}, 0);
	b.quad(bucket, {-hw, hh, z0}, {-hw, -hh, z0}, {-hw, -hh, z1}, {-hw, hh, z1}, {s, 0, 0}, 1);
	b.quad(bucket, {hw, -hh, z0}, {hw, hh, z0}, {hw, hh, z1}, {hw, -hh, z1}, {-s, 0, 0}, 1);
}

// Flat frame band at height z between the rectangle (hw0, hh0) and (hw1, hh1).
void
band(Builder &b, int bucket, float hw0, float hh0, float hw1, float hh1, float z)
{
	b.zrect(bucket, -hw1, hh0, hw1, hh1, z, true, 0);   // top
	b.zrect(bucket, -hw1, -hh1, hw1, -hh0, z, true, 0); // bottom
	b.zrect(bucket, -hw1, -hh0, -hw0, hh0, z, true, 1); // left
	b.zrect(bucket, hw0, -hh0, hw1, hh0, z, true, 1);   // right
}

// Sloped ring between the rectangle (hw0, hh0) at z0 and (hw1, hh1) at z1 (a
// bevel), facing up and toward the larger rectangle's side it leans to.
void
slope_ring(Builder &b, int bucket, float hw0, float hh0, float z0, float hw1, float hh1, float z1)
{
	const float dr = hw1 - hw0, dz = z1 - z0;
	const float il = 1.0f / std::sqrt(dr * dr + dz * dz);
	// normal in the (radial, z) plane, perpendicular to (dr, dz), pointing up
	float nr = -dz * il, nz = dr * il;
	if (nz < 0) {
		nr = -nr;
		nz = -nz;
	}
	b.quad(bucket, {-hw0, hh0, z0}, {hw0, hh0, z0}, {hw1, hh1, z1}, {-hw1, hh1, z1}, {0, nr, nz}, 0);
	b.quad(bucket, {hw0, -hh0, z0}, {-hw0, -hh0, z0}, {-hw1, -hh1, z1}, {hw1, -hh1, z1}, {0, -nr, nz}, 0);
	b.quad(bucket, {hw0, hh0, z0}, {hw0, -hh0, z0}, {hw1, -hh1, z1}, {hw1, hh1, z1}, {nr, 0, nz}, 1);
	b.quad(bucket, {-hw0, -hh0, z0}, {-hw0, hh0, z0}, {-hw1, hh1, z1}, {-hw1, -hh1, z1}, {-nr, 0, nz}, 1);
}

} // namespace

MaterialParams
material_params(int material_enum)
{
	switch ((marble::Material)material_enum) {
	case marble::Material::Walnut: return {{0.26f, 0.15f, 0.080f}, 0.50f, 0.0f};
	case marble::Material::Oak: return {{0.34f, 0.26f, 0.175f}, 0.62f, 0.0f};
	case marble::Material::Brass: return {{0.91f, 0.74f, 0.42f}, 0.30f, 1.0f};
	case marble::Material::BrassFloor:
	default: return {{0.78f, 0.61f, 0.34f}, 0.46f, 1.0f};
	}
}

void
build_scene_meshes(const marble::Level &level, const std::vector<unsigned char> &glb, SceneMeshes &out,
                   float frame_top)
{
	out = SceneMeshes{};
	Builder b(out);
	const auto &solids = level.solids();
	const float hw = level.interior_width() * 0.5f, hh = level.interior_height() * 0.5f;
	const float fz = level.floor_z(), lz = frame_top > 0.0f ? std::min(frame_top, level.lid_z()) : level.lid_z();
	const float B = out.bezel_extent;

	// ---- static level: beauty mesh, else grey-box
	bool beauty = false;
	if (!glb.empty()) {
		std::string err;
		const size_t v0 = out.vertices.size();
		if (load_glb_level(glb, out.vertices, b.bucket_idx, &out.beauty_primitives, err)) {
			beauty = true;
			out.beauty_vertices = (uint32_t)(out.vertices.size() - v0);
		} else {
			LOGW("level mesh: beauty mesh rejected (%s); grey-box", err.c_str());
		}
	}
	if (!beauty) {
		std::vector<std::vector<Hole2D>> holes_of(solids.size());
		for (const marble::Hole &h : level.holes()) {
			if (h.solid < 0 || (size_t)h.solid >= solids.size()) {
				out.holes_skipped++;
				continue;
			}
			const marble::Solid &s = solids[(size_t)h.solid];
			const float ix0 = s.min.x + kHoleInset, iy0 = s.min.y + kHoleInset;
			const float ix1 = s.max.x - kHoleInset, iy1 = s.max.y - kHoleInset;
			Hole2D d{};
			if (h.shape == marble::HoleShape::Circle) {
				d.circle = true;
				d.cx = h.center.x;
				d.cy = h.center.y;
				d.r = h.radius;
				if (d.cx - d.r < ix0 || d.cx + d.r > ix1 || d.cy - d.r < iy0 || d.cy + d.r > iy1 || d.r <= 0) {
					LOGW("level mesh: circle hole on solid '%s' crosses the solid's edge; not cut", s.id.c_str());
					out.holes_skipped++;
					continue;
				}
			} else {
				d.circle = false;
				d.x0 = std::max(h.min.x, ix0);
				d.y0 = std::max(h.min.y, iy0);
				d.x1 = std::min(h.max.x, ix1);
				d.y1 = std::min(h.max.y, iy1);
				if (d.x1 - d.x0 <= 0 || d.y1 - d.y0 <= 0) {
					out.holes_skipped++;
					continue;
				}
			}
			holes_of[(size_t)h.solid].push_back(d);
			out.holes_cut++;
		}
		for (size_t i = 0; i < solids.size(); ++i) {
			add_solid(b, solids[i], holes_of[i]);
		}
		// Implied lower floor and the frame walls below the glass.
		b.zrect(kBBrassFloor, -hw, -hh, hw, hh, fz, true);
		ring_walls(b, kBBrass, hw, hh, fz, 0.0f, 1.0f);
	}
	out.level_lightmapped = beauty;
	for (int m = 0; m < 4; ++m) out.level[m] = b.flush(m);

	// ---- the box in front of the glass (both modes): inner walls from the glass
	// (z = 0) up to lid_z, a rim at lid_z, its outer face back down to the glass,
	// and the bezel plate at z = 0 out to the panel edge. The beauty mesh's own
	// frame rim (kBeautyFrameWidth wide, top at z = 0) stays visible between the
	// rim and the bezel.
	const float rw = hw + kRimWidth, rh = hh + kRimWidth;
	if (lz > 0.0f) {
		// Crafted box edge: inner wall, a 1 mm chamfer up to a 1 mm flat top,
		// a 1 mm chamfer down the outside, outer wall.
		const float c = std::min(0.001f, 0.4f * lz);
		ring_walls(b, kBFrameExt, hw, hh, 0.0f, lz - c, 1.0f);
		slope_ring(b, kBFrameExt, hw, hh, lz - c, hw + c, hh + c, lz);
		band(b, kBFrameExt, hw + c, hh + c, rw - c, rh - c, lz);
		slope_ring(b, kBFrameExt, rw, rh, lz - c, rw - c, rh - c, lz);
		ring_walls(b, kBFrameExt, rw, rh, 0.0f, lz - c, -1.0f);
	} else {
		band(b, kBFrameExt, hw, hh, rw, rh, 0.0f);
	}
	out.frame_ext = b.flush(kBFrameExt);
	// ---- the bezel: anchored to the GLASS, not the level. The plate at z = 0 out
	// to the panel edge, plus a skirt at the level's outer frame edge whose z runs
	// 0..1 here and is stretched at draw time to the level's depth offset (scene.vert
	// flag 2), so a level placed in front of (or behind) the glass still sits on a
	// plate that stays on the screen plane (no window violation at the edges).
	const float bw = beauty ? hw + kBeautyFrameWidth : rw, bh = beauty ? hh + kBeautyFrameWidth : rh;
	// Chamfer: from the frame edge at z = 1 (stretched to the offset) down and out
	// to the plate at z = 0, kChamferWidth wide. Normals for the nominal offset.
	const float cw = bw + kChamferWidth, ch = bh + kChamferWidth;
	{
		const float nz = kChamferWidth, nh = kChamferNominalRise;
		const float il = 1.0f / std::sqrt(nz * nz + nh * nh);
		const float up = nz * il, out_ = nh * il;
		b.quad(kBFrameExt, {-bw, bh, 1}, {bw, bh, 1}, {cw, ch, 0}, {-cw, ch, 0}, {0, out_, up}, 0);       // +y
		b.quad(kBFrameExt, {bw, -bh, 1}, {-bw, -bh, 1}, {-cw, -ch, 0}, {cw, -ch, 0}, {0, -out_, up}, 0);  // -y
		b.quad(kBFrameExt, {bw, bh, 1}, {bw, -bh, 1}, {cw, -ch, 0}, {cw, ch, 0}, {out_, 0, up}, 1);       // +x
		b.quad(kBFrameExt, {-bw, -bh, 1}, {-bw, bh, 1}, {-cw, ch, 0}, {-cw, -ch, 0}, {-out_, 0, up}, 1);  // -x
	}
	band(b, kBFrameExt, cw, ch, B, B, 0.0f);
	out.bezel = b.flush(kBFrameExt);
	out.frame_half_w = bw;
	out.frame_half_h = bh;
	out.rim_half_w = rw;
	out.rim_half_h = rh;

	// ---- glass lid
	b.zrect(kBLid, -hw, -hh, hw, hh, lz > 0.0f ? lz : 0.0f, true);
	out.lid = b.flush(kBLid);

	// ---- unit sphere, 64 x 32 (material from push constants)
	{
		const uint32_t start = (uint32_t)out.indices.size();
		const int kLon = 64, kLat = 32;
		const uint32_t base = (uint32_t)out.vertices.size();
		for (int la = 0; la <= kLat; ++la) {
			float th = kPi * la / kLat;
			for (int lo = 0; lo <= kLon; ++lo) {
				float ph = 2 * kPi * lo / kLon;
				V3 n{std::sin(th) * std::cos(ph), std::sin(th) * std::sin(ph), std::cos(th)};
				b.vert(n, n, 1.0f, 0);
			}
		}
		for (int la = 0; la < kLat; ++la)
			for (int lo = 0; lo < kLon; ++lo) {
				uint32_t a = base + la * (kLon + 1) + lo, c = a + kLon + 1;
				out.indices.insert(out.indices.end(), {a, c, a + 1, a + 1, c, c + 1});
			}
		out.sphere = MeshRange{start, (uint32_t)out.indices.size() - start};
	}

	// ---- unit crystal: hexagonal prism (axis +z) with pointed terminations, flat
	// facets (one normal per face, no smoothing), fits in the unit sphere.
	{
		const float r = 0.58f, h = 0.42f, tip = 1.0f;
		V3 top[6], bot[6];
		for (int i = 0; i < 6; ++i) {
			const float a = kPi / 3.0f * i;
			top[i] = {r * std::cos(a), r * std::sin(a), h};
			bot[i] = {r * std::cos(a), r * std::sin(a), -h};
		}
		const V3 pt{0, 0, tip}, pb{0, 0, -tip};
		for (int i = 0; i < 6; ++i) {
			const int j = (i + 1) % 6;
			const V3 side = normalize(V3{std::cos(kPi / 3.0f * (i + 0.5f)), std::sin(kPi / 3.0f * (i + 0.5f)), 0});
			b.quad(kBLid, bot[i], bot[j], top[j], top[i], side, 0);
			b.tri(kBLid, top[i], top[j], pt, normalize(cross(top[j] - top[i], pt - top[i])));
			b.tri(kBLid, bot[j], bot[i], pb, normalize(cross(bot[i] - bot[j], pb - bot[j])));
		}
		out.gem = b.flush(kBLid);
	}
	// ---- brilliant crystal: 12-sided, double terminated, with a bevel ring at each
	// end between the sides and the point (more facets catch light at once). Ring
	// profile (z, radius): tip 1.0/0, bevel 0.62/0.40, shoulder 0.30/0.58, mirrored.
	// Alternate rings are rotated half a step so the bevels are kite-like facets.
	{
		const int kN = 12;
		const float zr[4][2] = {{0.30f, 0.58f}, {0.62f, 0.40f}, {-0.30f, 0.58f}, {-0.62f, 0.40f}};
		auto ring = [&](int k, int i) {
			const float rot = (k == 1 || k == 3) ? 0.5f : 0.0f;
			const float a = 2.0f * kPi / kN * (i + rot);
			return V3{zr[k][1] * std::cos(a), zr[k][1] * std::sin(a), zr[k][0]};
		};
		auto face = [&](V3 a, V3 c, V3 d) { b.tri(kBLid, a, c, d, normalize(cross(c - a, d - a))); };
		const V3 pt{0, 0, 1.0f}, pb{0, 0, -1.0f};
		for (int i = 0; i < kN; ++i) {
			const int j = (i + 1) % kN, h = (i + kN - 1) % kN;
			const V3 s0 = ring(2, i), s1 = ring(2, j), t0 = ring(0, i), t1 = ring(0, j);
			b.quad(kBLid, s0, s1, t1, t0, normalize(cross(s1 - s0, t0 - s0)), 0);
			// upper: shoulder edge (t0, t1) with the bevel vertex between them
			const V3 bu = ring(1, i), buh = ring(1, h);
			face(t0, t1, bu);
			face(t0, bu, buh);
			face(buh, bu, pt);
			// lower, mirrored winding
			const V3 bl = ring(3, i), blh = ring(3, h);
			face(s1, s0, bl);
			face(bl, s0, blh);
			face(bl, blh, pb);
		}
		out.gem_brilliant = b.flush(kBLid);
	}

	// ---- unit disc facing +z
	{
		const int kSeg = 48;
		for (int i = 0; i < kSeg; ++i) {
			float a0 = 2 * kPi * i / kSeg, a1 = 2 * kPi * (i + 1) / kSeg;
			b.tri(kBLid, {0, 0, 0}, {std::cos(a0), std::sin(a0), 0}, {std::cos(a1), std::sin(a1), 0}, {0, 0, 1});
		}
		out.disc = b.flush(kBLid);
	}

	uint32_t level_idx = 0;
	for (int m = 0; m < 4; ++m) level_idx += out.level[m].index_count;
	if (beauty) {
		LOGI("level mesh: BEAUTY glb, %u primitives, %u verts; + frame/lid/props: %zu verts, %zu indices total "
		     "(level %u)",
		     out.beauty_primitives, out.beauty_vertices, out.vertices.size(), out.indices.size(), level_idx);
	} else {
		LOGI("level mesh: GREY-BOX, %zu solids, %u holes cut, %u skipped, %zu verts, %zu indices (level %u)",
		     solids.size(), out.holes_cut, out.holes_skipped, out.vertices.size(), out.indices.size(), level_idx);
	}
}
