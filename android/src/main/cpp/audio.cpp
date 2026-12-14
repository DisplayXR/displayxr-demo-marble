// SPDX-License-Identifier: Apache-2.0

#include "audio.h"

#include <aaudio/AAudio.h>
#include <android/log.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <thread>

#define LOG_TAG "marble"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)

namespace {

constexpr float kPi = 3.14159265358979f;
constexpr float kMaster = 0.55f;

// ─── game thread -> callback ──────────────────────────────────────────────
struct ImpactMsg
{
	int kind;
	float strength, pan;
};
constexpr uint32_t kRing = 64;
ImpactMsg g_ring[kRing];
std::atomic<uint32_t> g_ring_head{0}, g_ring_tail{0}; // head: producer, tail: consumer

std::atomic<float> g_roll_speed{0}, g_roll_pan{0};
std::atomic<int> g_roll_surface{0};
std::atomic<float> g_tone_gain{0}, g_tone_pan{0};
float g_tone_gain_s = 0, g_tone_pan_s = 0;
double g_tone_ph[3] = {0, 0, 0}, g_swell_ph = 0;

// ─── stream ───────────────────────────────────────────────────────────────
std::mutex g_stream_mutex;
AAudioStream *g_stream = nullptr;
std::atomic<bool> g_wanted{false};
std::atomic<int> g_rate{48000};
std::atomic<long> g_callbacks{0};

// ─── synth state (callback thread only) ───────────────────────────────────
uint32_t g_rng = 0x12345678u;
inline float
noise()
{
	g_rng ^= g_rng << 13;
	g_rng ^= g_rng >> 17;
	g_rng ^= g_rng << 5;
	return (float)(int32_t)g_rng * (1.0f / 2147483648.0f);
}

// Two-pole resonator (damped sinusoid) driven by an initial impulse.
struct Mode
{
	float c = 0, r = 0, y1 = 0, y2 = 0;
};
struct Voice
{
	bool active = false;
	int nmodes = 0;
	Mode m[5];
	float gl = 0, gr = 0;
	float noise_amp = 0, noise_decay = 0, noise_lp = 0, noise_lp_a = 0;
	float delay = 0; // samples before it starts (chime arpeggio)
	int quiet = 0;
};
constexpr int kVoices = 16;
Voice g_voices[kVoices];
int g_next_voice = 0;

// Rolling noise: state-variable filter + a low rumble, smoothed controls.
float g_svf_lp = 0, g_svf_bp = 0, g_rumble = 0;
float g_roll_gain_s = 0, g_roll_fc_s = 400, g_roll_q_s = 1, g_roll_pan_s = 0, g_roll_rumble_s = 0;

void
pan_gains(float pan, float &l, float &r)
{
	pan = pan < -1 ? -1 : (pan > 1 ? 1 : pan);
	const float a = (pan + 1.0f) * 0.25f * kPi;
	l = std::cos(a);
	r = std::sin(a);
}

void
start_voice(const float *freq, const float *tau, const float *amp, int n, float gain, float pan, float noise_amp,
            float noise_tau, float noise_cut, float delay_s)
{
	const float fs = (float)g_rate.load();
	Voice &v = g_voices[g_next_voice];
	g_next_voice = (g_next_voice + 1) % kVoices;
	v = Voice{};
	v.active = true;
	float l, r;
	pan_gains(pan, l, r);
	v.gl = l * gain;
	v.gr = r * gain;
	const float detune = 1.0f + 0.03f * noise();
	for (int i = 0; i < n && i < 5; ++i) {
		const float f = freq[i] * detune;
		if (f <= 0 || f >= fs * 0.45f) continue;
		Mode &m = v.m[v.nmodes++];
		const float w = 2 * kPi * f / fs;
		m.r = std::exp(-1.0f / (tau[i] * fs));
		m.c = 2 * m.r * std::cos(w);
		// Impulse response y[n] = A r^n sin(w (n+1)) / sin(w) ~ amplitude A.
		m.y1 = amp[i] * std::sin(w);
		m.y2 = 0;
	}
	v.noise_amp = noise_amp;
	v.noise_decay = noise_tau > 0 ? std::exp(-1.0f / (noise_tau * fs)) : 0;
	v.noise_lp_a = 1.0f - std::exp(-2 * kPi * noise_cut / fs);
	v.delay = delay_s * fs;
}

void
trigger(const ImpactMsg &msg)
{
	const float s = msg.strength < 0 ? 0 : (msg.strength > 1 ? 1 : msg.strength);
	const float g = std::pow(s, 0.8f);
	switch ((AudioImpact)msg.kind) {
	case AudioImpact::Wood: {
		const float f[3] = {210, 560, 1180}, t[3] = {0.045f, 0.030f, 0.020f}, a[3] = {1.0f, 0.6f, 0.35f};
		start_voice(f, t, a, 3, 0.55f * g, msg.pan, 0.6f * g, 0.004f, 2500, 0);
		break;
	}
	case AudioImpact::Brass: {
		const float f[4] = {870, 1450, 3720, 6150}, t[4] = {0.30f, 0.25f, 0.18f, 0.12f}, a[4] = {0.4f, 0.6f, 0.5f, 0.3f};
		start_voice(f, t, a, 4, 0.35f * g, msg.pan, 0.3f * g, 0.002f, 6000, 0);
		break;
	}
	case AudioImpact::Land: {
		const float f[3] = {95, 240, 610}, t[3] = {0.12f, 0.08f, 0.05f}, a[3] = {1.0f, 0.55f, 0.3f};
		start_voice(f, t, a, 3, 0.9f * g, msg.pan, 0.9f * g, 0.02f, 600, 0);
		break;
	}
	case AudioImpact::Glass: {
		const float f[2] = {4200, 6900}, t[2] = {0.035f, 0.025f}, a[2] = {0.5f, 0.3f};
		start_voice(f, t, a, 2, 0.35f * g, msg.pan, 0.15f * g, 0.0015f, 8000, 0);
		break;
	}
	case AudioImpact::Chime: {
		const float f[4] = {1318.5f, 1975.5f, 2637.0f, 3951.0f}, t[4] = {0.9f, 0.7f, 0.5f, 0.3f},
		            a[4] = {0.5f, 0.35f, 0.25f, 0.12f};
		start_voice(f, t, a, 4, 0.30f, msg.pan, 0, 0, 1000, 0);
		break;
	}
	case AudioImpact::Lift: {
		// spring thunk: low body + a slightly detuned brass "boing" that rings
		const float f[4] = {120, 260, 523, 1046}, t[4] = {0.10f, 0.12f, 0.35f, 0.20f}, a[4] = {1.0f, 0.6f, 0.35f, 0.15f};
		start_voice(f, t, a, 4, 0.85f, msg.pan, 0.7f, 0.012f, 900, 0);
		// rising whoosh: short noise grains with a climbing cutoff
		for (int i = 0; i < 7; ++i) {
			const float u = i / 6.0f;
			start_voice(nullptr, nullptr, nullptr, 0, 1.0f, msg.pan, 0.22f * (1.0f - 0.5f * u), 0.035f,
			            700.0f + 5200.0f * u * u, 0.03f + 0.035f * i);
		}
		break;
	}
	case AudioImpact::LiftLand: {
		const float f[3] = {760, 1530, 2290}, t[3] = {0.06f, 0.04f, 0.025f}, a[3] = {0.8f, 0.35f, 0.15f};
		start_voice(f, t, a, 3, 0.5f, msg.pan, 0.25f, 0.003f, 3000, 0);
		break;
	}
	case AudioImpact::Win: {
		const float notes[4] = {523.25f, 659.25f, 783.99f, 1046.5f};
		for (int i = 0; i < 4; ++i) {
			const float f[3] = {notes[i], notes[i] * 2.0f, notes[i] * 3.0f}, t[3] = {0.8f, 0.5f, 0.3f},
			            a[3] = {0.5f, 0.2f, 0.08f};
			start_voice(f, t, a, 3, 0.28f, msg.pan, 0, 0, 1000, 0.11f * i);
		}
		break;
	}
	}
}

aaudio_data_callback_result_t
data_cb(AAudioStream *, void *, void *audio, int32_t frames)
{
	g_callbacks.fetch_add(1, std::memory_order_relaxed);
	float *out = (float *)audio;
	const float fs = (float)g_rate.load(std::memory_order_relaxed);

	// Drain impacts.
	uint32_t tail = g_ring_tail.load(std::memory_order_relaxed);
	const uint32_t head = g_ring_head.load(std::memory_order_acquire);
	while (tail != head) {
		trigger(g_ring[tail % kRing]);
		tail++;
	}
	g_ring_tail.store(tail, std::memory_order_release);

	// Rolling controls (targets), smoothed per sample.
	const float speed = g_roll_speed.load(std::memory_order_relaxed);
	const int surface = g_roll_surface.load(std::memory_order_relaxed);
	const float pan_t = g_roll_pan.load(std::memory_order_relaxed);
	float gain_t = 0, fc_t = 400, q_t = 1, rumble_t = 0;
	if (surface != 0 && speed > 0.002f) {
		float x = speed / 0.25f;
		x = x > 1.5f ? 1.5f : x;
		const float level = std::pow(x, 1.3f);
		if (surface == 1) { // wood: dark, woody, with a low rumble
			gain_t = 0.20f * level;
			fc_t = 220 + 1400 * speed / 0.25f;
			q_t = 0.9f;
			rumble_t = 0.9f * level;
		} else { // brass: brighter, ringier hiss
			gain_t = 0.12f * level;
			fc_t = 1100 + 4200 * speed / 0.25f;
			q_t = 3.0f;
			rumble_t = 0.25f * level;
		}
	}
	const float sm = 1.0f - std::exp(-1.0f / (0.02f * fs)); // 20 ms control smoothing
	const float rumble_a = 1.0f - std::exp(-2 * kPi * 110.0f / fs);

	const float tone_t = g_tone_gain.load(std::memory_order_relaxed);
	const float tone_pan_t = g_tone_pan.load(std::memory_order_relaxed);
	const float tone_sm = 1.0f - std::exp(-1.0f / (0.25f * fs)); // 250 ms: swells, never clicks
	// A low, slightly beating brass-bowl tone: 110 Hz + 2.76x and 5.4x partials,
	// with a slow 0.35 Hz swell.
	const double tone_f[3] = {110.0, 110.0 * 2.76 + 0.6, 110.0 * 5.40};
	const float tone_a[3] = {1.0f, 0.42f, 0.16f};
	for (int32_t i = 0; i < frames; ++i) {
		g_tone_gain_s += (tone_t - g_tone_gain_s) * tone_sm;
		g_tone_pan_s += (tone_pan_t - g_tone_pan_s) * tone_sm;
		g_roll_gain_s += (gain_t - g_roll_gain_s) * sm;
		g_roll_fc_s += (fc_t - g_roll_fc_s) * sm;
		g_roll_q_s += (q_t - g_roll_q_s) * sm;
		g_roll_pan_s += (pan_t - g_roll_pan_s) * sm;
		g_roll_rumble_s += (rumble_t - g_roll_rumble_s) * sm;

		float L = 0, R = 0;
		if (g_roll_gain_s > 1e-5f || g_roll_rumble_s > 1e-5f) {
			const float n = noise();
			float fc = g_roll_fc_s > fs * 0.4f ? fs * 0.4f : g_roll_fc_s;
			const float f = 2.0f * std::sin(kPi * fc / fs);
			const float q = 1.0f / g_roll_q_s;
			const float hp = n - g_svf_lp - q * g_svf_bp;
			g_svf_bp += f * hp;
			g_svf_lp += f * g_svf_bp;
			g_rumble += (n - g_rumble) * rumble_a;
			const float sig = g_svf_bp * g_roll_gain_s + g_rumble * 0.35f * g_roll_rumble_s * g_roll_gain_s * 4.0f;
			float pl, pr;
			pan_gains(g_roll_pan_s, pl, pr);
			L += sig * pl;
			R += sig * pr;
		}

		if (g_tone_gain_s > 1e-5f) {
			float s = 0;
			for (int k = 0; k < 3; ++k) {
				g_tone_ph[k] += tone_f[k] / fs;
				if (g_tone_ph[k] > 1.0) g_tone_ph[k] -= 1.0;
				s += tone_a[k] * (float)std::sin(2.0 * kPi * g_tone_ph[k]);
			}
			g_swell_ph += 0.35 / fs;
			if (g_swell_ph > 1.0) g_swell_ph -= 1.0;
			const float swell = 0.8f + 0.2f * (float)std::sin(2.0 * kPi * g_swell_ph);
			float pl, pr;
			pan_gains(g_tone_pan_s, pl, pr);
			const float v = s * 0.05f * g_tone_gain_s * swell;
			L += v * pl;
			R += v * pr;
		}
		for (Voice &v : g_voices) {
			if (!v.active) continue;
			if (v.delay > 0) {
				v.delay -= 1;
				continue;
			}
			float s = 0;
			for (int k = 0; k < v.nmodes; ++k) {
				Mode &m = v.m[k];
				const float y = m.c * m.y1 - m.r * m.r * m.y2;
				m.y2 = m.y1;
				m.y1 = y;
				s += y;
			}
			if (v.noise_amp > 1e-5f) {
				v.noise_lp += (noise() * v.noise_amp - v.noise_lp) * v.noise_lp_a;
				s += v.noise_lp;
				v.noise_amp *= v.noise_decay;
			}
			L += s * v.gl;
			R += s * v.gr;
			if (std::fabs(s) < 1e-4f) {
				if (++v.quiet > 2048) v.active = false;
			} else {
				v.quiet = 0;
			}
		}
		out[2 * i + 0] = std::tanh(L * kMaster);
		out[2 * i + 1] = std::tanh(R * kMaster);
	}
	return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

bool open_stream_locked();

void
error_cb(AAudioStream *, void *, aaudio_result_t err)
{
	LOGW("audio: stream error %d (%s); reopening", (int)err, AAudio_convertResultToText(err));
	// The stream must not be closed from this callback: do it on a thread.
	std::thread([]() {
		std::lock_guard<std::mutex> lk(g_stream_mutex);
		if (g_stream != nullptr) {
			AAudioStream_close(g_stream);
			g_stream = nullptr;
		}
		if (g_wanted.load()) open_stream_locked();
	}).detach();
}

bool
open_stream_locked()
{
	AAudioStreamBuilder *b = nullptr;
	if (AAudio_createStreamBuilder(&b) != AAUDIO_OK) return false;
	AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_OUTPUT);
	AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
	AAudioStreamBuilder_setSharingMode(b, AAUDIO_SHARING_MODE_SHARED);
	AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_FLOAT);
	AAudioStreamBuilder_setChannelCount(b, 2);
	AAudioStreamBuilder_setUsage(b, AAUDIO_USAGE_GAME);
	AAudioStreamBuilder_setContentType(b, AAUDIO_CONTENT_TYPE_SONIFICATION);
	AAudioStreamBuilder_setDataCallback(b, data_cb, nullptr);
	AAudioStreamBuilder_setErrorCallback(b, error_cb, nullptr);
	aaudio_result_t r = AAudioStreamBuilder_openStream(b, &g_stream);
	AAudioStreamBuilder_delete(b);
	if (r != AAUDIO_OK || g_stream == nullptr) {
		LOGW("audio: openStream failed %d (%s); no audio", (int)r, AAudio_convertResultToText(r));
		g_stream = nullptr;
		return false;
	}
	g_rate.store(AAudioStream_getSampleRate(g_stream));
	r = AAudioStream_requestStart(g_stream);
	LOGI("audio: AAudio stream %d Hz, %d ch, burst %d frames, perf mode %d, start %s", AAudioStream_getSampleRate(g_stream),
	     AAudioStream_getChannelCount(g_stream), AAudioStream_getFramesPerBurst(g_stream),
	     (int)AAudioStream_getPerformanceMode(g_stream), r == AAUDIO_OK ? "ok" : AAudio_convertResultToText(r));
	return r == AAUDIO_OK;
}

} // namespace

bool
audio_start()
{
	std::lock_guard<std::mutex> lk(g_stream_mutex);
	g_wanted.store(true);
	if (g_stream != nullptr) return true;
	return open_stream_locked();
}

void
audio_stop()
{
	std::lock_guard<std::mutex> lk(g_stream_mutex);
	g_wanted.store(false);
	if (g_stream != nullptr) {
		AAudioStream_requestStop(g_stream);
		AAudioStream_close(g_stream);
		g_stream = nullptr;
		LOGI("audio: stream closed");
	}
}

void
audio_set_roll(float speed_mps, AudioSurface surface, float pan)
{
	g_roll_speed.store(speed_mps, std::memory_order_relaxed);
	g_roll_surface.store((int)surface, std::memory_order_relaxed);
	g_roll_pan.store(pan, std::memory_order_relaxed);
}

void
audio_set_exit_tone(float gain, float pan)
{
	g_tone_gain.store(gain < 0 ? 0 : (gain > 1 ? 1 : gain), std::memory_order_relaxed);
	g_tone_pan.store(pan, std::memory_order_relaxed);
}

void
audio_impact(AudioImpact kind, float strength, float pan)
{
	const uint32_t head = g_ring_head.load(std::memory_order_relaxed);
	const uint32_t tail = g_ring_tail.load(std::memory_order_acquire);
	if (head - tail >= kRing) return; // full: drop
	g_ring[head % kRing] = ImpactMsg{(int)kind, strength, pan};
	g_ring_head.store(head + 1, std::memory_order_release);
}

int
audio_sample_rate()
{
	return g_rate.load();
}

long
audio_callbacks()
{
	return g_callbacks.load();
}
