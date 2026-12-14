// SPDX-License-Identifier: Apache-2.0
// Shared declarations for the scene shaders. Must match FrameUboStd140 and
// PushBlock in renderer.cpp (std140 / push-constant layout).

#define MAX_VIEWS 16      // 0..7 eye views, 8..13 the ball cubemap faces
#define CUBE_VIEW_BASE 8

struct ViewData {
	mat4 viewProj;
	vec4 camPos;       // xyz eye position (scene frame)
};

layout(set = 0, binding = 0, std140) uniform Frame {
	ViewData views[MAX_VIEWS];
	mat4 envRot;       // scene (contract) frame -> room frame, upper 3x3
	vec4 ball;         // xyz centre (scene), w radius
	vec4 keyDir;       // xyz unit direction TO the key light (scene frame), w unused
	vec4 keyColor;     // rgb radiance
	vec4 sh[9];        // irradiance / pi, SH9 (room frame)
	vec4 params;       // x exposure, y env max mip, z ibl intensity, w time (s)
	vec4 depthAO;      // x floor z, y deck-bottom z (scene), z min ambient factor
	vec4 ballCube;     // x dynamic cube valid (0/1), y its max mip, z lid reflection gain
	vec4 gems[8];      // xyz crystal render centre (scene), w render radius (0 = none)
	vec4 gemInfo;      // x count, y caustic strength
	vec4 exitPos;      // xyz exit centre on the floor (scene), w level scale (0 = no exit)
	vec4 exitState;    // x open 0..1, y pulse 0..1, z s since arrival thunk (< 0 none), w locked flicker
	vec4 exitMarks;    // x lit mask, y mark count (0 = no socket), z exit radius, w ball radius (level units)
	vec4 glint;        // travelling glint xyz (scene), w strength
	vec4 ripple;       // lid ripple xyz (scene), w age s (< 0 none)
	vec4 xray;         // x amount 0..1, y level z above which wood fades, z lower-floor light lift
} frame;

// Kinds: 0 level (textured), 1 ball, 2 emissive prop, 3 glass lid, 4 crystal gem,
// 5 lid-hit ripple, 6 soft additive glow sprite (halo, glint), 7 exit socket (ray-cast),
// 8 soft additive ring (mat.x ring radius, mat.y width, mat.z strength, mat.w centre-dot weight; unit disc).
// Kind 4 flag 4: the pickup burst (blended, alpha = mat.z).
// Kind 0 flag 8: brushed brass (anisotropic key specular along U).
// Kind 0 flag 16: wood base layer (key specular x the wood_spec constant).
// Kind 0 flag 32: rustic wood, strength in albedo.x.
// Flags: bit 0 = sample the lightmap (beauty mesh, uv1); bit 1 = stretch z by
// mat.w (the glass-anchored bezel skirt, scene.vert).
layout(push_constant) uniform Push {
	mat4 model;
	vec4 albedo;       // rgb base colour (kinds 1..3); w relief amplitude in UV units (kind 0, 0 = none)
	vec4 mat;          // x roughness, y metallic, z emissive, w finish weight (kind 0) or bezel z stretch (flag 2)
	ivec4 misc;        // x view index, y kind, z flags
} pc;

layout(set = 0, binding = 1) uniform samplerCube envCube;
layout(set = 0, binding = 2) uniform sampler2D lightmapTex;
layout(set = 0, binding = 3) uniform sampler2D scuffTex;
layout(set = 0, binding = 4) uniform samplerCube ballCubeTex;
layout(set = 1, binding = 0) uniform sampler2D albedoTex;
layout(set = 1, binding = 1) uniform sampler2D normalTex;
layout(set = 1, binding = 2) uniform sampler2D ormTex;
layout(set = 1, binding = 3) uniform sampler2D reliefTex; // R height, GB grain (cos, sin), A coherence

vec3 shIrradiance(vec3 n)
{
	vec3 r = frame.sh[0].rgb * 0.282095;
	r += frame.sh[1].rgb * 0.488603 * n.y;
	r += frame.sh[2].rgb * 0.488603 * n.z;
	r += frame.sh[3].rgb * 0.488603 * n.x;
	r += frame.sh[4].rgb * 1.092548 * n.x * n.y;
	r += frame.sh[5].rgb * 1.092548 * n.y * n.z;
	r += frame.sh[6].rgb * 0.315392 * (3.0 * n.z * n.z - 1.0);
	r += frame.sh[7].rgb * 1.092548 * n.x * n.z;
	r += frame.sh[8].rgb * 0.546274 * (n.x * n.x - n.y * n.y);
	return max(r, vec3(0.0));
}

// RGBM lightmap, linear light: L = rgb * a * 8 (tools/build_level.py).
vec3 decodeRgbm(vec4 t)
{
	return t.rgb * t.a * 8.0;
}
