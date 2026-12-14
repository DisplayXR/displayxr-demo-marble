// SPDX-License-Identifier: Apache-2.0
//
// NDK sensors on their own looper thread: gravity and game rotation vector at
// 200 Hz, the raw accelerometer and TYPE_LINEAR_ACCELERATION at the fastest rate
// the device offers (HIGH_SAMPLING_RATE_SENSORS). All in the Android DEVICE frame
// (natural orientation: +x right, +y up, +z out of the screen). The render thread
// reads the latest slow values without waiting (latest()) and drains EVERY motion
// sample in order with its own timestamp (drain_motion()), so a 20-60 ms jolt is
// fed to the sim whole. remap_to_contract() turns device-frame vectors into the
// game's screen-aligned contract frame for the current display rotation.
#pragma once

#include "math3d.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <thread>

struct SensorSnapshot
{
	// Raw Android values, device frame.
	mx::V3 gravity_up{0, 0, 9.81f}; // TYPE_GRAVITY: points AWAY from the ground (flat = +z)
	mx::V3 linear_accel{0, 0, 0};    // TYPE_LINEAR_ACCELERATION: device acceleration, no gravity
	float quat[4] = {0, 0, 0, 1};    // TYPE_GAME_ROTATION_VECTOR as x, y, z, w (device -> world)
	bool have_gravity = false;
	bool have_linear = false;
	bool have_rotation = false;
	uint64_t gravity_count = 0, linear_count = 0, rotation_count = 0, accel_count = 0;
	int64_t gravity_ts_ns = 0;
};

// One motion sample (device frame, m/s^2, no gravity). kind 0: raw accelerometer
// minus the latest TYPE_GRAVITY estimate (no fusion filter, so no lag); kind 1:
// TYPE_LINEAR_ACCELERATION (the platform's fused estimate).
struct MotionSample
{
	int64_t ts_ns = 0; // sensor timestamp (CLOCK_BOOTTIME)
	mx::V3 accel{0, 0, 0};
	uint8_t kind = 0;
};

class SensorThread
{
public:
	// jolt_log: log both motion streams around every jolt (> 3 m/s^2) plus each
	// stream's peak and timing, to compare them. Set before start().
	void set_jolt_log(bool on) { jolt_log_ = on; }
	// Every motion sample since the last call, oldest first (SPSC ring; the
	// oldest are dropped if the reader falls more than ~1 s behind).
	size_t drain_motion(MotionSample *out, size_t max);
	bool start();   // false when there is no gravity source at all
	void stop();
	SensorSnapshot latest() const;
	const char *gravity_source() const { return gravity_source_; }

private:
	void run();
	std::thread thread_;
	std::atomic<bool> running_{false};
	mutable std::mutex mu_;
	SensorSnapshot snap_;
	const char *gravity_source_ = "none";
	bool use_accel_lowpass_ = false;
	bool jolt_log_ = false;
	static constexpr uint32_t kRing = 1024;
	MotionSample ring_[kRing];
	std::atomic<uint32_t> head_{0}, tail_{0};
	void push_motion(const MotionSample &m);
};

// Android device frame -> contract frame (screen-aligned for the CURRENT display
// rotation; rotation = Surface.ROTATION_0/90/180/270 as 0..3). z is unchanged.
mx::V3 remap_to_contract(mx::V3 d, int rotation);
// The inverse: contract frame -> device frame, as a matrix (columns = images of
// the contract axes in device coordinates).
mx::M3 contract_to_device(int rotation);
