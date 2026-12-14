// SPDX-License-Identifier: Apache-2.0
//
// APK asset access. The APK carries the repo-root levels/ and assets/ trees with
// the same layout (staged by android/build.gradle), e.g. "levels/first_drop.json",
// "assets/env/studio.hdr". Every file is optional.
#pragma once

#include <string>
#include <vector>

struct AAssetManager;

void assets_init(AAssetManager *mgr);
// True and fills `out` if the asset exists.
bool asset_read(const char *path, std::vector<unsigned char> &out);
bool asset_read_text(const char *path, std::string &out);
