// SPDX-License-Identifier: Apache-2.0

#include "ibl.h"
#include "math3d.h"

#include <android/log.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <functional>
#include <thread>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_HDR
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#include "stb_image.h"

#define LOG_TAG "marble"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)

using namespace mx;

namespace {

constexpr float kPi = 3.14159265358979f;

float
smoothstep(float a, float b, float x)
{
	float t = std::min(1.0f, std::max(0.0f, (x - a) / (b - a)));
	return t * t * (3 - 2 * t);
}

V3
lerp(V3 a, V3 b, float t)
{
	return a + (b - a) * t;
}

// ---------------------------------------------------------------- sources
// Procedural warm studio: a mid-grey room (warm walls, darker floor, lighter
// ceiling) with three soft boxes. World frame, z up.
struct Softbox
{
	V3 c, u, v;
	float a, b; // half extents in tangent units
	V3 radiance;
};

struct Studio
{
	Softbox boxes[3];
	Studio()
	{
		auto make = [](V3 c, float a, float b, V3 rad) {
			Softbox s;
			s.c = normalize(c);
			V3 ref = std::fabs(s.c.z) > 0.9f ? V3{1, 0, 0} : V3{0, 0, 1};
			s.u = normalize(cross(ref, s.c));
			s.v = cross(s.c, s.u);
			s.a = a;
			s.b = b;
			s.radiance = rad;
			return s;
		};
		boxes[0] = make({0.05f, 0.1f, 1.0f}, 0.55f, 0.35f, {5.0f, 4.7f, 4.3f});     // overhead
		boxes[1] = make({-0.65f, 0.55f, 0.55f}, 0.35f, 0.55f, {3.6f, 3.3f, 2.9f});  // key, upper left
		boxes[2] = make({0.85f, -0.35f, 0.30f}, 0.07f, 0.65f, {2.2f, 2.3f, 2.5f});  // strip, right
	}
	V3 eval(V3 d) const
	{
		const float up = d.z;
		V3 floor{0.085f, 0.072f, 0.060f};
		V3 wall{0.30f, 0.26f, 0.215f};
		V3 ceil{0.36f, 0.335f, 0.31f};
		V3 col = lerp(floor, wall, smoothstep(-0.35f, 0.05f, up));
		col = lerp(col, ceil, smoothstep(0.35f, 0.85f, up));
		for (const Softbox &s : boxes) {
			float t = dot(d, s.c);
			if (t <= 0.05f) {
				continue;
			}
			float x = std::fabs(dot(d, s.u) / t);
			float y = std::fabs(dot(d, s.v) / t);
			const float e = 0.07f;
			float m = (1 - smoothstep(s.a - e, s.a + e, x)) * (1 - smoothstep(s.b - e, s.b + e, y));
			if (m > 0) {
				// slightly brighter centre, like a diffused soft box
				float centre = 0.85f + 0.15f * (1 - std::min(1.0f, (x / s.a) * (x / s.a) + (y / s.b) * (y / s.b)));
				col = col + s.radiance * (m * centre);
			}
		}
		return col;
	}
};

struct Equirect
{
	int w = 0, h = 0;
	const float *px = nullptr; // RGB
	V3 texel(int x, int y) const
	{
		x = (x % w + w) % w;
		y = std::min(h - 1, std::max(0, y));
		const float *p = px + 3 * ((size_t)y * w + x);
		return {p[0], p[1], p[2]};
	}
	V3 eval(V3 d) const
	{
		float lon = std::atan2(d.y, d.x);
		float lat = std::acos(std::min(1.0f, std::max(-1.0f, d.z)));
		float fx = (0.5f + lon / (2 * kPi)) * w - 0.5f;
		float fy = (lat / kPi) * h - 0.5f;
		int x0 = (int)std::floor(fx), y0 = (int)std::floor(fy);
		float tx = fx - x0, ty = fy - y0;
		V3 a = lerp(texel(x0, y0), texel(x0 + 1, y0), tx);
		V3 b = lerp(texel(x0, y0 + 1), texel(x0 + 1, y0 + 1), tx);
		return lerp(a, b, ty);
	}
};

// ---------------------------------------------------------------- cube helpers
V3
face_dir(int face, float u, float v)
{
	switch (face) {
	case 0: return normalize({1, -v, -u});
	case 1: return normalize({-1, -v, u});
	case 2: return normalize({u, 1, v});
	case 3: return normalize({u, -1, -v});
	case 4: return normalize({u, -v, 1});
	default: return normalize({-u, -v, -1});
	}
}

void
dir_to_face(V3 d, int &face, float &u, float &v)
{
	float ax = std::fabs(d.x), ay = std::fabs(d.y), az = std::fabs(d.z);
	if (ax >= ay && ax >= az) {
		if (d.x > 0) { face = 0; u = -d.z / ax; v = -d.y / ax; }
		else { face = 1; u = d.z / ax; v = -d.y / ax; }
	} else if (ay >= az) {
		if (d.y > 0) { face = 2; u = d.x / ay; v = d.z / ay; }
		else { face = 3; u = d.x / ay; v = -d.z / ay; }
	} else {
		if (d.z > 0) { face = 4; u = d.x / az; v = -d.y / az; }
		else { face = 5; u = -d.x / az; v = -d.y / az; }
	}
}

// Float RGB cube level.
struct CubeF
{
	int size = 0;
	std::vector<V3> px; // 6 * size * size
	V3 &at(int f, int x, int y) { return px[((size_t)f * size + y) * size + x]; }
	const V3 &at(int f, int x, int y) const { return px[((size_t)f * size + y) * size + x]; }
	V3 sample(V3 d) const
	{
		int f;
		float u, v;
		dir_to_face(d, f, u, v);
		float fx = (u * 0.5f + 0.5f) * size - 0.5f;
		float fy = (v * 0.5f + 0.5f) * size - 0.5f;
		fx = std::min((float)size - 1, std::max(0.0f, fx));
		fy = std::min((float)size - 1, std::max(0.0f, fy));
		int x0 = (int)fx, y0 = (int)fy;
		int x1 = std::min(size - 1, x0 + 1), y1 = std::min(size - 1, y0 + 1);
		float tx = fx - x0, ty = fy - y0;
		V3 a = lerp(at(f, x0, y0), at(f, x1, y0), tx);
		V3 b = lerp(at(f, x0, y1), at(f, x1, y1), tx);
		return lerp(a, b, ty);
	}
};

uint16_t
f2h(float f)
{
	uint32_t x;
	std::memcpy(&x, &f, 4);
	uint32_t sign = (x >> 16) & 0x8000;
	int32_t e = (int32_t)((x >> 23) & 0xff) - 127 + 15;
	uint32_t m = x & 0x7fffff;
	if (e <= 0) {
		return (uint16_t)sign; // flush tiny values to zero
	}
	if (e >= 31) {
		return (uint16_t)(sign | 0x7bff); // clamp to max finite
	}
	return (uint16_t)(sign | ((uint32_t)e << 10) | (m >> 13)); // truncating; plenty for radiance
}

void
parallel_faces(const std::function<void(int)> &fn)
{
	std::thread t[6];
	for (int f = 0; f < 6; ++f) t[f] = std::thread(fn, f);
	for (int f = 0; f < 6; ++f) t[f].join();
}

V3
hammersley_ggx(uint32_t i, uint32_t n, float a2, V3 N, V3 T, V3 B)
{
	uint32_t bits = i;
	bits = (bits << 16u) | (bits >> 16u);
	bits = ((bits & 0x55555555u) << 1u) | ((bits & 0xAAAAAAAAu) >> 1u);
	bits = ((bits & 0x33333333u) << 2u) | ((bits & 0xCCCCCCCCu) >> 2u);
	bits = ((bits & 0x0F0F0F0Fu) << 4u) | ((bits & 0xF0F0F0F0u) >> 4u);
	bits = ((bits & 0x00FF00FFu) << 8u) | ((bits & 0xFF00FF00u) >> 8u);
	float e1 = (float)i / n, e2 = bits * 2.3283064365386963e-10f;
	float phi = 2 * kPi * e1;
	float cos_t = std::sqrt((1 - e2) / (1 + (a2 - 1) * e2));
	float sin_t = std::sqrt(std::max(0.0f, 1 - cos_t * cos_t));
	return normalize(T * (sin_t * std::cos(phi)) + B * (sin_t * std::sin(phi)) + N * cos_t);
}

} // namespace

bool
build_env(const std::vector<unsigned char> &hdr, EnvMaps &out)
{
	auto t0 = std::chrono::steady_clock::now();
	Studio studio;
	Equirect eq;
	float *hdr_px = nullptr;
	if (!hdr.empty()) {
		int w = 0, h = 0, n = 0;
		hdr_px = stbi_loadf_from_memory(hdr.data(), (int)hdr.size(), &w, &h, &n, 3);
		if (hdr_px != nullptr && w > 0 && h > 0) {
			eq.w = w;
			eq.h = h;
			eq.px = hdr_px;
			LOGI("env: studio.hdr %dx%d", w, h);
		} else {
			LOGW("env: studio.hdr present but failed to decode (%s); using the procedural studio",
			     stbi_failure_reason());
		}
	}
	out.from_hdr = eq.px != nullptr;
	auto eval = [&](V3 d) { return out.from_hdr ? eq.eval(d) : studio.eval(d); };

	// Source radiance chain: mip 0 supersampled 3x3 from the environment, the rest
	// box-filtered.
	std::vector<CubeF> src(kEnvMips);
	src[0].size = kEnvBase;
	src[0].px.resize(6 * kEnvBase * kEnvBase);
	parallel_faces([&](int f) {
		const int s = kEnvBase;
		for (int y = 0; y < s; ++y)
			for (int x = 0; x < s; ++x) {
				V3 acc{0, 0, 0};
				for (int sy = 0; sy < 3; ++sy)
					for (int sx = 0; sx < 3; ++sx) {
						float u = ((x + (sx + 0.5f) / 3.0f) / s) * 2 - 1;
						float v = ((y + (sy + 0.5f) / 3.0f) / s) * 2 - 1;
						acc = acc + eval(face_dir(f, u, v));
					}
				src[0].at(f, x, y) = acc * (1.0f / 9.0f);
			}
	});
	for (int m = 1; m < kEnvMips; ++m) {
		src[m].size = src[m - 1].size / 2;
		src[m].px.resize(6 * src[m].size * src[m].size);
		for (int f = 0; f < 6; ++f)
			for (int y = 0; y < src[m].size; ++y)
				for (int x = 0; x < src[m].size; ++x) {
					const CubeF &p = src[m - 1];
					src[m].at(f, x, y) = (p.at(f, 2 * x, 2 * y) + p.at(f, 2 * x + 1, 2 * y) +
					                      p.at(f, 2 * x, 2 * y + 1) + p.at(f, 2 * x + 1, 2 * y + 1)) *
					                     0.25f;
				}
	}
	if (hdr_px) {
		stbi_image_free(hdr_px);
	}

	// GGX prefilter (filtered importance sampling, Karis 2013).
	out.mips.assign(kEnvMips, {});
	const float sa_texel = 4 * kPi / (6.0f * kEnvBase * kEnvBase);
	for (int m = 0; m < kEnvMips; ++m) {
		const int s = kEnvBase >> m;
		std::vector<uint16_t> &dst = out.mips[m];
		dst.resize((size_t)6 * s * s * 4);
		const float rough = (float)m / (kEnvMips - 1);
		const float a = rough * rough, a2 = a * a;
		const uint32_t kSamples = m == 0 ? 1 : 64;
		parallel_faces([&](int f) {
			for (int y = 0; y < s; ++y)
				for (int x = 0; x < s; ++x) {
					V3 N = face_dir(f, ((x + 0.5f) / s) * 2 - 1, ((y + 0.5f) / s) * 2 - 1);
					V3 col{0, 0, 0};
					if (m == 0) {
						col = src[0].at(f, x, y);
					} else {
						V3 up = std::fabs(N.z) < 0.999f ? V3{0, 0, 1} : V3{1, 0, 0};
						V3 T = normalize(cross(up, N));
						V3 B = cross(N, T);
						float wsum = 0;
						for (uint32_t i = 0; i < kSamples; ++i) {
							V3 H = hammersley_ggx(i, kSamples, a2, N, T, B);
							float ndh = dot(N, H);
							V3 L = H * (2 * ndh) - N;
							float ndl = dot(N, L);
							if (ndl <= 0) {
								continue;
							}
							float d = (ndh * ndh) * (a2 - 1) + 1;
							float D = a2 / (kPi * d * d);
							float pdf = D * 0.25f; // N = V: pdf = D * ndh / (4 vdh) = D / 4
							float sa_sample = 1.0f / (kSamples * pdf + 1e-6f);
							float lod = std::max(0.0f, 0.5f * std::log2(sa_sample / sa_texel) + 1.0f);
							lod = std::min(lod, (float)(kEnvMips - 1));
							int l0 = (int)lod;
							int l1 = std::min(kEnvMips - 1, l0 + 1);
							float t = lod - l0;
							V3 c = lerp(src[l0].sample(L), src[l1].sample(L), t);
							col = col + c * ndl;
							wsum += ndl;
						}
						col = col * (1.0f / std::max(wsum, 1e-6f));
					}
					uint16_t *p = &dst[(((size_t)f * s + y) * s + x) * 4];
					p[0] = f2h(col.x);
					p[1] = f2h(col.y);
					p[2] = f2h(col.z);
					p[3] = f2h(1.0f);
				}
		});
	}

	// SH9 irradiance from the 16 px source level.
	{
		const CubeF &c = src[3];
		const int s = c.size;
		double sh[9][3] = {};
		double wtot = 0;
		for (int f = 0; f < 6; ++f)
			for (int y = 0; y < s; ++y)
				for (int x = 0; x < s; ++x) {
					float u = ((x + 0.5f) / s) * 2 - 1, v = ((y + 0.5f) / s) * 2 - 1;
					float tmp = 1 + u * u + v * v;
					float w = 4.0f / (std::sqrt(tmp) * tmp);
					V3 d = face_dir(f, u, v);
					const V3 &L = c.at(f, x, y);
					float Y[9] = {0.282095f,
					              0.488603f * d.y,
					              0.488603f * d.z,
					              0.488603f * d.x,
					              1.092548f * d.x * d.y,
					              1.092548f * d.y * d.z,
					              0.315392f * (3 * d.z * d.z - 1),
					              1.092548f * d.x * d.z,
					              0.546274f * (d.x * d.x - d.y * d.y)};
					for (int i = 0; i < 9; ++i) {
						sh[i][0] += L.x * Y[i] * w;
						sh[i][1] += L.y * Y[i] * w;
						sh[i][2] += L.z * Y[i] * w;
					}
					wtot += w;
				}
		const double norm = 4 * kPi / wtot;
		// Cosine-lobe convolution (A0 = pi, A1 = 2pi/3, A2 = pi/4), then / pi.
		const double band[9] = {1.0, 2.0 / 3, 2.0 / 3, 2.0 / 3, 0.25, 0.25, 0.25, 0.25, 0.25};
		for (int i = 0; i < 9; ++i)
			for (int k = 0; k < 3; ++k) out.sh[i][k] = (float)(sh[i][k] * norm * band[i]);
	}

	out.build_ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count();
	LOGI("env: %s, prefiltered cube %d px x %d mips + SH9 in %.1f ms", out.from_hdr ? "studio.hdr" : "procedural studio",
	     kEnvBase, kEnvMips, out.build_ms);
	return true;
}
