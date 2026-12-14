#version 450
// SPDX-License-Identifier: Apache-2.0
//
// Upscaling tone map (render scale < 1): each full-size eye tile samples its
// own scaled HDR tile (coordinates clamped inside it, so no neighbour tile
// bleeds across the seam), bilinear or Catmull-Rom (5 bilinear taps, the
// corner taps dropped), then the same Khronos PBR Neutral as tonemap.frag.
#extension GL_GOOGLE_include_directive : require
#include "tonemap_common.glsl"

layout(set = 0, binding = 0) uniform sampler2D hdrTex;
layout(push_constant) uniform Up {
	vec4 tile;   // full tile w, h; scaled tile w, h (texels)
	vec4 invSrc; // 1 / scaled target w, h; filter (0 bilinear, 1 Catmull-Rom)
} up;
layout(constant_id = 0) const bool kEncodeSrgb = false;
layout(location = 0) out vec4 outColor;

vec2 lo, hi; // this tile's texel-centre bounds in the scaled target (texels)

vec3 tap(vec2 texel)
{
	return textureLod(hdrTex, clamp(texel, lo, hi) * up.invSrc.xy, 0.0).rgb;
}

vec3 catmullRom(vec2 p)
{
	vec2 c = floor(p - 0.5) + 0.5;
	vec2 f = p - c;
	vec2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
	vec2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
	vec2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
	vec2 w3 = f * f * (-0.5 + 0.5 * f);
	vec2 w12 = w1 + w2;
	vec2 t12 = c + w2 / w12;
	vec2 t0 = c - 1.0;
	vec2 t3 = c + 2.0;
	vec3 r = tap(vec2(t12.x, t0.y)) * (w12.x * w0.y);
	r += tap(vec2(t0.x, t12.y)) * (w0.x * w12.y);
	r += tap(t12) * (w12.x * w12.y);
	r += tap(vec2(t3.x, t12.y)) * (w3.x * w12.y);
	r += tap(vec2(t12.x, t3.y)) * (w12.x * w3.y);
	float wsum = w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y;
	return r / wsum;
}

void main()
{
	vec2 frag = gl_FragCoord.xy;
	vec2 cell = floor(frag / up.tile.xy);       // which eye tile
	vec2 local = frag - cell * up.tile.xy;      // position inside it (pixels)
	vec2 base = cell * up.tile.zw;
	lo = base + 0.5;
	hi = base + up.tile.zw - 0.5;
	vec2 p = base + local * (up.tile.zw / up.tile.xy);
	vec3 hdr = up.invSrc.z > 0.5 ? catmullRom(p) : tap(p);
	vec3 c = pbrNeutral(max(hdr, vec3(0.0)));
	c = clamp(c, 0.0, 1.0);
	if (kEncodeSrgb) c = encodeSrgb(c);
	outColor = vec4(c, 1.0);
}
