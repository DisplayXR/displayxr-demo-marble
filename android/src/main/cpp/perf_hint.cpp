// SPDX-License-Identifier: Apache-2.0
#include "perf_hint.h"

#include <android/log.h>
#include <dlfcn.h>
#include <unistd.h>

#define LOG_TAG "marble"
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)

namespace perf_hint {
namespace {

struct Manager;
struct Session;
struct WorkDuration;

struct Api
{
	bool resolved = false;
	Manager *(*get_manager)() = nullptr;
	Session *(*create)(Manager *, const int32_t *, size_t, int64_t) = nullptr;
	int (*update_target)(Session *, int64_t) = nullptr;
	int (*report_actual)(Session *, int64_t) = nullptr;
	void (*close)(Session *) = nullptr;
	int64_t (*preferred_rate)(Manager *) = nullptr;
	// API 35: CPU + GPU durations.
	WorkDuration *(*wd_create)() = nullptr;
	void (*wd_release)(WorkDuration *) = nullptr;
	void (*wd_start)(WorkDuration *, int64_t) = nullptr;
	void (*wd_total)(WorkDuration *, int64_t) = nullptr;
	void (*wd_cpu)(WorkDuration *, int64_t) = nullptr;
	void (*wd_gpu)(WorkDuration *, int64_t) = nullptr;
	int (*report2)(Session *, WorkDuration *) = nullptr;
} g_api;

Session *g_session = nullptr;
WorkDuration *g_wd = nullptr;
int64_t g_target = 0;
unsigned g_report_errors = 0;

template <typename T>
void
sym(void *lib, T &fn, const char *name)
{
	fn = reinterpret_cast<T>(dlsym(lib, name));
}

void
resolve()
{
	if (g_api.resolved) return;
	g_api.resolved = true;
	void *lib = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
	if (!lib) return;
	sym(lib, g_api.get_manager, "APerformanceHint_getManager");
	sym(lib, g_api.create, "APerformanceHint_createSession");
	sym(lib, g_api.update_target, "APerformanceHint_updateTargetWorkDuration");
	sym(lib, g_api.report_actual, "APerformanceHint_reportActualWorkDuration");
	sym(lib, g_api.close, "APerformanceHint_closeSession");
	sym(lib, g_api.preferred_rate, "APerformanceHint_getPreferredUpdateRateNanos");
	sym(lib, g_api.wd_create, "AWorkDuration_create");
	sym(lib, g_api.wd_release, "AWorkDuration_release");
	sym(lib, g_api.wd_start, "AWorkDuration_setWorkPeriodStartTimestampNanos");
	sym(lib, g_api.wd_total, "AWorkDuration_setActualTotalDurationNanos");
	sym(lib, g_api.wd_cpu, "AWorkDuration_setActualCpuDurationNanos");
	sym(lib, g_api.wd_gpu, "AWorkDuration_setActualGpuDurationNanos");
	sym(lib, g_api.report2, "APerformanceHint_reportActualWorkDuration2");
}

} // namespace

bool
start(int64_t target_ns)
{
	resolve();
	if (!g_api.get_manager || !g_api.create || !g_api.update_target || !g_api.report_actual || !g_api.close) {
		LOGW("ADPF: APerformanceHint not in this platform (API < 33); no hint session");
		return false;
	}
	Manager *m = g_api.get_manager();
	if (!m) {
		LOGW("ADPF: no PerformanceHintManager; no hint session");
		return false;
	}
	const int32_t tid = (int32_t)gettid();
	g_session = g_api.create(m, &tid, 1, target_ns);
	if (!g_session) {
		const long long rate = g_api.preferred_rate ? (long long)g_api.preferred_rate(m) : -2;
		LOGW("ADPF: createSession failed (render tid %d, target %.2f ms, preferred rate %lld ns: -1 = the Power HAL "
		     "has no hint sessions); no hint session",
		     tid, target_ns / 1e6, rate);
		return false;
	}
	g_target = target_ns;
	const bool gpu = g_api.wd_create && g_api.wd_release && g_api.wd_start && g_api.wd_total && g_api.wd_cpu &&
	                 g_api.wd_gpu && g_api.report2;
	if (gpu) g_wd = g_api.wd_create();
	LOGW("ADPF: hint session created (render tid %d, target %.2f ms, %s)", tid, target_ns / 1e6,
	     g_wd ? "CPU + GPU work durations (API 35)" : "CPU work duration only");
	return true;
}

void
set_target(int64_t target_ns)
{
	if (!g_session || target_ns <= 0 || target_ns == g_target) return;
	if (g_api.update_target(g_session, target_ns) == 0) g_target = target_ns;
}

void
report(int64_t start_ns, int64_t cpu_ns, int64_t gpu_ns)
{
	if (!g_session || cpu_ns <= 0) return;
	int r;
	if (g_wd) {
		g_api.wd_start(g_wd, start_ns);
		g_api.wd_cpu(g_wd, cpu_ns);
		g_api.wd_gpu(g_wd, gpu_ns > 0 ? gpu_ns : 0);
		g_api.wd_total(g_wd, gpu_ns > cpu_ns ? gpu_ns : cpu_ns);
		r = g_api.report2(g_session, g_wd);
	} else {
		r = g_api.report_actual(g_session, cpu_ns);
	}
	if (r != 0 && g_report_errors++ == 0) LOGW("ADPF: report failed (%d); further failures not logged", r);
}

void
stop()
{
	if (g_wd) g_api.wd_release(g_wd);
	g_wd = nullptr;
	if (g_session) g_api.close(g_session);
	g_session = nullptr;
}

bool
active()
{
	return g_session != nullptr;
}

} // namespace perf_hint
