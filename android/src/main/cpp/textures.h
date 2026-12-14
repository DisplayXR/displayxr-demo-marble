// SPDX-License-Identifier: Apache-2.0
//
// PNG textures from the APK (assets/textures/, assets/lightmaps/), decoded at
// load with stb_image into RGBA8. Conventions (tools/make_textures.py,
// tools/build_level.py):
//   <material>_albedo.png  sRGB base colour
//   <material>_normal.png  tangent-space normal, OpenGL convention (green up)
//   <material>_orm.png     R occlusion, G roughness, B metallic (linear)
//   <material>_height.png  16-bit relief height, 0.5 = mean (optional; walnut, oak, brass_floor)
//   <material>_grain.png   RG = (cos, sin) of the grain angle from +U, B = coherence (optional)
//   ball_scuff.png         greyscale roughness of the chrome ball, equirect UV
//   lightmaps/<level>.png  RGBM, linear light: L = RGB * A * 8
// Material texel density: 8 texels/mm (walnut/oak/brass_floor: 1024 px = 128 mm
// per UV unit; brass: 512 px = 64 mm per UV unit).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

struct Rgba8Image
{
	int w = 0, h = 0;
	std::vector<uint8_t> px; // w * h * 4
	bool empty() const { return w <= 0 || h <= 0 || px.empty(); }
};

constexpr int kMaterialCount = 4; // marble::Material order: walnut, oak, brass, brass_floor
constexpr float kLightmapRgbmRange = 8.0f;

// Texture-space scale of the material UVs: metres per UV unit (same as
// tools/build_level.py TILE), used for the grey-box UVs.
float material_tile_m(int material);
const char *material_texture_name(int material);

// Full height range of each material's _height.png in millimetres on the model
// (tools/make_textures.py: walnut amp_mm 0.25, oak 0.30, BRASS_FLOOR_AMP_MM 0.03).
// 0 = no relief (brass).
float material_relief_mm(int material);
// Weight of the thin clear finish layer per material (0 = none).
float material_finish_weight(int material);

struct MaterialImages
{
	Rgba8Image albedo[kMaterialCount], normal[kMaterialCount], orm[kMaterialCount];
	// Packed relief: R height, G/B grain (cos, sin) * 0.5 + 0.5, A grain coherence.
	// Empty when the material has no _height.png (shading falls back cleanly).
	Rgba8Image relief[kMaterialCount];
	Rgba8Image ball_scuff;
	int loaded = 0, missing = 0;
	double load_ms = 0;
};

// Decodes all material textures + the ball scuff (threads, one per file).
void load_material_images(MaterialImages &out);

// Decodes one PNG asset to RGBA8. False if absent or undecodable.
bool load_png_asset(const std::string &path, Rgba8Image &out);
