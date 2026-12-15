// SPDX-License-Identifier: Apache-2.0
//
// The AAudio subset of compat/aaudio/AAudio.h over WASAPI: a shared-mode,
// event-driven render client on the default output device, 32-bit float
// stereo at the device mix rate (the engine converts if the mix format
// differs). A render thread waits on the buffer event and asks the data
// callback for exactly the free part of the buffer. A device loss reports
// AAUDIO_ERROR_DISCONNECTED through the error callback (audio.cpp then reopens
// on its own thread, as on Android).

#include <aaudio/AAudio.h>

#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>

#include <atomic>
#include <thread>

struct AAudioStreamBuilder
{
	AAudioStream_dataCallback data_cb = nullptr;
	void *data_user = nullptr;
	AAudioStream_errorCallback error_cb = nullptr;
	void *error_user = nullptr;
	int32_t channels = 2;
};

struct AAudioStream
{
	AAudioStream_dataCallback data_cb = nullptr;
	void *data_user = nullptr;
	AAudioStream_errorCallback error_cb = nullptr;
	void *error_user = nullptr;
	IMMDevice *device = nullptr;
	IAudioClient *client = nullptr;
	IAudioRenderClient *render = nullptr;
	HANDLE event = nullptr;
	UINT32 buffer_frames = 0;
	int32_t rate = 48000;
	std::thread thread;
	std::atomic<bool> running{false};
};

namespace {

void
release_all(AAudioStream *s)
{
	if (s->render) s->render->Release();
	if (s->client) s->client->Release();
	if (s->device) s->device->Release();
	if (s->event) CloseHandle(s->event);
	s->render = nullptr;
	s->client = nullptr;
	s->device = nullptr;
	s->event = nullptr;
}

void
render_thread(AAudioStream *s)
{
	const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
	bool failed = false;
	while (s->running.load(std::memory_order_acquire)) {
		const DWORD w = WaitForSingleObject(s->event, 200);
		if (!s->running.load(std::memory_order_acquire)) break;
		if (w != WAIT_OBJECT_0) continue;
		UINT32 padding = 0;
		HRESULT hr = s->client->GetCurrentPadding(&padding);
		if (FAILED(hr)) {
			failed = true;
			break;
		}
		const UINT32 frames = s->buffer_frames - padding;
		if (frames == 0) continue;
		BYTE *buf = nullptr;
		hr = s->render->GetBuffer(frames, &buf);
		if (FAILED(hr)) {
			failed = true;
			break;
		}
		const aaudio_data_callback_result_t r = s->data_cb(s, s->data_user, buf, (int32_t)frames);
		s->render->ReleaseBuffer(frames, 0);
		if (r == AAUDIO_CALLBACK_RESULT_STOP) break;
	}
	if (failed && s->error_cb) s->error_cb(s, s->error_user, AAUDIO_ERROR_DISCONNECTED);
	if (SUCCEEDED(co)) CoUninitialize();
}

} // namespace

aaudio_result_t
AAudio_createStreamBuilder(AAudioStreamBuilder **builder)
{
	*builder = new AAudioStreamBuilder;
	return AAUDIO_OK;
}
void AAudioStreamBuilder_setDirection(AAudioStreamBuilder *, aaudio_direction_t) {}
void AAudioStreamBuilder_setPerformanceMode(AAudioStreamBuilder *, aaudio_performance_mode_t) {}
void AAudioStreamBuilder_setSharingMode(AAudioStreamBuilder *, aaudio_sharing_mode_t) {}
void AAudioStreamBuilder_setFormat(AAudioStreamBuilder *, aaudio_format_t) {}
void AAudioStreamBuilder_setChannelCount(AAudioStreamBuilder *b, int32_t n) { b->channels = n; }
void AAudioStreamBuilder_setUsage(AAudioStreamBuilder *, aaudio_usage_t) {}
void AAudioStreamBuilder_setContentType(AAudioStreamBuilder *, aaudio_content_type_t) {}
void
AAudioStreamBuilder_setDataCallback(AAudioStreamBuilder *b, AAudioStream_dataCallback cb, void *user)
{
	b->data_cb = cb;
	b->data_user = user;
}
void
AAudioStreamBuilder_setErrorCallback(AAudioStreamBuilder *b, AAudioStream_errorCallback cb, void *user)
{
	b->error_cb = cb;
	b->error_user = user;
}
aaudio_result_t
AAudioStreamBuilder_delete(AAudioStreamBuilder *b)
{
	delete b;
	return AAUDIO_OK;
}

aaudio_result_t
AAudioStreamBuilder_openStream(AAudioStreamBuilder *b, AAudioStream **out)
{
	*out = nullptr;
	if (b->data_cb == nullptr || b->channels != 2) return AAUDIO_ERROR_INTERNAL;
	// COM may already be initialised on this thread in another model; either is fine.
	const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	AAudioStream *s = new AAudioStream;
	s->data_cb = b->data_cb;
	s->data_user = b->data_user;
	s->error_cb = b->error_cb;
	s->error_user = b->error_user;
	IMMDeviceEnumerator *en = nullptr;
	HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
	                              (void **)&en);
	if (SUCCEEDED(hr)) hr = en->GetDefaultAudioEndpoint(eRender, eConsole, &s->device);
	if (en) en->Release();
	if (SUCCEEDED(hr)) hr = s->device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void **)&s->client);
	WAVEFORMATEX *mix = nullptr;
	if (SUCCEEDED(hr)) hr = s->client->GetMixFormat(&mix);
	if (SUCCEEDED(hr)) {
		s->rate = (int32_t)mix->nSamplesPerSec;
		CoTaskMemFree(mix);
		WAVEFORMATEXTENSIBLE fmt = {};
		fmt.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
		fmt.Format.nChannels = 2;
		fmt.Format.nSamplesPerSec = (DWORD)s->rate;
		fmt.Format.wBitsPerSample = 32;
		fmt.Format.nBlockAlign = 8;
		fmt.Format.nAvgBytesPerSec = fmt.Format.nSamplesPerSec * 8;
		fmt.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
		fmt.Samples.wValidBitsPerSample = 32;
		fmt.dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
		fmt.SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
		const DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
		                    AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
		hr = s->client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 200000 /* 20 ms */, 0, &fmt.Format, nullptr);
	}
	if (SUCCEEDED(hr)) hr = s->client->GetBufferSize(&s->buffer_frames);
	if (SUCCEEDED(hr)) {
		s->event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
		hr = s->event ? s->client->SetEventHandle(s->event) : E_FAIL;
	}
	if (SUCCEEDED(hr)) hr = s->client->GetService(__uuidof(IAudioRenderClient), (void **)&s->render);
	if (SUCCEEDED(co)) CoUninitialize();
	if (FAILED(hr)) {
		release_all(s);
		delete s;
		return AAUDIO_ERROR_UNAVAILABLE;
	}
	*out = s;
	return AAUDIO_OK;
}

aaudio_result_t
AAudioStream_requestStart(AAudioStream *s)
{
	if (s->running.load()) return AAUDIO_OK;
	// Pre-fill with the callback's first output so the start is not a click of silence.
	BYTE *buf = nullptr;
	if (SUCCEEDED(s->render->GetBuffer(s->buffer_frames, &buf))) {
		s->data_cb(s, s->data_user, buf, (int32_t)s->buffer_frames);
		s->render->ReleaseBuffer(s->buffer_frames, 0);
	}
	if (FAILED(s->client->Start())) return AAUDIO_ERROR_INTERNAL;
	s->running.store(true, std::memory_order_release);
	s->thread = std::thread(render_thread, s);
	return AAUDIO_OK;
}

aaudio_result_t
AAudioStream_requestStop(AAudioStream *s)
{
	s->running.store(false, std::memory_order_release);
	if (s->event) SetEvent(s->event);
	if (s->thread.joinable() && s->thread.get_id() != std::this_thread::get_id()) s->thread.join();
	if (s->client) s->client->Stop();
	return AAUDIO_OK;
}

aaudio_result_t
AAudioStream_close(AAudioStream *s)
{
	AAudioStream_requestStop(s);
	if (s->thread.joinable()) s->thread.detach();
	release_all(s);
	delete s;
	return AAUDIO_OK;
}

int32_t AAudioStream_getSampleRate(AAudioStream *s) { return s->rate; }
int32_t AAudioStream_getChannelCount(AAudioStream *) { return 2; }
int32_t AAudioStream_getFramesPerBurst(AAudioStream *s) { return (int32_t)s->buffer_frames; }
aaudio_performance_mode_t AAudioStream_getPerformanceMode(AAudioStream *) { return AAUDIO_PERFORMANCE_MODE_LOW_LATENCY; }

const char *
AAudio_convertResultToText(aaudio_result_t r)
{
	switch (r) {
	case AAUDIO_OK: return "AAUDIO_OK";
	case AAUDIO_ERROR_DISCONNECTED: return "AAUDIO_ERROR_DISCONNECTED (WASAPI device lost)";
	case AAUDIO_ERROR_UNAVAILABLE: return "AAUDIO_ERROR_UNAVAILABLE (no WASAPI output)";
	default: return "AAUDIO_ERROR_INTERNAL";
	}
}
