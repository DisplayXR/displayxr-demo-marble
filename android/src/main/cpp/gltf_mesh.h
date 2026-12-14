// SPDX-License-Identifier: Apache-2.0
//
// Reads a level beauty mesh (.glb from tools/build_level.py) into MeshVertex
// form. Contract coordinates are kept as is (the exporter writes them with no
// Y-up rotation). Each primitive's material name (walnut / oak / brass /
// brass_floor) picks the bucket its indices go to.
#pragma once

#include "level_mesh.h"

#include <cstdint>
#include <string>
#include <vector>

// Appends vertices to `vertices`; indices (absolute) go to buckets[material].
// False (and nothing appended) if the file does not parse or lacks POSITION,
// NORMAL, TANGENT, TEXCOORD_0 or TEXCOORD_1.
bool load_glb_level(const std::vector<unsigned char> &glb, std::vector<MeshVertex> &vertices,
                    std::vector<uint32_t> buckets[4], uint32_t *primitive_count, std::string &err);
