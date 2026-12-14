// SPDX-License-Identifier: Apache-2.0
//
// Image-based lighting, built on the CPU at start-up:
//  - a GGX-prefiltered specular cube (128 px base, kEnvMips levels, RGBA16F;
//    mip m holds roughness m / (kEnvMips - 1)),
//  - 9 spherical-harmonic coefficients of the cosine-convolved irradiance,
//    pre-divided by pi (shader: diffuse = albedo * sh_eval(n)).
// The environment lives in the ROOM frame (z up, as Android's world frame); the
// shader rotates lookups by the inverse device orientation.
#pragma once

#include <cstdint>
#include <vector>

constexpr int kEnvBase = 128;
constexpr int kEnvMips = 6;

struct EnvMaps
{
	// mips[m] = 6 faces * size * size * 4 half floats, face order +X -X +Y -Y +Z -Z.
	std::vector<std::vector<uint16_t>> mips;
	float sh[9][3] = {};
	bool from_hdr = false;
	float build_ms = 0;
};

// hdr: the bytes of a Radiance .hdr (equirectangular, top row = up), or empty
// for the procedural warm studio.
bool build_env(const std::vector<unsigned char> &hdr, EnvMaps &out);
