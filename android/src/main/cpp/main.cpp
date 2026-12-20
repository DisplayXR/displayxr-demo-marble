// SPDX-License-Identifier: Apache-2.0
//
// DXR Marble (Android): OpenXR session + Vulkan renderer + NDK sensors
// around the marble_core simulation.
//
// The OpenXR half follows the runtime's reference handle-class Android app
// (test_apps/handle/cube_handle_vk_android): XR_KHR_vulkan_enable2, the app's
// own ANativeWindow handed over with XR_DXR_android_surface_binding, rendering
// modes from XR_DXR_display_info, one tiled atlas swapchain, and render-ready
// views from XR_DXR_view_rig. What differs:
//  - the rig is FIXED: identity pose (the virtual display plane IS the glass)
//    and virtualDisplayHeight = the physical canvas height, so one scene unit is
//    one metre and the contract frame (docs/CONTRACT.md) is the rig frame;
//  - no drag-orbit, no HUD, no stylus; a double tap recalibrates the tilt, a
//    three-finger tap restarts the level;
//  - portrait: the level is rotated 90 degrees about z so its long axis stays
//    along the panel's long axis (render + gravity input; the sim stays in
//    level coordinates).
// Game flow: ExitReached -> a short pause -> the next level (first_drop,
// second_floor, long_way_down, loop).
//
// Threads: android_main (lifecycle + OpenXR frame loop + rendering + sim),
// marble-sensors (NDK sensor looper, 200 Hz), marble-haptics (Kotlin side),
// the AAudio data callback (procedural synth, audio.cpp).

#include <android/log.h>
#include <android_native_app_glue.h>

#define XR_USE_PLATFORM_ANDROID
#define XR_USE_GRAPHICS_API_VULKAN
#include <vulkan/vulkan.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <openxr/XR_DXR_display_info.h>
#include <openxr/XR_DXR_view_rig.h>
#include <openxr/XR_DXR_android_surface_binding.h>

#include "dxr_view_config.h"
#include <mode_switch.h>
#include <vk_frame_ring.h>

#include <marble/marble.h>

#include "assets.h"
#include "audio.h"
#include "fallback_level.h"
#include "ibl.h"
#include "level_mesh.h"
#include "math3d.h"
#include "renderer.h"
#include "perf_hint.h"
#include "sensors.h"
#include "textures.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <sys/system_properties.h>
#include <cstdio>
#include <cstring>
#include <jni.h>
#include <memory>
#include <string>
#include <thread>
#include <time.h>
#include <unistd.h>
#include <vector>

#define LOG_TAG "marble"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

using namespace mx;

namespace {

// ─── OpenXR / Vulkan state ────────────────────────────────────────────────
constexpr uint32_t kMaxViews = 8;

XrInstance g_instance = XR_NULL_HANDLE;
XrSystemId g_system_id = XR_NULL_SYSTEM_ID;
XrVersion g_required_vk_version = XR_MAKE_VERSION(1, 1, 0);
XrSession g_session = XR_NULL_HANDLE;
XrSessionState g_session_state = XR_SESSION_STATE_UNKNOWN;
bool g_session_running = false;
bool g_adpf = true;          // launch option adpf: performance-hint session for the render thread
bool g_adpf_started = false;
uint32_t g_fif = 3;          // launch option fif: GPU frames in flight (2..4)
bool g_exit_requested = false;
XrSpace g_app_space = XR_NULL_HANDLE;
XrViewConfigurationType g_view_config_type = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;

VkInstance g_vk_instance = VK_NULL_HANDLE;
VkPhysicalDevice g_vk_phys = VK_NULL_HANDLE;
VkDevice g_vk_device = VK_NULL_HANDLE;
VkQueue g_vk_queue = VK_NULL_HANDLE;
uint32_t g_vk_queue_family = UINT32_MAX;
bool g_aniso_enabled = false;

bool g_has_display_info = false;
bool g_has_view_rig = false;
bool g_has_surface_binding = false;
PFN_xrEnumerateDisplayRenderingModesDXR g_pfnEnumModes = nullptr;
PFN_xrRequestDisplayRenderingModeDXR g_pfnRequestMode = nullptr;
PFN_xrSetAndroidSurfaceDXR g_pfnSetAndroidSurface = nullptr;
PFN_xrSetAndroidWindowGeometryDXR g_pfnSetAndroidWindowGeometry = nullptr;

std::atomic<bool> g_runtime_unavailable{false};
std::atomic<int> g_display_rotation{0};
std::atomic<ANativeWindow *> g_app_window{nullptr};

struct RenderingModeInfo
{
	uint32_t view_count = 2, tile_columns = 2, tile_rows = 1;
	float view_scale_x = 0.5f, view_scale_y = 1.0f;
	bool hardware_3d = true, requestable = true;
	char name[64] = "Stereo";
};
RenderingModeInfo g_modes[kMaxViews];
uint32_t g_mode_count = 0;
uint32_t g_mode_view_counts[kMaxViews] = {};
std::atomic<uint32_t> g_current_mode{0};
uint32_t g_max_view_count = 2;
uint32_t g_display_px_w = 0, g_display_px_h = 0;
float g_display_m_w = 0, g_display_m_h = 0;
dxr::ModeSwitch g_mode_switch;
bool g_requested_3d = false;

// Window geometry sampled on the UI thread (MainActivity's Choreographer poll).
struct WindowRectSample
{
	int32_t x = 0, y = 0, w = 0, h = 0, panel_w = 0, panel_h = 0, display_id = 0;
};
std::atomic<uint64_t> g_win_rect_seq{0};
WindowRectSample g_win_rect;

// #1396 mini-window layout hint (XR_DXR_android_surface_binding spec v2).
std::atomic<bool> g_hint_active{false};
std::atomic<int32_t> g_hint_layout_w{0}, g_hint_layout_h{0}, g_hint_buf_w{0}, g_hint_buf_h{0};
ANativeWindow *g_hint_applied_win = nullptr;
int32_t g_hint_applied_w = 0, g_hint_applied_h = 0, g_hint_apply_fails = 0;
constexpr int32_t kHintApplyMaxFails = 30;

struct AtlasSwapchain
{
	XrSwapchain swapchain = XR_NULL_HANDLE;
	uint32_t width = 0, height = 0, image_count = 0;
	XrSwapchainImageVulkanKHR images[8] = {};
};
AtlasSwapchain g_atlas;
VkFormat g_swapchain_format = VK_FORMAT_UNDEFINED;

dxr::VkFrameRing g_ring;
Renderer g_renderer;
bool g_renderer_ready = false;

// ─── game state ───────────────────────────────────────────────────────────
marble::Level g_level;
std::unique_ptr<marble::Sim> g_sim;
// Level order (repo levels/<stem>.json), looping.
const char *const kLevelStems[] = {"first_drop", "second_floor", "long_way_down"};
constexpr int kLevelCount = 3;
int g_level_index = 0;
std::string g_level_stem = "first_drop"; // "" = built-in fallback
bool g_level_dirty = false;              // geometry needs re-upload
std::atomic<bool> g_restart{false};      // three-finger tap
float g_win_timer = -1.0f;               // >= 0 while the win pause runs
constexpr float kWinPauseS = 2.0f;
float g_level_rot = 0;
// Rendering configuration: the shipped defaults, overridden per launch by
// MainActivity intent extras (read_render_options; docs/app.md).
RenderConfig g_cfg;
// Jolt input: 1 = TYPE_LINEAR_ACCELERATION (default, docs/core.md), 0 = raw
// accelerometer minus the TYPE_GRAVITY estimate (no fusion filter). jolt_log logs both around each jolt.
int g_jolt_src = 1;
bool g_jolt_log = false;
int64_t g_sim_clock_ns = 0;      // sensor-clock time the sim has been stepped to
V3 g_motion_now[2] = {};          // latest motion sample per kind (device frame)
std::vector<MotionSample> g_motion_hold; // drained samples newer than the frame's target
// Level built off the render thread: the next level is prefetched on a worker
// during the win pause, then staged without a GPU wait.
struct LoadedLevel
{
	int index = 0;
	std::string stem, source;
	marble::Level level;
	SceneMeshes meshes;
	Rgba8Image lightmap;
	double build_ms = 0;
};
std::unique_ptr<LoadedLevel> g_pending_geometry; // applied, not yet handed to the renderer
std::thread g_prefetch_thread;
std::unique_ptr<LoadedLevel> g_prefetch_result;
std::atomic<bool> g_prefetch_done{false};
bool g_prefetch_ok = false;
// Test hooks (MainActivity intent extras "level", "autowin_s").
int g_start_level = 0;
float g_autowin_s = 0;
float g_autothump_s = 0;                    // test hook "autothump_s": touch mode thumps every N s (adb cannot inject a 2nd finger)
float g_level_time_s = 0;                   // portrait rotation about z (rad), 0 or pi/2
MaterialImages g_material_images;
std::vector<GemDraw> g_gem_draws;
SensorThread g_sensors;
std::atomic<bool> g_recalibrate{false};

// ─── tilt source: IMU (default) or touch (test mode, docs/app.md) ─────────
// Touch: a one-finger drag sets the board tilt (offset from the window centre,
// saturating at kTouchTiltMaxDeg at 40 % of the short side); release springs
// back to level. The board visibly tilts about the screen centre on the glass;
// the core gets world gravity in the tilted board frame. A second finger added
// while the first is down (> 200 ms after it) is a thump. Four-finger tap
// toggles the mode. Never persisted: every cold launch starts in IMU.
enum TiltSrc : int { kTiltImu = 0, kTiltTouch = 1 };
constexpr float kTouchTiltMaxDeg = 12.0f;
constexpr float kTouchFullFrac = 0.40f;     // offset / short side for (nearly) full tilt
constexpr float kTouchSpringW = 40.0f;      // rad/s, critically damped: settles in ~150 ms
float kThumpG = 2.0f, kThumpS = 0.040f;     // launch options thump_g, thump_ms
constexpr int64_t kThumpSecondFingerMs = 200;
std::atomic<int> g_tilt_src_req{kTiltImu};  // set by the toggle (touch thread) or the launch option
int g_tilt_src = kTiltImu;                  // render thread's current mode
// Table mode: real gravity. Flat is level and stays level: none of the core's re-level rules
// run and a double tap does nothing. It is the only IMU mode; the launch option `table 0`
// keeps the old tared behaviour for tests.
std::atomic<bool> g_table_req{false};
int g_table_opt = 1;        // launch option table (test): 0 = old tared behaviour
bool g_table_decided = false;
bool g_table = false;
float g_raw_tilt_deg = 0; // device tilt from flat, for the tracking log

void
apply_table_tuning()
{
	if (!g_sim) return;
	const marble::Tuning d;
	marble::Tuning t = g_sim->tuning();
	t.steady_retare_s = g_table ? 0.0f : d.steady_retare_s;
	t.retare_s = g_table ? 0.0f : d.retare_s;
	t.true_gravity_exit_deg = g_table ? 90.0f : d.true_gravity_exit_deg;
	g_sim->set_tuning(t);
	if (g_table) g_sim->recalibrate(marble::Vec3{0, 0, -9.81f});
}
std::atomic<bool> g_touch_down{false};      // one-finger tilt drag active
std::atomic<float> g_touch_fx{0}, g_touch_fy{0}; // finger offset / short side, x right, y up
std::atomic<int> g_thump_req{0};
float g_tilt_x = 0, g_tilt_y = 0, g_tilt_vx = 0, g_tilt_vy = 0; // tilt vector (rad), downhill direction
int g_thump_seen = 0;
int64_t g_thump_until_ns = 0;               // sim clock
int64_t g_thump_watch_ns = 0;               // sim clock: watch the ball after a thump
float g_thump_z0 = 0, g_thump_zmax = 0;
bool g_thump_left = false;

// ─── see-through upper deck ("x-ray", docs/app.md) ──────────────────────────
// IMU mode: one finger held still (< 12 px) for 350 ms. Touch-tilt mode (one
// finger is the tilt): two fingers put down together (within 200 ms, so not a
// thump) and held still for 350 ms. Fades in/out over 150 ms. Launch option
// xray 1 forces it on (screenshots / tests).
constexpr int64_t kXrayHoldNs = 350'000'000;
constexpr float kXrayMovePx = 12.0f, kXrayFadeS = 0.15f;
std::atomic<bool> g_xray_armed{false};
std::atomic<int64_t> g_xray_t0_ns{0};
bool g_xray_force = false;
float g_xray_lin = 0;   // 0..1 linear ramp (render thread)
bool g_xray_on_logged = false;
float g_last_canvas_m_w = 0, g_last_canvas_m_h = 0; // from XrViewDisplayRawDXR
XrTime g_last_display_time = 0;
float g_time_s = 0;
// Thickness of the bezel margin kept around the interior when fitting the level
// to the canvas (level units).
constexpr float kFitMargin = 0.003f;

// ─── depth placement + frame inset ────────────────────────────────────────
// The level is placed g_depth_mm (level units, mm) in front of the glass: a
// render-only z shift (physics unchanged, no z scaling). Adjusted live by a
// two-finger vertical drag, persisted in the app's internal storage.
constexpr float kDepthMinMm = -5.0f, kDepthMaxMm = 20.0f;
constexpr float kDepthDefaultMm = 6.5f;     // upper deck (z = -0.5 mm) about 6 mm in front
constexpr float kDragMmPerPx = 0.016f;      // 1600 px of drag = 25.6 mm
std::atomic<float> g_depth_mm{kDepthDefaultMm};   // requested (drag)
std::atomic<bool> g_depth_settled{false};         // finger lifted: log + persist
float g_depth_used_mm = kDepthDefaultMm;          // after the inset clamp
std::string g_depth_file;
float g_depth_override_mm = -1000.0f; // launch option depth_mm (not persisted)
// Launch option frame_mm (> 0): the visible brass frame + rim rise this far above the
// upper deck; the lid stays at lid_z as an invisible physics ceiling (no glass, no rim).
float g_frame_mm = 10.0f; // default: the low frame (owner); 0 = the tall frame + glass lid at lid_z
// Crystal render scale (option gem_scale; the physics pickup radius is unchanged).
float g_gem_scale = 1.7f;

// ─── game-side visual effects (exit socket, crystal bursts, lid ripple) ─────
ExitFx g_exit_fx;
struct Arrival
{
	bool active = false;
	float t = 0;
	V3 p0{0, 0, 0};
	float q0[4] = {0, 0, 0, 1};
	float spin = 0;
	bool thunk = false;
} g_arrival;
constexpr float kThunkS = 0.32f;   // ease-in duration until the thunk
V3 g_glint_from{0, 0, 0}, g_glint_to{0, 0, 0};
float g_glint_t = -1;              // 0..1 along the path (< 0: none)
constexpr float kGlintS = 0.7f;
V3 g_ripple_pos{0, 0, 0};
float g_ripple_age = -1;
// Lift pads (docs/app.md "Lift pads").
LiftFx g_lift_fx;
bool g_lift_flying = false;   // launched, waiting for the landing cue
int g_lift_start = -1;        // test hook "lift_start": start the ball on pad N (and after a restart)
float g_lift_pulse_t = 0;

void
build_lift_draws()
{
	g_lift_fx = LiftFx{};
	g_lift_flying = false;
	const float r = g_level.ball_radius(), fz = g_level.floor_z();
	for (const marble::Lift &l : g_level.lifts()) {
		LiftDraw d;
		d.pad = V3{l.pos.x, l.pos.y, fz};
		d.active_r = l.radius;
		d.plate_r = std::max(l.capture_radius, l.radius + 0.0012f); // the core's detent zone
		d.to = V3{l.to.x, l.to.y, l.to_z};
		// Ballistic path of the ball's centre: pad -> to, apex under the lid (core contract).
		const float z0 = fz + r, z1 = l.to_z + r, za = g_level.lid_z() - 2.0f * r - 0.001f;
		const float D = std::max(za - z0, 1e-4f), E = z1 - z0;
		const float B = 4.0f * D - 2.0f * E;
		const float a = 0.5f * (B + std::sqrt(std::max(B * B - 4.0f * E * E, 0.0f)));
		const float b = a + E;
		for (int k = 0; k < kLiftArcPoints; ++k) {
			const float u = k / (float)(kLiftArcPoints - 1);
			d.arc[k] = V3{l.pos.x + (l.to.x - l.pos.x) * u, l.pos.y + (l.to.y - l.pos.y) * u, z0 + b * u - a * u * u};
		}
		g_lift_fx.pads.push_back(d);
		LOGI("lift pad '%s': (%.1f, %.1f) mm, radius %.1f mm, capture ring %.1f mm, lands at (%.1f, %.1f, %.1f) mm", l.id.c_str(),
		     l.pos.x * 1e3f, l.pos.y * 1e3f, l.radius * 1e3f, d.plate_r * 1e3f, l.to.x * 1e3f, l.to.y * 1e3f,
		     l.to_z * 1e3f);
	}
}

// Test hook: put the ball at rest on pad g_lift_start.
void
apply_lift_start()
{
	if (g_lift_start < 0 || !g_sim) return;
	if ((size_t)g_lift_start >= g_level.lifts().size()) {
		LOGW("test hook lift_start %d: level has %zu pads", g_lift_start, g_level.lifts().size());
		return;
	}
	const marble::Lift &l = g_level.lifts()[(size_t)g_lift_start];
	g_sim->set_ball_state({l.pos.x, l.pos.y, g_level.floor_z() + g_level.ball_radius()}, {0, 0, 0});
	LOGW("test hook: ball placed on lift pad %d '%s'", g_lift_start, l.id.c_str());
}
bool g_on_locked_exit = false;
float g_open_target = 0;
float
frame_top_z(const marble::Level &L)
{
	if (g_frame_mm <= 0.0f) return 0.0f;
	float deck = L.floor_z();
	for (const marble::Solid &so : L.solids())
		if (so.kind == marble::SolidKind::Deck) deck = std::max(deck, so.max.z);
	return deck + g_frame_mm * 1e-3f;
}
// Head range the frame must stay inside the screen for (launch options).
float g_head_x_mm = 100.0f, g_head_y_mm = 60.0f, g_view_mm = 350.0f;
// The level's frame outline (level units), from its meshes.
float g_frame_hw = 0.081f, g_frame_hh = 0.040f, g_rim_hw = 0.078f, g_rim_hh = 0.037f, g_deck_top_z = -0.0005f;

// ─── haptics + audio hooks ────────────────────────────────────────────────
JavaVM *g_vm = nullptr;
jobject g_activity = nullptr;
JNIEnv *g_render_env = nullptr;
jmethodID g_on_ball_hit = nullptr;

int64_t
now_ns()
{
	return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
	    .count();
}

// Impulse (N*s) -> 0..1 with a soft knee; ~0.005 N*s is a hard hit (core docs).
float
impulse_strength(float impulse)
{
	float s = impulse / 0.005f;
	return s / (1.0f + s);
}

// Pan in [-1, 1] from a level-frame position, through the portrait rotation:
// scene x over the half canvas width.
float g_pan_half_width = 0.075f; // scene metres, updated per frame
float
pan_of(const marble::Vec3 &p, float scale)
{
	const float c = std::cos(g_level_rot), sn = std::sin(g_level_rot);
	const float x = (c * p.x - sn * p.y) * scale;
	float pan = g_pan_half_width > 0 ? x / g_pan_half_width : 0;
	return pan < -1 ? -1 : (pan > 1 ? 1 : pan);
}
float g_last_scale = 1.0f;

bool
material_is_wood(marble::Material m)
{
	return m == marble::Material::Walnut || m == marble::Material::Oak;
}

void
audio_on_event(const marble::Event &e)
{
	const float pan = pan_of(e.pos, g_last_scale);
	const float st = impulse_strength(e.impulse);
	auto material_impact = [&](int id) {
		if (id >= 0 && (size_t)id < g_level.solids().size()) {
			return material_is_wood(g_level.solids()[(size_t)id].material) ? AudioImpact::Wood : AudioImpact::Brass;
		}
		return AudioImpact::Brass; // implied frame walls and lower floor are brass
	};
	switch (e.type) {
	case marble::EventType::WallHit:
	case marble::EventType::FloorHit:
		if (st > 0.02f) audio_impact(material_impact(e.id), st, pan);
		break;
	case marble::EventType::LidHit: audio_impact(AudioImpact::Glass, std::max(st, 0.15f), pan); break;
	case marble::EventType::Land:
		audio_impact(AudioImpact::Land, std::max(st, 0.3f), pan);
		audio_impact(material_impact(e.id), st * 0.7f, pan);
		break;
	case marble::EventType::GemCollected: audio_impact(AudioImpact::Chime, 1.0f, pan); break;
	case marble::EventType::ExitReached: audio_impact(AudioImpact::Win, 1.0f, pan); break;
	case marble::EventType::LiftLaunch: audio_impact(AudioImpact::Lift, 1.0f, pan); break;
	default: break;
	}
}

// What the ball rolls on (for the rolling timbre), from its contact point.
AudioSurface
rolling_surface()
{
	if (!g_sim || !g_sim->on_surface()) return AudioSurface::None;
	const marble::Vec3 c = g_sim->ball_center();
	const float bottom = c.z - g_level.ball_radius();
	const float tol = 0.0015f;
	if (std::fabs(bottom - g_level.floor_z()) < tol) return AudioSurface::Brass;
	for (const marble::Solid &s : g_level.solids()) {
		if (c.x >= s.min.x && c.x <= s.max.x && c.y >= s.min.y && c.y <= s.max.y && std::fabs(bottom - s.max.z) < tol) {
			return material_is_wood(s.material) ? AudioSurface::Wood : AudioSurface::Brass;
		}
	}
	return AudioSurface::None;
}

// ─── haptics ─────────────────────────────────────────────────────────────
// One pulse per frame at most, the STRONGEST hit of that frame (a frame can hold
// several contacts: a rolling floor tick, then a wall hit; first-come used to win
// and the 30 ms limiter then dropped the wall hit). A stronger hit inside the
// limiter window still fires if it is clearly stronger than the last pulse.
// Mapping re-derived for core's current impulses (ball 3.0 g): a wall hit at a
// normal rolling speed of 0.15 m/s is about 0.0007 N*s, a brisk 0.4 m/s one about
// 0.0018, a 16 mm hop landing about 0.003. Strength = i / (i + i_ref) per type;
// on a motor with no amplitude control (the NP02J) strength becomes DURATION
// (MainActivity: 14 + 30 s ms), so ordinary wall hits give ~22 ms, rolling
// floor ticks are dropped below their own threshold.
enum class HapticType : int { Wall = 0, Floor = 1, Lid = 2, Land = 3, Event = 4, Thunk = 5 };
const char *haptic_name(HapticType t)
{
	switch (t) {
	case HapticType::Wall: return "wall";
	case HapticType::Floor: return "floor";
	case HapticType::Lid: return "lid";
	case HapticType::Land: return "land";
	case HapticType::Thunk: return "thunk";
	default: return "event";
	}
}
float
impulse_to_haptic(float impulse, HapticType t)
{
	float ref = 0.0015f, floor_s = 0.10f;
	switch (t) {
	case HapticType::Wall: ref = 0.0015f; floor_s = 0.12f; break;  // >= ~0.05 m/s hits
	case HapticType::Floor: ref = 0.0020f; floor_s = 0.22f; break; // rolling ticks stay out
	case HapticType::Lid: ref = 0.0015f; floor_s = 0.12f; break;
	case HapticType::Land: ref = 0.0020f; floor_s = 0.0f; break;   // always felt (min below)
	default: ref = 0.0050f; floor_s = 0.04f; break;
	}
	const float s = impulse / (impulse + ref);
	if (s < floor_s) return 0.0f;
	if (t == HapticType::Land) return std::max(s, 0.35f);
	return s;
}
int64_t g_last_haptic_ns = 0;
float g_last_haptic_s = 0;
uint32_t g_haptic_count = 0, g_haptic_logged = 0;
int64_t g_haptic_log_window = 0;
void
haptic_pulse(HapticType t, float s, float impulse)
{
	if (g_on_ball_hit == nullptr || g_render_env == nullptr || s <= 0.0f) return;
	const int64_t now = now_ns();
	if (now - g_last_haptic_ns < 30'000'000 && s < 1.5f * g_last_haptic_s) return;
	g_last_haptic_ns = now;
	g_last_haptic_s = s;
	g_haptic_count++;
	if (now - g_haptic_log_window > 1'000'000'000LL) {
		g_haptic_log_window = now;
		g_haptic_logged = 0;
	}
	if (g_haptic_logged++ < 4) {
		LOGI("haptic: %s impulse %.5f N*s -> strength %.2f (%d ms on a no-amplitude motor)", haptic_name(t), impulse, s,
		     (int)(14 + 30 * s));
	}
	g_render_env->CallVoidMethod(g_activity, g_on_ball_hit, (jfloat)s, (jint)t);
	if (g_render_env->ExceptionCheck()) g_render_env->ExceptionClear();
}
// Per-frame aggregation of contact hits.
float g_frame_hit_s = 0, g_frame_hit_impulse = 0;
HapticType g_frame_hit_type = HapticType::Wall;
void
haptic_collect(HapticType t, float impulse)
{
	const float s = impulse_to_haptic(impulse, t);
	if (s > g_frame_hit_s) {
		g_frame_hit_s = s;
		g_frame_hit_impulse = impulse;
		g_frame_hit_type = t;
	}
}
void
haptic_flush()
{
	if (g_frame_hit_s > 0) haptic_pulse(g_frame_hit_type, g_frame_hit_s, g_frame_hit_impulse);
	g_frame_hit_s = 0;
}

void
haptic_hit(float impulse)
{
	haptic_pulse(HapticType::Event, impulse_to_haptic(impulse, HapticType::Event), impulse);
}

// Launch options (intent extras) -> g_cfg. Missing extras keep the defaults.
void
read_render_options(jclass cls)
{
	jmethodID gi = g_render_env->GetMethodID(cls, "getIntOption", "(Ljava/lang/String;I)I");
	jmethodID gf = g_render_env->GetMethodID(cls, "getFloatOption", "(Ljava/lang/String;F)F");
	if (gi == nullptr || gf == nullptr) {
		g_render_env->ExceptionClear();
		LOGW("render options: MainActivity getters missing; defaults");
		return;
	}
	auto geti = [&](const char *name, int def) {
		jstring js = g_render_env->NewStringUTF(name);
		int v = g_render_env->CallIntMethod(g_activity, gi, js, (jint)def);
		g_render_env->DeleteLocalRef(js);
		if (g_render_env->ExceptionCheck()) {
			g_render_env->ExceptionClear();
			v = def;
		}
		return v;
	};
	auto getf = [&](const char *name, float def) {
		jstring js = g_render_env->NewStringUTF(name);
		float v = g_render_env->CallFloatMethod(g_activity, gf, js, (jfloat)def);
		g_render_env->DeleteLocalRef(js);
		if (g_render_env->ExceptionCheck()) {
			g_render_env->ExceptionClear();
			v = def;
		}
		return v;
	};
	g_cfg.msaa = (uint32_t)geti("msaa", (int)g_cfg.msaa);
	{
		// Per-device default render scale: the Lume Pad phone (LPD-20W, 1080x2400, 60 Hz
		// as configured) measured steadier at 0.85 (57-59 fps vs 42-59 at 1.0, 10-minute
		// runs, docs/app.md); everything else (the NP02J tablet) stays at 1.0. The
		// "scale" launch option overrides either.
		char model[PROP_VALUE_MAX] = {};
		__system_property_get("ro.product.model", model);
		const bool phone = std::strcmp(model, "LPD-20W") == 0;
		const float def = phone ? 0.85f : g_cfg.scale;
		g_cfg.scale = getf("scale", def);
		LOGI("render scale: %.2f (device default %.2f for model '%s'%s)", g_cfg.scale, def, model,
		     g_cfg.scale != def ? ", launch option override" : "");
	}
	g_cfg.upscale = (uint32_t)geti("upscale", (int)g_cfg.upscale);
	const int cube = geti("cube", -1); // -1 = default (6 with the auto fallback)
	if (cube >= 0) {
		g_cfg.cube_faces = (uint32_t)cube;
		g_cfg.cube_auto = false;
	}
	g_cfg.lid = geti("lid", g_cfg.lid ? 1 : 0) != 0;
	g_cfg.scene = geti("scene", g_cfg.scene ? 1 : 0) != 0;
	g_cfg.front_to_back = geti("order", g_cfg.front_to_back ? 1 : 0) != 0;
	g_cfg.lite = (uint32_t)geti("lite", (int)g_cfg.lite);
	g_cfg.anisotropy = (float)geti("aniso", (int)g_cfg.anisotropy);
	g_cfg.wood = (uint32_t)geti("wood", (int)g_cfg.wood) & kWoodAll;
	g_cfg.relief_gain = std::min(std::max(getf("relief_gain", g_cfg.relief_gain), 0.0f), 8.0f);
	g_cfg.wood_spec = std::min(std::max(getf("wood_spec", g_cfg.wood_spec), 0.0f), 2.0f);
	// rustic: 1 (default) = rustic oak walls, 0 = the previous oiled look (A/B).
	// rustic_walnut 0..1: the same treatment on the walnut deck (default 0 = as before).
	g_cfg.rustic_oak = geti("rustic", 1) != 0 ? std::min(std::max(getf("rustic_oak", 1.0f), 0.0f), 1.0f) : 0.0f;
	g_cfg.rustic_walnut = std::min(std::max(getf("rustic_walnut", 0.0f), 0.0f), 1.0f);
	g_cfg.rustic_brass = std::min(std::max(getf("rustic_brass", 1.0f), 0.0f), 1.0f);
	g_xray_force = geti("xray", 0) != 0;
	LOGI("wood: rustic oak %.2f, rustic walnut %.2f; x-ray forced %s", g_cfg.rustic_oak, g_cfg.rustic_walnut,
	     g_xray_force ? "ON (test option)" : "off");
	g_adpf = geti("adpf", 1) != 0;
	g_fif = (uint32_t)std::min(std::max(geti("fif", (int)g_fif), 2), 4);
	{
		// tilt_src: "imu" (default) or "touch"; --ei tilt_src 1 also selects touch. Never persisted.
		std::string src = "imu";
		jmethodID gs = g_render_env->GetMethodID(cls, "getStringOption", "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;");
		if (gs == nullptr) {
			g_render_env->ExceptionClear();
		} else {
			jstring jn = g_render_env->NewStringUTF("tilt_src"), jd = g_render_env->NewStringUTF("imu");
			jstring jr = (jstring)g_render_env->CallObjectMethod(g_activity, gs, jn, jd);
			if (g_render_env->ExceptionCheck()) {
				g_render_env->ExceptionClear();
			} else if (jr != nullptr) {
				const char *c = g_render_env->GetStringUTFChars(jr, nullptr);
				if (c) src = c;
				g_render_env->ReleaseStringUTFChars(jr, c);
				g_render_env->DeleteLocalRef(jr);
			}
			g_render_env->DeleteLocalRef(jn);
			g_render_env->DeleteLocalRef(jd);
		}
		const bool touch = src == "touch" || geti("tilt_src", 0) == 1;
		g_autothump_s = std::max(0.0f, getf("autothump_s", 0.0f));
		g_lift_start = geti("lift_start", -1);
		if (g_lift_start >= 0) LOGW("test hook: start on lift pad %d", g_lift_start);
		kThumpG = std::min(std::max(getf("thump_g", kThumpG), 0.5f), 3.0f); // the core clamps the pseudo-force at 3 g
		kThumpS = std::min(std::max(getf("thump_ms", kThumpS * 1e3f), 10.0f), 100.0f) * 1e-3f;
		if (g_autothump_s > 0) LOGW("test hook: thump every %.1f s in touch mode", g_autothump_s);
		g_tilt_src_req.store(touch ? kTiltTouch : kTiltImu);
		LOGW("tilt source option: %s", touch ? "touch" : "imu");
		g_table_opt = geti("table", 1);
	}
	LOGW("pacing options: frames in flight %u, ADPF %s", g_fif, g_adpf ? "on" : "off");
	g_cfg.crystal = (uint32_t)geti("crystal", (int)g_cfg.crystal) & kCrystalAll;
	g_depth_override_mm = getf("depth_mm", -1000.0f);
	g_frame_mm = std::max(0.0f, getf("frame_mm", g_frame_mm));
	g_gem_scale = std::min(std::max(getf("gem_scale", g_gem_scale), 0.5f), 3.0f);
	g_cfg.exit = (uint32_t)geti("exit", (int)g_cfg.exit) & kExitAll;
	g_cfg.lid_ripple = geti("lid_ripple", 1) != 0;
	LOGW("fx options: gem_scale %.2f, exit 0x%x, lid_ripple %s", g_gem_scale, g_cfg.exit, g_cfg.lid_ripple ? "on" : "off");
	if (g_frame_mm > 0.0f) {
		g_cfg.lid = false; // invisible ceiling: no glass pass
		LOGW("frame_mm %.1f: brass frame + rim rise %.1f mm above the upper deck; lid_z stays the physics ceiling, "
		     "not drawn; inset from the frame top and the ball's highest reachable point",
		     g_frame_mm, g_frame_mm);
	}
	g_head_x_mm = getf("head_x_mm", g_head_x_mm);
	g_head_y_mm = getf("head_y_mm", g_head_y_mm);
	g_view_mm = std::max(150.0f, getf("view_mm", g_view_mm));
	LOGW("frame inset: kept inside the screen for head motion +-%.0f mm x, +-%.0f mm y at %.0f mm", g_head_x_mm,
	     g_head_y_mm, g_view_mm);
	g_jolt_src = geti("jolt_src", g_jolt_src) == 0 ? 0 : 1;
	g_jolt_log = geti("jolt_log", 0) != 0;
	LOGW("input options: jolt source %s, jolt log %s", g_jolt_src ? "TYPE_LINEAR_ACCELERATION" : "raw accelerometer - gravity",
	     g_jolt_log ? "ON" : "off");
}

void
init_jni(struct android_app *app)
{
	g_vm = app->activity->vm;
	if (g_vm->AttachCurrentThread(&g_render_env, nullptr) != JNI_OK) {
		LOGW("haptics: AttachCurrentThread failed; no haptics");
		g_render_env = nullptr;
		return;
	}
	g_activity = g_render_env->NewGlobalRef(app->activity->clazz);
	jclass cls = g_render_env->GetObjectClass(g_activity);
	g_on_ball_hit = g_render_env->GetMethodID(cls, "onBallHit", "(FI)V");
	if (g_on_ball_hit == nullptr) {
		g_render_env->ExceptionClear();
		LOGW("haptics: MainActivity.onBallHit(FI)V not found");
	}
	jmethodID get_level = g_render_env->GetMethodID(cls, "getStartLevel", "()I");
	jmethodID get_autowin = g_render_env->GetMethodID(cls, "getAutoWinSeconds", "()F");
	if (get_level != nullptr && get_autowin != nullptr) {
		g_start_level = g_render_env->CallIntMethod(g_activity, get_level);
		g_autowin_s = g_render_env->CallFloatMethod(g_activity, get_autowin);
		if (g_start_level != 0 || g_autowin_s > 0) {
			LOGW("test hooks: start level %d, autowin after %.1f s", g_start_level, g_autowin_s);
		}
	}
	if (g_render_env->ExceptionCheck()) g_render_env->ExceptionClear();
	read_render_options(cls);
	g_render_env->DeleteLocalRef(cls);
}

void
shutdown_jni()
{
	if (g_render_env != nullptr) {
		if (g_activity != nullptr) {
			g_render_env->DeleteGlobalRef(g_activity);
		}
		g_activity = nullptr;
		g_on_ball_hit = nullptr;
		g_vm->DetachCurrentThread();
		g_render_env = nullptr;
	}
}

// ─── frame statistics ─────────────────────────────────────────────────────
struct FrameStats
{
	int64_t window_start_ns = 0;
	uint32_t frames = 0, rendered = 0;
	double cpu_ms_sum = 0, cpu_ms_max = 0;   // xrWaitFrame return .. xrEndFrame return
	double wait_ms_sum = 0, wait_ms_max = 0; // inside xrWaitFrame
	double work_ms_sum = 0, work_ms_max = 0; // xrWaitFrame return .. xrEndFrame call (app CPU work + submit)
	double end_ms_sum = 0, end_ms_max = 0;   // inside xrEndFrame (the runtime's late weave sleeps here)
	uint32_t long_intervals = 0;             // frame intervals > 1.5 panel periods (a missed vblank)
	double interval_ms_sum = 0, interval_ms_max = 0;
	int64_t last_frame_ns = 0;
	uint64_t last_grav = 0, last_lin = 0, last_rot = 0, last_acc = 0;
	uint32_t events[16] = {}; // indexed by marble::EventType
	bool last_tracking = false;
};
FrameStats g_stats;

const char *
event_name(marble::EventType t)
{
	switch (t) {
	case marble::EventType::WallHit: return "WallHit";
	case marble::EventType::FloorHit: return "FloorHit";
	case marble::EventType::LidHit: return "LidHit";
	case marble::EventType::Drop: return "Drop";
	case marble::EventType::Land: return "Land";
	case marble::EventType::GemCollected: return "GemCollected";
	case marble::EventType::ExitReached: return "ExitReached";
	case marble::EventType::RollTick: return "RollTick";
	case marble::EventType::LiftLaunch: return "LiftLaunch";
	}
	return "?";
}

void
log_xr(const char *what, XrResult r)
{
	if (r == XR_SUCCESS) {
		LOGI("%s -> XR_SUCCESS", what);
	} else {
		LOGW("%s -> XrResult(%d)", what, (int)r);
	}
}

// ─── level ────────────────────────────────────────────────────────────────
// The CPU part of a level switch: parse the level, read its assets, build the
// meshes, decode the lightmap. Touches no globals: safe on a worker thread.
// Returns false only if not even the built-in level loads.
bool
build_level(int index, LoadedLevel &out)
{
	const auto t0 = std::chrono::steady_clock::now();
	std::string text, err;
	out.index = ((index % kLevelCount) + kLevelCount) % kLevelCount;
	out.stem = kLevelStems[out.index];
	const std::string path = "levels/" + out.stem + ".json";
	out.source = path + " (APK)";
	bool ok = false;
	if (asset_read_text(path.c_str(), text)) {
		ok = marble::load_level(text.data(), text.size(), out.level, err);
		if (!ok) {
			LOGW("level: %s failed to load: %s; using the built-in level", path.c_str(), err.c_str());
		}
	} else {
		LOGI("level: no %s in the APK; using the built-in level", path.c_str());
	}
	if (!ok) {
		out.source = "built-in fallback";
		out.stem.clear();
		err.clear();
		out.level = marble::Level{};
		ok = marble::load_level(kFallbackLevelJson, sizeof(kFallbackLevelJson) - 1, out.level, err);
		if (!ok) {
			LOGE("level: built-in level failed to load: %s", err.c_str());
			return false;
		}
	}
	// Beauty mesh when BOTH assets/meshes/<stem>.glb and assets/lightmaps/<stem>.png
	// exist, else the grey-box.
	std::vector<unsigned char> glb;
	bool have_glb = false, have_lm = false;
	if (!out.stem.empty()) {
		const std::string mpath = "assets/meshes/" + out.stem + ".glb";
		const std::string lpath = "assets/lightmaps/" + out.stem + ".png";
		have_glb = asset_read(mpath.c_str(), glb) && !glb.empty();
		have_lm = load_png_asset(lpath, out.lightmap);
		LOGI("level assets for '%s': %s %s, %s %s -> %s", out.stem.c_str(), mpath.c_str(),
		     have_glb ? "present" : "absent", lpath.c_str(), have_lm ? "present" : "absent",
		     (have_glb && have_lm) ? "beauty mesh" : "grey-box");
	}
	if (!(have_glb && have_lm)) glb.clear();
	build_scene_meshes(out.level, glb, out.meshes, frame_top_z(out.level));
	out.build_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
	return true;
}

// Render thread: make a built level the current game level. Its geometry goes
// to the renderer at the next frame (upload_level_geometry).
void
apply_level(std::unique_ptr<LoadedLevel> L)
{
	g_level_index = L->index;
	g_level_stem = L->stem;
	g_level = L->level;
	g_sim.reset(new marble::Sim(g_level));
	if (g_tilt_src == kTiltTouch) {
		// A new Sim takes its first gravity sample as level; in touch mode that may be a tilted
		// board (finger down at the level switch). Flat is always level there.
		g_sim->recalibrate(marble::Vec3{0, 0, -9.81f});
	} else if (g_table) {
		apply_table_tuning();
	}
	build_lift_draws();
	apply_lift_start();
	g_gem_draws.clear();
	for (size_t gi = 0; gi < g_level.gems().size(); ++gi) {
		const marble::Gem &g = g_level.gems()[gi];
		// Render scale, clamped per gem: the crystal (half-width 0.58 R, height 2 R,
		// its bottom tip kept where the pickup sphere's bottom is) must clear every
		// solid but the one it stands on, the lid, and stay inside the interior.
		const float r = g.radius, zb = g.pos.z - r;
		auto fits = [&](float R) {
			const float w = 0.58f * R + 0.0003f, z0 = zb + 0.0002f, z1 = zb + 2.0f * R;
			if (z1 > g_level.lid_z()) return false;
			if (std::fabs(g.pos.x) + w > 0.5f * g_level.interior_width() ||
			    std::fabs(g.pos.y) + w > 0.5f * g_level.interior_height())
				return false;
			for (const marble::Solid &so : g_level.solids()) {
				if (so.max.z <= z0 || so.min.z >= z1) continue;
				if (g.pos.x + w <= so.min.x || g.pos.x - w >= so.max.x) continue;
				if (g.pos.y + w <= so.min.y || g.pos.y - w >= so.max.y) continue;
				return false;
			}
			return true;
		};
		float R = r * g_gem_scale;
		while (R > r && !fits(R)) R *= 0.95f;
		if (R < r) R = r;
		GemDraw gd{{g.pos.x, g.pos.y, zb + R}, R, true};
		g_gem_draws.push_back(gd);
		LOGI("crystal %zu '%s': render scale %.2f (asked %.2f%s), render radius %.1f mm, pickup radius %.1f mm", gi,
		     g.id.c_str(), R / r, g_gem_scale, R / r < g_gem_scale - 0.01f ? ", CLAMPED by clearance" : "", R * 1e3f,
		     r * 1e3f);
	}
	g_exit_fx = ExitFx{};
	g_exit_fx.marks = (uint32_t)std::min<size_t>(g_level.gems().size(), 16);
	g_arrival = Arrival{};
	g_glint_t = -1;
	g_ripple_age = -1;
	g_on_locked_exit = false;
	g_open_target = g_level.gems().empty() ? 1.0f : 0.0f;
	g_win_timer = -1.0f;
	g_level_time_s = 0;
	g_level_dirty = true;
	g_frame_hw = L->meshes.frame_half_w;
	g_frame_hh = L->meshes.frame_half_h;
	g_rim_hw = L->meshes.rim_half_w;
	g_rim_hh = L->meshes.rim_half_h;
	g_deck_top_z = g_level.floor_z();
	for (const marble::Solid &so : g_level.solids()) {
		if (so.kind == marble::SolidKind::Deck) g_deck_top_z = std::max(g_deck_top_z, so.max.z);
	}
	LOGI("level %d: '%s' from %s (built in %.1f ms): interior %.3fx%.3f m, floor %.4f, lid %.4f, ball r %.4f, %zu "
	     "solids, %zu holes, %zu gems, exit %s",
	     g_level_index, g_level.name().c_str(), L->source.c_str(), L->build_ms, g_level.interior_width(),
	     g_level.interior_height(), g_level.floor_z(), g_level.lid_z(), g_level.ball_radius(), g_level.solids().size(),
	     g_level.holes().size(), g_level.gems().size(), g_level.has_exit() ? "yes" : "no");
	g_pending_geometry = std::move(L);
}

// Synchronous load (start-up only).
bool
load_game_level(int index)
{
	std::unique_ptr<LoadedLevel> L(new LoadedLevel);
	if (!build_level(index, *L)) return false;
	apply_level(std::move(L));
	return true;
}

// Win pause: build the next level on a worker so the switch itself is cheap.
void
start_level_prefetch(int index)
{
	if (g_prefetch_thread.joinable()) return;
	g_prefetch_done.store(false);
	g_prefetch_result.reset(new LoadedLevel);
	LoadedLevel *out = g_prefetch_result.get();
	g_prefetch_thread = std::thread([out, index]() {
		g_prefetch_ok = build_level(index, *out);
		g_prefetch_done.store(true, std::memory_order_release);
	});
}

// Takes the prefetched level (waiting for the worker if it is somehow not done).
std::unique_ptr<LoadedLevel>
finish_level_prefetch()
{
	if (!g_prefetch_thread.joinable()) return nullptr;
	const bool was_done = g_prefetch_done.load(std::memory_order_acquire);
	const auto t0 = std::chrono::steady_clock::now();
	g_prefetch_thread.join();
	if (!was_done) {
		LOGW("level prefetch was not ready at the switch: waited %.1f ms",
		     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
	}
	if (!g_prefetch_ok) {
		g_prefetch_result.reset();
		return nullptr;
	}
	return std::move(g_prefetch_result);
}

// Hands the current level's geometry to the renderer (no GPU wait).
bool
upload_level_geometry()
{
	if (!g_pending_geometry) {
		g_level_dirty = false;
		return true;
	}
	const auto t0 = std::chrono::steady_clock::now();
	LoadedLevel &L = *g_pending_geometry;
	const bool ok = g_renderer.set_level(L.meshes, L.meshes.level_lightmapped ? &L.lightmap : nullptr);
	LOGI("level geometry handed to the renderer in %.1f ms (%s)",
	     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(),
	     L.meshes.level_lightmapped ? "beauty + lightmap" : "grey-box");
	g_pending_geometry.reset();
	g_level_dirty = false;
	return ok;
}

// ─── OpenXR bring-up (reference app paths) ───────────────────────────────
bool
initialize_loader(struct android_app *app)
{
	PFN_xrInitializeLoaderKHR init = nullptr;
	XrResult res =
	    xrGetInstanceProcAddr(XR_NULL_HANDLE, "xrInitializeLoaderKHR", reinterpret_cast<PFN_xrVoidFunction *>(&init));
	if (res != XR_SUCCESS || init == nullptr) {
		LOGE("xrGetInstanceProcAddr(xrInitializeLoaderKHR) failed (%d)", (int)res);
		return false;
	}
	XrLoaderInitInfoAndroidKHR li = {XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR};
	li.applicationVM = app->activity->vm;
	li.applicationContext = app->activity->clazz;
	res = init(reinterpret_cast<const XrLoaderInitInfoBaseHeaderKHR *>(&li));
	log_xr("xrInitializeLoaderKHR", res);
	return res == XR_SUCCESS;
}

bool
create_instance(struct android_app *app)
{
	g_runtime_unavailable.store(false);
	g_has_display_info = g_has_view_rig = g_has_surface_binding = false;
	uint32_t n = 0;
	if (xrEnumerateInstanceExtensionProperties(nullptr, 0, &n, nullptr) == XR_SUCCESS && n > 0) {
		std::vector<XrExtensionProperties> props(n, {XR_TYPE_EXTENSION_PROPERTIES});
		if (xrEnumerateInstanceExtensionProperties(nullptr, n, &n, props.data()) == XR_SUCCESS) {
			for (const auto &p : props) {
				if (!std::strcmp(p.extensionName, XR_DXR_DISPLAY_INFO_EXTENSION_NAME)) g_has_display_info = true;
				if (!std::strcmp(p.extensionName, XR_DXR_VIEW_RIG_EXTENSION_NAME)) g_has_view_rig = true;
				if (!std::strcmp(p.extensionName, XR_DXR_ANDROID_SURFACE_BINDING_EXTENSION_NAME))
					g_has_surface_binding = true;
			}
		}
	}
	LOGI("extensions: display_info=%d view_rig=%d android_surface_binding=%d", g_has_display_info, g_has_view_rig,
	     g_has_surface_binding);
	if (!g_has_view_rig) {
		LOGW("XR_DXR_view_rig missing: views come from the runtime default rig (scale is not 1:1)");
	}

	const char *exts[5] = {XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME, XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME};
	uint32_t ext_count = 2;
	if (g_has_display_info) exts[ext_count++] = XR_DXR_DISPLAY_INFO_EXTENSION_NAME;
	if (g_has_view_rig) exts[ext_count++] = XR_DXR_VIEW_RIG_EXTENSION_NAME;
	if (g_has_surface_binding) exts[ext_count++] = XR_DXR_ANDROID_SURFACE_BINDING_EXTENSION_NAME;

	XrInstanceCreateInfoAndroidKHR android_info = {XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR};
	android_info.applicationVM = app->activity->vm;
	android_info.applicationActivity = app->activity->clazz;
	XrInstanceCreateInfo ci = {XR_TYPE_INSTANCE_CREATE_INFO};
	ci.next = &android_info;
	std::strncpy(ci.applicationInfo.applicationName, "DXR Marble", XR_MAX_APPLICATION_NAME_SIZE - 1);
	ci.applicationInfo.applicationVersion = 1;
	std::strncpy(ci.applicationInfo.engineName, "marble", XR_MAX_ENGINE_NAME_SIZE - 1);
	ci.applicationInfo.engineVersion = 1;
	ci.applicationInfo.apiVersion = XR_CURRENT_API_VERSION;
	ci.enabledExtensionCount = ext_count;
	ci.enabledExtensionNames = exts;

	XrResult res = XR_ERROR_RUNTIME_UNAVAILABLE;
	for (int attempt = 0; attempt < 5; ++attempt) {
		res = xrCreateInstance(&ci, &g_instance);
		if (res != XR_ERROR_RUNTIME_UNAVAILABLE) break;
		LOGW("xrCreateInstance: runtime unavailable (attempt %d/5)", attempt + 1);
		usleep(400 * 1000);
	}
	log_xr("xrCreateInstance", res);
	if (res != XR_SUCCESS) {
		if (res == XR_ERROR_RUNTIME_UNAVAILABLE) g_runtime_unavailable.store(true);
		return false;
	}
	XrInstanceProperties ip = {XR_TYPE_INSTANCE_PROPERTIES};
	if (xrGetInstanceProperties(g_instance, &ip) == XR_SUCCESS) {
		LOGI("runtime: \"%s\" v%u.%u.%u", ip.runtimeName, XR_VERSION_MAJOR(ip.runtimeVersion),
		     XR_VERSION_MINOR(ip.runtimeVersion), XR_VERSION_PATCH(ip.runtimeVersion));
	}
	return true;
}

bool
query_system_and_graphics_reqs()
{
	XrSystemGetInfo si = {XR_TYPE_SYSTEM_GET_INFO};
	si.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
	XrResult res = xrGetSystem(g_instance, &si, &g_system_id);
	if (res != XR_SUCCESS) {
		si.formFactor = XR_FORM_FACTOR_HANDHELD_DISPLAY;
		res = xrGetSystem(g_instance, &si, &g_system_id);
	}
	log_xr("xrGetSystem", res);
	if (res != XR_SUCCESS) return false;

	g_view_config_type = DxrSelectViewConfigType(g_instance, g_system_id);
	LOGI("view configuration: %s", DxrViewConfigTypeName(g_view_config_type));

	PFN_xrGetVulkanGraphicsRequirements2KHR get_reqs = nullptr;
	xrGetInstanceProcAddr(g_instance, "xrGetVulkanGraphicsRequirements2KHR",
	                      reinterpret_cast<PFN_xrVoidFunction *>(&get_reqs));
	if (get_reqs == nullptr) return false;
	XrGraphicsRequirementsVulkanKHR reqs = {XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN_KHR};
	res = get_reqs(g_instance, g_system_id, &reqs);
	log_xr("xrGetVulkanGraphicsRequirements2KHR", res);
	if (res != XR_SUCCESS) return false;
	g_required_vk_version = reqs.minApiVersionSupported;
	return true;
}

bool
create_vulkan()
{
	PFN_xrCreateVulkanInstanceKHR create_inst = nullptr;
	PFN_xrGetVulkanGraphicsDevice2KHR get_phys = nullptr;
	PFN_xrCreateVulkanDeviceKHR create_dev = nullptr;
	xrGetInstanceProcAddr(g_instance, "xrCreateVulkanInstanceKHR", reinterpret_cast<PFN_xrVoidFunction *>(&create_inst));
	xrGetInstanceProcAddr(g_instance, "xrGetVulkanGraphicsDevice2KHR", reinterpret_cast<PFN_xrVoidFunction *>(&get_phys));
	xrGetInstanceProcAddr(g_instance, "xrCreateVulkanDeviceKHR", reinterpret_cast<PFN_xrVoidFunction *>(&create_dev));
	if (!create_inst || !get_phys || !create_dev) {
		LOGE("XR_KHR_vulkan_enable2 entry points missing");
		return false;
	}

	VkApplicationInfo ai = {VK_STRUCTURE_TYPE_APPLICATION_INFO};
	ai.pApplicationName = "DXR Marble";
	ai.applicationVersion = 1;
	ai.pEngineName = "marble";
	ai.apiVersion = VK_MAKE_VERSION(XR_VERSION_MAJOR(g_required_vk_version), XR_VERSION_MINOR(g_required_vk_version), 0);
	VkInstanceCreateInfo vci = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
	vci.pApplicationInfo = &ai;
	XrVulkanInstanceCreateInfoKHR xci = {XR_TYPE_VULKAN_INSTANCE_CREATE_INFO_KHR};
	xci.systemId = g_system_id;
	xci.pfnGetInstanceProcAddr = &vkGetInstanceProcAddr;
	xci.vulkanCreateInfo = &vci;
	VkResult vr = VK_SUCCESS;
	XrResult res = create_inst(g_instance, &xci, &g_vk_instance, &vr);
	log_xr("xrCreateVulkanInstanceKHR", res);
	if (res != XR_SUCCESS || vr != VK_SUCCESS) return false;

	XrVulkanGraphicsDeviceGetInfoKHR gi = {XR_TYPE_VULKAN_GRAPHICS_DEVICE_GET_INFO_KHR};
	gi.systemId = g_system_id;
	gi.vulkanInstance = g_vk_instance;
	res = get_phys(g_instance, &gi, &g_vk_phys);
	log_xr("xrGetVulkanGraphicsDevice2KHR", res);
	if (res != XR_SUCCESS) return false;

	uint32_t qf_count = 0;
	vkGetPhysicalDeviceQueueFamilyProperties(g_vk_phys, &qf_count, nullptr);
	std::vector<VkQueueFamilyProperties> qf(qf_count);
	vkGetPhysicalDeviceQueueFamilyProperties(g_vk_phys, &qf_count, qf.data());
	for (uint32_t i = 0; i < qf_count; ++i) {
		if (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
			g_vk_queue_family = i;
			break;
		}
	}
	if (g_vk_queue_family == UINT32_MAX) return false;

	const float prio = 1.0f;
	VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
	qci.queueFamilyIndex = g_vk_queue_family;
	qci.queueCount = 1;
	qci.pQueuePriorities = &prio;
	VkPhysicalDeviceFeatures avail = {};
	vkGetPhysicalDeviceFeatures(g_vk_phys, &avail);
	VkPhysicalDeviceFeatures feats = {};
	feats.samplerAnisotropy = avail.samplerAnisotropy;
	g_aniso_enabled = avail.samplerAnisotropy == VK_TRUE;
	VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
	dci.queueCreateInfoCount = 1;
	dci.pQueueCreateInfos = &qci;
	dci.pEnabledFeatures = &feats;
	XrVulkanDeviceCreateInfoKHR xdci = {XR_TYPE_VULKAN_DEVICE_CREATE_INFO_KHR};
	xdci.systemId = g_system_id;
	xdci.pfnGetInstanceProcAddr = &vkGetInstanceProcAddr;
	xdci.vulkanPhysicalDevice = g_vk_phys;
	xdci.vulkanCreateInfo = &dci;
	res = create_dev(g_instance, &xdci, &g_vk_device, &vr);
	log_xr("xrCreateVulkanDeviceKHR", res);
	if (res != XR_SUCCESS || vr != VK_SUCCESS) return false;
	vkGetDeviceQueue(g_vk_device, g_vk_queue_family, 0, &g_vk_queue);

	VkPhysicalDeviceProperties pp;
	vkGetPhysicalDeviceProperties(g_vk_phys, &pp);
	LOGI("GPU: %s (Vulkan %u.%u)", pp.deviceName, VK_VERSION_MAJOR(pp.apiVersion), VK_VERSION_MINOR(pp.apiVersion));
	return true;
}

bool
create_session()
{
	XrGraphicsBindingVulkanKHR binding = {XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR};
	binding.instance = g_vk_instance;
	binding.physicalDevice = g_vk_phys;
	binding.device = g_vk_device;
	binding.queueFamilyIndex = g_vk_queue_family;
	binding.queueIndex = 0;
	XrSessionCreateInfo ci = {XR_TYPE_SESSION_CREATE_INFO};
	ci.next = &binding;
	ci.systemId = g_system_id;

	XrAndroidSurfaceBindingCreateInfoDXR sb = {XR_TYPE_ANDROID_SURFACE_BINDING_CREATE_INFO_DXR};
	if (g_has_surface_binding) {
		sb.next = &binding;
		sb.nativeWindow = g_app_window.load();
		sb.screenOffsetX = g_win_rect.x;
		sb.screenOffsetY = g_win_rect.y;
		sb.transparentBackgroundEnabled = XR_FALSE;
		ci.next = &sb;
		LOGI("xrCreateSession: chaining XR_DXR_android_surface_binding (window=%p)", (void *)sb.nativeWindow);
	}
	XrResult res = xrCreateSession(g_instance, &ci, &g_session);
	log_xr("xrCreateSession", res);
	if (res == XR_SUCCESS && g_has_surface_binding) {
		xrGetInstanceProcAddr(g_instance, "xrSetAndroidSurfaceDXR", (PFN_xrVoidFunction *)&g_pfnSetAndroidSurface);
		xrGetInstanceProcAddr(g_instance, "xrSetAndroidWindowGeometryDXR",
		                      (PFN_xrVoidFunction *)&g_pfnSetAndroidWindowGeometry);
	}
	return res == XR_SUCCESS;
}

void
forget_hint_buffer_geometry()
{
	g_hint_applied_win = nullptr;
	g_hint_applied_w = g_hint_applied_h = 0;
	g_hint_apply_fails = 0;
}

void
apply_hint_buffer_geometry()
{
	if (!g_hint_active.load(std::memory_order_acquire)) return;
	ANativeWindow *win = g_app_window.load(std::memory_order_acquire);
	const int32_t bw = g_hint_buf_w.load(), bh = g_hint_buf_h.load();
	if (win == nullptr || bw <= 0 || bh <= 0) return;
	if (win == g_hint_applied_win && bw == g_hint_applied_w && bh == g_hint_applied_h) return;
	const int32_t rc = ANativeWindow_setBuffersGeometry(win, bw, bh, 0);
	if (rc == 0) {
		g_hint_applied_win = win;
		g_hint_applied_w = bw;
		g_hint_applied_h = bh;
		g_hint_apply_fails = 0;
		LOGI("miniWindow1to1: setBuffersGeometry(%d,%d) -> 0", bw, bh);
		return;
	}
	if (g_hint_apply_fails == 0) LOGW("miniWindow1to1: setBuffersGeometry(%d,%d) failed (%d)", bw, bh, (int)rc);
	if (++g_hint_apply_fails >= kHintApplyMaxFails) {
		LOGW("miniWindow1to1: giving up; the runtime keeps its 2D fallback");
		g_hint_active.store(false);
		forget_hint_buffer_geometry();
	}
}

void
publish_app_surface(ANativeWindow *win)
{
	g_app_window.store(win, std::memory_order_release);
	if (g_pfnSetAndroidSurface == nullptr || g_session == XR_NULL_HANDLE) return;
	XrAndroidSurfaceBindingCreateInfoDXR b = {XR_TYPE_ANDROID_SURFACE_BINDING_CREATE_INFO_DXR};
	b.nativeWindow = win;
	b.screenOffsetX = g_win_rect.x;
	b.screenOffsetY = g_win_rect.y;
	XrResult res = g_pfnSetAndroidSurface(g_session, win != nullptr ? &b : nullptr);
	LOGI("xrSetAndroidSurfaceDXR(%p) -> %d", (void *)win, (int)res);
}

void
push_window_geometry()
{
	if (g_pfnSetAndroidWindowGeometry == nullptr || g_session == XR_NULL_HANDLE) return;
	apply_hint_buffer_geometry();
	static uint64_t last_seq = 0;
	static int32_t last_w = -1, last_h = -1;
	const uint64_t seq = g_win_rect_seq.load(std::memory_order_acquire);
	if (seq == 0) return;
	const WindowRectSample r = g_win_rect;
	if (r.w <= 0 || r.h <= 0) return;
	int32_t pw = r.w, ph = r.h;
	if (g_hint_active.load(std::memory_order_acquire)) {
		ANativeWindow *win = g_app_window.load(std::memory_order_acquire);
		const int32_t lw = g_hint_layout_w.load(), lh = g_hint_layout_h.load();
		if (win != nullptr && win == g_hint_applied_win && g_hint_applied_w > 0 && g_hint_applied_h > 0 && lw > 0 &&
		    lh > 0 && r.w == lw && r.h == lh) {
			pw = g_hint_applied_w;
			ph = g_hint_applied_h;
		}
	}
	if (seq == last_seq && pw == last_w && ph == last_h) return;
	last_seq = seq;
	last_w = pw;
	last_h = ph;
	XrAndroidWindowGeometryDXR g = {XR_TYPE_ANDROID_WINDOW_GEOMETRY_DXR};
	g.windowRect = XrRect2Di{{r.x, r.y}, {pw, ph}};
	g.panelExtent = XrExtent2Di{r.panel_w, r.panel_h};
	g.displayId = r.display_id;
	XrResult res = g_pfnSetAndroidWindowGeometry(g_session, &g);
	LOGI("window screen rect: %d,%d %dx%d panel %dx%d display %d -> %d", r.x, r.y, pw, ph, r.panel_w, r.panel_h,
	     r.display_id, (int)res);
}

const RenderingModeInfo &
active_mode()
{
	static const RenderingModeInfo kDefault = {};
	if (g_mode_count == 0) return kDefault;
	uint32_t i = g_current_mode.load();
	return g_modes[i < g_mode_count ? i : 0];
}

uint32_t
active_view_count()
{
	return std::min(std::max(active_mode().view_count, 1u), kMaxViews);
}

// The held orientation: whichever panel edge is horizontal right now.
bool
is_portrait()
{
	const uint64_t seq = g_win_rect_seq.load(std::memory_order_acquire);
	if (seq != 0) {
		const WindowRectSample s = g_win_rect;
		if (s.panel_w > 0 && s.panel_h > 0) return s.panel_h > s.panel_w;
	}
	ANativeWindow *win = g_app_window.load(std::memory_order_acquire);
	if (win != nullptr) {
		const int32_t w = ANativeWindow_getWidth(win), h = ANativeWindow_getHeight(win);
		if (w > 0 && h > 0) return h > w;
	}
	const int rot = g_display_rotation.load();
	return rot == 1 || rot == 3;
}

// Per-tile render size + grid for the active mode in the held orientation
// (INV-4.3: canvas x view scale; the swapchain is worst-case sized).
void
active_tile_dims(uint32_t *rw_out, uint32_t *rh_out, uint32_t *cols_out, uint32_t *rows_out)
{
	const RenderingModeInfo &m = active_mode();
	const uint32_t c = m.tile_columns ? m.tile_columns : 1, r = m.tile_rows ? m.tile_rows : 1;
	const uint32_t big = std::max(g_display_px_w, g_display_px_h), small = std::min(g_display_px_w, g_display_px_h);
	uint32_t dw = 0, dh = 0;
	// Prefer the window's own size (a freeform/split window is not the panel).
	const uint64_t seq = g_win_rect_seq.load(std::memory_order_acquire);
	if (seq != 0) {
		const WindowRectSample s = g_win_rect;
		if (s.w > 0 && s.h > 0) {
			dw = (uint32_t)s.w;
			dh = (uint32_t)s.h;
			if (g_hint_active.load() && g_hint_applied_w > 0 && g_hint_applied_h > 0) {
				dw = (uint32_t)g_hint_applied_w;
				dh = (uint32_t)g_hint_applied_h;
			}
		}
	}
	if (dw == 0 || dh == 0) {
		const bool portrait = is_portrait();
		dw = portrait ? small : big;
		dh = portrait ? big : small;
	}
	if (dw == 0 || dh == 0) {
		dw = g_atlas.width / c;
		dh = g_atlas.height / r;
	}
	uint32_t rw = (uint32_t)((double)dw * m.view_scale_x), rh = (uint32_t)((double)dh * m.view_scale_y);
	if (rw == 0) rw = dw;
	if (rh == 0) rh = dh;
	rw = std::min(rw, g_atlas.width / c);
	rh = std::min(rh, g_atlas.height / r);
	*rw_out = rw;
	*rh_out = rh;
	*cols_out = c;
	*rows_out = r;
}

bool
query_display_info_and_modes()
{
	uint32_t vc = 0;
	if (xrEnumerateViewConfigurationViews(g_instance, g_system_id, g_view_config_type, 0, &vc, nullptr) ==
	        XR_SUCCESS &&
	    vc > 0) {
		g_max_view_count = std::min(vc, kMaxViews);
	}
	LOGI("runtime advertises %u views (max across modes)", g_max_view_count);
	if (g_has_display_info) {
		XrDisplayInfoDXR di = {XR_TYPE_DISPLAY_INFO_DXR};
		XrSystemProperties sp = {XR_TYPE_SYSTEM_PROPERTIES};
		sp.next = &di;
		if (xrGetSystemProperties(g_instance, g_system_id, &sp) == XR_SUCCESS) {
			g_display_px_w = di.displayPixelWidth;
			g_display_px_h = di.displayPixelHeight;
			g_display_m_w = di.displaySizeMeters.width;
			g_display_m_h = di.displaySizeMeters.height;
			LOGI("display: %ux%u px, %.4fx%.4f m", g_display_px_w, g_display_px_h, g_display_m_w, g_display_m_h);
		}
		xrGetInstanceProcAddr(g_instance, "xrEnumerateDisplayRenderingModesDXR",
		                      reinterpret_cast<PFN_xrVoidFunction *>(&g_pfnEnumModes));
		xrGetInstanceProcAddr(g_instance, "xrRequestDisplayRenderingModeDXR",
		                      reinterpret_cast<PFN_xrVoidFunction *>(&g_pfnRequestMode));
	}
	if (g_pfnEnumModes != nullptr) {
		uint32_t mc = 0;
		if (g_pfnEnumModes(g_session, 0, &mc, nullptr) == XR_SUCCESS && mc > 0) {
			mc = std::min(mc, kMaxViews);
			XrDisplayRenderingModeInfoDXR modes[kMaxViews] = {};
			for (uint32_t i = 0; i < mc; ++i) modes[i].type = XR_TYPE_DISPLAY_RENDERING_MODE_INFO_DXR;
			if (g_pfnEnumModes(g_session, mc, &mc, modes) == XR_SUCCESS) {
				g_mode_count = mc;
				for (uint32_t i = 0; i < mc; ++i) {
					RenderingModeInfo &m = g_modes[i];
					m.view_count = modes[i].viewCount ? modes[i].viewCount : 1;
					m.tile_columns = modes[i].tileColumns ? modes[i].tileColumns : 1;
					m.tile_rows = modes[i].tileRows ? modes[i].tileRows : 1;
					m.view_scale_x = modes[i].viewScaleX > 0 ? modes[i].viewScaleX : 1.0f;
					m.view_scale_y = modes[i].viewScaleY > 0 ? modes[i].viewScaleY : 1.0f;
					m.hardware_3d = modes[i].hardwareDisplay3D != 0;
					m.requestable = modes[i].isRequestable != 0;
					std::strncpy(m.name, modes[i].modeName, sizeof(m.name) - 1);
					g_mode_view_counts[i] = m.view_count;
					LOGI("  mode [%u] %s views=%u tiles=%ux%u scale=%.2fx%.2f 3D=%d active=%d req=%d",
					     modes[i].modeIndex, m.name, m.view_count, m.tile_columns, m.tile_rows, m.view_scale_x,
					     m.view_scale_y, (int)m.hardware_3d, (int)modes[i].isActive, (int)m.requestable);
					if (modes[i].isActive) g_current_mode.store(modes[i].modeIndex);
				}
			}
		}
	}
	if (g_mode_count == 0) LOGW("no rendering modes enumerated; defaulting to a 2-view SBS atlas");
	return true;
}

bool
create_swapchain()
{
	uint32_t fc = 0;
	if (xrEnumerateSwapchainFormats(g_session, 0, &fc, nullptr) != XR_SUCCESS || fc == 0) return false;
	std::vector<int64_t> formats(fc);
	xrEnumerateSwapchainFormats(g_session, fc, &fc, formats.data());
	// INV-4.6: _SRGB first. The tone-map subpass writes linear values and the
	// attachment encodes them.
	const int64_t preferred[] = {VK_FORMAT_B8G8R8A8_SRGB, VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_B8G8R8A8_UNORM,
	                             VK_FORMAT_R8G8B8A8_UNORM};
	for (int64_t p : preferred) {
		if (std::find(formats.begin(), formats.end(), p) != formats.end()) {
			g_swapchain_format = (VkFormat)p;
			break;
		}
	}
	if (g_swapchain_format == VK_FORMAT_UNDEFINED) g_swapchain_format = (VkFormat)formats[0];
	LOGI("swapchain format %d", (int)g_swapchain_format);

	XrViewConfigurationView vcv[kMaxViews];
	for (auto &v : vcv) v = {XR_TYPE_VIEW_CONFIGURATION_VIEW};
	uint32_t got = 0;
	xrEnumerateViewConfigurationViews(g_instance, g_system_id, g_view_config_type, g_max_view_count, &got, vcv);

	// Worst case over every mode AND both orientations (#518): the swapchain
	// is never recreated on rotation; each frame renders a sub-rect.
	uint32_t aw = 0, ah = 0;
	if (g_display_px_w > 0 && g_display_px_h > 0) {
		const uint32_t big = std::max(g_display_px_w, g_display_px_h), small = std::min(g_display_px_w, g_display_px_h);
		aw = ah = big;
		for (uint32_t i = 0; i < g_mode_count; ++i) {
			const uint32_t dims[2][2] = {{big, small}, {small, big}};
			for (auto &d : dims) {
				aw = std::max(aw, (uint32_t)(g_modes[i].tile_columns * g_modes[i].view_scale_x * d[0]));
				ah = std::max(ah, (uint32_t)(g_modes[i].tile_rows * g_modes[i].view_scale_y * d[1]));
			}
		}
	} else if (got > 0) {
		aw = vcv[0].recommendedImageRectWidth * active_mode().tile_columns;
		ah = vcv[0].recommendedImageRectHeight * active_mode().tile_rows;
	}
	if (aw == 0 || ah == 0) return false;
	g_atlas.width = aw;
	g_atlas.height = ah;

	XrSwapchainCreateInfo ci = {XR_TYPE_SWAPCHAIN_CREATE_INFO};
	ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
	ci.format = g_swapchain_format;
	ci.sampleCount = 1;
	ci.width = aw;
	ci.height = ah;
	ci.faceCount = 1;
	ci.arraySize = 1;
	ci.mipCount = 1;
	XrResult res = xrCreateSwapchain(g_session, &ci, &g_atlas.swapchain);
	log_xr("xrCreateSwapchain", res);
	if (res != XR_SUCCESS) return false;
	uint32_t ic = 0;
	xrEnumerateSwapchainImages(g_atlas.swapchain, 0, &ic, nullptr);
	ic = std::min(ic, 8u);
	for (uint32_t i = 0; i < ic; ++i) g_atlas.images[i].type = XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR;
	res = xrEnumerateSwapchainImages(g_atlas.swapchain, ic, &ic,
	                                 reinterpret_cast<XrSwapchainImageBaseHeader *>(g_atlas.images));
	if (res != XR_SUCCESS) return false;
	g_atlas.image_count = ic;
	LOGI("atlas swapchain %ux%u, %u images", aw, ah, ic);
	return true;
}

bool
create_reference_space()
{
	XrReferenceSpaceCreateInfo ci = {XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
	ci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
	ci.poseInReferenceSpace.orientation = {0, 0, 0, 1};
	XrResult res = xrCreateReferenceSpace(g_session, &ci, &g_app_space);
	log_xr("xrCreateReferenceSpace(LOCAL)", res);
	return res == XR_SUCCESS;
}

bool
create_renderer()
{
	dxr::VkFrameRing::Config cfg;
	cfg.framesInFlight = g_fif;
	if (!g_ring.init(g_vk_device, g_vk_phys, g_vk_queue, g_vk_queue_family, cfg)) {
		LOGE("frame ring init failed");
		return false;
	}
	const bool srgb = g_swapchain_format == VK_FORMAT_B8G8R8A8_SRGB || g_swapchain_format == VK_FORMAT_R8G8B8A8_SRGB;
	RenderConfig rcfg = g_cfg;
	if (g_aniso_enabled) {
		VkPhysicalDeviceProperties pp;
		vkGetPhysicalDeviceProperties(g_vk_phys, &pp);
		rcfg.anisotropy = std::min(rcfg.anisotropy, pp.limits.maxSamplerAnisotropy);
	} else {
		rcfg.anisotropy = 1.0f;
	}
	if (!g_renderer.init(g_vk_phys, g_vk_device, g_vk_queue, g_vk_queue_family, &g_ring, g_swapchain_format, srgb,
	                     rcfg)) {
		return false;
	}
	VkImage imgs[8];
	for (uint32_t i = 0; i < g_atlas.image_count; ++i) imgs[i] = g_atlas.images[i].image;
	if (!g_renderer.set_swapchain_images(imgs, g_atlas.image_count, g_atlas.width, g_atlas.height)) return false;

	std::vector<unsigned char> hdr;
	if (!asset_read("assets/env/studio.hdr", hdr)) {
		LOGI("env: no assets/env/studio.hdr in the APK; procedural studio");
		hdr.clear();
	}
	EnvMaps env;
	build_env(hdr, env);
	if (!g_renderer.upload_env(env)) return false;

	// Material textures: decoded once at load (PNG through stb_image).
	const auto t0 = std::chrono::steady_clock::now();
	load_material_images(g_material_images);
	if (!g_renderer.upload_materials(g_material_images)) return false;
	LOGI("textures: decode + upload %.1f ms total",
	     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
	g_material_images = MaterialImages{}; // the GPU has them now

	if (!upload_level_geometry()) return false;
	g_renderer_ready = true;
	return true;
}

void
destroy_all()
{
	g_sensors.stop();
	audio_stop();
	if (g_prefetch_thread.joinable()) g_prefetch_thread.join();
	g_prefetch_result.reset();
	if (g_vk_device != VK_NULL_HANDLE) {
		g_ring.waitAll();
		vkDeviceWaitIdle(g_vk_device);
	}
	perf_hint::stop();
	g_adpf_started = false;
	g_renderer.destroy();
	g_renderer_ready = false;
	g_ring.destroy();
	if (g_app_space != XR_NULL_HANDLE) xrDestroySpace(g_app_space);
	g_app_space = XR_NULL_HANDLE;
	if (g_atlas.swapchain != XR_NULL_HANDLE) xrDestroySwapchain(g_atlas.swapchain);
	g_atlas = AtlasSwapchain{};
	if (g_session != XR_NULL_HANDLE) xrDestroySession(g_session);
	g_session = XR_NULL_HANDLE;
	if (g_vk_device != VK_NULL_HANDLE) vkDestroyDevice(g_vk_device, nullptr);
	g_vk_device = VK_NULL_HANDLE;
	if (g_vk_instance != VK_NULL_HANDLE) vkDestroyInstance(g_vk_instance, nullptr);
	g_vk_instance = VK_NULL_HANDLE;
	if (g_instance != XR_NULL_HANDLE) xrDestroyInstance(g_instance);
	g_instance = XR_NULL_HANDLE;
	g_session_running = false;
}

// ─── session events ───────────────────────────────────────────────────────
void
handle_session_state(XrSessionState s)
{
	g_session_state = s;
	switch (s) {
	case XR_SESSION_STATE_READY: {
		XrSessionBeginInfo bi = {XR_TYPE_SESSION_BEGIN_INFO};
		bi.primaryViewConfigurationType = g_view_config_type;
		XrResult res = xrBeginSession(g_session, &bi);
		log_xr("xrBeginSession", res);
		if (res == XR_SUCCESS) g_session_running = true;
		break;
	}
	case XR_SESSION_STATE_STOPPING:
		log_xr("xrEndSession", xrEndSession(g_session));
		g_session_running = false;
		break;
	case XR_SESSION_STATE_EXITING:
	case XR_SESSION_STATE_LOSS_PENDING: g_exit_requested = true; break;
	default: break;
	}
}

void
poll_xr_events()
{
	for (;;) {
		XrEventDataBuffer ev = {XR_TYPE_EVENT_DATA_BUFFER};
		XrResult res = xrPollEvent(g_instance, &ev);
		if (res != XR_SUCCESS) break;
		if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
			const auto *e = reinterpret_cast<const XrEventDataSessionStateChanged *>(&ev);
			LOGI("session state -> %d", (int)e->state);
			handle_session_state(e->state);
		} else if (ev.type == XR_TYPE_EVENT_DATA_RENDERING_MODE_CHANGED_DXR) {
			const auto *e = reinterpret_cast<const XrEventDataRenderingModeChangedDXR *>(&ev);
			if (e->currentModeIndex < g_mode_count) {
				g_current_mode.store(e->currentModeIndex);
				const RenderingModeInfo &m = g_modes[e->currentModeIndex];
				LOGI("rendering mode -> %u (%s): %u views, tiles %ux%u, hardware 3D %d", e->currentModeIndex, m.name,
				     m.view_count, m.tile_columns, m.tile_rows, (int)m.hardware_3d);
			}
		} else if (ev.type == XR_TYPE_EVENT_DATA_ANDROID_WINDOW_LAYOUT_HINT_DXR) {
			const auto *e = reinterpret_cast<const XrEventDataAndroidWindowLayoutHintDXR *>(&ev);
			if (e->active) {
				g_hint_layout_w.store(e->layoutSize.width);
				g_hint_layout_h.store(e->layoutSize.height);
				g_hint_buf_w.store(e->bufferSize.width);
				g_hint_buf_h.store(e->bufferSize.height);
				g_hint_apply_fails = 0;
				g_hint_active.store(true, std::memory_order_release);
				LOGI("miniWindow1to1 HINT: layout %dx%d buffer %dx%d", e->layoutSize.width, e->layoutSize.height,
				     e->bufferSize.width, e->bufferSize.height);
				apply_hint_buffer_geometry();
			} else {
				g_hint_active.store(false, std::memory_order_release);
				ANativeWindow *win = g_app_window.load();
				if (win != nullptr) ANativeWindow_setBuffersGeometry(win, 0, 0, 0);
				forget_hint_buffer_geometry();
				LOGI("miniWindow1to1 HINT: OFF");
			}
		} else if (ev.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
			g_exit_requested = true;
		}
	}
}

// First requestable hardware-3D mode with at least two views, or -1.
int32_t
preferred_3d_mode()
{
	for (uint32_t i = 0; i < g_mode_count; ++i) {
		if (g_modes[i].hardware_3d && g_modes[i].view_count >= 2 && g_modes[i].requestable) return (int32_t)i;
	}
	return -1;
}

// ─── view math ────────────────────────────────────────────────────────────
M4
view_from_pose(const XrPosef &p)
{
	const M3 r = m3_from_quat(p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w);
	const M3 rt = transpose(r);
	const V3 t = mul(rt, V3{p.position.x, p.position.y, p.position.z}) * -1.0f;
	return m4_from_m3_t(rt, t);
}

// Off-axis projection straight from the runtime's per-eye FOV (Vulkan clip:
// y down, z in [0,1]).
M4
proj_from_fov(const XrFovf &fov, float n, float f)
{
	const float l = std::tan(fov.angleLeft), r = std::tan(fov.angleRight);
	const float d = std::tan(fov.angleDown), u = std::tan(fov.angleUp);
	M4 p{};
	p.m[0] = 2.0f / (r - l);
	p.m[5] = -2.0f / (u - d);
	p.m[8] = (r + l) / (r - l);
	p.m[9] = -(u + d) / (u - d);
	p.m[10] = -f / (f - n);
	p.m[11] = -1.0f;
	p.m[14] = -(f * n) / (f - n);
	return p;
}

// Room orientation for the environment: scene (contract) frame -> room frame.
M3
environment_rotation(const SensorSnapshot &s, int rotation)
{
	M3 dev_to_world;
	if (s.have_rotation) {
		dev_to_world = m3_from_quat(s.quat[0], s.quat[1], s.quat[2], s.quat[3]);
	} else {
		// Tilt only, from gravity: world z = up, yaw fixed.
		V3 z = normalize(s.gravity_up);
		V3 x = normalize(cross(V3{0, 1, 0}, z));
		if (length(cross(V3{0, 1, 0}, z)) < 1e-3f) x = V3{1, 0, 0};
		V3 y = cross(z, x);
		// Rows of device->world are the world axes in device coordinates.
		dev_to_world = transpose(m3_from_cols(x, y, z));
	}
	return mul(dev_to_world, contract_to_device(rotation));
}

// ─── per-frame ────────────────────────────────────────────────────────────
// Visual effect timers + exit state (runs during the win pause too).
void
update_fx(float dt)
{
	for (GemDraw &gd : g_gem_draws) {
		if (gd.burst >= 0) {
			gd.burst += dt;
			if (gd.burst > kBurstS) gd.burst = -1;
		}
	}
	if (g_ripple_age >= 0) {
		g_ripple_age += dt;
		if (g_ripple_age > 0.15f) g_ripple_age = -1;
	}
	// Lift pads: glow (faint idle, slow pulse when the ball is near on the lower
	// floor, steady when it would fire), landing marker, bursts, flight streak.
	if (g_sim && !g_lift_fx.pads.empty()) {
		g_lift_pulse_t += dt;
		const marble::Vec3 bc = g_sim->ball_center(), bv = g_sim->ball_velocity();
		const float r = g_level.ball_radius();
		const bool low = bc.z < g_level.floor_z() + r + 0.001f;
		const float speed = std::sqrt(bv.x * bv.x + bv.y * bv.y + bv.z * bv.z);
		for (size_t i = 0; i < g_lift_fx.pads.size(); ++i) {
			LiftDraw &d = g_lift_fx.pads[i];
			const marble::Lift &l = g_level.lifts()[i];
			const float dist = std::hypot(bc.x - l.pos.x, bc.y - l.pos.y);
			const bool armed = g_sim->lift_armed(i) && !g_sim->lift_in_flight();
			const bool on = armed && low && dist <= l.radius;
			const bool ready = on && speed <= 0.15f;
			const bool near = armed && low && dist < 0.03f;
			float target = 0.10f;
			if (ready) target = 1.0f;
			else if (on) target = 0.75f;
			else if (near) target = 0.32f + 0.22f * std::sin(6.2832f * 0.7f * g_lift_pulse_t);
			d.glow += (target - d.glow) * std::min(1.0f, dt / 0.08f);
			const float mt = on ? 1.0f : 0.0f;
			d.marker += (mt - d.marker) * std::min(1.0f, dt / 0.2f);
		}
		LiftFx &f = g_lift_fx;
		if (f.burst_age >= 0 && (f.burst_age += dt) > 0.35f) f.burst_age = -1;
		if (f.land_age >= 0 && (f.land_age += dt) > 0.3f) f.land_age = -1;
		if (g_sim->lift_in_flight()) {
			for (int k = 7; k > 0; --k) f.trail[k] = f.trail[k - 1];
			f.trail[0] = V3{bc.x, bc.y, bc.z};
			f.trail_n = std::min(f.trail_n + 1, 8);
		} else if (f.trail_n > 0) {
			f.trail_n--; // the streak drains after landing
		}
	}
	if (g_glint_t >= 0) {
		g_glint_t += dt / kGlintS;
		if (g_glint_t > 1) g_glint_t = -1;
	}
	ExitFx &x = g_exit_fx;
	const float k = 1.0f - std::exp(-dt / 0.35f);
	x.open += (((g_cfg.exit & kExitState) ? g_open_target : 0.0f) - x.open) * k;
	x.pulse = 0.5f + 0.5f * std::sin(2.0f * 3.14159265f * 0.45f * g_time_s);
	if (x.flicker > 0) x.flicker = std::max(0.0f, x.flicker - dt / 0.45f);
	if (x.arrive_t >= 0) x.arrive_t += dt;
	if (g_glint_t >= 0) {
		const float u = g_glint_t;
		const float e = u * u * (3 - 2 * u);
		V3 p = g_glint_from + (g_glint_to - g_glint_from) * e;
		p.z += 0.012f * std::sin(3.14159265f * u); // a small arc
		x.glint_pos = p;
		x.glint = std::sin(3.14159265f * u);
	} else {
		x.glint = 0;
	}
	// Exit tone: on while open, louder as the ball nears.
	if (g_sim && g_level.has_exit() && (g_cfg.exit & kExitState)) {
		const marble::Vec3 b = g_sim->ball_center(), e = g_level.exit().pos;
		const float d = std::sqrt((b.x - e.x) * (b.x - e.x) + (b.y - e.y) * (b.y - e.y) + (b.z - e.z) * (b.z - e.z));
		const float near = std::min(std::max(1.0f - d / 0.09f, 0.0f), 1.0f);
		const float fade = g_win_timer >= 0 ? std::max(0.0f, 1.0f - g_win_timer / 1.2f) : 1.0f;
		audio_set_exit_tone(x.open * (0.35f + 0.65f * near) * fade, pan_of(e, g_last_scale));
	} else {
		audio_set_exit_tone(0, 0);
	}
	// Arrival: ease the (rendered) ball into the cup, thunk, ring ripple.
	if (g_arrival.active) {
		g_arrival.t += dt;
		if (!g_arrival.thunk && g_arrival.t >= kThunkS) {
			g_arrival.thunk = true;
			x.arrive_t = 0;
			const float pan = pan_of(g_level.exit().pos, g_last_scale);
			audio_impact(AudioImpact::Brass, 0.9f, pan);
			audio_impact(AudioImpact::Land, 1.0f, pan);
			haptic_pulse(HapticType::Thunk, 1.0f, 0.03f);
		}
	}
	// Locked: rolling over the exit while crystals remain.
	if (g_sim && g_level.has_exit() && (g_cfg.exit & kExitLocked) && g_win_timer < 0) {
		const marble::Vec3 b = g_sim->ball_center(), e = g_level.exit().pos;
		const float dxy = std::sqrt((b.x - e.x) * (b.x - e.x) + (b.y - e.y) * (b.y - e.y));
		const bool over = dxy < g_level.exit().radius && (b.z - g_level.ball_radius()) - e.z < g_level.ball_radius();
		if (over && !g_on_locked_exit && !g_sim->all_gems_collected()) {
			x.flicker = 1.0f;
			audio_impact(AudioImpact::Wood, 0.18f, pan_of(e, g_last_scale));
			LOGI("exit: rolled over while locked (%zu/%zu crystals)", g_sim->gems_collected(), g_level.gems().size());
		}
		g_on_locked_exit = over;
	}
}

// Rendered ball during the arrival: a decaying orbit into the cup centre (the
// physics ball is frozen in the win pause), with a spin-down.
bool
arrival_ball(V3 &pos, float q[4])
{
	if (!g_arrival.active) return false;
	const marble::Exit &ex = g_level.exit();
	const float r = g_level.ball_radius();
	const V3 c{ex.pos.x, ex.pos.y, ex.pos.z + r - 0.0012f}; // settles 1.2 mm into the dish
	const float t = g_arrival.t;
	const float u = std::min(t / kThunkS, 1.0f);
	const float decay = std::exp(-4.0f * u) * (1.0f - u);
	const V3 d = g_arrival.p0 - c;
	const float ang = 7.0f * u;
	const float ca = std::cos(ang), sa = std::sin(ang);
	pos = c + V3{(ca * d.x - sa * d.y) * decay, (sa * d.x + ca * d.y) * decay, d.z * decay};
	// spin about z, slowing to rest
	const float spin = 9.0f * (1.0f - std::exp(-t / 0.18f)) * 0.18f;
	const float h = 0.5f * spin;
	const float sz = std::sin(h), cz = std::cos(h);
	const float *a = g_arrival.q0;
	q[0] = cz * a[0] + sz * a[1];
	q[1] = cz * a[1] - sz * a[0];
	q[2] = cz * a[2] + sz * a[3];
	q[3] = cz * a[3] - sz * a[2];
	return true;
}

void
step_sim(float dt, const SensorSnapshot &snap, int rotation)
{
	if (!g_sim) return;
	update_fx(dt);
	marble::Input in{};
	// TYPE_GRAVITY points away from the ground; the contract wants the
	// acceleration of gravity (flat, screen up: (0,0,-9.81)).
	const V3 gc = remap_to_contract(snap.gravity_up, rotation) * -1.0f;
	// Contract (screen) frame -> level frame: undo the portrait rotation.
	const float c = std::cos(g_level_rot), sn = std::sin(g_level_rot);
	auto to_level = [&](V3 v) { return V3{c * v.x + sn * v.y, -sn * v.x + c * v.y, v.z}; };
	const V3 g = to_level(gc);
	in.gravity = {g.x, g.y, g.z};
	auto set_accel = [&](V3 device) {
		const V3 a = to_level(remap_to_contract(device, rotation));
		in.linear_accel = {a.x, a.y, a.z};
	};
	set_accel(g_motion_now[g_jolt_src]);

	// ---- tilt source switch (four-finger tap or launch option).
	const int want_src = g_tilt_src_req.load();
	if (want_src != g_tilt_src) {
		g_tilt_src = want_src;
		g_tilt_x = g_tilt_y = g_tilt_vx = g_tilt_vy = 0;
		g_thump_until_ns = g_thump_watch_ns = 0;
		g_thump_seen = g_thump_req.load();
		if (g_tilt_src == kTiltTouch) {
			const marble::Vec3 flat{0, 0, -9.81f};
			g_sim->recalibrate(flat); // flat = level: true-gravity mode, no tare
		} else {
			if (g_table) apply_table_tuning(); // real gravity again
			else g_sim->recalibrate(in.gravity); // the pose the device is in now becomes level
		}
		LOGW("tilt source: %s (%s)", g_tilt_src == kTiltTouch ? "TOUCH" : "IMU",
		     g_tilt_src == kTiltTouch ? "one-finger drag tilts, second finger = thump, four-finger tap = back to IMU"
		                              : "device tilt, real gravity");
		haptic_pulse(HapticType::Event, 0.6f, 0.0f);
	}
	if (g_tilt_src == kTiltTouch) {
		// Target tilt from the finger (soft knee: ~84 % of max at 40 % of the short side).
		float tx = 0, ty = 0;
		if (g_touch_down.load()) {
			const float fx = g_touch_fx.load(), fy = g_touch_fy.load();
			const float r = std::sqrt(fx * fx + fy * fy) / kTouchFullFrac;
			if (r > 1e-4f) {
				const float th = kTouchTiltMaxDeg * 0.0174533f * r / std::pow(1.0f + r * r * r * r, 0.25f);
				tx = th * fx / (r * kTouchFullFrac);
				ty = th * fy / (r * kTouchFullFrac);
			}
		}
		// Critically damped spring toward the target, exact for this dt.
		auto spring = [&](float &x, float &v, float target) {
			const float w = kTouchSpringW, e = std::exp(-w * dt);
			const float x0 = x - target, c = v + w * x0;
			x = target + (x0 + c * dt) * e;
			v = (c - w * (x0 + c * dt)) * e;
		};
		spring(g_tilt_x, g_tilt_vx, tx);
		spring(g_tilt_y, g_tilt_vy, ty);
		// World gravity (into the screen) in the tilted board frame: R^T (0,0,-g),
		// R = rotation about z x d by |t| (the downhill side goes away from the viewer).
		const float th = std::sqrt(g_tilt_x * g_tilt_x + g_tilt_y * g_tilt_y);
		V3 gb{0, 0, -9.81f};
		if (th > 1e-6f) {
			const float dx = g_tilt_x / th, dy = g_tilt_y / th, sth = std::sin(th), cth = std::cos(th);
			gb = V3{9.81f * sth * dx, 9.81f * sth * dy, -9.81f * cth};
		}
		const V3 gl = to_level(gb);
		in.gravity = {gl.x, gl.y, gl.z};
		in.linear_accel = {0, 0, 0};
		static uint32_t s_tilt_log = 0;
		static float s_last_logged = -1;
		if (std::fabs(th - s_last_logged) > 0.0175f && s_tilt_log++ < 2000) {
			s_last_logged = th;
			LOGI("touch tilt: %.1f deg toward (%.2f, %.2f) (finger %s, offset %.2f/%.2f of the short side)",
			     th * 57.2958f, th > 1e-6f ? g_tilt_x / th : 0.0f, th > 1e-6f ? g_tilt_y / th : 0.0f,
			     g_touch_down.load() ? "down" : "up", g_touch_fx.load(), g_touch_fy.load());
		}
	}
	if (g_recalibrate.load() && g_tilt_src == kTiltTouch) {
		g_recalibrate.store(false); // no IMU pose to take in touch mode
		LOGI("recalibrate ignored: touch tilt mode");
	}
	bool gn_ok = false;
	{
		const float gn = std::sqrt(g.x * g.x + g.y * g.y + g.z * g.z);
		gn_ok = gn > 5.0f; // a real gravity sample has arrived
		g_raw_tilt_deg = gn > 1e-3f ? std::acos(std::min(1.0f, std::max(-1.0f, -g.z / gn))) * 57.2958f : 0.0f;
	}
	if (!g_table_decided && gn_ok) {
		// Table mode is the only IMU mode. `table 0` (test option) brings back the old
		// behaviour: the start pose or a held pose becomes level, a double tap re-levels.
		g_table_decided = true;
		g_table_req.store(g_table_opt != 0);
	}
	if (g_recalibrate.exchange(false) && !g_table_req.load()) {
		g_sim->recalibrate(in.gravity);
		LOGI("recalibrate (double tap): gravity now (%.2f, %.2f, %.2f) (level frame)", g.x, g.y, g.z);
	}
	if (g_tilt_src == kTiltImu && g_table_req.load() != g_table) {
		g_table = g_table_req.load();
		apply_table_tuning();
		LOGW("table mode %s (device %.1f deg from flat)", g_table ? "ON: flat is level, no re-levelling" : "off", g_raw_tilt_deg);
		haptic_pulse(HapticType::Event, g_table ? 0.8f : 0.4f, 0.0f);
	}
	if (g_restart.exchange(false)) {
		g_sim->reset();
		build_lift_draws();
		apply_lift_start();
		for (GemDraw &gd : g_gem_draws) {
			gd.visible = true;
			gd.burst = -1;
		}
		g_exit_fx.marks_lit = 0;
		g_exit_fx.open = 0;
		g_open_target = g_level.gems().empty() ? 1.0f : 0.0f;
		g_arrival = Arrival{};
		g_win_timer = -1.0f;
		LOGI("restart (three-finger tap): level %d '%s'", g_level_index, g_level.name().c_str());
	}
	// Every motion sample since the last frame, in order, each held for its own
	// timestamp spacing (a 20-60 ms jolt is several samples; feeding only the
	// latest value once per frame would smear or miss it). The sim runs on the
	// sensor clock, up to "now" minus nothing (samples newer than now wait).
	MotionSample ms[256];
	std::vector<MotionSample> samples;
	samples.swap(g_motion_hold);
	size_t got;
	while ((got = g_sensors.drain_motion(ms, 256)) > 0) samples.insert(samples.end(), ms, ms + got);
	timespec tsp;
	clock_gettime(CLOCK_BOOTTIME, &tsp);
	const int64_t target = (int64_t)tsp.tv_sec * 1000000000LL + tsp.tv_nsec;
	if (g_sim_clock_ns == 0 || target - g_sim_clock_ns > 100'000'000 || target < g_sim_clock_ns) {
		g_sim_clock_ns = target - (int64_t)(dt * 1e9f); // first frame, or after a pause: one frame's worth
	}
	// Win pause: the ball rests, then the next level loads (render_frame).
	if (g_win_timer >= 0.0f) {
		for (const MotionSample &m : samples) g_motion_now[m.kind & 1] = m.accel;
		g_sim_clock_ns = target;
		g_win_timer += dt;
		audio_set_roll(0, AudioSurface::None, 0);
		return;
	}
	double stepped = 0;
	if (g_tilt_src == kTiltTouch) {
		for (const MotionSample &m : samples) g_motion_now[m.kind & 1] = m.accel; // IMU ignored
		static float s_next_autothump = -1;
		if (g_autothump_s > 0) {
			if (s_next_autothump < 0) s_next_autothump = g_level_time_s + g_autothump_s;
			if (g_level_time_s >= s_next_autothump) {
				s_next_autothump = g_level_time_s + g_autothump_s;
				g_thump_req.fetch_add(1);
			}
		}
		const int req = g_thump_req.load();
		if (req != g_thump_seen) {
			g_thump_seen = req;
			g_thump_until_ns = g_sim_clock_ns + (int64_t)(kThumpS * 1e9f);
			g_thump_watch_ns = g_sim_clock_ns + 1'000'000'000LL;
			g_thump_z0 = g_thump_zmax = g_sim->ball_center().z;
			g_thump_left = false;
			LOGW("thump: %.1f g for %.0f ms along the board normal (ball z %.1f mm, %s)", kThumpG, kThumpS * 1e3f,
			     g_thump_z0 * 1e3f, g_sim->on_surface() ? "on a surface" : "in the air");
			haptic_pulse(HapticType::Land, 0.8f, 0.0f);
		}
		while (target > g_sim_clock_ns) {
			int64_t next = std::min(target, g_sim_clock_ns + 2'000'000);
			if (g_thump_until_ns > g_sim_clock_ns && g_thump_until_ns < next) next = g_thump_until_ns;
			// Pseudo-force = -linear_accel: an upward (board-normal) push of kThumpG g.
			const float a = g_thump_until_ns > g_sim_clock_ns ? -kThumpG * 9.81f : 0.0f;
			in.linear_accel = {0, 0, a};
			const double h = (next - g_sim_clock_ns) / 1e9;
			g_sim->step(in, (float)h);
			stepped += h;
			g_sim_clock_ns = next;
			if (g_thump_watch_ns > g_sim_clock_ns) {
				const float z = g_sim->ball_center().z;
				g_thump_zmax = std::max(g_thump_zmax, z);
				if (!g_thump_left && !g_sim->on_surface()) {
					g_thump_left = true;
					LOGW("thump: ball left the surface");
				}
			} else if (g_thump_watch_ns != 0) {
				g_thump_watch_ns = 0;
				LOGW("thump: ball rose %.1f mm (z %.1f -> peak %.1f mm), now %s at z %.1f mm", (g_thump_zmax - g_thump_z0) * 1e3f,
				     g_thump_z0 * 1e3f, g_thump_zmax * 1e3f, g_sim->on_surface() ? "on a surface" : "in the air",
				     g_sim->ball_center().z * 1e3f);
			}
		}
		samples.clear();
	}
	for (const MotionSample &m : samples) {
		if (m.ts_ns > target) {
			g_motion_hold.push_back(m);
			continue;
		}
		if (m.ts_ns > g_sim_clock_ns) {
			const double h = (m.ts_ns - g_sim_clock_ns) / 1e9;
			g_sim->step(in, (float)h); // the previous sample's value until this one
			stepped += h;
			g_sim_clock_ns = m.ts_ns;
		}
		g_motion_now[m.kind & 1] = m.accel;
		if ((m.kind & 1) == g_jolt_src) set_accel(m.accel);
	}
	if (target > g_sim_clock_ns) {
		const double h = (target - g_sim_clock_ns) / 1e9;
		g_sim->step(in, (float)h);
		stepped += h;
		g_sim_clock_ns = target;
	}
	g_level_time_s += (float)stepped;
	if (g_autowin_s > 0 && g_level_time_s >= g_autowin_s) {
		LOGW("test hook: autowin -> win pause on level %d '%s'", g_level_index, g_level.name().c_str());
		audio_impact(AudioImpact::Win, 1.0f, 0.0f);
		g_win_timer = 0.0f;
		return;
	}

	marble::Event ev[64];
	size_t n;
	while ((n = g_sim->poll_events(ev, 64)) > 0) {
		for (size_t i = 0; i < n; ++i) {
			const marble::Event &e = ev[i];
			g_stats.events[(int)e.type & 15]++;
			audio_on_event(e);
			switch (e.type) {
			case marble::EventType::WallHit:
			case marble::EventType::FloorHit:
			case marble::EventType::LidHit:
			case marble::EventType::Land:
				if (e.type == marble::EventType::LidHit && g_cfg.lid_ripple) {
					g_ripple_pos = V3{e.pos.x, e.pos.y, g_level.lid_z()};
					g_ripple_age = 0;
				}
				// Strongest hit of the frame wins (flushed after the event loop); a
				// landing always buzzes, even a soft one (a hop ends in Land).
				haptic_collect(e.type == marble::EventType::WallHit    ? HapticType::Wall
				               : e.type == marble::EventType::FloorHit ? HapticType::Floor
				               : e.type == marble::EventType::LidHit   ? HapticType::Lid
				                                                        : HapticType::Land,
				               e.impulse);
				if (e.type == marble::EventType::Land) {
					LOGI("event Land on %d impulse %.4f N*s", e.id, e.impulse);
					if (g_lift_flying && !g_sim->lift_in_flight()) {
						g_lift_flying = false;
						g_lift_fx.land_pos = V3{e.pos.x, e.pos.y, e.pos.z + 0.0002f};
						g_lift_fx.land_age = 0;
						audio_impact(AudioImpact::LiftLand, 1.0f, pan_of(e.pos, g_last_scale));
						LOGW("lift landing: on solid %d at (%.1f, %.1f, %.1f) mm", e.id, e.pos.x * 1e3f, e.pos.y * 1e3f,
						     e.pos.z * 1e3f);
					}
				}
				break;
			case marble::EventType::GemCollected:
				if (e.id >= 0 && (size_t)e.id < g_gem_draws.size()) {
					GemDraw &gd = g_gem_draws[(size_t)e.id];
					gd.visible = false;
					if (g_cfg.crystal & kCrystalBurst) gd.burst = 0;
					if (e.id < 16) g_exit_fx.marks_lit |= 1u << e.id;
					if ((g_cfg.exit & kExitState) && g_level.has_exit()) {
						g_glint_from = gd.pos;
						const marble::Vec3 xp = g_level.exit().pos;
						g_glint_to = V3{xp.x, xp.y, xp.z + 0.0005f};
						g_glint_t = 0;
					}
				}
				if (g_sim->all_gems_collected()) g_open_target = 1.0f;
				LOGI("event GemCollected %d (%zu/%zu)", e.id, g_sim->gems_collected(), g_level.gems().size());
				haptic_hit(0.004f);
				break;
			case marble::EventType::Drop: LOGI("event Drop through hole %d at %.3f m/s", e.id, e.impulse); break;
			case marble::EventType::LiftLaunch:
				g_lift_flying = true;
				g_lift_fx.burst_pos = V3{e.pos.x, e.pos.y, e.pos.z + g_level.ball_radius()};
				g_lift_fx.burst_age = 0;
				g_lift_fx.trail_n = 0;
				haptic_pulse(HapticType::Thunk, 1.0f, e.impulse);
				LOGW("event LiftLaunch: pad %d at %.3f m/s (%s)", e.id, e.impulse,
				     g_tilt_src == kTiltTouch ? "touch mode" : "IMU mode");
				break;
			case marble::EventType::ExitReached: {
				LOGI("event ExitReached: level %d '%s' complete (%zu/%zu gems); next level in %.1f s", g_level_index,
				     g_level.name().c_str(), g_sim->gems_collected(), g_level.gems().size(), kWinPauseS);
				g_win_timer = 0.0f;
				if (g_cfg.exit & kExitArrive) {
					const marble::Vec3 bc = g_sim->ball_center();
					const marble::Quat bq = g_sim->ball_rotation();
					g_arrival = Arrival{};
					g_arrival.active = true;
					g_arrival.p0 = V3{bc.x, bc.y, bc.z};
					g_arrival.q0[0] = bq.x;
					g_arrival.q0[1] = bq.y;
					g_arrival.q0[2] = bq.z;
					g_arrival.q0[3] = bq.w;
				} else {
					haptic_hit(0.005f);
				}
				break;
			}
			default: break;
			}
		}
	}
	haptic_flush();
	const marble::Vec3 v = g_sim->ball_velocity();
	const float speed = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
	audio_set_roll(speed, rolling_surface(), pan_of(g_sim->ball_center(), g_last_scale));
}

void
log_stats(int64_t now, const SensorSnapshot &snap, int rotation, const XrViewDisplayRawDXR &raw, bool raw_valid)
{
	const double secs = (now - g_stats.window_start_ns) / 1e9;
	if (secs < 5.0) return;
	const double fps = g_stats.frames / secs;
	const double cpu_avg = g_stats.frames ? g_stats.cpu_ms_sum / g_stats.frames : 0;
	const double int_avg = g_stats.frames ? g_stats.interval_ms_sum / g_stats.frames : 0;
	const V3 g = remap_to_contract(snap.gravity_up, rotation) * -1.0f;
	const double grav_hz = (snap.gravity_count - g_stats.last_grav) / secs;
	const double lin_hz = (snap.linear_count - g_stats.last_lin) / secs;
	const double rot_hz = (snap.rotation_count - g_stats.last_rot) / secs;
	const double acc_hz = (snap.accel_count - g_stats.last_acc) / secs;
	const double n = g_stats.frames ? (double)g_stats.frames : 1.0;
	LOGI("stats: %.1f fps (%u rendered), frame interval avg %.2f max %.2f ms, %u intervals > 25 ms, mode '%s' %u views, "
	     "%u haptic pulses",
	     fps, g_stats.rendered, int_avg, g_stats.interval_ms_max, g_stats.long_intervals, active_mode().name,
	     active_view_count(), g_haptic_count);
	g_haptic_count = 0;
	LOGI("cpu: xrWaitFrame %.2f/%.2f ms, app work+submit %.2f/%.2f ms, xrEndFrame %.2f/%.2f ms (avg/max), "
	     "waitFrame-return..endFrame-return avg %.2f max %.2f ms",
	     g_stats.wait_ms_sum / n, g_stats.wait_ms_max, g_stats.work_ms_sum / n, g_stats.work_ms_max,
	     g_stats.end_ms_sum / n, g_stats.end_ms_max, cpu_avg, g_stats.cpu_ms_max);
	{
		const GpuTimes gt = g_renderer.take_gpu_times();
		if (gt.available && gt.samples > 0) {
			LOGI("gpu: frame %.2f ms avg %.2f max (timestamps, %u frames): cube %.2f (%u faces/frame), main pass %.2f, "
			     "upscale pass %.2f ms avg",
			     gt.frame_ms_avg, gt.frame_ms_max, gt.samples, gt.cube_ms_avg, g_renderer.cube_faces_per_frame(),
			     gt.main_ms_avg, gt.up_ms_avg);
		} else {
			LOGI("gpu: no timestamp samples this window");
		}
		LOGI("audio: %d Hz, %ld callbacks so far, level %d '%s'%s", audio_sample_rate(), audio_callbacks(),
		     g_level_index, g_level.name().c_str(), g_win_timer >= 0 ? " (win pause)" : "");
	}
	LOGI("sensors: gravity(contract) (%.2f, %.2f, %.2f) m/s2 @ %.0f Hz [%s], accelerometer @ %.0f Hz, linear @ %.0f Hz, "
	     "game-rot @ %.0f Hz, rotation %d, jolt source %s",
	     g.x, g.y, g.z, grav_hz, g_sensors.gravity_source(), acc_hz, lin_hz, rot_hz, rotation,
	     g_jolt_src ? "linear" : "raw-gravity");
	if (g_sim) {
		const marble::Vec3 c = g_sim->ball_center();
		const marble::Vec3 eg = g_sim->effective_gravity();
		LOGI("sim: ball (%.4f, %.4f, %.4f) on_surface %d, tilt %.1f deg, g_eff (%.2f, %.2f, %.2f), gems %zu/%zu, "
		     "events wall %u floor %u land %u drop %u roll %u",
		     c.x, c.y, c.z, (int)g_sim->on_surface(), g_sim->effective_tilt_deg(), eg.x, eg.y, eg.z,
		     g_sim->gems_collected(), g_level.gems().size(), g_stats.events[(int)marble::EventType::WallHit],
		     g_stats.events[(int)marble::EventType::FloorHit], g_stats.events[(int)marble::EventType::Land],
		     g_stats.events[(int)marble::EventType::Drop], g_stats.events[(int)marble::EventType::RollTick]);
	}
	if (raw_valid) {
		const uint32_t e1 = raw.eyeCountOutput >= 2 ? 1 : 0;
		LOGI("view: canvas %.4fx%.4f m (%dx%d px), tracking %d, eye centre (%.3f, %.3f, %.3f) m", raw.canvasSizeMeters.width,
		     raw.canvasSizeMeters.height, raw.canvasRectPx.extent.width, raw.canvasRectPx.extent.height,
		     (int)raw.isTracking, 0.5f * (raw.rawEyes[0].x + raw.rawEyes[e1].x),
		     0.5f * (raw.rawEyes[0].y + raw.rawEyes[e1].y), 0.5f * (raw.rawEyes[0].z + raw.rawEyes[e1].z));
	}
	g_stats = FrameStats{};
	g_stats.window_start_ns = now;
	g_stats.last_grav = snap.gravity_count;
	g_stats.last_lin = snap.linear_count;
	g_stats.last_rot = snap.rotation_count;
	g_stats.last_acc = snap.accel_count;
}

// Frame inset. A point at lateral a and height z (in front of the glass) seen
// from an eye offset e at distance D lands at a + (a + e) z / (D - z), so it
// stays on screen (half extent W) iff a <= W - z (W + e) / D. The parts in front
// of the glass are the rim (outer edge at lid_z + offset) and the frame edge (at
// the offset), with the chamfer down to the glass plate. Returns the largest
// level scale that keeps them inside for the head range, on both axes.
struct FitResult
{
	float scale = 1, free_scale = 1, margin_x_mm = 0, margin_y_mm = 0;
};
// lift_rad > 0 (touch tilt mode): the board may tilt by up to this angle in any
// direction about the screen centre, which raises a corner at radius rho by up
// to rho sin(lift); the check uses that raised height at the full lateral extent
// (conservative: the lateral extent shrinks by cos(lift) at the same time).
FitResult
fit_level(float canvas_w, float canvas_h, bool rotated, float depth_m, float lift_rad = 0.0f)
{
	FitResult r;
	const float D = g_view_mm * 1e-3f;
	// Level axes -> screen half extents and head offsets.
	const float Wl[2] = {0.5f * (rotated ? canvas_h : canvas_w), 0.5f * (rotated ? canvas_w : canvas_h)};
	const float El[2] = {(rotated ? g_head_y_mm : g_head_x_mm) * 1e-3f, (rotated ? g_head_x_mm : g_head_y_mm) * 1e-3f};
	const float rim[2] = {g_rim_hw, g_rim_hh}, frame[2] = {g_frame_hw, g_frame_hh};
	const float top = g_frame_mm > 0.0f ? frame_top_z(g_level) : g_level.lid_z();
	const float sl = std::sin(lift_rad);
	const float lift_r = sl * std::sqrt(g_rim_hw * g_rim_hw + g_rim_hh * g_rim_hh);
	const float lift_f = sl * std::sqrt(g_frame_hw * g_frame_hw + g_frame_hh * g_frame_hh);
	const float lift_b = sl * 0.5f * std::sqrt(g_level.interior_width() * g_level.interior_width() +
	                                           g_level.interior_height() * g_level.interior_height());
	const float zr = std::max(0.0f, top + depth_m + lift_r), zf = std::max(0.0f, depth_m + lift_f);
	// With frame_mm the ball can rise above the frame (up to lid_z): check its
	// highest reachable point at its outermost reachable position too.
	const float br = g_level.ball_radius();
	const float half[2] = {0.5f * g_level.interior_width(), 0.5f * g_level.interior_height()};
	r.scale = 1e9f;
	r.free_scale = 1e9f;
	for (int k = 0; k < 2; ++k) {
		const float g = (Wl[k] + El[k]) / D;
		const float base = frame[k] + kChamferWidth;
		r.free_scale = std::min(r.free_scale, Wl[k] / base);
		r.scale = std::min({r.scale, Wl[k] / base, Wl[k] / (rim[k] + zr * g), Wl[k] / (frame[k] + zf * g)});
		if (g_frame_mm > 0.0f) {
			const float zt = std::max(0.0f, g_level.lid_z() + depth_m + lift_b);      // ball top, centre at hw - r
			const float ze = std::max(0.0f, g_level.lid_z() - br + depth_m + lift_b); // ball edge at hw
			r.scale = std::min({r.scale, Wl[k] / (half[k] - br + zt * g), Wl[k] / (half[k] + ze * g)});
		}
	}
	// Margin actually left at the rim (screen mm), per screen axis.
	const float mlx = (Wl[0] - rim[0] * r.scale) * 1e3f, mly = (Wl[1] - rim[1] * r.scale) * 1e3f;
	r.margin_x_mm = rotated ? mly : mlx;
	r.margin_y_mm = rotated ? mlx : mly;
	return r;
}

// Depth offset after the inset clamp: the board may shrink at most ~20 % below
// its no-inset fit; a larger forward offset is clamped (logged).
float
clamp_depth_for_inset(float canvas_w, float canvas_h, bool rotated, float want_mm)
{
	auto ok = [&](float mm) {
		const FitResult f = fit_level(canvas_w, canvas_h, rotated, mm * 1e-3f);
		return f.scale >= 0.8f * f.free_scale;
	};
	if (want_mm <= 0 || ok(want_mm)) return want_mm;
	float lo = 0, hi = want_mm;
	for (int i = 0; i < 20; ++i) {
		const float mid = 0.5f * (lo + hi);
		(ok(mid) ? lo : hi) = mid;
	}
	return lo;
}

// Touch tilt mode: the requested depth if the tilted board still fits at >= 80 %
// of its no-inset size, else the largest depth (down to 40 mm behind the glass)
// that does: the board is pushed back first, and only then shrinks.
float
touch_depth_for_inset(float canvas_w, float canvas_h, bool rotated, float want_mm, float lift_rad)
{
	auto ok = [&](float mm) {
		const FitResult f = fit_level(canvas_w, canvas_h, rotated, mm * 1e-3f, lift_rad);
		return f.scale >= 0.8f * f.free_scale;
	};
	if (ok(want_mm)) return want_mm;
	float lo = -40.0f, hi = want_mm;
	if (!ok(lo)) return lo;
	for (int i = 0; i < 24; ++i) {
		const float mid = 0.5f * (lo + hi);
		(ok(mid) ? lo : hi) = mid;
	}
	return lo;
}

void
save_depth(float mm)
{
	if (g_depth_file.empty()) return;
	FILE *f = std::fopen(g_depth_file.c_str(), "w");
	if (f) {
		std::fprintf(f, "%.2f\n", mm);
		std::fclose(f);
	}
}

void
load_depth()
{
	if (g_depth_file.empty()) return;
	FILE *f = std::fopen(g_depth_file.c_str(), "r");
	float mm = kDepthDefaultMm;
	if (f) {
		if (std::fscanf(f, "%f", &mm) != 1) mm = kDepthDefaultMm;
		std::fclose(f);
	}
	mm = std::min(std::max(mm, kDepthMinMm), kDepthMaxMm);
	g_depth_mm.store(mm);
	LOGI("depth offset: %.1f mm (level units) %s", mm, f ? "from the saved setting" : "default");
}

void
render_frame()
{
	push_window_geometry();

	XrFrameWaitInfo wi = {XR_TYPE_FRAME_WAIT_INFO};
	XrFrameState fs = {XR_TYPE_FRAME_STATE};
	const int64_t t_wait = now_ns();
	XrResult res = xrWaitFrame(g_session, &wi, &fs);
	if (res != XR_SUCCESS) {
		log_xr("xrWaitFrame", res);
		return;
	}
	const int64_t t_start = now_ns();
	if (g_adpf && !g_adpf_started) {
		g_adpf_started = true;
		perf_hint::start(fs.predictedDisplayPeriod > 0 ? fs.predictedDisplayPeriod : 16666667);
	} else if (perf_hint::active()) {
		perf_hint::set_target(fs.predictedDisplayPeriod);
	}

	// Steady dt from the runtime's display clock.
	float dt = 1.0f / 60.0f;
	if (g_last_display_time != 0 && fs.predictedDisplayTime > g_last_display_time) {
		dt = (float)((fs.predictedDisplayTime - g_last_display_time) / 1e9);
	}
	dt = std::min(std::max(dt, 0.0f), 0.1f);
	g_last_display_time = fs.predictedDisplayTime;
	g_time_s += dt;

	// Latest sensor sample (never waits on the sensor thread beyond a mutex).
	const SensorSnapshot snap = g_sensors.latest();
	const int rotation = g_display_rotation.load();
	step_sim(dt, snap, rotation);
	if (g_win_timer >= 0.0f && !g_prefetch_thread.joinable() && !g_prefetch_result) {
		start_level_prefetch(g_level_index + 1); // built on a worker during the win pause
	}
	if (g_win_timer >= kWinPauseS) {
		std::unique_ptr<LoadedLevel> next = finish_level_prefetch();
		if (next) {
			apply_level(std::move(next));
		} else {
			load_game_level(g_level_index + 1);
		}
	}
	if (g_level_dirty && g_renderer_ready) {
		upload_level_geometry(); // no GPU wait: buffers now, lightmap copy in this frame's command buffer
	}

	// Rendering mode: ask for 3D once, eased through dxr::ModeSwitch (INV-2.9).
	int32_t want = -1;
	if (!g_requested_3d && g_session_running && g_mode_count > 0) {
		g_requested_3d = true;
		const int32_t m3d = preferred_3d_mode();
		if (m3d >= 0 && (uint32_t)m3d != g_current_mode.load()) {
			want = m3d;
			LOGI("requesting 3D rendering mode %d (%s)", m3d, g_modes[m3d].name);
		}
	}
	const dxr::ModeSwitchFrame msf =
	    g_mode_switch.step(dt, want, g_mode_count, g_mode_view_counts, g_current_mode.load(), 1.0f, 1.0f);
	if (msf.fire && g_pfnRequestMode != nullptr) {
		log_xr("xrRequestDisplayRenderingModeDXR", g_pfnRequestMode(g_session, msf.mode));
	}

	XrFrameBeginInfo bi = {XR_TYPE_FRAME_BEGIN_INFO};
	res = xrBeginFrame(g_session, &bi);
	if (res != XR_SUCCESS) {
		log_xr("xrBeginFrame", res);
		return;
	}

	const uint32_t submit_views = active_view_count();
	uint32_t rw = 0, rh = 0, cols = 1, rows = 1;
	active_tile_dims(&rw, &rh, &cols, &rows);

	// Fixed display rig: identity pose (glass = rig plane at z = 0) and a
	// virtual display height equal to the canvas's PHYSICAL height, so m2v = 1
	// and scene units are metres. The canvas size comes from the previous
	// frame's raw readback; before the first, the panel size in the held
	// orientation.
	float canvas_w = g_last_canvas_m_w, canvas_h = g_last_canvas_m_h;
	if (canvas_w <= 0 || canvas_h <= 0) {
		const float big = std::max(g_display_m_w, g_display_m_h), small = std::min(g_display_m_w, g_display_m_h);
		const bool portrait = is_portrait();
		canvas_w = portrait ? small : big;
		canvas_h = portrait ? big : small;
	}
	if (canvas_w <= 0 || canvas_h <= 0) {
		canvas_w = 0.155f;
		canvas_h = 0.072f;
	}

	XrDisplayRigDXR rig = {XR_TYPE_DISPLAY_RIG_DXR};
	rig.pose.orientation = {0, 0, 0, 1};
	rig.pose.position = {0, 0, 0};
	rig.virtualDisplayHeight = canvas_h;
	rig.ipdFactor = msf.ipd;
	rig.parallaxFactor = msf.parallax;
	rig.perspectiveFactor = 1.0f;

	XrViewDisplayRawDXR raw = {XR_TYPE_VIEW_DISPLAY_RAW_DXR};
	XrViewState vs = {XR_TYPE_VIEW_STATE};
	if (g_has_view_rig) vs.next = &raw;
	XrViewLocateInfo li = {XR_TYPE_VIEW_LOCATE_INFO};
	li.viewConfigurationType = g_view_config_type;
	li.displayTime = fs.predictedDisplayTime;
	li.space = g_app_space;
	if (g_has_view_rig) li.next = &rig;
	XrView views[kMaxViews];
	for (auto &v : views) v = {XR_TYPE_VIEW};
	uint32_t located = 0;
	// Exactly ONE xrLocateViews per frame, every frame, at this fixed point.
	res = xrLocateViews(g_session, &li, &vs, g_max_view_count, &located, views);
	const bool raw_valid = res == XR_SUCCESS && g_has_view_rig && raw.canvasSizeMeters.height > 0;
	if (raw_valid) {
		g_last_canvas_m_w = raw.canvasSizeMeters.width;
		g_last_canvas_m_h = raw.canvasSizeMeters.height;
		if (raw.isTracking != (XrBool32)g_stats.last_tracking) {
			LOGI("viewer tracking %s at device tilt %.1f deg from flat%s", raw.isTracking ? "LOCKED" : "lost (nominal viewer)",
			     g_raw_tilt_deg, g_table ? ", table mode" : "");
		}
		g_stats.last_tracking = raw.isTracking != 0;
	}

	XrCompositionLayerProjectionView pv[kMaxViews] = {};
	uint32_t layer_views = submit_views;
	bool rendered = false;
	if (fs.shouldRender && res == XR_SUCCESS && located >= submit_views && g_renderer_ready) {
		// Fit the level (plus a thin margin) into the canvas, uniformly. In
		// portrait the level turns 90 degrees so its long axis stays along the
		// panel's long axis (not shrunk to the short one).
		const float W = g_level.interior_width() + 2 * kFitMargin, H = g_level.interior_height() + 2 * kFitMargin;
		const bool canvas_portrait = canvas_h > canvas_w;
		const bool level_portrait = H > W;
		const float rot = (canvas_portrait != level_portrait) ? 1.57079633f : 0.0f;
		if (rot != g_level_rot) {
			LOGI("level orientation: %s (canvas %.4fx%.4f m)", rot != 0 ? "rotated 90 deg (portrait)" : "as authored",
			     canvas_w, canvas_h);
			g_level_rot = rot;
		}
		(void)W;
		(void)H;
		// Depth offset (requested, clamped so the inset never shrinks the board by
		// more than ~20 %), then the largest scale that keeps everything in front
		// of the glass inside the screen for the head range.
		const float want_mm = g_depth_mm.load();
		const bool touch_tilt = g_tilt_src == kTiltTouch;
		const float lift = touch_tilt ? kTouchTiltMaxDeg * 0.0174533f : 0.0f;
		const float depth_mm = touch_tilt ? touch_depth_for_inset(canvas_w, canvas_h, rot != 0, want_mm, lift)
		                                  : clamp_depth_for_inset(canvas_w, canvas_h, rot != 0, want_mm);
		const FitResult fit = fit_level(canvas_w, canvas_h, rot != 0, depth_mm * 1e-3f, lift);
		const float scale = fit.scale;
		static float s_logged_mm = -1e9f, s_logged_cw = 0;
		static int s_logged_src = -1;
		const bool settled = g_depth_settled.exchange(false);
		if (settled || s_logged_mm < -1e8f || s_logged_cw != canvas_w || s_logged_src != g_tilt_src) {
			s_logged_src = g_tilt_src;
			if (touch_tilt) {
				const FitResult f0 = fit_level(canvas_w, canvas_h, rot != 0, want_mm * 1e-3f);
				LOGW("touch tilt inset: max tilt %.0f deg; depth %.1f mm (requested %.1f), scale %.3f (IMU mode at the "
				     "requested depth: %.3f), board at %.0f%% of its no-inset fit, margin at the rim %.1f / %.1f mm",
				     kTouchTiltMaxDeg, depth_mm, want_mm, fit.scale, f0.scale, 100.0f * fit.scale / fit.free_scale,
				     fit.margin_x_mm, fit.margin_y_mm);
			}
			LOGI("depth offset: %.1f mm (level units; requested %.1f%s), upper deck %.1f mm in front of the glass, lower "
			     "floor %.1f mm behind (physical: x%.3f); frame inset: board at %.0f%% of its no-inset fit, margin at the "
			     "rim %.1f mm (x) / %.1f mm (y) of screen, head range +-%.0f/%.0f mm at %.0f mm",
			     depth_mm, want_mm, depth_mm < want_mm - 0.05f ? ", CLAMPED by the 20% inset limit" : "",
			     (g_deck_top_z * 1e3f + depth_mm) * scale, -(g_level.floor_z() * 1e3f + depth_mm) * scale, scale,
			     100.0f * fit.scale / fit.free_scale, fit.margin_x_mm, fit.margin_y_mm, g_head_x_mm, g_head_y_mm,
			     g_view_mm);
			s_logged_mm = depth_mm;
			s_logged_cw = canvas_w;
			if (settled) save_depth(want_mm);
		}
		g_depth_used_mm = depth_mm;
		g_last_scale = scale;
		g_pan_half_width = 0.5f * canvas_w;
		const float rc = std::cos(rot), rs = std::sin(rot);
		const M3 level_rot = m3_from_cols({rc, rs, 0}, {-rs, rc, 0}, {0, 0, 1});

		FrameInputs in;
		in.views.count = submit_views;
		for (uint32_t i = 0; i < submit_views; ++i) {
			const float ez = views[i].pose.position.z; // identity rig: rig-local = locate space
			const float n = std::max(0.01f, ez - 0.25f);
			const float f = ez + 2.0f;
			in.views.view_proj[i] = mul(proj_from_fov(views[i].fov, n, f), view_from_pose(views[i].pose));
			in.views.cam_pos[i] = V3{views[i].pose.position.x, views[i].pose.position.y, views[i].pose.position.z};
		}
		in.tile_w = rw;
		in.tile_h = rh;
		in.cols = cols;
		in.rows = rows;
		in.level_scale = scale;
		in.level_rot = level_rot;
		in.z_offset = depth_mm * 1e-3f * scale;
		in.glass_to_scene = m4_from_m3_t(level_rot, {0, 0, 0}, scale);
		in.level_to_scene = m4_from_m3_t(level_rot, {0, 0, in.z_offset}, scale);
		if (touch_tilt) {
			// Board-attached geometry tilts about the screen centre on the glass; the
			// glass-anchored bezel (glass_to_scene) and the lighting stay put.
			const float th = std::sqrt(g_tilt_x * g_tilt_x + g_tilt_y * g_tilt_y);
			if (th > 1e-6f) {
				const V3 ax = normalize(V3{-g_tilt_y, g_tilt_x, 0}); // z x downhill
				const float c = std::cos(th), sn = std::sin(th), t = 1 - c;
				const M3 R = m3_from_cols({t * ax.x * ax.x + c, t * ax.x * ax.y + sn * ax.z, t * ax.x * ax.z - sn * ax.y},
				                          {t * ax.x * ax.y - sn * ax.z, t * ax.y * ax.y + c, t * ax.y * ax.z + sn * ax.x},
				                          {t * ax.x * ax.z + sn * ax.y, t * ax.y * ax.z - sn * ax.x, t * ax.z * ax.z + c});
				in.level_rot = mul(R, level_rot);
				in.level_to_scene = mul(m4_from_m3_t(R, {0, 0, 0}), in.level_to_scene);
			}
		}
		in.env_rot = environment_rotation(snap, rotation);
		const marble::Vec3 bc = g_sim->ball_center();
		const marble::Quat bq = g_sim->ball_rotation();
		in.ball_center = V3{bc.x, bc.y, bc.z};
		in.ball_quat[0] = bq.x;
		in.ball_quat[1] = bq.y;
		in.ball_quat[2] = bq.z;
		in.ball_quat[3] = bq.w;
		arrival_ball(in.ball_center, in.ball_quat);
		in.exit_fx = g_exit_fx;
		in.exit_fx.flicker = g_exit_fx.flicker;
		in.ripple_pos = g_ripple_pos;
		in.ripple_age = g_ripple_age;
		in.lifts = &g_lift_fx;
		in.ball_radius = g_level.ball_radius();
		in.gems = &g_gem_draws;
		in.has_exit = g_level.has_exit();
		in.exit_pos = V3{g_level.exit().pos.x, g_level.exit().pos.y, g_level.exit().pos.z};
		in.exit_radius = g_level.exit().radius;
		in.floor_z = g_level.floor_z();
		in.deck_bottom_z = -0.0045f;
		for (const marble::Solid &s : g_level.solids()) {
			if (s.kind == marble::SolidKind::Deck) {
				in.deck_bottom_z = s.min.z;
				break;
			}
		}
		in.time_s = g_time_s;
		{
			const bool held = g_xray_armed.load() && now_ns() - g_xray_t0_ns.load() >= kXrayHoldNs;
			const bool want = held || g_xray_force;
			g_xray_lin = std::min(1.0f, std::max(0.0f, g_xray_lin + (want ? dt : -dt) / kXrayFadeS));
			in.xray = g_xray_lin * g_xray_lin * (3.0f - 2.0f * g_xray_lin);
			if (want != g_xray_on_logged) {
				g_xray_on_logged = want;
				LOGI("x-ray: %s (%s)", want ? "ON" : "off",
				     g_xray_force ? "launch option" : (g_tilt_src == kTiltTouch ? "two-finger hold" : "long press"));
			}
		}

		XrSwapchainImageAcquireInfo acq = {XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
		uint32_t img = 0;
		res = xrAcquireSwapchainImage(g_atlas.swapchain, &acq, &img);
		if (res == XR_SUCCESS) {
			XrSwapchainImageWaitInfo wait = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
			wait.timeout = XR_INFINITE_DURATION;
			res = xrWaitSwapchainImage(g_atlas.swapchain, &wait);
		}
		if (res == XR_SUCCESS) {
			const bool ok = g_renderer.render(img, in); // submits before the release
			XrSwapchainImageReleaseInfo rel = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
			res = xrReleaseSwapchainImage(g_atlas.swapchain, &rel);
			if (ok && res == XR_SUCCESS) {
				for (uint32_t i = 0; i < submit_views; ++i) {
					pv[i].type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
					pv[i].pose = views[i].pose;
					pv[i].fov = views[i].fov;
					pv[i].subImage.swapchain = g_atlas.swapchain;
					pv[i].subImage.imageRect.offset = {(int32_t)((i % cols) * rw), (int32_t)((i / cols) * rh)};
					pv[i].subImage.imageRect.extent = {(int32_t)rw, (int32_t)rh};
					pv[i].subImage.imageArrayIndex = 0;
				}
				// INV-3.4: the layer carries the LOCATED count; the inactive
				// tail aliases view 0's tile.
				DxrAliasInactiveViews(pv, views, located, submit_views);
				layer_views = located;
				rendered = true;
			}
		}
		if (!rendered) log_xr("atlas acquire/wait/release", res);
	} else if (res != XR_SUCCESS) {
		log_xr("xrLocateViews", res);
	}

	XrCompositionLayerProjection layer = {XR_TYPE_COMPOSITION_LAYER_PROJECTION};
	layer.space = g_app_space;
	layer.viewCount = layer_views;
	layer.views = pv;
	const XrCompositionLayerBaseHeader *layers[1] = {reinterpret_cast<const XrCompositionLayerBaseHeader *>(&layer)};
	XrFrameEndInfo ei = {XR_TYPE_FRAME_END_INFO};
	ei.displayTime = fs.predictedDisplayTime;
	ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
	ei.layerCount = rendered ? 1 : 0;
	ei.layers = rendered ? layers : nullptr;
	const int64_t t_endcall = now_ns();
	res = xrEndFrame(g_session, &ei);
	if (res != XR_SUCCESS) log_xr("xrEndFrame", res);

	// Stats.
	const int64_t t_end = now_ns();
	if (perf_hint::active()) {
		const double g = g_renderer.last_gpu_ms();
		perf_hint::report(t_start, t_end - t_start, g > 0 ? (int64_t)(g * 1e6) : -1);
	}
	const double cpu_ms = (t_end - t_start) / 1e6;
	const double wait_ms = (t_start - t_wait) / 1e6, work_ms = (t_endcall - t_start) / 1e6,
	             end_ms = (t_end - t_endcall) / 1e6;
	g_stats.wait_ms_sum += wait_ms;
	g_stats.wait_ms_max = std::max(g_stats.wait_ms_max, wait_ms);
	g_stats.work_ms_sum += work_ms;
	g_stats.work_ms_max = std::max(g_stats.work_ms_max, work_ms);
	g_stats.end_ms_sum += end_ms;
	g_stats.end_ms_max = std::max(g_stats.end_ms_max, end_ms);
	if (g_stats.window_start_ns == 0) g_stats.window_start_ns = t_end;
	if (g_stats.last_frame_ns != 0) {
		const double iv = (t_end - g_stats.last_frame_ns) / 1e6;
		g_stats.interval_ms_sum += iv;
		g_stats.interval_ms_max = std::max(g_stats.interval_ms_max, iv);
		if (iv > 25.0) g_stats.long_intervals++;
	}
	g_stats.last_frame_ns = t_end;
	g_stats.frames++;
	if (rendered) g_stats.rendered++;
	g_stats.cpu_ms_sum += cpu_ms;
	g_stats.cpu_ms_max = std::max(g_stats.cpu_ms_max, cpu_ms);
	log_stats(t_end, snap, rotation, raw, raw_valid);
}

// ─── lifecycle + input ────────────────────────────────────────────────────
void
handle_cmd(struct android_app *app, int32_t cmd)
{
	switch (cmd) {
	case APP_CMD_INIT_WINDOW:
		LOGI("APP_CMD_INIT_WINDOW (window=%p)", (void *)app->window);
		publish_app_surface(app->window);
		apply_hint_buffer_geometry();
		if (g_instance == XR_NULL_HANDLE) {
			const bool ok = create_instance(app) && query_system_and_graphics_reqs() && create_vulkan() &&
			                create_session() && query_display_info_and_modes() && create_swapchain() &&
			                create_reference_space() && create_renderer();
			if (ok) {
				LOGI("bring-up complete; awaiting session state events");
			} else {
				LOGW("bring-up failed; see the log above");
			}
		}
		break;
	case APP_CMD_TERM_WINDOW:
		LOGI("APP_CMD_TERM_WINDOW");
		publish_app_surface(nullptr);
		forget_hint_buffer_geometry();
		break;
	case APP_CMD_RESUME:
		g_sensors.start();
		audio_start();
		break;
	case APP_CMD_PAUSE:
		g_sensors.stop();
		audio_stop();
		break;
	case APP_CMD_DESTROY:
		LOGI("APP_CMD_DESTROY");
		destroy_all();
		break;
	default: break;
	}
}

// One finger: a double tap (two taps < 320 ms apart, < 40 px travel)
// recalibrates. Three fingers down together and lifted within 600 ms restarts
// the level. A gesture that ever had more than one finger is never a tap.
void
process_touch_event(int32_t action, float x, float y, int32_t pointers, int64_t time_ms)
{
	static float down_x = 0, down_y = 0;
	static int64_t last_up_ms = 0, down_ms = 0, three_ms = 0;
	static int32_t max_pointers = 0;
	static bool thump_gesture = false; // touch mode: the second finger came late = thump, not depth drag
	const bool touch_mode = g_tilt_src_req.load() == kTiltTouch;
	// Touch tilt: offset of the primary finger from the window centre.
	auto set_touch = [&](bool down) {
		const WindowRectSample r = g_win_rect;
		const float shortside = (float)std::max(1, std::min(r.w, r.h));
		g_touch_fx.store((x - (r.x + 0.5f * r.w)) / shortside);
		g_touch_fy.store(-(y - (r.y + 0.5f * r.h)) / shortside);
		g_touch_down.store(down);
	};
	if (touch_mode) {
		if (action == AMOTION_EVENT_ACTION_DOWN) {
			thump_gesture = false;
			set_touch(true);
		} else if (action == AMOTION_EVENT_ACTION_MOVE && (pointers == 1 || thump_gesture)) {
			set_touch(true);
		} else if (action == AMOTION_EVENT_ACTION_POINTER_DOWN && pointers == 2 && max_pointers == 1 &&
		           time_ms - down_ms > kThumpSecondFingerMs) {
			thump_gesture = true;
			g_thump_req.fetch_add(1);
		} else if (action == AMOTION_EVENT_ACTION_UP || action == AMOTION_EVENT_ACTION_CANCEL) {
			g_touch_down.store(false);
		} else if (action == AMOTION_EVENT_ACTION_POINTER_DOWN && !thump_gesture) {
			g_touch_down.store(false); // two fingers together: depth drag / taps, no tilt
		}
	}
	// X-ray hold (see the globals): arm, then disarm on movement / any finger change.
	static float xray_x0 = 0, xray_y0 = 0;
	auto xray_arm = [&]() {
		xray_x0 = x;
		xray_y0 = y;
		g_xray_t0_ns.store(now_ns());
		g_xray_armed.store(true);
	};
	if (action == AMOTION_EVENT_ACTION_DOWN) {
		if (!touch_mode) xray_arm(); else g_xray_armed.store(false);
	} else if (action == AMOTION_EVENT_ACTION_POINTER_DOWN) {
		if (touch_mode && pointers == 2 && max_pointers == 1 && time_ms - down_ms <= kThumpSecondFingerMs) xray_arm();
		else g_xray_armed.store(false);
	} else if (action == AMOTION_EVENT_ACTION_MOVE) {
		if (g_xray_armed.load() && std::hypot(x - xray_x0, y - xray_y0) > kXrayMovePx) g_xray_armed.store(false);
	} else {
		g_xray_armed.store(false); // UP, POINTER_UP, CANCEL
	}
	// Two-finger vertical drag: depth offset (up = further out of the screen).
	static bool two_active = false;
	static float two_y0 = 0, two_mm0 = 0;
	if (action == AMOTION_EVENT_ACTION_MOVE && pointers == 2 && max_pointers == 2 && !thump_gesture) {
		if (!two_active) {
			two_active = true;
			two_y0 = y;
			two_mm0 = g_depth_mm.load();
		}
		const float mm = std::min(std::max(two_mm0 + (two_y0 - y) * kDragMmPerPx, kDepthMinMm), kDepthMaxMm);
		g_depth_mm.store(mm);
		return;
	}
	if (two_active && (action == AMOTION_EVENT_ACTION_UP || action == AMOTION_EVENT_ACTION_POINTER_UP ||
	                   action == AMOTION_EVENT_ACTION_CANCEL || pointers != 2)) {
		two_active = false;
		g_depth_settled.store(true); // render thread logs + persists
	}
	if (action == AMOTION_EVENT_ACTION_DOWN) {
		down_x = x;
		down_y = y;
		down_ms = time_ms;
		max_pointers = 1;
		three_ms = 0;
	} else if (action == AMOTION_EVENT_ACTION_POINTER_DOWN) {
		max_pointers = std::max(max_pointers, pointers);
		if (pointers >= 3 && three_ms == 0) three_ms = time_ms;
	} else if (action == AMOTION_EVENT_ACTION_UP) {
		if (max_pointers >= 4) {
			if (time_ms - down_ms < 600) {
				g_tilt_src_req.store(g_tilt_src_req.load() == kTiltTouch ? kTiltImu : kTiltTouch);
			}
			last_up_ms = 0;
			return;
		}
		if (max_pointers >= 3) {
			if (three_ms != 0 && time_ms - down_ms < 600) {
				g_restart.store(true);
			}
			last_up_ms = 0;
			return;
		}
		if (max_pointers > 1) {
			last_up_ms = 0;
			return;
		}
		const float moved = std::fabs(x - down_x) + std::fabs(y - down_y);
		if (moved > 40.0f || time_ms - down_ms >= kXrayHoldNs / 1000000) { // a hold is not a tap
			last_up_ms = 0;
			return;
		}
		const int64_t dt = time_ms - last_up_ms;
		if (last_up_ms != 0 && dt > 0 && dt < 320) {
			g_recalibrate.store(true);
			last_up_ms = 0;
		} else {
			last_up_ms = time_ms;
		}
	} else if (action == AMOTION_EVENT_ACTION_CANCEL) {
		last_up_ms = 0;
		max_pointers = 0;
	}
}

int32_t
handle_input(struct android_app *, AInputEvent *event)
{
	if (AInputEvent_getType(event) != AINPUT_EVENT_TYPE_MOTION) return 0;
	process_touch_event(AMotionEvent_getAction(event) & AMOTION_EVENT_ACTION_MASK, AMotionEvent_getX(event, 0),
	                    AMotionEvent_getY(event, 0), (int32_t)AMotionEvent_getPointerCount(event),
	                    AMotionEvent_getEventTime(event) / 1000000);
	return 1;
}

} // namespace

// ─── JNI bridge (MainActivity) ────────────────────────────────────────────
extern "C" JNIEXPORT void JNICALL
Java_com_displayxr_demo_marble_MainActivity_nativeSetRotation(JNIEnv *, jobject, jint rotation)
{
	g_display_rotation.store(rotation & 3);
	LOGI("display rotation: ROTATION_%d", (int)(rotation & 3) * 90);
}

extern "C" JNIEXPORT void JNICALL
Java_com_displayxr_demo_marble_MainActivity_nativeOnTouch(JNIEnv *, jobject, jint action, jfloat x, jfloat y,
                                                          jint pointerCount, jlong eventTimeMs)
{
	process_touch_event((int32_t)action, (float)x, (float)y, (int32_t)pointerCount, (int64_t)eventTimeMs);
}

extern "C" JNIEXPORT void JNICALL
Java_com_displayxr_demo_marble_MainActivity_nativeSetWindowRect(JNIEnv *, jobject, jint x, jint y, jint w, jint h,
                                                                jint panelW, jint panelH, jint displayId)
{
	g_win_rect.x = x;
	g_win_rect.y = y;
	g_win_rect.w = w;
	g_win_rect.h = h;
	g_win_rect.panel_w = panelW;
	g_win_rect.panel_h = panelH;
	g_win_rect.display_id = displayId;
	g_win_rect_seq.fetch_add(1, std::memory_order_release);
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_displayxr_demo_marble_MainActivity_nativeGetWindowLayoutRequest(JNIEnv *env, jobject, jintArray out)
{
	if (out == nullptr || env->GetArrayLength(out) < 2 || !g_hint_active.load(std::memory_order_acquire)) {
		return JNI_FALSE;
	}
	jint v[2] = {g_hint_layout_w.load(), g_hint_layout_h.load()};
	if (v[0] <= 0 || v[1] <= 0) return JNI_FALSE;
	env->SetIntArrayRegion(out, 0, 2, v);
	return JNI_TRUE;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_displayxr_demo_marble_MainActivity_nativeRuntimeUnavailable(JNIEnv *, jobject)
{
	return g_runtime_unavailable.load() ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_displayxr_demo_marble_MainActivity_nativeXrReady(JNIEnv *, jobject)
{
	return g_instance != XR_NULL_HANDLE ? JNI_TRUE : JNI_FALSE;
}

extern "C" void
android_main(struct android_app *app)
{
	LOGI("DXR Marble: android_main (core: marble_core)");
	app->onAppCmd = handle_cmd;
	app->onInputEvent = handle_input;
	assets_init(app->activity->assetManager);
	init_jni(app);
	if (app->activity->internalDataPath != nullptr) {
		g_depth_file = std::string(app->activity->internalDataPath) + "/depth_offset_mm.txt";
	}
	load_depth();
	if (g_depth_override_mm > -999.0f) {
		g_depth_mm.store(std::min(std::max(g_depth_override_mm, kDepthMinMm), kDepthMaxMm));
		LOGI("depth offset: %.1f mm from the launch option", g_depth_mm.load());
	}
	if (!load_game_level(g_start_level)) {
		LOGE("no level could be loaded; exiting");
		shutdown_jni();
		return;
	}
	g_sensors.set_jolt_log(g_jolt_log);
	g_sensors.start();
	audio_start();
	if (!initialize_loader(app)) {
		LOGE("OpenXR loader init failed");
	}

	while (true) {
		const int timeout = g_session_running ? 0 : 250;
		int events;
		struct android_poll_source *source;
		while (ALooper_pollOnce(timeout, nullptr, &events, (void **)&source) >= 0) {
			if (source != nullptr) source->process(app, source);
			if (app->destroyRequested != 0) {
				destroy_all();
				shutdown_jni();
				return;
			}
			if (g_session_running) break; // one event batch, then a frame
		}
		if (g_instance != XR_NULL_HANDLE) {
			poll_xr_events();
			if (g_exit_requested) {
				destroy_all();
				shutdown_jni();
				return;
			}
			// F-1: frames from READY on, gated on the running flag and a live
			// surface; drawing itself is gated on frameState.shouldRender.
			if (app->window != nullptr && g_session_running) {
				render_frame();
			}
		}
	}
}
