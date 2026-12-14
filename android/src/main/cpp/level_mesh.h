// SPDX-License-Identifier: Apache-2.0
//
// Level geometry, in level units (metres as authored; the renderer applies the
// fit-to-panel scale and the portrait rotation).
//
// Two sources for the static level:
//  - the beauty mesh assets/meshes/<level>.glb (tools/build_level.py: one mesh,
//    primitives per material, TEXCOORD_0 material UVs, TEXCOORD_1 lightmap UVs,
//    tangents; it also carries the brass frame rim from below the floor up to
//    the glass), used when the level's lightmap is present too;
//  - otherwise the grey-box generated from marble::Level accessors: solids as
//    boxes with their holes cut (earcut), the implied lower floor and frame
//    walls, with box-projected UVs at the textures' texel density.
// Always generated: the part of the box in front of the glass (frame inner
// walls from z = 0 up to lid_z, a rim at lid_z, the bezel plate at z = 0 out to
// the panel edge), the glass lid quad at lid_z, and the unit meshes for the
// ball, gems and exit disc.
#pragma once

#include <cstdint>
#include <vector>

namespace marble {
class Level;
}

struct MeshVertex
{
	float pos[3];
	float nrm[3];
	float tan[4]; // xyz tangent (+u), w bitangent sign (glTF convention)
	float uv0[2]; // material UVs
	float uv1[2]; // lightmap UVs (beauty mesh only)
};

struct MeshRange
{
	uint32_t first_index = 0;
	uint32_t index_count = 0;
};

struct SceneMeshes
{
	std::vector<MeshVertex> vertices;
	std::vector<uint32_t> indices;
	MeshRange level[4];      // static level geometry per material (marble::Material order)
	bool level_lightmapped = false; // level[] is the beauty mesh (uv1 = lightmap)
	MeshRange frame_ext;     // brass: walls up to lid_z, rim and its outer face (no lightmap)
	MeshRange bezel;         // brass plate on the glass + skirt (z 0..1, stretched to the depth offset)
	float frame_half_w = 0, frame_half_h = 0; // outer edge of the level's frame (level units, top at z = 0)
	float rim_half_w = 0, rim_half_h = 0;     // outer edge of the rim (top at lid_z)
	MeshRange lid;           // glass quad at lid_z
	MeshRange sphere;        // unit sphere (ball)
	MeshRange gem;           // unit crystal (hexagonal prism, pointed ends, flat facets)
	MeshRange gem_brilliant; // unit crystal: 12 sides, double-terminated, two bevel rings per end
	MeshRange disc;          // unit disc facing +z (exit)
	float bezel_extent = 0.4f; // |x|,|y| the bezel plate reaches (level units)
	// Diagnostics.
	uint32_t holes_cut = 0, holes_skipped = 0;
	uint32_t beauty_vertices = 0, beauty_primitives = 0;
};

// Flat PBR parameters per material (fallback when a texture is missing).
struct MaterialParams
{
	float albedo[3];
	float roughness;
	float metallic;
};
MaterialParams material_params(int material_enum);

// Rim width of the brass frame part above the glass (level units).
constexpr float kRimWidth = 0.003f;
// Width of the beauty mesh's frame rim around the interior (tools/build_level.py FRAME_W).
constexpr float kBeautyFrameWidth = 0.006f;
// Bezel chamfer from the frame edge (at the depth offset) down to the glass plate.
constexpr float kChamferWidth = 0.008f;
constexpr float kChamferNominalRise = 0.0065f; // offset the chamfer normals are computed for

// glb: the level's beauty mesh bytes, or empty for the grey-box. If the glb does
// not parse, the grey-box is used (logged).
// frame_top > 0: the brass frame walls and rim rise only to this z (level units)
// instead of lid_z (launch option frame_mm; the lid stays a physics-only ceiling).
void build_scene_meshes(const marble::Level &level, const std::vector<unsigned char> &glb, SceneMeshes &out,
                        float frame_top = 0.0f);
