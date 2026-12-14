// SPDX-License-Identifier: Apache-2.0

#include "sensors.h"

#include <android/log.h>
#include <android/looper.h>
#include <android/sensor.h>
#include <cmath>
#include <pthread.h>

#define LOG_TAG "marble"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)

namespace {

constexpr int32_t kPeriodUs = 5000;   // 200 Hz: gravity, game rotation
constexpr int32_t kFastPeriodUs = 1250; // ask for 800 Hz (clamped to minDelay): accelerometer, linear accel
constexpr int kLooperIdent = 7;

// TYPE_GAME_ROTATION_VECTOR is 15; the NDK names it ASENSOR_TYPE_GAME_ROTATION_VECTOR.
constexpr int kTypeGravity = ASENSOR_TYPE_GRAVITY;
constexpr int kTypeLinear = ASENSOR_TYPE_LINEAR_ACCELERATION;
constexpr int kTypeGameRot = ASENSOR_TYPE_GAME_ROTATION_VECTOR;
constexpr int kTypeAccel = ASENSOR_TYPE_ACCELEROMETER;

ASensorManager *
get_sensor_manager()
{
	// ASensorManager_getInstanceForPackage (API 26) avoids the deprecated
	// global instance.
	return ASensorManager_getInstanceForPackage("com.displayxr.demo.marble");
}

} // namespace

bool
SensorThread::start()
{
	if (running_.exchange(true)) {
		return true;
	}
	thread_ = std::thread([this] { run(); });
	return true;
}

void
SensorThread::stop()
{
	if (!running_.exchange(false)) {
		return;
	}
	if (thread_.joinable()) {
		thread_.join();
	}
}

void
SensorThread::push_motion(const MotionSample &m)
{
	const uint32_t h = head_.load(std::memory_order_relaxed);
	ring_[h % kRing] = m;
	head_.store(h + 1, std::memory_order_release);
	// Reader more than a ring behind: drop its oldest (it only happens while the
	// render thread is not running, e.g. paused).
	uint32_t t = tail_.load(std::memory_order_acquire);
	while (h + 1 - t > kRing - 1 && !tail_.compare_exchange_weak(t, h + 2 - kRing)) {
	}
}

size_t
SensorThread::drain_motion(MotionSample *out, size_t max)
{
	size_t n = 0;
	uint32_t t = tail_.load(std::memory_order_acquire);
	const uint32_t h = head_.load(std::memory_order_acquire);
	while (t != h && n < max) {
		out[n++] = ring_[t % kRing];
		++t;
	}
	tail_.store(t, std::memory_order_release);
	return n;
}

SensorSnapshot
SensorThread::latest() const
{
	std::lock_guard<std::mutex> lk(mu_);
	return snap_;
}

void
SensorThread::run()
{
	pthread_setname_np(pthread_self(), "marble-sensors");
	ASensorManager *mgr = get_sensor_manager();
	if (mgr == nullptr) {
		LOGW("sensors: no ASensorManager");
		return;
	}
	ALooper *looper = ALooper_prepare(ALOOPER_PREPARE_ALLOW_NON_CALLBACKS);
	ASensorEventQueue *queue = ASensorManager_createEventQueue(mgr, looper, kLooperIdent, nullptr, nullptr);
	if (queue == nullptr) {
		LOGW("sensors: createEventQueue failed");
		return;
	}

	const ASensor *grav = ASensorManager_getDefaultSensor(mgr, kTypeGravity);
	const ASensor *lin = ASensorManager_getDefaultSensor(mgr, kTypeLinear);
	const ASensor *rot = ASensorManager_getDefaultSensor(mgr, kTypeGameRot);
	// The raw accelerometer always: the lag-free jolt source (minus gravity), and
	// the gravity fallback (low-passed) when there is no fused gravity.
	const ASensor *acc = ASensorManager_getDefaultSensor(mgr, kTypeAccel);
	use_accel_lowpass_ = grav == nullptr && acc != nullptr;
	gravity_source_ = grav ? "TYPE_GRAVITY" : (acc ? "TYPE_ACCELEROMETER (low-passed)" : "none");

	auto reg = [&](const ASensor *s, const char *name, int32_t want_us) {
		if (s == nullptr) {
			LOGW("sensors: %s not available", name);
			return;
		}
		int min_delay = ASensor_getMinDelay(s);
		int period = want_us < min_delay ? min_delay : want_us;
		int rc = ASensorEventQueue_registerSensor(queue, s, period, 0);
		LOGI("sensors: %s '%s' (%s) period=%d us minDelay=%d us -> %d", name, ASensor_getName(s),
		     ASensor_getVendor(s), period, min_delay, rc);
	};
	reg(grav, "gravity", kPeriodUs);
	reg(acc, "accelerometer", kFastPeriodUs);
	reg(lin, "linear_acceleration", kFastPeriodUs);
	reg(rot, "game_rotation_vector", kPeriodUs);

	ASensorEvent ev[32];
	mx::V3 acc_lp{0, 0, 9.81f};
	bool acc_init = false;
	// Jolt log state (jolt_log_ only).
	constexpr float kJoltThreshold = 3.0f; // m/s^2
	constexpr int64_t kJoltWindowNs = 250'000'000;
	int64_t jolt_start = 0;
	float peak_raw = 0, peak_fused = 0;
	int64_t peak_raw_ts = 0, peak_fused_ts = 0, first_raw_ts = 0, first_fused_ts = 0;
	uint32_t jolt_n = 0;
	auto jolt_sample = [&](int64_t ts, float mag, bool raw) {
		if (!jolt_log_) return;
		if (jolt_start == 0) {
			if (mag < kJoltThreshold) return;
			jolt_start = ts;
			peak_raw = peak_fused = 0;
			peak_raw_ts = peak_fused_ts = first_raw_ts = first_fused_ts = 0;
			jolt_n++;
		}
		const double t_ms = (ts - jolt_start) / 1e6;
		if (raw) {
			if (mag > peak_raw) { peak_raw = mag; peak_raw_ts = ts; }
			if (first_raw_ts == 0 && mag >= kJoltThreshold) first_raw_ts = ts;
		} else {
			if (mag > peak_fused) { peak_fused = mag; peak_fused_ts = ts; }
			if (first_fused_ts == 0 && mag >= kJoltThreshold) first_fused_ts = ts;
		}
		LOGI("jolt %u: %+7.2f ms %s |a| %.2f m/s2", jolt_n, t_ms, raw ? "raw-g  " : "linear ", mag);
		if (ts - jolt_start > kJoltWindowNs) {
			auto rel = [&](int64_t t) { return t ? (t - jolt_start) / 1e6 : -1.0; };
			LOGI("jolt %u summary: raw accel-gravity peak %.2f m/s2 at %+.1f ms (crossed %.0f at %+.1f ms); "
			     "TYPE_LINEAR_ACCELERATION peak %.2f at %+.1f ms (crossed at %+.1f ms); fused lags raw by %.1f ms at the "
			     "peak",
			     jolt_n, peak_raw, rel(peak_raw_ts), kJoltThreshold, rel(first_raw_ts), peak_fused, rel(peak_fused_ts),
			     rel(first_fused_ts), (peak_fused_ts && peak_raw_ts) ? (peak_fused_ts - peak_raw_ts) / 1e6 : 0.0);
			jolt_start = 0;
		}
	};
	while (running_.load(std::memory_order_relaxed)) {
		int ident = ALooper_pollOnce(100, nullptr, nullptr, nullptr);
		if (ident != kLooperIdent) {
			continue;
		}
		ssize_t n;
		while ((n = ASensorEventQueue_getEvents(queue, ev, 32)) > 0) {
			std::lock_guard<std::mutex> lk(mu_);
			for (ssize_t i = 0; i < n; ++i) {
				const ASensorEvent &e = ev[i];
				switch (e.type) {
				case kTypeGravity:
					snap_.gravity_up = {e.data[0], e.data[1], e.data[2]};
					snap_.have_gravity = true;
					snap_.gravity_count++;
					snap_.gravity_ts_ns = e.timestamp;
					break;
				case kTypeAccel: {
					mx::V3 a{e.data[0], e.data[1], e.data[2]};
					if (use_accel_lowpass_) {
						acc_lp = acc_init ? acc_lp + (a - acc_lp) * 0.08f : a;
						acc_init = true;
						snap_.gravity_up = acc_lp;
						snap_.have_gravity = true;
						snap_.gravity_count++;
						snap_.gravity_ts_ns = e.timestamp;
					}
					snap_.accel_count++;
					if (snap_.have_gravity) {
						// The accelerometer reads gravity_up at rest: what is left is
						// the device's own acceleration, unfiltered.
						MotionSample m;
						m.ts_ns = e.timestamp;
						m.accel = a - snap_.gravity_up;
						m.kind = 0;
						push_motion(m);
						jolt_sample(e.timestamp, mx::length(m.accel), true);
					}
					break;
				}
				case kTypeLinear: {
					snap_.linear_accel = {e.data[0], e.data[1], e.data[2]};
					snap_.have_linear = true;
					snap_.linear_count++;
					MotionSample m;
					m.ts_ns = e.timestamp;
					m.accel = snap_.linear_accel;
					m.kind = 1;
					push_motion(m);
					jolt_sample(e.timestamp, mx::length(m.accel), false);
					break;
				}
				case kTypeGameRot: {
					float x = e.data[0], y = e.data[1], z = e.data[2];
					// data[3] (w) is optional on old HALs; derive it if absent/zero.
					float w = e.data[3];
					float s = 1.0f - (x * x + y * y + z * z);
					if (!(w > 0.0f || w < 0.0f)) {
						w = s > 0.0f ? std::sqrt(s) : 0.0f;
					}
					snap_.quat[0] = x;
					snap_.quat[1] = y;
					snap_.quat[2] = z;
					snap_.quat[3] = w;
					snap_.have_rotation = true;
					snap_.rotation_count++;
					break;
				}
				default: break;
				}
			}
		}
	}

	if (grav) ASensorEventQueue_disableSensor(queue, grav);
	if (acc) ASensorEventQueue_disableSensor(queue, acc);
	if (lin) ASensorEventQueue_disableSensor(queue, lin);
	if (rot) ASensorEventQueue_disableSensor(queue, rot);
	ASensorManager_destroyEventQueue(mgr, queue);
	LOGI("sensors: thread exit");
}

// Device frame -> screen-aligned frame. Surface.ROTATION_90 means the device is
// turned 90 degrees counter-clockwise from its natural orientation, so the
// device's natural +y points to the screen's -x and its natural +x points to the
// screen's +y.
mx::V3
remap_to_contract(mx::V3 d, int rotation)
{
	switch (rotation & 3) {
	case 1: return {-d.y, d.x, d.z};
	case 2: return {-d.x, -d.y, d.z};
	case 3: return {d.y, -d.x, d.z};
	default: return d;
	}
}

mx::M3
contract_to_device(int rotation)
{
	// Columns: device-frame images of contract +x, +y, +z (the inverse of the
	// remap above).
	switch (rotation & 3) {
	case 1: return mx::m3_from_cols({0, -1, 0}, {1, 0, 0}, {0, 0, 1});
	case 2: return mx::m3_from_cols({-1, 0, 0}, {0, -1, 0}, {0, 0, 1});
	case 3: return mx::m3_from_cols({0, 1, 0}, {-1, 0, 0}, {0, 0, 1});
	default: return mx::m3_identity();
	}
}
