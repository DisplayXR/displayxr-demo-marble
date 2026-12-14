#version 450
// SPDX-License-Identifier: Apache-2.0
//
// Forward PBR (metallic-roughness, GGX) with image-based lighting:
//  - materials from textures (albedo sRGB, tangent-space normal, ORM);
//  - beauty mesh: baked diffuse light from the RGBM lightmap (uv1), with the
//    live ball's occlusion and key-light shadow taken out of it, plus per-eye
//    specular IBL and the key light's specular;
//  - grey-box: SH9 irradiance + key light diffuse/specular + a depth falloff;
//  - specular: prefiltered environment cube (room frame), split-sum with the
//    analytic mobile BRDF approximation (no LUT texture);
//  - the ball: chrome, roughness from ball_scuff.png, reflecting the dynamic
//    cubemap of the maze around it blended with the environment by roughness;
//  - the lid: glass, a faint Fresnel environment reflection (blended pass).
// Output is scene-linear HDR; tonemap.frag maps it to the swapchain.
#extension GL_GOOGLE_include_directive : require
#include "common.glsl"

layout(location = 0) in vec3 vWorld;
layout(location = 1) in vec3 vNrm;
layout(location = 2) in vec4 vTan;
layout(location = 3) in vec2 vUv0;
layout(location = 4) in vec2 vUv1;
layout(location = 5) in vec3 vLocal;

layout(location = 0) out vec4 outColor;

// Shading-lite bits (renderer.h kLite*; measurement launch option, 0 = full):
// 1 no normal map, 2 no ORM texture, 4 no analytic ball occlusion/shadow,
// 8 no key-light specular.
layout(constant_id = 0) const int kLite = 0;
const bool kNoNormalMap = (kLite & 1) != 0;
const bool kNoOrm = (kLite & 2) != 0;
const bool kNoBallShadow = (kLite & 4) != 0;
const bool kNoKeySpec = (kLite & 8) != 0;

// Realistic wood bits (renderer.h kWood*): 1 relief (POM), 2 specular AA,
// 4 anisotropic grain, 8 finish layer, 16 relief self-shadow.
layout(constant_id = 1) const int kWood = 31;
const bool kRelief = (kWood & 1) != 0;
const bool kSpecAA = (kWood & 2) != 0;
const bool kAniso = (kWood & 4) != 0;
const bool kFinish = (kWood & 8) != 0;
const bool kSelfShadow = (kWood & 16) != 0;
// Crystal bits (renderer.h kCrystal*): 1 refraction, 2 dispersion, 4 glints.
layout(constant_id = 2) const int kCrystal = 7;
// Key-light specular on the wood base layer (kind 0 flag 16) x this; the brass and
// the ball keep theirs. 0.4: the head-on lift on walnut about 10 % (was 25 %).
layout(constant_id = 3) const float kWoodSpec = 1.0;
// See-through upper deck (renderer.cpp x-ray pipelines): 0 off, 1 opaque pass with
// the upper wood cut away, 2 the upper wood blended (colour), 3 its depth pre-pass.
layout(constant_id = 4) const int kXray = 0;

const float PI = 3.14159265;

// Karis, "Physically Based Shading on Mobile".
vec2 envBrdfApprox(float rough, float NoV)
{
	const vec4 c0 = vec4(-1.0, -0.0275, -0.572, 0.022);
	const vec4 c1 = vec4(1.0, 0.0425, 1.04, -0.04);
	vec4 r = rough * c0 + c1;
	float a004 = min(r.x * r.x, exp2(-9.28 * NoV)) * r.x + r.y;
	return vec2(-1.04, 1.04) * a004 + r.zw;
}

// Inigo Quilez: analytic sphere occlusion and soft shadow.
float sphOcclusion(vec3 pos, vec3 nor, vec4 sph)
{
	vec3 r = sph.xyz - pos;
	float l = length(r);
	return clamp(dot(nor, r) * (sph.w * sph.w) / (l * l * l), 0.0, 1.0);
}

float sphSoftShadow(vec3 ro, vec3 rd, vec4 sph, float k)
{
	vec3 oc = ro - sph.xyz;
	float b = dot(oc, rd);
	float c = dot(oc, oc) - sph.w * sph.w;
	float h = b * b - c;
	float d = sqrt(max(0.0, sph.w * sph.w - h)) - sph.w;
	float t = -b - sqrt(max(h, 0.0));
	return (t < 0.0) ? 1.0 : smoothstep(0.0, 1.0, 2.5 * k * d / t);
}

vec3 keySpecular(vec3 N, vec3 V, vec3 L, float NoV, float rough, vec3 F0, out vec3 F)
{
	vec3 H = normalize(L + V);
	float NoL = max(dot(N, L), 0.0);
	float NoH = max(dot(N, H), 0.0);
	float VoH = max(dot(V, H), 0.0);
	float a = rough * rough;
	float a2 = a * a;
	float dd = NoH * NoH * (a2 - 1.0) + 1.0;
	float D = a2 / (PI * dd * dd);
	float vis = 0.5 / (NoL * sqrt(NoV * NoV * (1.0 - a2) + a2) + NoV * sqrt(NoL * NoL * (1.0 - a2) + a2) + 1e-5);
	F = F0 + (1.0 - F0) * pow(1.0 - VoH, 5.0);
	return D * vis * F * NoL;
}

// Anisotropic GGX (Burley / Heitz height-correlated Smith), alpha along T / B.
vec3 anisoSpecular(vec3 N, vec3 T, vec3 B, vec3 V, vec3 L, float NoV, float at, float ab, vec3 F0)
{
	vec3 H = normalize(L + V);
	float NoL = max(dot(N, L), 0.0);
	float NoH = max(dot(N, H), 0.0);
	float VoH = max(dot(V, H), 0.0);
	float ToH = dot(T, H), BoH = dot(B, H);
	float d = ToH * ToH / (at * at) + BoH * BoH / (ab * ab) + NoH * NoH;
	float D = 1.0 / (PI * at * ab * d * d);
	float lv = NoL * length(vec3(at * dot(T, V), ab * dot(B, V), NoV));
	float ll = NoV * length(vec3(at * dot(T, L), ab * dot(B, L), NoL));
	float vis = 0.5 / (lv + ll + 1e-5);
	vec3 F = F0 + (1.0 - F0) * pow(1.0 - VoH, 5.0);
	return D * vis * F * NoL;
}

// Key-light specular for wood and brushed brass: anisotropic along Tg (fibres or
// brush lines: smoother along, rougher across), else isotropic GGX. k is the
// anisotropy (docs/assets.md: wood 0.35 x grain coherence, brushed brass 0.5).
vec3 woodKeySpec(vec3 N, vec3 V, vec3 L, float NoV, float rough, vec3 F0, vec3 Tg, vec3 Bg, float k)
{
	if (kAniso && k > 0.01) {
		float a = max(rough * rough, 0.002);
		float at = max(a * (1.0 - k), 0.002), ab = min(a * (1.0 + k), 1.0);
		return anisoSpecular(N, Tg, Bg, V, L, NoV, at, ab, F0);
	}
	vec3 F;
	return keySpecular(N, V, L, NoV, rough, F0, F);
}

// Parallax occlusion mapping. vts: view direction in tangent space (z up),
// amp: full height range in UV units. Returns the UV offset; hOut the height
// (0..1) at the hit.
vec2 parallaxUv(vec2 uv, vec3 vts, float amp, vec2 dx, vec2 dy, out float hOut)
{
	float n = mix(12.0, 6.0, clamp(vts.z, 0.0, 1.0));
	float step_ = 1.0 / n;
	// March down from the top (height 1) along the view ray.
	vec2 delta = -vts.xy / max(vts.z, 0.15) * amp * step_;
	float layer = 1.0;
	vec2 cur = uv;
	float h = textureGrad(reliefTex, cur, dx, dy).r;
	float prevH = h, prevLayer = layer;
	vec2 prev = cur;
	for (int i = 0; i < 12; ++i) {
		if (h >= layer || float(i) >= n) break;
		prev = cur;
		prevH = h;
		prevLayer = layer;
		cur += delta;
		layer -= step_;
		h = textureGrad(reliefTex, cur, dx, dy).r;
	}
	// Refinement: intersect the two last segments (secant).
	float a = prevLayer - prevH, b = h - layer;
	float t = clamp(a / max(a + b, 1e-5), 0.0, 1.0);
	vec2 hit = mix(prev, cur, t);
	hOut = mix(prevH, h, t);
	return hit - uv;
}

// Relief self-shadow toward the key light (tangent space), soft.
float reliefShadow(vec2 uv, float h0, vec3 lts, float amp, vec2 dx, vec2 dy)
{
	if (lts.z <= 0.0) return 0.0;
	const int kSteps = 6;
	float s = 1.0;
	vec2 delta = lts.xy / max(lts.z, 0.2) * amp * (1.0 - h0) / float(kSteps);
	float dh = (1.0 - h0) / float(kSteps);
	for (int i = 1; i <= kSteps; ++i) {
		float h = textureGrad(reliefTex, uv + delta * float(i), dx, dy).r;
		float above = h - (h0 + dh * float(i));
		s = min(s, 1.0 - clamp(above * 12.0, 0.0, 1.0) * (1.0 - float(i) / float(kSteps + 1)));
	}
	return s;
}

// ---- the exit socket, ray-cast on a disc lying on the floor. Level-unit radii
// (x frame.exitPos.w to scene): a shallow dish the ball's size, a polished
// raised lip, engraved rings, a pale iridescent inlay band, one engraved mark
// per crystal. True per-eye ray-cast into the dish, so its depth reads the same
// in both eyes. Writes premultiplied alpha 1 (drawn with the blended pipeline).
float hash12(vec2 p) { return fract(sin(dot(p, vec2(12.9898, 78.233))) * 43758.5453); }

void shadeExitSocket(vec3 camPos, vec3 V, mat3 envRot)
{
	const float s = frame.exitPos.w;
	const vec3 C = frame.exitPos.xyz;
	const float rb = frame.exitMarks.w;
	const float a = rb * 1.1;          // dish radius
	const float dd = 0.0018;           // dish depth
	const float lip0 = a, lip1 = a + 0.0012;
	const float g1 = a + 0.0025, g2 = a + 0.0060, g3 = a + 0.0080;
	const float in0 = a + 0.0029, in1 = a + 0.0056;
	const float markR = a + 0.0070;
	const float outer = a + 0.0085;
	vec2 q = (vWorld.xy - C.xy) / s;
	float r = length(q);
	if (r > outer) discard;
	vec3 rd = -V;
	vec3 N = vec3(0.0, 0.0, 1.0);
	vec3 P = vWorld;
	float rough = 0.28;
	float aoDish = 1.0;
	bool inlay = false, mark = false;
	float markLit = 0.0;
	if (r < a) {
		// dish: sphere through the rim with its bottom dd below the floor
		float Rs = (a * a + dd * dd) / (2.0 * dd);
		vec3 Sc = C + vec3(0.0, 0.0, (Rs - dd) * s);
		vec3 oc = camPos - Sc;
		float b = dot(oc, rd);
		float c = dot(oc, oc) - Rs * Rs * s * s;
		float h = b * b - c;
		if (h > 0.0) {
			float t = -b + sqrt(h); // far root: the bowl's inner surface
			P = camPos + rd * t;
			N = normalize(Sc - P);
		}
		rough = 0.16;
		float rr = length((P.xy - C.xy) / s) / a;
		aoDish = mix(0.55, 1.0, rr * rr);
	} else {
		// engraved relief as a height profile h(r); normal from dh/dr
		float h = 0.0, dh = 0.0;
		float lc = 0.5 * (lip0 + lip1), lw = 0.5 * (lip1 - lip0);
		if (abs(r - lc) < lw) {
			float x = (r - lc) / lw;
			h += 0.0004 * (1.0 - x * x);
			dh += 0.0004 * (-2.0 * x / lw);
			rough = 0.10;
		}
		const float gw = 0.00025;
		float gr[3] = float[3](g1, g2, g3);
		for (int i = 0; i < 3; ++i) {
			float x = (r - gr[i]) / gw;
			float e = exp(-x * x);
			h -= 0.00012 * e;
			dh -= 0.00012 * e * (-2.0 * x / gw);
			aoDish *= 1.0 - 0.45 * e;
		}
		vec2 radial = q / max(r, 1e-6);
		N = normalize(vec3(-dh * radial, 1.0));
		inlay = r > in0 && r < in1;
		// marks: engraved dots on markR, one per crystal
		float n = frame.exitMarks.y;
		if (n > 0.5) {
			float ang = atan(q.y, q.x);
			float k = floor(ang / (6.2832 / n) + 0.5);
			float ak = k * 6.2832 / n;
			vec2 mc = markR * vec2(cos(ak), sin(ak));
			float md = length(q - mc);
			if (md < 0.0008) {
				mark = true;
				int idx = int(mod(k + n, n));
				uint lit = uint(frame.exitMarks.x);
				markLit = ((lit >> uint(idx)) & 1u) != 0u ? 1.0 : 0.0;
				aoDish *= 0.6 + 0.4 * smoothstep(0.0004, 0.0008, md);
			}
		}
	}
	float NoV = clamp(dot(N, V), 1e-4, 1.0);
	vec3 L = frame.keyDir.xyz;
	float NoL = dot(N, L);
	float sh = sphSoftShadow(P, L, frame.ball, 2.0);
	float bao = 1.0 - 0.85 * sphOcclusion(P, N, frame.ball);
	vec3 color;
	vec3 Rv = reflect(-V, N);
	if (inlay) {
		// pale enamel / mother-of-pearl: light, mid-tone, a soft hue shift with view
		vec3 base = vec3(0.70, 0.69, 0.66);
		vec3 irid = 0.5 + 0.5 * cos(6.2832 * (NoV * 1.4 + vec3(0.0, 0.33, 0.67)));
		vec3 alb = mix(base, base * (0.75 + 0.5 * irid), 0.35);
		float dull = mix(0.7, 1.0, frame.exitState.x);
		color = alb * shIrradiance(envRot * N) * frame.params.z * dull;
		vec2 ab = envBrdfApprox(0.3, NoV);
		color += textureLod(envCube, envRot * Rv, 0.3 * frame.params.y).rgb * frame.params.z * (0.04 * ab.x + ab.y);
		if (NoL > 0.0) color += alb * NoL / PI * frame.keyColor.rgb * sh * dull;
		// open: a warm soft glow with a slow pulse (mid-tone, not white)
		color += vec3(1.0, 0.70, 0.40) * frame.exitState.x * (0.30 + 0.20 * frame.exitState.y);
	} else {
		vec3 F0 = vec3(0.91, 0.74, 0.42);
		vec2 ab = envBrdfApprox(rough, NoV);
		color = textureLod(envCube, envRot * Rv, rough * frame.params.y).rgb * frame.params.z * (F0 * ab.x + ab.y);
		if (NoL > 0.0) {
			vec3 Fk;
			color += keySpecular(N, V, L, NoV, rough, F0, Fk) * frame.keyColor.rgb * sh;
		}
		color += F0 * shIrradiance(envRot * N) * frame.params.z * 0.15; // stand-in for nearby diffuse bounce
	}
	color *= aoDish * bao;
	if (mark) {
		float fl = frame.exitState.w * (0.5 + 0.5 * sin(frame.params.w * 60.0));
		color += vec3(1.0, 0.72, 0.42) * (markLit * 0.55 + (1.0 - markLit) * 0.18 * fl);
	}
	// arrival: a ripple of light out along the rings
	if (frame.exitState.z >= 0.0) {
		float t = frame.exitState.z;
		float rr = a + t * 0.03;
		float ring = exp(-pow((r - rr) / 0.0009, 2.0)) * exp(-t / 0.45);
		color += vec3(1.0, 0.78, 0.50) * ring * 0.9;
	}
	outColor = vec4(color * frame.params.x, 1.0);
}

// Soft tinted caustic light patches from the crystals, and the open exit's warm
// light pool, added to the level's shading.
vec3 crystalAndExitLight(vec3 albedo, vec3 N)
{
	vec3 add = vec3(0.0);
	if ((kCrystal & 16) != 0) {
		int n = int(frame.gemInfo.x);
		vec3 L = frame.keyDir.xyz;
		for (int i = 0; i < 8; ++i) {
			if (i >= n) break;
			vec4 g = frame.gems[i];
			if (g.w <= 0.0 || vWorld.z > g.z) continue;
			// where the light through the crystal lands on this surface's height
			vec3 c = g.xyz - L * ((g.z - vWorld.z) / max(L.z, 0.25));
			vec2 q = (vWorld.xy - c.xy) / g.w;
			float d2 = dot(q, q);
			if (d2 > 7.0) continue;
			float t = frame.params.w;
			float pat = 0.0;
			for (int k = 0; k < 4; ++k) {
				float ph = float(k) * 1.5708 + float(i) * 0.7;
				vec2 o = 0.9 * vec2(cos(t * 0.37 + ph), sin(t * 0.51 + ph * 1.3));
				vec2 e = q - o;
				pat += exp(-dot(e, e) * 5.0);
			}
			pat = pat * 0.6 + exp(-d2 * 0.9) * 0.4;
			// slight dispersion fringe: channels sampled at a slightly shifted radius
			vec3 fringe = vec3(exp(-d2 * 0.80), exp(-d2 * 0.9), exp(-d2 * 1.05));
			add += vec3(0.70, 0.95, 0.90) * fringe * pat * max(dot(N, vec3(0.0, 0.0, 1.0)), 0.0);
		}
		add *= frame.gemInfo.y * 0.22 * frame.keyColor.rgb;
	}
	if (frame.exitState.x > 0.001 && frame.exitPos.w > 0.0) {
		vec3 dv = vWorld - frame.exitPos.xyz;
		float d = length(dv) / (frame.exitPos.w * 0.035);
		float facing = clamp(dot(N, normalize(-dv + vec3(0.0, 0.0, 0.004 * frame.exitPos.w))), 0.2, 1.0);
		add += vec3(1.0, 0.70, 0.42) * exp(-d * d) * facing * frame.exitState.x * (0.55 + 0.45 * frame.exitState.y) * 0.45;
	}
	return albedo * add;
}

void main()
{
	const int kind = pc.misc.y;
	const bool lightmapped = (pc.misc.z & 1) != 0;
	if (kXray != 0) {
		bool upper = vLocal.z > frame.xray.y; // only wood level draws use these pipelines
		if (kXray == 1 && upper) discard;
		if (kXray >= 2 && !upper) discard;
		if (kXray == 3) {
			outColor = vec4(0.0);
			return;
		}
	}
	const vec3 camPos = frame.views[pc.misc.x].camPos.xyz;
	const mat3 envRot = mat3(frame.envRot);
	vec3 N = normalize(vNrm);
	vec3 V = normalize(camPos - vWorld);

	// ---- glass lid: faint Fresnel reflection of the room, premultiplied over.
	if (kind == 3) {
		if (dot(N, V) < 0.0) N = -N;
		float NoV = clamp(dot(N, V), 1e-4, 1.0);
		float F = 0.04 + 0.96 * pow(1.0 - NoV, 5.0);
		vec3 R = reflect(-V, N);
		vec3 refl = textureLod(envCube, envRot * R, 0.6).rgb * frame.params.z;
		vec3 Fk;
		vec3 glint = keySpecular(N, V, frame.keyDir.xyz, NoV, 0.06, vec3(0.04), Fk) * frame.keyColor.rgb;
		float k = frame.ballCube.z;
		outColor = vec4((refl * F + glint * 0.5) * k * frame.params.x, F * k);
		return;
	}

	// ---- soft glow sprite (kind 6): additive, soft-edged, mid-tone.
	if (kind == 6) {
		float r = length(vLocal.xy);
		float g = exp(-r * r * 6.0) * (1.0 - smoothstep(0.7, 1.0, r));
		outColor = vec4(pc.albedo.rgb * g * pc.mat.z * frame.params.x, 0.0);
		return;
	}
	// ---- soft ring (kind 8): lift pad glow ring / landing marker. Additive.
	if (kind == 8) {
		float r = length(vLocal.xy);
		float ring = exp(-pow((r - pc.mat.x) / max(pc.mat.y, 0.02), 2.0));
		float dotc = pc.mat.w * exp(-r * r * 60.0);
		float g = (ring + dotc) * (1.0 - smoothstep(0.85, 1.0, r));
		outColor = vec4(pc.albedo.rgb * g * pc.mat.z * frame.params.x, 0.0);
		return;
	}
	// ---- lid-hit ripple (kind 5): a faint expanding specular ring at the contact
	// point on the invisible lid, fading over ~150 ms. Additive.
	if (kind == 5) {
		float u = clamp(pc.mat.z, 0.0, 1.0);
		float r = length(vLocal.xy);
		float ring = exp(-pow((r - (0.15 + 0.85 * u)) / 0.09, 2.0)) * (1.0 - u);
		vec3 Nz = vec3(0.0, 0.0, 1.0);
		vec3 R = reflect(-V, Nz);
		vec3 refl = textureLod(envCube, envRot * R, 1.0).rgb * frame.params.z;
		vec3 Fk;
		vec3 gl = keySpecular(Nz, V, frame.keyDir.xyz, clamp(V.z, 1e-3, 1.0), 0.12, vec3(0.04), Fk) * frame.keyColor.rgb;
		outColor = vec4((refl * 0.35 + min(gl, vec3(2.0)) * 0.15) * ring * frame.params.x, 0.0);
		return;
	}
	// ---- exit socket (kind 7): ray-cast turned-brass socket on a floor disc.
	if (kind == 7) {
		shadeExitSocket(camPos, V, envRot);
		return;
	}
	// ---- crystal gem (kind 4): opaque shading that carries its own transmission.
	// Refraction in at the facet, out through an approximate back facet (the
	// exit point from a fixed thickness, its normal snapped to the crystal's
	// facet set), of the environment + the ball's cubemap (no screen-space
	// scene colour: that would need a mid-pass resolve on the tiler). Three
	// indices for dispersion, Fresnel reflection, a faint body tint, per-facet
	// key glints and twinkles. Kept mid-tone: bright sparkles on a dark body
	// ghost on the lenticular display.
	if (kind == 4) {
		const bool brilliant = (kCrystal & 128) != 0;
		mat3 M = mat3(pc.model);
		float sc2 = max(dot(M[0], M[0]), 1e-12);
		mat3 toLocal = transpose(M) * (1.0 / sqrt(sc2)); // rotation^T
		mat3 toWorld = transpose(toLocal);
		if (dot(N, V) < 0.0) N = -N;
		float NoV = clamp(dot(N, V), 1e-4, 1.0);
		vec3 tint = pc.albedo.rgb;
		float F = 0.08 + 0.92 * pow(1.0 - NoV, 5.0);
		vec3 R = reflect(-V, N);
		vec3 refl = textureLod(envCube, envRot * R, 0.0).rgb * frame.params.z * 1.4;
		if (frame.ballCube.x > 0.5) {
			vec4 dyn = textureLod(ballCubeTex, R, 0.0);
			refl = mix(refl, dyn.rgb * 1.3, dyn.a * 0.75);
		}
		const float nSides = brilliant ? 12.0 : 6.0;
		const float zSide = brilliant ? 0.30 : 0.42;
		vec3 trans;
		if ((kCrystal & 1) != 0) {
			vec3 iors = (kCrystal & 2) != 0 ? vec3(1.47, 1.55, 1.65) : vec3(1.55);
			int nSamples = (kCrystal & 2) != 0 ? 3 : 1;
			vec3 pL = vLocal;
			for (int c = 0; c < 3; ++c) {
				if (c >= nSamples) {
					trans[c] = trans[0];
					continue;
				}
				vec3 rin = refract(-V, N, 1.0 / iors[c]);
				vec3 rl = toLocal * rin;
				// Exit point ~1.1 unit lengths through the body, then the nearest
				// facet normal of the cut (sides / bevel / point).
				vec3 pe = pL + rl * 1.1;
				float ang = atan(pe.y, pe.x);
				float step_ = 2.0 * PI / nSides;
				float sector = (floor(ang / step_) + 0.5) * step_;
				vec2 sideN = vec2(cos(sector), sin(sector));
				float az = abs(pe.z);
				float tilt = az < zSide ? 0.0 : (brilliant ? (az < 0.62 ? 0.51 : 0.80) : 0.785);
				vec3 ne = vec3(sideN * cos(tilt), sign(pe.z) * sin(tilt));
				vec3 nw = normalize(toWorld * ne);
				vec3 rout = refract(rin, -nw, iors[c]);
				if (dot(rout, rout) < 1e-6) rout = reflect(rin, -nw); // total internal reflection
				vec3 e = textureLod(envCube, envRot * rout, 0.3).rgb * frame.params.z;
				if (frame.ballCube.x > 0.5) {
					vec4 dyn = textureLod(ballCubeTex, rout, 0.3);
					e = mix(e, dyn.rgb, dyn.a * 0.7);
				}
				trans[c] = e[c];
			}
		} else {
			trans = shIrradiance(envRot * N) * frame.params.z;
		}
		// Body: faint tint, plus an ambient floor so it never reads as black;
		// higher under the upper deck (dimmer light there).
		float under = (vWorld.z < frame.depthAO.y) ? 2.2 : 1.0;
		vec3 amb = tint * shIrradiance(envRot * N) * frame.params.z * 0.14 * under;
		vec3 body = trans * mix(vec3(1.0), tint, 0.3) * 1.05 + amb;
		vec3 color = mix(body, refl, F);
		vec3 nl = toLocal * N;
		if ((kCrystal & 4) != 0) {
			vec3 Fk;
			float NoLk = dot(N, frame.keyDir.xyz);
			if (NoLk > 0.0) {
				vec3 g = keySpecular(N, V, frame.keyDir.xyz, NoV, 0.07, vec3(0.08), Fk) * frame.keyColor.rgb;
				color += min(g, vec3(3.0)) * 0.45;
			}
		}
		if ((kCrystal & 8) != 0) {
			// Twinkle: each facet has its own "sun" direction in the room; the facet
			// flares (soft, tinted) when its reflection sweeps across it, i.e. as
			// the head or the device moves. Facets are flat, so one lights at a time.
			float fa = floor(atan(nl.y, nl.x) / (2.0 * PI / nSides) + 0.5);
			float fz = floor(nl.z * 3.0 + 0.5);
			float h = fract(sin(fa * 12.9898 + fz * 78.233) * 43758.5453);
			float h2 = fract(h * 91.7 + 0.31);
			vec3 sunDir = normalize(vec3(cos(h * 6.2832) * 0.8, sin(h * 6.2832) * 0.8, 0.35 + 0.6 * h2));
			float al = dot(envRot * R, sunDir);
			float fl = smoothstep(0.985, 0.999, al);
			vec3 hue = 0.75 + 0.25 * cos(6.2832 * (h2 + vec3(0.0, 0.33, 0.67)));
			color += hue * fl * 0.9;
		}
		color = min(color, vec3(2.2)); // soft cap: no hard white points
		if ((pc.misc.z & 4) != 0) {
			// pickup burst: brighten and fade (premultiplied)
			float a = clamp(pc.mat.z, 0.0, 1.0);
			outColor = vec4(color * 1.6 * a * frame.params.x, a);
			return;
		}
		outColor = vec4(color * frame.params.x, 1.0);
		return;
	}

	vec3 albedo;
	float rough, metal, emissive = 0.0, aoTex = 1.0;
	// Wood extras (kind 0 only).
	const bool bezel = (pc.misc.z & 2) != 0;
	float amp = (kind == 0 && !bezel && kRelief) ? pc.albedo.w : 0.0;
	float finishW = (kind == 0 && !bezel && kFinish) ? pc.mat.w : 0.0;
	// Rustic wood: open grain, matte, hand-worn (strength 0..1).
	const float rustic = (kind == 0 && (pc.misc.z & 32) != 0) ? clamp(pc.albedo.x, 0.0, 1.0) : 0.0;
	amp *= 1.0 + 0.6 * rustic;
	finishW *= 1.0 - rustic;
	vec3 Tg = vec3(1.0, 0.0, 0.0), Bg = vec3(0.0, 1.0, 0.0), Ngeo = N;
	float coherence = 0.0, hRel = 0.5, selfShadow = 1.0, ntLen = 1.0;
	if (kind == 0) {
		if (dot(N, V) < 0.0) N = -N; // double-sided faces seen from behind
		Ngeo = N;
		vec2 uv = vUv0;
		vec2 dx = dFdx(uv), dy = dFdy(uv);
		vec3 T = vTan.xyz - N * dot(N, vTan.xyz);
		bool haveT = dot(T, T) > 1e-12;
		T = haveT ? normalize(T) : vec3(1.0, 0.0, 0.0);
		vec3 B = cross(N, T) * vTan.w;
		vec4 rel = vec4(0.5, 1.0, 0.5, 0.0);
		if (amp > 0.0 && haveT) {
			// Fade: grazing angles (POM breaks down) and minification (relief
			// finer than a pixel: about 4+ texels per pixel at 1024 px per UV).
			vec3 vts = vec3(dot(V, T), dot(V, B), dot(V, N));
			float texPerPx = max(length(dx), length(dy)) * 1024.0;
			float fade = smoothstep(0.08, 0.3, vts.z) * (1.0 - smoothstep(2.0, 6.0, texPerPx));
			// Bevels: the box UVs jump at every bevel, so relief there shows as
			// blobs. Fade to flat away from the axis-aligned faces (docs/assets.md).
			vec3 an = abs(Ngeo);
			fade *= pow(max(an.x, max(an.y, an.z)), 24.0);
			if (fade > 0.0) {
				float hHit;
				vec2 off = parallaxUv(uv, vts, amp * fade, dx, dy, hHit);
				uv += off;
				if (kSelfShadow) {
					vec3 lts = vec3(dot(frame.keyDir.xyz, T), dot(frame.keyDir.xyz, B), dot(frame.keyDir.xyz, N));
					selfShadow = mix(1.0, reliefShadow(uv, hHit, lts, amp * fade, dx, dy), fade);
				}
			}
		}
		if (kind == 0 && !bezel && (kRelief || kAniso)) rel = textureGrad(reliefTex, uv, dx, dy);
		hRel = rel.r;
		albedo = textureGrad(albedoTex, uv, dx, dy).rgb;
		if (kNoOrm) {
			rough = pc.mat.x;
			metal = pc.mat.y;
		} else {
			vec3 orm = textureGrad(ormTex, uv, dx, dy).rgb;
			aoTex = orm.r;
			rough = orm.g;
			metal = orm.b;
		}
		vec3 nt = kNoNormalMap ? vec3(0.0, 0.0, 1.0) : textureGrad(normalTex, uv, dx, dy).xyz * 2.0 - 1.0;
		ntLen = length(nt);
		if (!kNoNormalMap && haveT) {
			N = normalize(T * nt.x + B * nt.y + N * max(nt.z, 0.05));
		}
		if (kAniso && pc.albedo.w > 0.0) {
			// Grain direction in the tangent plane; pores (low height) rougher.
			vec2 g = rel.gb * 2.0 - 1.0;
			coherence = 0.35 * rel.a; // the anisotropy k (the ORM already makes pores rougher)
			vec3 gt = dot(g, g) > 1e-4 ? normalize(T * g.x + B * g.y) : T;
			Tg = normalize(gt - N * dot(N, gt));
			Bg = cross(N, Tg);
		} else if (kAniso && (pc.misc.z & 8) != 0 && haveT) {
			// Brushed brass frame: brushed along U.
			coherence = 0.5;
			Tg = normalize(T - N * dot(N, T));
			Bg = cross(N, Tg);
		}
		if (rustic > 0.0) {
			float lum = dot(albedo, vec3(0.2126, 0.7152, 0.0722));
			albedo = mix(albedo, lum * vec3(1.10, 0.98, 0.84), 0.30 * rustic);
			rough = mix(rough, 1.0 - (1.0 - rough) * 0.45, rustic);
			coherence *= 1.0 - 0.5 * rustic;
		}
		if (kSpecAA) {
			// Toksvig from the filtered normal's shortening, plus the screen-space
			// normal variance (Tokuyoshi-Kaplanyan): widen roughness, not alias.
			float a = rough * rough;
			float tok = (ntLen < 0.999 && ntLen > 0.0) ? (1.0 - ntLen) / max(ntLen, 1e-3) : 0.0;
			vec3 du = dFdx(N), dv = dFdy(N);
			float kernel = min(2.0 * 0.25 * (dot(du, du) + dot(dv, dv)), 0.18);
			rough = sqrt(sqrt(clamp(a * a + kernel + tok * 0.5, 0.0, 1.0)));
		}
	} else if (kind == 1) {
		// Chrome ball: roughness from ball_scuff.png (equirect over the ball's own
		// unrotated sphere, so the scuffs roll with it). Gradients from whichever
		// u parametrisation has no seam here.
		vec3 d = normalize(vLocal);
		float u1 = atan(d.y, d.x) * (0.5 / PI) + 0.5;
		float u2 = fract(u1 + 0.5) - 0.5;
		float v = acos(clamp(d.z, -1.0, 1.0)) / PI;
		vec2 dx1 = vec2(dFdx(u1), dFdx(v)), dy1 = vec2(dFdy(u1), dFdy(v));
		vec2 dx2 = vec2(dFdx(u2), dFdx(v)), dy2 = vec2(dFdy(u2), dFdy(v));
		bool use2 = abs(dx2.x) + abs(dy2.x) < abs(dx1.x) + abs(dy1.x);
		float s = textureGrad(scuffTex, vec2(u1, v), use2 ? dx2 : dx1, use2 ? dy2 : dy1).r;
		rough = s;
		albedo = vec3(0.96, 0.955, 0.94) * (1.0 - 0.25 * smoothstep(0.08, 0.35, s));
		metal = 1.0;
	} else {
		albedo = pc.albedo.rgb;
		rough = pc.mat.x;
		metal = pc.mat.y;
		emissive = pc.mat.z;
	}
	rough = clamp(rough, 0.045, 1.0);

	float NoV = clamp(dot(N, V), 1e-4, 1.0);
	vec3 F0 = mix(vec3(0.04), albedo, metal);
	vec3 diffColor = albedo * (1.0 - metal);
	vec3 R = reflect(-V, N);
	vec2 ab = envBrdfApprox(rough, NoV);

	// ---- specular IBL (room frame); the ball also sees the maze around it.
	vec3 spec = textureLod(envCube, envRot * R, rough * frame.params.y).rgb * frame.params.z;
	if (kind == 1 && frame.ballCube.x > 0.5) {
		vec4 dyn = textureLod(ballCubeTex, R, rough * frame.ballCube.y);
		float w = dyn.a * (1.0 - smoothstep(0.08, 0.6, rough) * 0.65);
		spec = mix(spec, dyn.rgb, clamp(w, 0.0, 1.0));
	}
	vec3 specAmbient = spec * (F0 * ab.x + ab.y);
	// Rustic: less sheen, and softer highlights on the bevels (off-axis normals).
	float rusticSpec = 1.0;
	if (rustic > 0.0) {
		vec3 an = abs(Ngeo);
		float edge = 1.0 - pow(max(an.x, max(an.y, an.z)), 8.0);
		rusticSpec = (1.0 - 0.6 * rustic) * (1.0 - 0.5 * rustic * edge);
		specAmbient *= 1.0 - 0.5 * rustic;
	}

	// ---- grounding from the live ball (it is not in the bake)
	float ballAo = (kind != 1 && !kNoBallShadow) ? 1.0 - 0.85 * sphOcclusion(vWorld, N, frame.ball) : 1.0;
	vec3 L = frame.keyDir.xyz;
	float NoL = dot(N, L);
	float shadow = (kind == 1 || kNoBallShadow) ? 1.0 : sphSoftShadow(vWorld, L, frame.ball, 2.0);

	vec3 color;
	if (kind == 0 && lightmapped) {
		vec3 baked = decodeRgbm(texture(lightmapTex, vUv1));
		// X-ray: lift the lower level's baked light a little while the deck is faded.
		if (kXray == 1) baked *= 1.0 + frame.xray.z * frame.xray.x;
		// The key light is roughly half the baked light where it reaches: take
		// that share out under the ball's shadow.
		float keyShare = 0.55 * clamp(NoL, 0.0, 1.0);
		// ORM occlusion multiplies the ambient and the lightmap, never direct light.
		vec3 diffuse = diffColor * baked * aoTex * (1.0 - keyShare * (1.0 - shadow)) * ballAo;
		color = diffuse + specAmbient * aoTex * ballAo;
		if (!kNoKeySpec && NoL > 0.0) {
			color += woodKeySpec(N, V, L, NoV, rough, F0, Tg, Bg, coherence) * frame.keyColor.rgb * shadow * selfShadow *
			         (((pc.misc.z & 16) != 0) ? kWoodSpec : 1.0) * rusticSpec;
		}
		// Relief self-shadow also darkens the baked key share.
		color *= mix(1.0, selfShadow, keyShare);
	} else {
		float ao = ballAo * aoTex;
		if (kind == 0) {
			ao *= mix(frame.depthAO.z, 1.0, smoothstep(frame.depthAO.x, frame.depthAO.y, vWorld.z));
		}
		color = (diffColor * shIrradiance(envRot * N) * frame.params.z + specAmbient) * ao;
		if (NoL > 0.0) {
			vec3 F;
			vec3 s = kNoKeySpec ? vec3(0.0) : keySpecular(N, V, L, NoV, rough, F0, F);
			if (kNoKeySpec) F = F0;
			if (kind == 0 && !kNoKeySpec) s = woodKeySpec(N, V, L, NoV, rough, F0, Tg, Bg, coherence);
			if ((pc.misc.z & 16) != 0) s *= kWoodSpec * rusticSpec;
			vec3 direct = diffColor * (1.0 - F) / PI * NoL + s;
			color += direct * frame.keyColor.rgb * shadow * selfShadow;
		}
	}

	// Oil finish over the wood (docs/assets.md "Finish"): dielectric F0 0.04,
	// roughness 0.30, its normal halfway between the geometric and the mapped
	// normal (the oil only partly levels the pores), times (0.6 + 0.4 occlusion)
	// so the pores stay matte; the base is attenuated by weight x F_coat.
	if (finishW > 0.0) {
		vec3 Nc = normalize(mix(Ngeo, N, 0.5));
		float NoVc = clamp(dot(Nc, V), 1e-4, 1.0);
		float Fc = (0.04 + 0.96 * pow(1.0 - NoVc, 5.0)) * finishW;
		const float cr = 0.30;
		float poreMask = 0.6 + 0.4 * aoTex;
		vec3 Rc = reflect(-V, Nc);
		vec3 coatEnv = textureLod(envCube, envRot * Rc, cr * frame.params.y).rgb * frame.params.z;
		vec3 coat = coatEnv * Fc * ballAo;
		float NoLc = dot(Nc, L);
		if (NoLc > 0.0 && !kNoKeySpec) {
			vec3 Fk;
			coat += keySpecular(Nc, V, L, NoVc, cr, vec3(0.04), Fk) * finishW * frame.keyColor.rgb * shadow;
		}
		color = color * (1.0 - Fc) + coat * poreMask;
	}

	if (kind == 0) color += crystalAndExitLight(albedo, Ngeo);
	color += albedo * emissive;
	if (kXray == 2) {
		// Faded upper wood: ~22 % on the deck top, more on wall tops, ~70 % on the
		// vertical faces (hole rims, deck edges, wall sides) so the outlines stay.
		vec3 zAxis = normalize(mat3(pc.model)[2]);
		float side = 1.0 - abs(dot(normalize(vNrm), zAxis));
		float a = mix(0.22, 0.36, step(frame.xray.y + 0.0049, vLocal.z)); // above the deck top: wall tops
		a = mix(a, 0.72, smoothstep(0.3, 0.8, side));
		a = mix(1.0, a, frame.xray.x);
		outColor = vec4(color * frame.params.x * a, a);
		return;
	}
	outColor = vec4(color * frame.params.x, 1.0);
}
