#version 450
// SPDX-License-Identifier: Apache-2.0
//
// Diffuse-only proxy of the level for the ball's dynamic cubemap (64 px faces,
// rendered from the ball centre once per frame, shared by both eyes). Alpha 1
// where geometry is, cleared to 0 elsewhere, so the ball blends the maze over
// the environment by coverage.
#extension GL_GOOGLE_include_directive : require
#include "common.glsl"

layout(location = 0) in vec3 vWorld;
layout(location = 1) in vec3 vNrm;
layout(location = 2) in vec4 vTan;
layout(location = 3) in vec2 vUv0;
layout(location = 4) in vec2 vUv1;
layout(location = 5) in vec3 vLocal;

layout(location = 0) out vec4 outColor;

void main()
{
	const int kind = pc.misc.y;
	vec3 N = normalize(vNrm);
	vec3 V = normalize(frame.ball.xyz - vWorld);
	if (dot(N, V) < 0.0) N = -N;
	vec3 color;
	if (kind == 0) {
		vec3 albedo = texture(albedoTex, vUv0, 2.0).rgb;
		float metal = texture(ormTex, vUv0, 2.0).b;
		// Metals have no diffuse; a proxy keeps a share so brass reads as brass.
		vec3 c = albedo * mix(1.0, 0.45, metal);
		if ((pc.misc.z & 1) != 0) {
			color = c * decodeRgbm(texture(lightmapTex, vUv1));
		} else {
			float NoL = max(dot(N, frame.keyDir.xyz), 0.0);
			float depth = mix(frame.depthAO.z, 1.0, smoothstep(frame.depthAO.x, frame.depthAO.y, vWorld.z));
			color = c * (shIrradiance(mat3(frame.envRot) * N) * frame.params.z * depth +
			             frame.keyColor.rgb * NoL / 3.14159265);
		}
	} else {
		color = pc.albedo.rgb * (pc.mat.z + shIrradiance(mat3(frame.envRot) * N) * frame.params.z);
	}
	outColor = vec4(color, 1.0); // pre-exposure: the ball shader applies it
}
