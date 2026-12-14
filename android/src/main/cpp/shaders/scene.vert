#version 450
// SPDX-License-Identifier: Apache-2.0
#extension GL_GOOGLE_include_directive : require
#include "common.glsl"

layout(location = 0) in vec3 inPos;
layout(location = 1) in vec3 inNrm;
layout(location = 2) in vec4 inTan;
layout(location = 3) in vec2 inUv0;
layout(location = 4) in vec2 inUv1;

layout(location = 0) out vec3 vWorld;
layout(location = 1) out vec3 vNrm;
layout(location = 2) out vec4 vTan;
layout(location = 3) out vec2 vUv0;
layout(location = 4) out vec2 vUv1;
layout(location = 5) out vec3 vLocal;

void main()
{
	// Flag 2: the glass-anchored bezel skirt, z 0..1 stretched to mat.w (the
	// level's depth offset in model units).
	vec3 p = inPos;
	if ((pc.misc.z & 2) != 0) p.z *= pc.mat.w;
	vec4 w = pc.model * vec4(p, 1.0);
	vWorld = w.xyz;
	// rotation * uniform scale; renormalised in the fragment shader
	vNrm = mat3(pc.model) * inNrm;
	vTan = vec4(mat3(pc.model) * inTan.xyz, inTan.w);
	vUv0 = inUv0;
	vUv1 = inUv1;
	vLocal = inPos;
	gl_Position = frame.views[pc.misc.x].viewProj * w;
}
