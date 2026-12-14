// SPDX-License-Identifier: Apache-2.0
// Android performance-hint (ADPF) session for the render thread, resolved with
// dlsym so it builds at minSdk 29 and no-ops where the platform has no hint
// sessions (the same pattern as the runtime's android_perf_hint.c).
#pragma once

#include <cstdint>

namespace perf_hint {

// Creates the session for the calling thread. target_ns: the frame period.
// Logs the outcome once. Safe to call when unsupported (returns false).
bool start(int64_t target_ns);
// Updates the target when the predicted display period changes.
void set_target(int64_t target_ns);
// Reports one frame: wall-clock start, CPU work, and the GPU work if known (< 0 =
// unknown). Uses the API 35 AWorkDuration path when present, else CPU only.
void report(int64_t start_ns, int64_t cpu_ns, int64_t gpu_ns);
void stop();
bool active();

} // namespace perf_hint
