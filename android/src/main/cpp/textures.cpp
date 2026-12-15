// SPDX-License-Identifier: Apache-2.0

#include "textures.h"

#include "assets.h"

#include <stb_image.h> // implementation lives in ibl.cpp (STBI_ONLY_HDR + STBI_ONLY_PNG)

#include <android/log.h>

#include <chrono>
#include <cstring>
#include <thread>

#define LOG_TAG "marble"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)

float
material_tile_m(int material)
{
	return material == 2 ? 0.064f : 0.128f; // brass 64 mm, the rest 128 mm per UV unit
}

float
material_relief_mm(int material)
{
	switch (material) {
	case 0: return 0.18f; // docs/assets.md "Wood relief"
	case 1: return 0.22f;
	default: return 0.0f; // brass_floor: normal map only (0.03 mm, not worth POM); brass: none
	}
}

float
material_finish_weight(int material)
{
	switch (material) {
	case 0: return 0.18f; // oiled, open pore, satin (docs/assets.md: 0.12 to 0.2)
	case 1: return 0.15f;
	default: return 0.0f;
	}
}

const char *
material_texture_name(int material)
{
	switch (material) {
	case 0: return "walnut";
	case 1: return "oak";
	case 2: return "brass";
	default: return "brass_floor";
	}
}

bool
load_png_asset(const std::string &path, Rgba8Image &out)
{
	out = Rgba8Image{};
	std::vector<unsigned char> bytes;
	if (!asset_read(path.c_str(), bytes) || bytes.empty()) {
		return false;
	}
	int w = 0, h = 0, n = 0;
	unsigned char *px = stbi_load_from_memory(bytes.data(), (int)bytes.size(), &w, &h, &n, 4);
	if (px == nullptr) {
		LOGW("texture: %s did not decode (%s)", path.c_str(), stbi_failure_reason());
		return false;
	}
	out.w = w;
	out.h = h;
	out.px.assign(px, px + (size_t)w * h * 4);
	stbi_image_free(px);
	return true;
}

// A 16-bit greyscale height PNG -> 8 bits in R with ordered dithering (a 4x4
// Bayer threshold), so there is no banding. Returns the source bit depth in
// *bits (0 if it did not decode).
bool
load_height_asset(const std::string &path, Rgba8Image &out, int *bits)
{
	out = Rgba8Image{};
	*bits = 0;
	std::vector<unsigned char> bytes;
	if (!asset_read(path.c_str(), bytes) || bytes.empty()) return false;
	int w = 0, h = 0, n = 0;
	if (stbi_is_16_bit_from_memory(bytes.data(), (int)bytes.size())) {
		stbi_us *px = stbi_load_16_from_memory(bytes.data(), (int)bytes.size(), &w, &h, &n, 1);
		if (px == nullptr) {
			LOGW("texture: %s did not decode as 16-bit (%s)", path.c_str(), stbi_failure_reason());
			return false;
		}
		static const float kBayer[16] = {0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5};
		out.w = w;
		out.h = h;
		out.px.resize((size_t)w * h * 4);
		for (int y = 0; y < h; ++y)
			for (int x = 0; x < w; ++x) {
				const size_t i = (size_t)y * w + x;
				const float v = px[i] / 257.0f + (kBayer[(y & 3) * 4 + (x & 3)] + 0.5f) / 16.0f - 0.5f;
				const int q = (int)(v + 0.5f);
				out.px[i * 4 + 0] = (uint8_t)(q < 0 ? 0 : (q > 255 ? 255 : q));
				out.px[i * 4 + 1] = out.px[i * 4 + 2] = out.px[i * 4 + 0];
				out.px[i * 4 + 3] = 255;
			}
		stbi_image_free(px);
		*bits = 16;
		return true;
	}
	if (!load_png_asset(path, out)) return false;
	*bits = 8;
	return true;
}

void
load_material_images(MaterialImages &out)
{
	const auto t0 = std::chrono::steady_clock::now();
	struct Job
	{
		std::string path;
		Rgba8Image *dst;
		bool ok = false;
	};
	std::vector<Job> jobs;
	for (int m = 0; m < kMaterialCount; ++m) {
		const std::string base = std::string("assets/textures/") + material_texture_name(m);
		jobs.push_back({base + "_albedo.png", &out.albedo[m]});
		jobs.push_back({base + "_normal.png", &out.normal[m]});
		jobs.push_back({base + "_orm.png", &out.orm[m]});
	}
	jobs.push_back({"assets/textures/ball_scuff.png", &out.ball_scuff});

	// A handful of decoder threads (PNG decode is the load-time cost).
	static constexpr size_t kThreads = 4; // static: usable in the lambda without a capture (MSVC needs it)
	std::vector<std::thread> pool;
	for (size_t t = 0; t < kThreads; ++t) {
		pool.emplace_back([&jobs, t]() {
			for (size_t i = t; i < jobs.size(); i += kThreads) {
				jobs[i].ok = load_png_asset(jobs[i].path, *jobs[i].dst);
			}
		});
	}
	for (auto &th : pool) th.join();

	out.loaded = out.missing = 0;
	for (const Job &j : jobs) {
		if (j.ok) {
			out.loaded++;
		} else {
			out.missing++;
			LOGW("texture: %s missing; flat fallback", j.path.c_str());
		}
	}
	// Optional relief: height (+ grain) packed into one RGBA8 image.
	{
		Rgba8Image hgt[kMaterialCount], grn[kMaterialCount];
		int bits[kMaterialCount] = {};
		std::vector<std::thread> rp;
		for (int m = 0; m < kMaterialCount; ++m) {
			if (material_relief_mm(m) <= 0) continue;
			rp.emplace_back([&, m]() {
				const std::string base = std::string("assets/textures/") + material_texture_name(m);
				if (!load_height_asset(base + "_height.png", hgt[m], &bits[m])) return;
				load_png_asset(base + "_grain.png", grn[m]);
			});
		}
		for (auto &th : rp) th.join();
		for (int m = 0; m < kMaterialCount; ++m) {
			if (hgt[m].empty()) {
				if (material_relief_mm(m) > 0) LOGW("texture: %s_height.png missing; no relief", material_texture_name(m));
				continue;
			}
			Rgba8Image &r = out.relief[m];
			r.w = hgt[m].w;
			r.h = hgt[m].h;
			r.px.resize((size_t)r.w * r.h * 4);
			const bool g = !grn[m].empty() && grn[m].w == r.w && grn[m].h == r.h;
			for (size_t i = 0; i < (size_t)r.w * r.h; ++i) {
				r.px[i * 4 + 0] = hgt[m].px[i * 4 + 0];
				r.px[i * 4 + 1] = g ? grn[m].px[i * 4 + 0] : 255;
				r.px[i * 4 + 2] = g ? grn[m].px[i * 4 + 1] : 128;
				r.px[i * 4 + 3] = g ? grn[m].px[i * 4 + 2] : 0;
			}
			LOGI("texture: %s relief %dx%d from a %d-bit height PNG%s, %.2f mm full range%s", material_texture_name(m),
			     r.w, r.h, bits[m], bits[m] == 16 ? " (dithered to 8 bits: 1/255 of the range)" : "",
			     material_relief_mm(m), g ? ", grain direction map" : ", no grain map (isotropic)");
		}
	}
	out.load_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
	LOGI("textures: %d decoded, %d missing, PNG decode %.1f ms (%zu threads)", out.loaded, out.missing, out.load_ms,
	     kThreads);
}
