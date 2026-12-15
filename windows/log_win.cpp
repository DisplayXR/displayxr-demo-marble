// SPDX-License-Identifier: Apache-2.0
//
// __android_log_print for Windows (see compat/android/log.h): one timestamped
// line per call to %LOCALAPPDATA%\DXRMarble\marble.log (truncated at start),
// stdout and OutputDebugString. Thread-safe.

#include <android/log.h>

#include <windows.h>

#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <string>

namespace {
std::mutex g_mu;
FILE *g_file = nullptr;
bool g_opened = false;
std::chrono::steady_clock::time_point g_t0;

void
open_locked()
{
	if (g_opened) return;
	g_opened = true;
	g_t0 = std::chrono::steady_clock::now();
	char dir[MAX_PATH] = {};
	DWORD n = GetEnvironmentVariableA("LOCALAPPDATA", dir, MAX_PATH);
	std::string path;
	if (n > 0 && n < MAX_PATH) {
		path = std::string(dir) + "\\DXRMarble";
		CreateDirectoryA(path.c_str(), nullptr);
		path += "\\marble.log";
	} else {
		path = "marble.log";
	}
	g_file = std::fopen(path.c_str(), "w");
}
} // namespace

extern "C" int
__android_log_print(int prio, const char *tag, const char *fmt, ...)
{
	char msg[2048];
	va_list ap;
	va_start(ap, fmt);
	std::vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);
	const char lv = prio >= ANDROID_LOG_ERROR ? 'E' : prio == ANDROID_LOG_WARN ? 'W' : prio == ANDROID_LOG_INFO ? 'I' : 'D';
	std::lock_guard<std::mutex> lk(g_mu);
	open_locked();
	const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_t0).count();
	char line[2200];
	std::snprintf(line, sizeof(line), "%9.3f %c %s: %s\n", t, lv, tag ? tag : "", msg);
	if (g_file) {
		std::fputs(line, g_file);
		std::fflush(g_file);
	}
	std::fputs(line, stdout);
	OutputDebugStringA(line);
	return 0;
}
