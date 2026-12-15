// SPDX-License-Identifier: Apache-2.0
//
// assets.h on Windows: the same relative paths as in the APK ("levels/...",
// "assets/..."), read from the directory of the executable (the build copies
// levels/ and assets/ there), else from the repo root this was built from.

#include "assets.h"

#include <windows.h>

#include <cstdio>

namespace {
std::string g_roots[2];

bool
read_file(const std::string &path, std::vector<unsigned char> &out)
{
	FILE *f = std::fopen(path.c_str(), "rb");
	if (!f) return false;
	std::fseek(f, 0, SEEK_END);
	const long len = std::ftell(f);
	std::fseek(f, 0, SEEK_SET);
	out.resize(len > 0 ? (size_t)len : 0);
	const size_t got = len > 0 ? std::fread(out.data(), 1, (size_t)len, f) : 0;
	std::fclose(f);
	return got == out.size();
}
} // namespace

void
assets_init(AAssetManager *)
{
	char exe[MAX_PATH] = {};
	const DWORD n = GetModuleFileNameA(nullptr, exe, MAX_PATH);
	std::string dir(exe, n);
	const size_t slash = dir.find_last_of("\\/");
	g_roots[0] = slash == std::string::npos ? std::string(".") : dir.substr(0, slash);
#ifdef MARBLE_DEV_ROOT
	g_roots[1] = MARBLE_DEV_ROOT;
#endif
}

bool
asset_read(const char *path, std::vector<unsigned char> &out)
{
	for (const std::string &root : g_roots) {
		if (root.empty()) continue;
		if (read_file(root + "/" + path, out)) return true;
	}
	return false;
}

bool
asset_read_text(const char *path, std::string &out)
{
	std::vector<unsigned char> buf;
	if (!asset_read(path, buf)) return false;
	out.assign(buf.begin(), buf.end());
	return true;
}
