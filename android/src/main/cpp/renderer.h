// SPDX-License-Identifier: Apache-2.0
//
// Forward renderer over the tiled atlas. Per frame, one command buffer:
//   1. the ball's dynamic cubemap: 64 px faces rendered from the ball centre
//      (diffuse-only proxy of the level), mip chain by blits; shared by all
//      eyes; falls back to 2 faces per frame if it measures over ~1 ms GPU;
//   2. the main render pass, two subpasses:
//      0: scene, 4x MSAA HDR colour + depth (transient, lazily allocated where
//         the GPU offers it), one viewport per eye tile, opaque then the glass
//         lid (blended), resolved on tile into a 1x HDR attachment;
//      1: tone map (Khronos PBR Neutral) reading that attachment as an input
//         attachment and writing the runtime's sRGB swapchain image.
// GPU time is measured with timestamp queries (cube, main pass, upscale pass).
//
// Performance knobs (RenderConfig, fixed at init; launch options in main.cpp):
// MSAA 4/2/1, render scale (< 1 renders the scene into a smaller HDR target in
// its own pass and upscales it in a separate tone-map pass, bilinear or
// Catmull-Rom), cube faces per frame, lid on/off, scene on/off (measurement),
// shading-lite bits (measurement), draw order.
#pragma once

#include "ibl.h"
#include "level_mesh.h"
#include "math3d.h"
#include "textures.h"

#include <vulkan/vulkan.h>

#include <cstdint>
#include <vector>

namespace dxr {
class VkFrameRing;
}

constexpr uint32_t kRendererMaxViews = 8;

struct RendererViews
{
	uint32_t count = 0;
	mx::M4 view_proj[kRendererMaxViews];
	mx::V3 cam_pos[kRendererMaxViews];
};

struct GemDraw
{
	mx::V3 pos;         // render centre (level units; lifted so the bottom tip stays put)
	float radius;       // render radius (level units; the pickup radius x the clamped render scale)
	bool visible;
	float burst = -1;   // seconds since pickup (< 0: none); drawn fading for kBurstS
};
constexpr float kBurstS = 0.3f;

// Lift pad (core Level::lifts), drawn as an ebony-ringed brass inlay on the lower
// floor with a soft lime glow ring, plus a landing marker + arc on the upper deck.
constexpr int kLiftArcPoints = 14;
struct LiftDraw
{
	mx::V3 pad;          // pad centre on the floor (level units)
	float plate_r = 0;   // visual plate radius (level units; larger than the physics radius)
	float active_r = 0;  // the physics radius (the marked centre)
	float glow = 0;      // 0..1 glow-ring strength (idle faint, pulse when near, steady when it would fire)
	float marker = 0;    // 0..1 landing marker + arc visibility (the ball is on the pad)
	mx::V3 to;           // landing point on the deck top (level units)
	mx::V3 arc[kLiftArcPoints];
};
struct LiftFx
{
	std::vector<LiftDraw> pads;
	// Launch burst at a pad / landing ring at a deck: age s (< 0 = none).
	mx::V3 burst_pos{0, 0, 0};
	float burst_age = -1;
	mx::V3 land_pos{0, 0, 0};
	float land_age = -1;
	// Flight streak: the last ball centres, newest first (level units).
	mx::V3 trail[8];
	int trail_n = 0;
};

// Exit socket + feedback state (main.cpp drives it; scene.frag shades it).
struct ExitFx
{
	float open = 0;         // 0 locked .. 1 open (eased)
	float pulse = 0;        // 0..1 slow pulse while open
	float arrive_t = -1;    // seconds since the arrival thunk (< 0: none): ring ripple
	float flicker = 0;      // 0..1 locked-rollover flicker of the unlit marks
	uint32_t marks_lit = 0; // bit i: crystal i collected
	uint32_t marks = 0;     // number of crystals in the level
	mx::V3 glint_pos{0, 0, 0}; // travelling glint (level units)
	float glint = 0;        // its strength (0 = none)
};

struct FrameInputs
{
	RendererViews views;
	uint32_t tile_w = 0, tile_h = 0, cols = 1, rows = 1;
	// Level units -> scene metres: fit-to-canvas scale plus the portrait
	// rotation about z (level_rot is that rotation alone).
	mx::M4 level_to_scene = mx::m4_identity();   // includes the depth offset (z translation)
	mx::M4 glass_to_scene = mx::m4_identity();   // the same without the offset (the bezel plate)
	float z_offset = 0;      // scene metres the level sits in front of the glass (negative: behind)
	mx::M3 level_rot = mx::m3_identity();
	float level_scale = 1.0f;
	mx::M3 env_rot = mx::m3_identity(); // scene frame -> room frame
	mx::V3 ball_center{0, 0, 0};        // level units
	float ball_quat[4] = {0, 0, 0, 1};
	float ball_radius = 0.0045f;         // level units
	const std::vector<GemDraw> *gems = nullptr;
	const LiftFx *lifts = nullptr;
	bool has_exit = false;
	mx::V3 exit_pos{0, 0, 0};
	float exit_radius = 0;
	float floor_z = -0.02f, deck_bottom_z = -0.0045f; // level units
	// See-through upper deck (docs/app.md "X-ray"): 0 = off, 1 = fully faded. Wood
	// geometry above deck_bottom_z fades to a translucent layer (depth pre-pass +
	// blend, nearest surface only); everything else stays opaque.
	float xray = 0;
	float time_s = 0;
	ExitFx exit_fx;
	// Lid-hit ripple (level units, at the contact point); age < 0 = none.
	mx::V3 ripple_pos{0, 0, 0};
	float ripple_age = -1;
};

// Shading-lite bits (scene.frag specialisation constant; measurement only).
enum : uint32_t
{
	kLiteNoNormalMap = 1u, // no normal-map fetch / TBN
	kLiteNoOrm = 2u,       // no ORM fetch (push-constant roughness/metal)
	kLiteNoBallShadow = 4u, // no analytic ball occlusion / soft shadow
	kLiteNoKeySpec = 8u,    // no key-light specular
};

// Realistic wood (scene.frag specialisation constant 1).
enum : uint32_t {
	kWoodRelief = 1,      // parallax occlusion mapping from <material>_height.png
	kWoodSpecAA = 2,      // specular antialiasing (roughness widened by normal variance)
	kWoodAniso = 4,       // anisotropic GGX along the grain (<material>_grain.png)
	kWoodFinish = 8,      // thin clear finish lobe
	kWoodSelfShadow = 16, // relief self-shadowing of the key light
	kWoodAll = 31,
};
// Crystal gems (scene.frag specialisation constant 2).
enum : uint32_t {
	kCrystalRefract = 1,  // refraction of the environment + ball cubemap through the facets
	kCrystalDisperse = 2, // three-index chromatic dispersion
	kCrystalGlints = 4,   // per-facet key-light glints
	kCrystalTwinkle = 8,  // one facet at a time flares as the head / device moves
	kCrystalCaustic = 16, // soft tinted caustic patch on the surface under / beside each crystal
	kCrystalHalo = 32,    // small soft additive glow around each crystal
	kCrystalBurst = 64,   // pickup: brighten, scale up, fade over 300 ms
	kCrystalBrilliant = 128, // 12-sided double-terminated cut with bevel rings (else the 6-sided prism)
	kCrystalAll = 255,
};
// Exit socket (option `exit`).
enum : uint32_t {
	kExitSocket = 1,  // the turned-brass socket (ray-cast dish, lip, rings, inlay, marks)
	kExitState = 2,   // marks light per crystal, travelling glint, open glow + light pool + tone
	kExitArrive = 4,  // arrival: ease into the cup, thunk, ring ripple
	kExitLocked = 8,  // rolling over while locked: dull tick + mark flicker
	kExitAll = 15,
};

struct RenderConfig
{
	uint32_t msaa = 2;          // 1, 2 or 4
	float scale = 1.0f;         // scene render scale per axis (0.5 .. 1); 1: the GPU governor settles at 615 MHz, 0.85 can stall at 350-400 MHz (docs/app.md)
	uint32_t upscale = 0;       // scale < 1: 0 bilinear (default, 0.9 ms), 1 Catmull-Rom (sharper, 1.75 ms)
	uint32_t cube_faces = 6;    // ball cubemap faces per frame: 0 (off), 1, 2, 3, 6
	bool cube_auto = true;      // 6 faces: drop to 2 if they measure over ~1 ms
	bool lid = true;            // draw the glass lid
	bool scene = true;          // draw the scene at all (false: clear + tone map only)
	bool front_to_back = true;  // nearest-first opaque order (bezel/walls, ball, props, floor)
	uint32_t lite = 0;          // kLite* bits
	float anisotropy = 8.0f;    // material sampler anisotropy (1 = off)
	// kWood* bits (0 = the plain PBR path). Default: relief + specular AA + grain;
	// the finish layer (+1.0 ms) and self-shadow (+0.65 ms) are options (budget).
	uint32_t wood = kWoodRelief | kWoodSpecAA | kWoodAniso;
	float wood_spec = 0.4f;     // key-light specular on the wood base layer x this (head-on lift ~10 %, was ~25 % at 1)
	// Rustic wood (docs/app.md): strength 0..1 per wood material. 1 = open-grain,
	// matte, hand-worn: no oil coat, rougher, ~60 % less key specular, deeper relief,
	// slightly desaturated and warmer, softer edge highlights. 0 = the oiled look.
	float rustic_oak = 1.0f;    // the walls (oak)
	float rustic_walnut = 0.0f; // the upper deck play surface (walnut)
	float rustic_brass = 0.0f;  // the brushed-brass frame and bezel around the board (the outermost surround)
	float relief_gain = 1.0f;   // relief amplitude x this (1 = the real height range)
	uint32_t crystal = kCrystalAll; // kCrystal* bits (gems)
	uint32_t exit = kExitAll;   // kExit* bits
	bool lid_ripple = true;     // faint glint ripple at a lid hit
};

struct GpuTimes
{
	uint32_t samples = 0;
	double frame_ms_avg = 0, frame_ms_max = 0, cube_ms_avg = 0, main_ms_avg = 0, up_ms_avg = 0;
	bool available = false;
};

class Renderer
{
public:
	bool init(VkPhysicalDevice phys, VkDevice dev, VkQueue queue, uint32_t queue_family, dxr::VkFrameRing *ring,
	          VkFormat swapchain_format, bool swapchain_is_srgb, const RenderConfig &cfg);
	bool upload_env(const EnvMaps &env);
	bool upload_materials(const MaterialImages &mats);
	// Replaces the level geometry (and lightmap; nullptr or empty = none) without
	// blocking: new buffers + a new scene descriptor set now, the lightmap copy
	// recorded into the next frame, the old resources released once the frames
	// in flight that use them have completed.
	bool set_level(const SceneMeshes &m, const Rgba8Image *lightmap);
	// The runtime's swapchain images (COLOR_ATTACHMENT_OPTIMAL on acquire).
	bool set_swapchain_images(const VkImage *images, uint32_t count, uint32_t width, uint32_t height);
	// Records + submits ONE frame (ring.beginFrame .. ring.endFrame). The caller
	// releases the swapchain image afterwards.
	bool render(uint32_t image_index, const FrameInputs &in);
	// GPU times accumulated since the last call (then reset).
	GpuTimes take_gpu_times();
	uint32_t cube_faces_per_frame() const { return cube_faces_per_frame_; }
	// GPU time of the most recently read-back frame (ms; 0 until known).
	double last_gpu_ms() const { return last_gpu_ms_; }
	void destroy();

	const RenderConfig &config() const { return cfg_; }
	VkFormat hdr_format() const { return hdr_format_; }
	bool lazily_allocated() const { return lazy_mem_; }

private:
	struct Tex
	{
		VkImage img = VK_NULL_HANDLE;
		VkDeviceMemory mem = VK_NULL_HANDLE;
		VkImageView view = VK_NULL_HANDLE;
		uint32_t mips = 0;
	};

	bool split() const { return cfg_.scale < 0.999f; }
	bool create_render_pass();
	bool create_scene_set(VkDescriptorSet &out);
	void write_scene_set(VkDescriptorSet set);
	bool create_cube_resources();
	bool create_descriptors();
	bool create_pipelines();
	bool ensure_targets(uint32_t used_w, uint32_t used_h, uint32_t w, uint32_t h);
	void destroy_targets();
	void destroy_tex(Tex &t);
	uint32_t find_memory(uint32_t bits, VkMemoryPropertyFlags want, VkMemoryPropertyFlags fallback = 0);
	bool create_image(VkFormat fmt, uint32_t w, uint32_t h, VkSampleCountFlagBits samples, VkImageUsageFlags usage,
	                  VkImageAspectFlags aspect, VkImage &img, VkDeviceMemory &mem, VkImageView &view, bool transient);
	bool create_buffer(VkDeviceSize size, VkBufferUsageFlags usage, VkBuffer &buf, VkDeviceMemory &mem, void **mapped);
	bool create_texture(const Rgba8Image &im, VkFormat fmt, bool mips, Tex &out);
	void write_image_descriptor(VkDescriptorSet set, uint32_t binding, VkSampler sampler, VkImageView view);
	void record_cube(VkCommandBuffer cmd, const FrameInputs &in, uint32_t dyn_off);
	void draw_bezel(VkCommandBuffer cmd, const FrameInputs &in, uint32_t view, float rough);

	VkPhysicalDevice phys_ = VK_NULL_HANDLE;
	VkDevice dev_ = VK_NULL_HANDLE;
	VkQueue queue_ = VK_NULL_HANDLE;
	dxr::VkFrameRing *ring_ = nullptr;
	VkFormat swap_format_ = VK_FORMAT_UNDEFINED;
	bool swap_srgb_ = true;
	VkFormat hdr_format_ = VK_FORMAT_UNDEFINED;
	VkFormat depth_format_ = VK_FORMAT_UNDEFINED;
	bool lazy_mem_ = false;
	RenderConfig cfg_;
	VkSampleCountFlagBits samples_ = VK_SAMPLE_COUNT_4_BIT;
	bool blit_rgba8_ = false;

	// pass_: scene subpass (+ the tone-map subpass on tile when not split).
	// tone_pass_: split path only, the upscaling tone map into the swapchain.
	VkRenderPass pass_ = VK_NULL_HANDLE, tone_pass_ = VK_NULL_HANDLE;
	VkDescriptorSetLayout scene_dsl_ = VK_NULL_HANDLE, mat_dsl_ = VK_NULL_HANDLE, tone_dsl_ = VK_NULL_HANDLE;
	VkPipelineLayout scene_layout_ = VK_NULL_HANDLE, tone_layout_ = VK_NULL_HANDLE;
	VkPipeline scene_pipe_ = VK_NULL_HANDLE, lid_pipe_ = VK_NULL_HANDLE, cube_pipe_ = VK_NULL_HANDLE,
	           tone_pipe_ = VK_NULL_HANDLE;
	// X-ray: level wood with the upper part cut out; its depth pre-pass; its blended colour pass.
	VkPipeline xray_cut_pipe_ = VK_NULL_HANDLE, xray_depth_pipe_ = VK_NULL_HANDLE, xray_color_pipe_ = VK_NULL_HANDLE;
	VkDescriptorPool pool_ = VK_NULL_HANDLE;
	VkDescriptorSet scene_set_ = VK_NULL_HANDLE, tone_set_ = VK_NULL_HANDLE;
	VkDescriptorSet mat_set_[kMaterialCount] = {};

	// Frame UBO: one slice per ring slot (dynamic offset).
	VkBuffer ubo_ = VK_NULL_HANDLE;
	VkDeviceMemory ubo_mem_ = VK_NULL_HANDLE;
	void *ubo_mapped_ = nullptr;
	VkDeviceSize ubo_stride_ = 0;
	uint32_t ubo_slots_ = 0;

	// Samplers.
	VkSampler env_sampler_ = VK_NULL_HANDLE, tex_sampler_ = VK_NULL_HANDLE, lm_sampler_ = VK_NULL_HANDLE;

	// Environment.
	VkImage env_img_ = VK_NULL_HANDLE;
	VkDeviceMemory env_mem_ = VK_NULL_HANDLE;
	VkImageView env_view_ = VK_NULL_HANDLE;
	float sh_[9][3] = {};
	float env_max_mip_ = 0;

	// Material textures, ball scuff, lightmap.
	Tex albedo_[kMaterialCount], normal_[kMaterialCount], orm_[kMaterialCount], relief_[kMaterialCount];
	bool has_relief_[kMaterialCount] = {};
	Tex scuff_, lightmap_;
	bool level_lightmapped_ = false;

	// Meshes.
	VkBuffer vbuf_ = VK_NULL_HANDLE, ibuf_ = VK_NULL_HANDLE;
	VkDeviceMemory vmem_ = VK_NULL_HANDLE, imem_ = VK_NULL_HANDLE;
	MeshRange level_[4], frame_ext_, bezel_, lid_, sphere_, gem_, gem_brilliant_, disc_;

	// Ball dynamic cubemap.
	static constexpr uint32_t kCubeSize = 64;
	VkRenderPass cube_pass_ = VK_NULL_HANDLE;
	VkImage cube_img_ = VK_NULL_HANDLE;
	VkDeviceMemory cube_mem_ = VK_NULL_HANDLE;
	VkImageView cube_view_ = VK_NULL_HANDLE, cube_face_view_[6] = {};
	VkFramebuffer cube_fb_[6] = {};
	VkImage cube_depth_img_ = VK_NULL_HANDLE;
	VkDeviceMemory cube_depth_mem_ = VK_NULL_HANDLE;
	VkImageView cube_depth_view_ = VK_NULL_HANDLE;
	uint32_t cube_mips_ = 1;
	uint32_t cube_faces_per_frame_ = 6, cube_next_face_ = 0, cube_faces_done_ = 0;
	bool cube_valid_ = false;
	bool cube_fallback_decided_ = false;

	// GPU timestamps: 4 per ring slot (frame start, after the cube, after the
	// main pass, frame end).
	VkQueryPool query_pool_ = VK_NULL_HANDLE;
	double ts_period_ns_ = 0;
	uint64_t ts_mask_ = 0;
	std::vector<bool> ts_written_;
	double gpu_frame_sum_ = 0, gpu_frame_max_ = 0, gpu_cube_sum_ = 0, gpu_main_sum_ = 0, gpu_up_sum_ = 0;
	uint32_t gpu_samples_ = 0;
	double last_gpu_ms_ = 0;
	double gpu_cube_sum_full_ = 0;
	uint32_t gpu_samples_full_ = 0;

	// Swapchain images + per-image framebuffers.
	struct SwapImage
	{
		VkImage image = VK_NULL_HANDLE;
		VkImageView view = VK_NULL_HANDLE;
		VkFramebuffer fb = VK_NULL_HANDLE; // pass_ (on-tile) or tone_pass_ (split)
	};
	std::vector<SwapImage> swap_;
	uint32_t swap_w_ = 0, swap_h_ = 0;

	// Scene targets sized to the CURRENT used atlas extent times the render
	// scale (rebuilt on rotation, when the used extent changes). msaa_* exists
	// only with MSAA; hdr_* is the 1x HDR image (resolve target, or the colour
	// attachment itself at 1x): transient + input attachment on tile, sampled +
	// stored on the split path.
	uint32_t target_w_ = 0, target_h_ = 0, used_w_ = 0, used_h_ = 0;
	VkImage msaa_img_ = VK_NULL_HANDLE, depth_img_ = VK_NULL_HANDLE, hdr_img_ = VK_NULL_HANDLE;
	VkDeviceMemory msaa_mem_ = VK_NULL_HANDLE, depth_mem_ = VK_NULL_HANDLE, hdr_mem_ = VK_NULL_HANDLE;
	VkImageView msaa_view_ = VK_NULL_HANDLE, depth_view_ = VK_NULL_HANDLE, hdr_view_ = VK_NULL_HANDLE;
	VkFramebuffer scene_fb_ = VK_NULL_HANDLE; // split path: the scene pass framebuffer
	VkSampler up_sampler_ = VK_NULL_HANDLE;

	// Level staged by set_level(): the lightmap copy recorded into the next frame.
	struct PendingUpload
	{
		VkBuffer stage = VK_NULL_HANDLE;
		VkDeviceMemory stage_mem = VK_NULL_HANDLE;
		VkImage img = VK_NULL_HANDLE;
		uint32_t w = 0, h = 0;
	};
	PendingUpload pending_lm_;
};
