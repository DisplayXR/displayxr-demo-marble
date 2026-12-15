// SPDX-License-Identifier: Apache-2.0
//
// Windows stand-in for the subset of the NDK's <aaudio/AAudio.h> that
// android/src/main/cpp/audio.cpp uses, so the procedural synth runs unchanged.
// The stream is a shared-mode, event-driven WASAPI render client on the
// default output device (windows/aaudio_wasapi.cpp). Only output, float,
// stereo, data + error callbacks.
#pragma once

#include <cstdint>

typedef int32_t aaudio_result_t;
typedef int32_t aaudio_data_callback_result_t;
typedef int32_t aaudio_direction_t;
typedef int32_t aaudio_performance_mode_t;
typedef int32_t aaudio_sharing_mode_t;
typedef int32_t aaudio_format_t;
typedef int32_t aaudio_usage_t;
typedef int32_t aaudio_content_type_t;

enum : int32_t
{
	AAUDIO_OK = 0,
	AAUDIO_ERROR_BASE = -900,
	AAUDIO_ERROR_DISCONNECTED = -899,
	AAUDIO_ERROR_INTERNAL = -896,
	AAUDIO_ERROR_UNAVAILABLE = -889,
};
enum : int32_t { AAUDIO_CALLBACK_RESULT_CONTINUE = 0, AAUDIO_CALLBACK_RESULT_STOP = 1 };
enum : int32_t { AAUDIO_DIRECTION_OUTPUT = 0, AAUDIO_DIRECTION_INPUT = 1 };
enum : int32_t { AAUDIO_PERFORMANCE_MODE_NONE = 10, AAUDIO_PERFORMANCE_MODE_POWER_SAVING = 11, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY = 12 };
enum : int32_t { AAUDIO_SHARING_MODE_EXCLUSIVE = 0, AAUDIO_SHARING_MODE_SHARED = 1 };
enum : int32_t { AAUDIO_FORMAT_PCM_I16 = 1, AAUDIO_FORMAT_PCM_FLOAT = 2 };
enum : int32_t { AAUDIO_USAGE_MEDIA = 1, AAUDIO_USAGE_GAME = 14 };
enum : int32_t { AAUDIO_CONTENT_TYPE_MUSIC = 2, AAUDIO_CONTENT_TYPE_SONIFICATION = 4 };

struct AAudioStream;
struct AAudioStreamBuilder;

typedef aaudio_data_callback_result_t (*AAudioStream_dataCallback)(AAudioStream *stream, void *userData,
                                                                    void *audioData, int32_t numFrames);
typedef void (*AAudioStream_errorCallback)(AAudioStream *stream, void *userData, aaudio_result_t error);

aaudio_result_t AAudio_createStreamBuilder(AAudioStreamBuilder **builder);
void AAudioStreamBuilder_setDirection(AAudioStreamBuilder *b, aaudio_direction_t d);
void AAudioStreamBuilder_setPerformanceMode(AAudioStreamBuilder *b, aaudio_performance_mode_t m);
void AAudioStreamBuilder_setSharingMode(AAudioStreamBuilder *b, aaudio_sharing_mode_t m);
void AAudioStreamBuilder_setFormat(AAudioStreamBuilder *b, aaudio_format_t f);
void AAudioStreamBuilder_setChannelCount(AAudioStreamBuilder *b, int32_t n);
void AAudioStreamBuilder_setUsage(AAudioStreamBuilder *b, aaudio_usage_t u);
void AAudioStreamBuilder_setContentType(AAudioStreamBuilder *b, aaudio_content_type_t c);
void AAudioStreamBuilder_setDataCallback(AAudioStreamBuilder *b, AAudioStream_dataCallback cb, void *user);
void AAudioStreamBuilder_setErrorCallback(AAudioStreamBuilder *b, AAudioStream_errorCallback cb, void *user);
aaudio_result_t AAudioStreamBuilder_openStream(AAudioStreamBuilder *b, AAudioStream **stream);
aaudio_result_t AAudioStreamBuilder_delete(AAudioStreamBuilder *b);

aaudio_result_t AAudioStream_requestStart(AAudioStream *s);
aaudio_result_t AAudioStream_requestStop(AAudioStream *s);
aaudio_result_t AAudioStream_close(AAudioStream *s);
int32_t AAudioStream_getSampleRate(AAudioStream *s);
int32_t AAudioStream_getChannelCount(AAudioStream *s);
int32_t AAudioStream_getFramesPerBurst(AAudioStream *s);
aaudio_performance_mode_t AAudioStream_getPerformanceMode(AAudioStream *s);
const char *AAudio_convertResultToText(aaudio_result_t r);
