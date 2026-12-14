#version 450
// SPDX-License-Identifier: Apache-2.0
//
// Tone-map subpass: reads the resolved HDR colour of the same pixel (input
// attachment, stays on tile) and applies Khronos PBR Neutral at the fixed
// exposure already baked into the scene pass. The swapchain is _SRGB, so the
// attachment encodes on write; kEncodeSrgb covers a UNORM-only runtime.

layout(input_attachment_index = 0, set = 0, binding = 0) uniform subpassInput hdrColor;
layout(constant_id = 0) const bool kEncodeSrgb = false;
layout(location = 0) out vec4 outColor;

#extension GL_GOOGLE_include_directive : require
#include "tonemap_common.glsl"

void main()
{
	vec3 c = pbrNeutral(max(subpassLoad(hdrColor).rgb, vec3(0.0)));
	c = clamp(c, 0.0, 1.0);
	if (kEncodeSrgb) c = encodeSrgb(c);
	outColor = vec4(c, 1.0);
}
