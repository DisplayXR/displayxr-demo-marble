// SPDX-License-Identifier: Apache-2.0
//
// Minimal vector / matrix helpers. Column-major 4x4 (m[col*4 + row]) so a Mat4
// lands in GLSL mat4 layout without transposition.
#pragma once

#include <cmath>

namespace mx {

struct V3 { float x = 0, y = 0, z = 0; };
inline V3 v3(float x, float y, float z) { return V3{x, y, z}; }
inline V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline V3 operator*(V3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
inline V3 operator*(float s, V3 a) { return {a.x * s, a.y * s, a.z * s}; }
inline V3 mul(V3 a, V3 b) { return {a.x * b.x, a.y * b.y, a.z * b.z}; }
inline float dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline V3 cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
inline float length(V3 a) { return std::sqrt(dot(a, a)); }
inline V3 normalize(V3 a) { float l = length(a); return l > 1e-20f ? a * (1.0f / l) : V3{0, 0, 1}; }

struct M3 { float c[3][3]; };  // c[col][row]
inline V3 mul(const M3 &m, V3 v)
{
	return {m.c[0][0] * v.x + m.c[1][0] * v.y + m.c[2][0] * v.z,
	        m.c[0][1] * v.x + m.c[1][1] * v.y + m.c[2][1] * v.z,
	        m.c[0][2] * v.x + m.c[1][2] * v.y + m.c[2][2] * v.z};
}
inline M3 mul(const M3 &a, const M3 &b)
{
	M3 r{};
	for (int col = 0; col < 3; ++col)
		for (int row = 0; row < 3; ++row) {
			float s = 0;
			for (int k = 0; k < 3; ++k) s += a.c[k][row] * b.c[col][k];
			r.c[col][row] = s;
		}
	return r;
}
inline M3 transpose(const M3 &a)
{
	M3 r{};
	for (int i = 0; i < 3; ++i)
		for (int j = 0; j < 3; ++j) r.c[i][j] = a.c[j][i];
	return r;
}
inline M3 m3_identity() { M3 r{}; r.c[0][0] = r.c[1][1] = r.c[2][2] = 1; return r; }
inline M3 m3_from_cols(V3 a, V3 b, V3 c)
{
	M3 r{};
	r.c[0][0] = a.x; r.c[0][1] = a.y; r.c[0][2] = a.z;
	r.c[1][0] = b.x; r.c[1][1] = b.y; r.c[1][2] = b.z;
	r.c[2][0] = c.x; r.c[2][1] = c.y; r.c[2][2] = c.z;
	return r;
}
// Rotation matrix of a unit quaternion (x, y, z, w).
inline M3 m3_from_quat(float x, float y, float z, float w)
{
	const float xx = x * x, yy = y * y, zz = z * z;
	const float xy = x * y, xz = x * z, yz = y * z;
	const float wx = w * x, wy = w * y, wz = w * z;
	return m3_from_cols({1 - 2 * (yy + zz), 2 * (xy + wz), 2 * (xz - wy)},
	                    {2 * (xy - wz), 1 - 2 * (xx + zz), 2 * (yz + wx)},
	                    {2 * (xz + wy), 2 * (yz - wx), 1 - 2 * (xx + yy)});
}

struct M4 { float m[16]; };
inline M4 m4_identity() { M4 r{}; r.m[0] = r.m[5] = r.m[10] = r.m[15] = 1; return r; }
inline M4 mul(const M4 &a, const M4 &b)
{
	M4 r{};
	for (int col = 0; col < 4; ++col)
		for (int row = 0; row < 4; ++row) {
			float s = 0;
			for (int k = 0; k < 4; ++k) s += a.m[k * 4 + row] * b.m[col * 4 + k];
			r.m[col * 4 + row] = s;
		}
	return r;
}
inline M4 m4_from_m3_t(const M3 &r, V3 t, float scale = 1.0f)
{
	M4 o = m4_identity();
	for (int col = 0; col < 3; ++col)
		for (int row = 0; row < 3; ++row) o.m[col * 4 + row] = r.c[col][row] * scale;
	o.m[12] = t.x; o.m[13] = t.y; o.m[14] = t.z;
	return o;
}
inline M4 m4_scale(float s) { M4 o = m4_identity(); o.m[0] = o.m[5] = o.m[10] = s; return o; }

}  // namespace mx
