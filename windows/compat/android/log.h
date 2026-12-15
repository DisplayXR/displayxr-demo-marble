// SPDX-License-Identifier: Apache-2.0
//
// Windows stand-in for the NDK's <android/log.h>, so the shared renderer
// sources under android/src/main/cpp compile unchanged. Lines go to
// %LOCALAPPDATA%\DXRMarble\marble.log (and stdout / OutputDebugString);
// implemented in windows/log_win.cpp.
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

enum android_LogPriority
{
	ANDROID_LOG_UNKNOWN = 0,
	ANDROID_LOG_DEFAULT,
	ANDROID_LOG_VERBOSE,
	ANDROID_LOG_DEBUG,
	ANDROID_LOG_INFO,
	ANDROID_LOG_WARN,
	ANDROID_LOG_ERROR,
	ANDROID_LOG_FATAL,
	ANDROID_LOG_SILENT,
};

int __android_log_print(int prio, const char *tag, const char *fmt, ...);

#ifdef __cplusplus
}
#endif
