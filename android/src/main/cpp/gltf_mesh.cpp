// SPDX-License-Identifier: Apache-2.0

#define CGLTF_IMPLEMENTATION
#include "gltf_mesh.h"

#include <cgltf.h>

#include <cmath>
#include <cstring>

namespace {

int
material_index(const cgltf_material *m)
{
	if (m == nullptr || m->name == nullptr) return -1;
	if (!std::strcmp(m->name, "walnut")) return 0;
	if (!std::strcmp(m->name, "oak")) return 1;
	if (!std::strcmp(m->name, "brass")) return 2;
	if (!std::strcmp(m->name, "brass_floor")) return 3;
	return -1;
}

const cgltf_accessor *
attribute(const cgltf_primitive &p, cgltf_attribute_type type, int index)
{
	for (cgltf_size i = 0; i < p.attributes_count; ++i) {
		if (p.attributes[i].type == type && p.attributes[i].index == index) return p.attributes[i].data;
	}
	return nullptr;
}

void
xform_point(const float m[16], const float in[3], float out[3])
{
	for (int r = 0; r < 3; ++r) out[r] = m[r] * in[0] + m[4 + r] * in[1] + m[8 + r] * in[2] + m[12 + r];
}

void
xform_dir(const float m[16], const float in[3], float out[3])
{
	float o[3];
	for (int r = 0; r < 3; ++r) o[r] = m[r] * in[0] + m[4 + r] * in[1] + m[8 + r] * in[2];
	const float l = std::sqrt(o[0] * o[0] + o[1] * o[1] + o[2] * o[2]);
	for (int r = 0; r < 3; ++r) out[r] = l > 1e-20f ? o[r] / l : 0.0f;
}

} // namespace

bool
load_glb_level(const std::vector<unsigned char> &glb, std::vector<MeshVertex> &vertices, std::vector<uint32_t> buckets[4],
               uint32_t *primitive_count, std::string &err)
{
	cgltf_options opt = {};
	cgltf_data *data = nullptr;
	if (cgltf_parse(&opt, glb.data(), glb.size(), &data) != cgltf_result_success) {
		err = "cgltf_parse failed";
		return false;
	}
	if (cgltf_load_buffers(&opt, data, nullptr) != cgltf_result_success) {
		err = "cgltf_load_buffers failed (GLB without an embedded binary chunk?)";
		cgltf_free(data);
		return false;
	}

	std::vector<MeshVertex> verts;
	std::vector<uint32_t> idx[4];
	uint32_t prims = 0;
	bool ok = true;
	for (cgltf_size ni = 0; ni < data->nodes_count && ok; ++ni) {
		const cgltf_node &node = data->nodes[ni];
		if (node.mesh == nullptr) continue;
		float world[16];
		cgltf_node_transform_world(&node, world);
		for (cgltf_size pi = 0; pi < node.mesh->primitives_count; ++pi) {
			const cgltf_primitive &p = node.mesh->primitives[pi];
			if (p.type != cgltf_primitive_type_triangles) continue;
			const int mat = material_index(p.material);
			const cgltf_accessor *pos = attribute(p, cgltf_attribute_type_position, 0);
			const cgltf_accessor *nrm = attribute(p, cgltf_attribute_type_normal, 0);
			const cgltf_accessor *tan = attribute(p, cgltf_attribute_type_tangent, 0);
			const cgltf_accessor *uv0 = attribute(p, cgltf_attribute_type_texcoord, 0);
			const cgltf_accessor *uv1 = attribute(p, cgltf_attribute_type_texcoord, 1);
			if (mat < 0 || !pos || !nrm || !tan || !uv0 || !uv1) {
				err = std::string("primitive without material name / POSITION / NORMAL / TANGENT / TEXCOORD_0 / "
				                  "TEXCOORD_1 (material ") +
				      (p.material && p.material->name ? p.material->name : "?") + ")";
				ok = false;
				break;
			}
			const uint32_t base = (uint32_t)(vertices.size() + verts.size());
			const cgltf_size n = pos->count;
			for (cgltf_size v = 0; v < n; ++v) {
				MeshVertex mv{};
				float t[4] = {1, 0, 0, 1};
				cgltf_accessor_read_float(pos, v, t, 3);
				xform_point(world, t, mv.pos);
				cgltf_accessor_read_float(nrm, v, t, 3);
				xform_dir(world, t, mv.nrm);
				float tg[4] = {1, 0, 0, 1};
				cgltf_accessor_read_float(tan, v, tg, 4);
				xform_dir(world, tg, mv.tan);
				mv.tan[3] = tg[3] < 0 ? -1.0f : 1.0f;
				cgltf_accessor_read_float(uv0, v, mv.uv0, 2);
				cgltf_accessor_read_float(uv1, v, mv.uv1, 2);
				verts.push_back(mv);
			}
			if (p.indices != nullptr) {
				for (cgltf_size i = 0; i < p.indices->count; ++i) {
					idx[mat].push_back(base + (uint32_t)cgltf_accessor_read_index(p.indices, i));
				}
			} else {
				for (cgltf_size i = 0; i < n; ++i) idx[mat].push_back(base + (uint32_t)i);
			}
			prims++;
		}
	}
	cgltf_free(data);
	if (!ok) return false;
	if (verts.empty()) {
		err = "no triangle primitives";
		return false;
	}
	vertices.insert(vertices.end(), verts.begin(), verts.end());
	for (int m = 0; m < 4; ++m) buckets[m].insert(buckets[m].end(), idx[m].begin(), idx[m].end());
	if (primitive_count) *primitive_count = prims;
	return true;
}
