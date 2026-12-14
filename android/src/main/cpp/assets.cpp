// SPDX-License-Identifier: Apache-2.0

#include "assets.h"

#include <android/asset_manager.h>

static AAssetManager *g_mgr = nullptr;

void
assets_init(AAssetManager *mgr)
{
	g_mgr = mgr;
}

bool
asset_read(const char *path, std::vector<unsigned char> &out)
{
	if (g_mgr == nullptr) {
		return false;
	}
	AAsset *a = AAssetManager_open(g_mgr, path, AASSET_MODE_BUFFER);
	if (a == nullptr) {
		return false;
	}
	const off64_t len = AAsset_getLength64(a);
	out.resize((size_t)len);
	const off64_t got = len > 0 ? AAsset_read(a, out.data(), (size_t)len) : 0;
	AAsset_close(a);
	return got == len;
}

bool
asset_read_text(const char *path, std::string &out)
{
	std::vector<unsigned char> buf;
	if (!asset_read(path, buf)) {
		return false;
	}
	out.assign(buf.begin(), buf.end());
	return true;
}
