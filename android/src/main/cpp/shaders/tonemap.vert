#version 450
// SPDX-License-Identifier: Apache-2.0
// Full-screen triangle over the render area (viewport set by the caller).
void main()
{
	vec2 uv = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
	gl_Position = vec4(uv * 2.0 - 1.0, 0.0, 1.0);
}
