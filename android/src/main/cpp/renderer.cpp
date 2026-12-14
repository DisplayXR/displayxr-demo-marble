// SPDX-License-Identifier: Apache-2.0

#include "renderer.h"

#include <vk_frame_ring.h>

#include <android/log.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

#include "shaders/scene.vert.h"
#include "shaders/scene.frag.h"
#include "shaders/cube.frag.h"
#include "shaders/tonemap.vert.h"
#include "shaders/tonemap.frag.h"
#include "shaders/tonemap_up.frag.h"

#define LOG_TAG "marble"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

using namespace mx;

namespace {

// Fixed exposure and lighting levels (scene-linear, before the tone map).
constexpr float kExposure = 1.0f;
constexpr float kIblIntensity = 1.0f;
// Key light: fixed to the box (a lamp above the viewer's left shoulder), in the
// contract frame, so the grounding shadow stays readable at any device pose.
const V3 kKeyDir = normalize(V3{-0.35f, 0.45f, 0.82f});
const V3 kKeyColor{2.2f, 2.05f, 1.85f};
// Backdrop: soft warm mid-tone (never bright-on-black: this display ghosts
// high-contrast edges). Scene-linear HDR, tone-mapped like everything else.
const float kBackdrop[4] = {0.20f, 0.165f, 0.13f, 1.0f};
constexpr float kMinAmbientAtFloor = 0.42f;

struct alignas(16) ViewDataStd140
{
	float view_proj[16];
	float cam_pos[4];
};

constexpr uint32_t kUboViews = 16; // 0..7 eye views, 8..13 cube faces (common.glsl)
constexpr uint32_t kCubeViewBase = 8;

struct FrameUboStd140
{
	ViewDataStd140 views[kUboViews];
	float env_rot[16];
	float ball[4];
	float key_dir[4];
	float key_color[4];
	float sh[9][4];
	float params[4];
	float depth_ao[4];
	float ball_cube[4];
	float gems[8][4];    // xyz render centre (scene), w render radius (scene; 0 = none)
	float gem_info[4];   // x count, y caustic strength, z unused, w unused
	float exit_pos[4];   // xyz exit centre (scene, on the floor), w scale (scene m per level m; 0 = no exit)
	float exit_state[4]; // x open 0..1, y pulse 0..1, z seconds since the arrival thunk (< 0 none), w locked flicker
	float exit_marks[4]; // x lit mask, y count, z exit radius (level units), w ball radius (level units)
	float glint[4];      // travelling glint: xyz scene, w strength
	float ripple[4];     // lid ripple: xyz scene, w age s (< 0 none)
	float xray[4];       // x amount 0..1, y level z above which wood fades (level units), z lower-floor light lift
};
static_assert(sizeof(FrameUboStd140) == 16 * 80 + 64 + 48 + 144 + 48 + 128 + 96 + 16, "FrameUbo std140 layout");

// Glass lid reflection gain (1 = physical Fresnel of glass, n = 1.5).
constexpr float kLidGain = 1.0f;
// Cube pass: fall back to staggered faces above this GPU cost.
constexpr double kCubeBudgetMs = 1.0;
constexpr uint32_t kCubeStaggerFaces = 2;

constexpr uint32_t kTsPerSlot = 4; // frame start, after cube, after main pass, frame end

// Upscaling tone map (split path): push constants of tonemap_up.frag.
struct UpPush
{
	float tile[4];   // full tile w, h; scaled tile w, h (texels)
	float inv_src[4]; // 1 / scaled target w, h; filter (0 bilinear, 1 Catmull-Rom); unused
};
static_assert(sizeof(UpPush) == 32, "up push");

struct PushBlock
{
	float model[16];
	float albedo[4];
	float mat[4];
	int32_t misc[4];
};
static_assert(sizeof(PushBlock) == 112, "push block");

VkShaderModule
make_module(VkDevice dev, const uint32_t *code, size_t bytes)
{
	VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
	ci.codeSize = bytes;
	ci.pCode = code;
	VkShaderModule m = VK_NULL_HANDLE;
	if (vkCreateShaderModule(dev, &ci, nullptr, &m) != VK_SUCCESS) {
		LOGE("vkCreateShaderModule failed");
	}
	return m;
}

bool
format_supports(VkPhysicalDevice phys, VkFormat f, VkFormatFeatureFlags feats)
{
	VkFormatProperties p;
	vkGetPhysicalDeviceFormatProperties(phys, f, &p);
	return (p.optimalTilingFeatures & feats) == feats;
}

M4
model_trs(V3 t, const M3 &r, float s)
{
	return m4_from_m3_t(r, t, s);
}

V3
xform(const M4 &m, V3 p)
{
	return V3{m.m[0] * p.x + m.m[4] * p.y + m.m[8] * p.z + m.m[12], m.m[1] * p.x + m.m[5] * p.y + m.m[9] * p.z + m.m[13],
	          m.m[2] * p.x + m.m[6] * p.y + m.m[10] * p.z + m.m[14]};
}

float
srgb_encode(float c)
{
	c = c < 0 ? 0 : (c > 1 ? 1 : c);
	return c <= 0.0031308f ? 12.92f * c : 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f;
}

Rgba8Image
solid_image(uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
	Rgba8Image im;
	im.w = im.h = 1;
	im.px = {r, g, b, a};
	return im;
}

// Cube face basis (Vulkan cube sampling: s = sc/|ma|, t = tc/|ma|, rows go
// down with t): right = direction of +NDC x, down = direction of +NDC y.
void
cube_face_axes(int face, V3 &fwd, V3 &right, V3 &down)
{
	switch (face) {
	case 0: fwd = {1, 0, 0}; right = {0, 0, -1}; down = {0, -1, 0}; break;
	case 1: fwd = {-1, 0, 0}; right = {0, 0, 1}; down = {0, -1, 0}; break;
	case 2: fwd = {0, 1, 0}; right = {1, 0, 0}; down = {0, 0, 1}; break;
	case 3: fwd = {0, -1, 0}; right = {1, 0, 0}; down = {0, 0, -1}; break;
	case 4: fwd = {0, 0, 1}; right = {1, 0, 0}; down = {0, -1, 0}; break;
	default: fwd = {0, 0, -1}; right = {-1, 0, 0}; down = {0, -1, 0}; break;
	}
}

M4
cube_face_view_proj(int face, V3 c, float n, float f)
{
	V3 fw, r, d;
	cube_face_axes(face, fw, r, d);
	const float A = f / (f - n), B = -n * f / (f - n);
	M4 m{};
	// rows: x = r.(p-c), y = d.(p-c), z = A fw.(p-c) + B, w = fw.(p-c)
	const V3 rows[4] = {r, d, fw * A, fw};
	const float tw[4] = {-dot(r, c), -dot(d, c), -A * dot(fw, c) + B, -dot(fw, c)};
	for (int row = 0; row < 4; ++row) {
		m.m[0 * 4 + row] = rows[row].x;
		m.m[1 * 4 + row] = rows[row].y;
		m.m[2 * 4 + row] = rows[row].z;
		m.m[3 * 4 + row] = tw[row];
	}
	return m;
}

} // namespace

uint32_t
Renderer::find_memory(uint32_t bits, VkMemoryPropertyFlags want, VkMemoryPropertyFlags fallback)
{
	VkPhysicalDeviceMemoryProperties mp;
	vkGetPhysicalDeviceMemoryProperties(phys_, &mp);
	for (int pass = 0; pass < 2; ++pass) {
		VkMemoryPropertyFlags w = pass == 0 ? want : fallback;
		if (pass == 1 && fallback == 0) break;
		for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
			if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & w) == w) {
				return i;
			}
		}
	}
	return UINT32_MAX;
}

bool
Renderer::create_buffer(VkDeviceSize size, VkBufferUsageFlags usage, VkBuffer &buf, VkDeviceMemory &mem, void **mapped)
{
	VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	bci.size = size;
	bci.usage = usage;
	bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	if (vkCreateBuffer(dev_, &bci, nullptr, &buf) != VK_SUCCESS) return false;
	VkMemoryRequirements req;
	vkGetBufferMemoryRequirements(dev_, buf, &req);
	VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
	mai.allocationSize = req.size;
	mai.memoryTypeIndex =
	    find_memory(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
	if (mai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(dev_, &mai, nullptr, &mem) != VK_SUCCESS) return false;
	vkBindBufferMemory(dev_, buf, mem, 0);
	if (mapped != nullptr && vkMapMemory(dev_, mem, 0, size, 0, mapped) != VK_SUCCESS) return false;
	return true;
}

bool
Renderer::create_image(VkFormat fmt, uint32_t w, uint32_t h, VkSampleCountFlagBits samples, VkImageUsageFlags usage,
                       VkImageAspectFlags aspect, VkImage &img, VkDeviceMemory &mem, VkImageView &view, bool transient)
{
	VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
	ici.imageType = VK_IMAGE_TYPE_2D;
	ici.format = fmt;
	ici.extent = {w, h, 1};
	ici.mipLevels = 1;
	ici.arrayLayers = 1;
	ici.samples = samples;
	ici.tiling = VK_IMAGE_TILING_OPTIMAL;
	ici.usage = usage | (transient ? VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT : 0);
	ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	if (vkCreateImage(dev_, &ici, nullptr, &img) != VK_SUCCESS) return false;
	VkMemoryRequirements req;
	vkGetImageMemoryRequirements(dev_, img, &req);
	VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
	mai.allocationSize = req.size;
	mai.memoryTypeIndex = UINT32_MAX;
	if (transient) {
		mai.memoryTypeIndex = find_memory(req.memoryTypeBits, VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT);
	}
	if (mai.memoryTypeIndex == UINT32_MAX) {
		mai.memoryTypeIndex = find_memory(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
	}
	if (mai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(dev_, &mai, nullptr, &mem) != VK_SUCCESS) return false;
	vkBindImageMemory(dev_, img, mem, 0);
	VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
	vci.image = img;
	vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
	vci.format = fmt;
	vci.subresourceRange = {aspect, 0, 1, 0, 1};
	return vkCreateImageView(dev_, &vci, nullptr, &view) == VK_SUCCESS;
}

bool
Renderer::init(VkPhysicalDevice phys, VkDevice dev, VkQueue queue, uint32_t queue_family, dxr::VkFrameRing *ring,
               VkFormat swapchain_format, bool swapchain_is_srgb, const RenderConfig &cfg)
{
	phys_ = phys;
	dev_ = dev;
	queue_ = queue;
	ring_ = ring;
	swap_format_ = swapchain_format;
	swap_srgb_ = swapchain_is_srgb;
	cfg_ = cfg;
	if (cfg_.msaa != 1 && cfg_.msaa != 2 && cfg_.msaa != 4) cfg_.msaa = 4;
	{
		VkPhysicalDeviceProperties pp;
		vkGetPhysicalDeviceProperties(phys, &pp);
		VkSampleCountFlags ok = pp.limits.framebufferColorSampleCounts & pp.limits.framebufferDepthSampleCounts;
		while (cfg_.msaa > 1 && !(ok & (VkSampleCountFlags)cfg_.msaa)) cfg_.msaa >>= 1;
	}
	samples_ = (VkSampleCountFlagBits)cfg_.msaa;
	if (!(cfg_.scale > 0.0f)) cfg_.scale = 1.0f;
	cfg_.scale = cfg_.scale < 0.5f ? 0.5f : (cfg_.scale > 1.0f ? 1.0f : cfg_.scale);
	if (cfg_.cube_faces != 0 && cfg_.cube_faces != 1 && cfg_.cube_faces != 2 && cfg_.cube_faces != 3) cfg_.cube_faces = 6;
	cube_faces_per_frame_ = cfg_.cube_faces;
	cube_fallback_decided_ = !(cfg_.cube_faces == 6 && cfg_.cube_auto);

	const VkFormatFeatureFlags color_feats = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT;
	hdr_format_ = format_supports(phys, VK_FORMAT_B10G11R11_UFLOAT_PACK32, color_feats)
	                  ? VK_FORMAT_B10G11R11_UFLOAT_PACK32
	                  : VK_FORMAT_R16G16B16A16_SFLOAT;
	const VkFormat depth_candidates[] = {VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D32_SFLOAT, VK_FORMAT_X8_D24_UNORM_PACK32,
	                                     VK_FORMAT_D16_UNORM};
	for (VkFormat f : depth_candidates) {
		if (format_supports(phys, f, VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) {
			depth_format_ = f;
			break;
		}
	}
	{
		VkPhysicalDeviceMemoryProperties mp;
		vkGetPhysicalDeviceMemoryProperties(phys, &mp);
		for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
			if (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT) lazy_mem_ = true;
		}
	}
	const VkFormatFeatureFlags blit_feats = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT |
	                                        VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
	blit_rgba8_ = format_supports(phys, VK_FORMAT_R8G8B8A8_SRGB, blit_feats) &&
	              format_supports(phys, VK_FORMAT_R8G8B8A8_UNORM, blit_feats);
	LOGI("renderer: HDR %s, depth fmt %d, lazily-allocated memory %s, swapchain fmt %d (%s), mip blits %s",
	     hdr_format_ == VK_FORMAT_B10G11R11_UFLOAT_PACK32 ? "B10G11R11_UFLOAT" : "RGBA16F", (int)depth_format_,
	     lazy_mem_ ? "yes" : "NO (transient targets cost real memory)", (int)swap_format_,
	     swap_srgb_ ? "sRGB" : "UNORM, encoding in shader", blit_rgba8_ ? "yes" : "NO (no mipmaps)");
	LOGW("renderer config: msaa %ux, scale %.2f (%s), cube %u faces/frame%s, lid %s, scene %s, order %s, lite 0x%x, "
	     "anisotropy %.0fx, wood 0x%x (relief %s, spec AA %s, grain %s, finish %s, self-shadow %s; relief gain %.2f, wood key specular "
	     "x%.2f), crystal 0x%x",
	     cfg_.msaa, cfg_.scale, split() ? (cfg_.upscale ? "own pass, Catmull-Rom upscale" : "own pass, bilinear upscale")
	                                    : "on tile",
	     cfg_.cube_faces, (cfg_.cube_faces == 6 && cfg_.cube_auto) ? " (auto)" : "", cfg_.lid ? "on" : "OFF",
	     cfg_.scene ? "on" : "OFF", cfg_.front_to_back ? "front-to-back" : "authored", cfg_.lite, cfg_.anisotropy,
	     cfg_.wood, (cfg_.wood & kWoodRelief) ? "on" : "off", (cfg_.wood & kWoodSpecAA) ? "on" : "off",
	     (cfg_.wood & kWoodAniso) ? "on" : "off", (cfg_.wood & kWoodFinish) ? "on" : "off",
	     (cfg_.wood & kWoodSelfShadow) ? "on" : "off", cfg_.relief_gain, cfg_.wood_spec, cfg_.crystal);

	// Frame UBO slices.
	VkPhysicalDeviceProperties props;
	vkGetPhysicalDeviceProperties(phys, &props);
	const VkDeviceSize align = props.limits.minUniformBufferOffsetAlignment;
	ubo_stride_ = (sizeof(FrameUboStd140) + align - 1) / align * align;
	ubo_slots_ = ring_->framesInFlight();
	if (!create_buffer(ubo_stride_ * ubo_slots_, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, ubo_, ubo_mem_, &ubo_mapped_)) {
		LOGE("renderer: UBO alloc failed");
		return false;
	}

	// GPU timestamps.
	{
		uint32_t qfc = 0;
		vkGetPhysicalDeviceQueueFamilyProperties(phys, &qfc, nullptr);
		std::vector<VkQueueFamilyProperties> qf(qfc);
		vkGetPhysicalDeviceQueueFamilyProperties(phys, &qfc, qf.data());
		const uint32_t bits = queue_family < qfc ? qf[queue_family].timestampValidBits : 0;
		if (bits > 0 && props.limits.timestampPeriod > 0) {
			VkQueryPoolCreateInfo qpci = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
			qpci.queryType = VK_QUERY_TYPE_TIMESTAMP;
			qpci.queryCount = kTsPerSlot * ubo_slots_;
			if (vkCreateQueryPool(dev_, &qpci, nullptr, &query_pool_) == VK_SUCCESS) {
				ts_period_ns_ = props.limits.timestampPeriod;
				ts_mask_ = bits >= 64 ? ~0ull : ((1ull << bits) - 1);
				ts_written_.assign(ubo_slots_, false);
			}
		}
		LOGI("renderer: GPU timestamps %s (valid bits %u, period %.2f ns)",
		     query_pool_ != VK_NULL_HANDLE ? "on" : "UNAVAILABLE", bits, props.limits.timestampPeriod);
	}

	VkSamplerCreateInfo sci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
	sci.magFilter = VK_FILTER_LINEAR;
	sci.minFilter = VK_FILTER_LINEAR;
	sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
	sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
	sci.maxLod = 16.0f;
	if (vkCreateSampler(dev_, &sci, nullptr, &env_sampler_) != VK_SUCCESS) return false;
	sci.maxLod = 0.0f;
	if (vkCreateSampler(dev_, &sci, nullptr, &lm_sampler_) != VK_SUCCESS) return false;
	sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
	if (vkCreateSampler(dev_, &sci, nullptr, &up_sampler_) != VK_SUCCESS) return false;
	sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
	sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
	sci.maxLod = 16.0f;
	if (cfg_.anisotropy > 1.0f) {
		sci.anisotropyEnable = VK_TRUE;
		sci.maxAnisotropy = cfg_.anisotropy;
	}
	if (vkCreateSampler(dev_, &sci, nullptr, &tex_sampler_) != VK_SUCCESS) return false;

	if (!(create_render_pass() && create_descriptors() && create_cube_resources() && create_pipelines())) {
		return false;
	}

	// Placeholders until the real textures arrive (every binding stays valid).
	MaterialImages none;
	if (!upload_materials(none)) return false;
	Rgba8Image lm = solid_image(32, 32, 32, 255);
	if (!create_texture(lm, VK_FORMAT_R8G8B8A8_UNORM, false, lightmap_)) return false;
	write_image_descriptor(scene_set_, 2, lm_sampler_, lightmap_.view);
	return true;
}

void
Renderer::write_image_descriptor(VkDescriptorSet set, uint32_t binding, VkSampler sampler, VkImageView view)
{
	VkDescriptorImageInfo ii = {sampler, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
	VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
	w.dstSet = set;
	w.dstBinding = binding;
	w.descriptorCount = 1;
	w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	w.pImageInfo = &ii;
	vkUpdateDescriptorSets(dev_, 1, &w, 0, nullptr);
}

void
Renderer::destroy_tex(Tex &t)
{
	if (t.view) vkDestroyImageView(dev_, t.view, nullptr);
	if (t.img) vkDestroyImage(dev_, t.img, nullptr);
	if (t.mem) vkFreeMemory(dev_, t.mem, nullptr);
	t = Tex{};
}

bool
Renderer::create_texture(const Rgba8Image &im, VkFormat fmt, bool mips, Tex &out)
{
	destroy_tex(out);
	const uint32_t w = (uint32_t)im.w, h = (uint32_t)im.h;
	uint32_t levels = 1;
	if (mips && blit_rgba8_) {
		uint32_t m = w > h ? w : h;
		while (m > 1) {
			m >>= 1;
			levels++;
		}
	}
	VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
	ici.imageType = VK_IMAGE_TYPE_2D;
	ici.format = fmt;
	ici.extent = {w, h, 1};
	ici.mipLevels = levels;
	ici.arrayLayers = 1;
	ici.samples = VK_SAMPLE_COUNT_1_BIT;
	ici.tiling = VK_IMAGE_TILING_OPTIMAL;
	ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
	ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	if (vkCreateImage(dev_, &ici, nullptr, &out.img) != VK_SUCCESS) return false;
	VkMemoryRequirements req;
	vkGetImageMemoryRequirements(dev_, out.img, &req);
	VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
	mai.allocationSize = req.size;
	mai.memoryTypeIndex = find_memory(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
	if (mai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(dev_, &mai, nullptr, &out.mem) != VK_SUCCESS) return false;
	vkBindImageMemory(dev_, out.img, out.mem, 0);

	const VkDeviceSize bytes = (VkDeviceSize)w * h * 4;
	VkBuffer stage = VK_NULL_HANDLE;
	VkDeviceMemory stage_mem = VK_NULL_HANDLE;
	void *mapped = nullptr;
	if (!create_buffer(bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, stage, stage_mem, &mapped)) return false;
	std::memcpy(mapped, im.px.data(), (size_t)bytes);

	VkResult res = ring_->submitImmediate([&](VkCommandBuffer cmd) {
		VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
		b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		b.image = out.img;
		b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, 1};
		b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
		                     nullptr, 1, &b);
		VkBufferImageCopy r = {};
		r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
		r.imageExtent = {w, h, 1};
		vkCmdCopyBufferToImage(cmd, stage, out.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
		int32_t mw = (int32_t)w, mh = (int32_t)h;
		for (uint32_t i = 1; i < levels; ++i) {
			b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, i - 1, 1, 0, 1};
			b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
			b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
			b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
			b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
			vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
			                     nullptr, 1, &b);
			const int32_t nw = mw > 1 ? mw / 2 : 1, nh = mh > 1 ? mh / 2 : 1;
			VkImageBlit blit = {};
			blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, i - 1, 0, 1};
			blit.srcOffsets[1] = {mw, mh, 1};
			blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, i, 0, 1};
			blit.dstOffsets[1] = {nw, nh, 1};
			vkCmdBlitImage(cmd, out.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, out.img,
			               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
			b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
			b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
			b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
			b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
			vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0,
			                     nullptr, 0, nullptr, 1, &b);
			mw = nw;
			mh = nh;
		}
		b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, levels - 1, 1, 0, 1};
		b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
		vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr,
		                     0, nullptr, 1, &b);
	});
	vkDestroyBuffer(dev_, stage, nullptr);
	vkFreeMemory(dev_, stage_mem, nullptr);
	if (res != VK_SUCCESS) {
		LOGE("renderer: texture upload failed (%d)", (int)res);
		return false;
	}
	VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
	vci.image = out.img;
	vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
	vci.format = fmt;
	vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, 1};
	if (vkCreateImageView(dev_, &vci, nullptr, &out.view) != VK_SUCCESS) return false;
	out.mips = levels;
	return true;
}

bool
Renderer::upload_materials(const MaterialImages &mats)
{
	if (ring_) ring_->waitAll(); // descriptors may be referenced by frames in flight
	const auto t0 = std::chrono::steady_clock::now();
	size_t bytes = 0;
	for (int m = 0; m < kMaterialCount; ++m) {
		const MaterialParams mp = material_params(m);
		const Rgba8Image fa = solid_image((uint8_t)(srgb_encode(mp.albedo[0]) * 255 + 0.5f),
		                                  (uint8_t)(srgb_encode(mp.albedo[1]) * 255 + 0.5f),
		                                  (uint8_t)(srgb_encode(mp.albedo[2]) * 255 + 0.5f), 255);
		const Rgba8Image fn = solid_image(128, 128, 255, 255);
		const Rgba8Image fo = solid_image(255, (uint8_t)(mp.roughness * 255), (uint8_t)(mp.metallic * 255), 255);
		const Rgba8Image &a = mats.albedo[m].empty() ? fa : mats.albedo[m];
		const Rgba8Image &n = mats.normal[m].empty() ? fn : mats.normal[m];
		const Rgba8Image &o = mats.orm[m].empty() ? fo : mats.orm[m];
		// No height map: a flat relief (no parallax, isotropic) and amplitude 0.
		const Rgba8Image fr = solid_image(128, 255, 128, 0);
		has_relief_[m] = !mats.relief[m].empty();
		const Rgba8Image &rl = has_relief_[m] ? mats.relief[m] : fr;
		if (!create_texture(a, VK_FORMAT_R8G8B8A8_SRGB, true, albedo_[m]) ||
		    !create_texture(n, VK_FORMAT_R8G8B8A8_UNORM, true, normal_[m]) ||
		    !create_texture(o, VK_FORMAT_R8G8B8A8_UNORM, true, orm_[m]) ||
		    !create_texture(rl, VK_FORMAT_R8G8B8A8_UNORM, true, relief_[m])) {
			LOGE("renderer: material %d texture upload failed", m);
			return false;
		}
		bytes += a.px.size() + n.px.size() + o.px.size() + rl.px.size();
		write_image_descriptor(mat_set_[m], 0, tex_sampler_, albedo_[m].view);
		write_image_descriptor(mat_set_[m], 1, tex_sampler_, normal_[m].view);
		write_image_descriptor(mat_set_[m], 2, tex_sampler_, orm_[m].view);
		write_image_descriptor(mat_set_[m], 3, tex_sampler_, relief_[m].view);
	}
	const Rgba8Image fs = solid_image(16, 16, 16, 255);
	const Rgba8Image &sc = mats.ball_scuff.empty() ? fs : mats.ball_scuff;
	if (!create_texture(sc, VK_FORMAT_R8G8B8A8_UNORM, true, scuff_)) return false;
	bytes += sc.px.size();
	write_image_descriptor(scene_set_, 3, tex_sampler_, scuff_.view);
	const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
	if (mats.loaded > 0) {
		LOGI("renderer: material textures uploaded (%.1f MB level 0 + mips, %u mip levels on walnut albedo) in %.1f ms",
		     bytes / 1048576.0, albedo_[0].mips, ms);
	}
	return true;
}

bool
Renderer::create_scene_set(VkDescriptorSet &out)
{
	VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
	ai.descriptorPool = pool_;
	ai.descriptorSetCount = 1;
	ai.pSetLayouts = &scene_dsl_;
	return vkAllocateDescriptorSets(dev_, &ai, &out) == VK_SUCCESS;
}

// Every binding of a scene set from the current resources.
void
Renderer::write_scene_set(VkDescriptorSet set)
{
	VkDescriptorBufferInfo bi = {ubo_, 0, sizeof(FrameUboStd140)};
	VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
	w.dstSet = set;
	w.dstBinding = 0;
	w.descriptorCount = 1;
	w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
	w.pBufferInfo = &bi;
	vkUpdateDescriptorSets(dev_, 1, &w, 0, nullptr);
	if (env_view_) write_image_descriptor(set, 1, env_sampler_, env_view_);
	if (lightmap_.view) write_image_descriptor(set, 2, lm_sampler_, lightmap_.view);
	if (scuff_.view) write_image_descriptor(set, 3, tex_sampler_, scuff_.view);
	if (cube_view_) write_image_descriptor(set, 4, env_sampler_, cube_view_);
}

bool
Renderer::set_level(const SceneMeshes &m, const Rgba8Image *lightmap)
{
	const auto t0 = std::chrono::steady_clock::now();
	if (pending_lm_.img != VK_NULL_HANDLE) {
		// A previous level's lightmap copy was never recorded (no frame since):
		// drop it; its image is replaced below.
		VkImage img = pending_lm_.img;
		VkBuffer sb = pending_lm_.stage;
		VkDeviceMemory sm = pending_lm_.stage_mem;
		ring_->deferDestroy([this, sb, sm]() {
			vkDestroyBuffer(dev_, sb, nullptr);
			vkFreeMemory(dev_, sm, nullptr);
		});
		(void)img;
		pending_lm_ = PendingUpload{};
	}

	// New vertex/index buffers (host-visible, written now). The old ones and the
	// old lightmap are released once every frame submitted so far completes.
	VkBuffer nv = VK_NULL_HANDLE, ni = VK_NULL_HANDLE;
	VkDeviceMemory nvm = VK_NULL_HANDLE, nim = VK_NULL_HANDLE;
	void *p = nullptr;
	const VkDeviceSize vbytes = m.vertices.size() * sizeof(MeshVertex);
	const VkDeviceSize ibytes = m.indices.size() * sizeof(uint32_t);
	if (!create_buffer(vbytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, nv, nvm, &p)) return false;
	std::memcpy(p, m.vertices.data(), (size_t)vbytes);
	vkUnmapMemory(dev_, nvm);
	if (!create_buffer(ibytes, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, ni, nim, &p)) return false;
	std::memcpy(p, m.indices.data(), (size_t)ibytes);
	vkUnmapMemory(dev_, nim);
	{
		VkBuffer ov = vbuf_, oi = ibuf_;
		VkDeviceMemory ovm = vmem_, oim = imem_;
		ring_->deferDestroy([this, ov, oi, ovm, oim]() {
			if (ov) vkDestroyBuffer(dev_, ov, nullptr);
			if (oi) vkDestroyBuffer(dev_, oi, nullptr);
			if (ovm) vkFreeMemory(dev_, ovm, nullptr);
			if (oim) vkFreeMemory(dev_, oim, nullptr);
		});
	}
	vbuf_ = nv;
	ibuf_ = ni;
	vmem_ = nvm;
	imem_ = nim;
	for (int i = 0; i < 4; ++i) level_[i] = m.level[i];
	frame_ext_ = m.frame_ext;
	bezel_ = m.bezel;
	lid_ = m.lid;
	sphere_ = m.sphere;
	gem_ = m.gem;
	gem_brilliant_ = m.gem_brilliant;
	disc_ = m.disc;

	// Lightmap: a new image now, its copy recorded at the start of the next frame.
	level_lightmapped_ = m.level_lightmapped && lightmap != nullptr && !lightmap->empty();
	const Rgba8Image lm_grey = solid_image(32, 32, 32, 255);
	const Rgba8Image &lm = level_lightmapped_ ? *lightmap : lm_grey;
	Tex nt;
	VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
	ici.imageType = VK_IMAGE_TYPE_2D;
	ici.format = VK_FORMAT_R8G8B8A8_UNORM;
	ici.extent = {(uint32_t)lm.w, (uint32_t)lm.h, 1};
	ici.mipLevels = 1;
	ici.arrayLayers = 1;
	ici.samples = VK_SAMPLE_COUNT_1_BIT;
	ici.tiling = VK_IMAGE_TILING_OPTIMAL;
	ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	if (vkCreateImage(dev_, &ici, nullptr, &nt.img) != VK_SUCCESS) return false;
	VkMemoryRequirements req;
	vkGetImageMemoryRequirements(dev_, nt.img, &req);
	VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
	mai.allocationSize = req.size;
	mai.memoryTypeIndex = find_memory(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
	if (mai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(dev_, &mai, nullptr, &nt.mem) != VK_SUCCESS) return false;
	vkBindImageMemory(dev_, nt.img, nt.mem, 0);
	VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
	vci.image = nt.img;
	vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
	vci.format = ici.format;
	vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
	if (vkCreateImageView(dev_, &vci, nullptr, &nt.view) != VK_SUCCESS) return false;
	nt.mips = 1;
	PendingUpload up;
	up.img = nt.img;
	up.w = (uint32_t)lm.w;
	up.h = (uint32_t)lm.h;
	void *mapped = nullptr;
	if (!create_buffer((VkDeviceSize)lm.w * lm.h * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, up.stage, up.stage_mem,
	                   &mapped)) {
		return false;
	}
	std::memcpy(mapped, lm.px.data(), (size_t)lm.w * lm.h * 4);
	pending_lm_ = up;
	{
		Tex old = lightmap_;
		ring_->deferDestroy([this, old]() mutable { destroy_tex(old); });
	}
	lightmap_ = nt;

	// A fresh scene set pointing at the new lightmap; the old one is freed once
	// the frames still reading it are done.
	VkDescriptorSet ns = VK_NULL_HANDLE;
	if (!create_scene_set(ns)) {
		LOGE("renderer: scene descriptor set allocation failed");
		return false;
	}
	write_scene_set(ns);
	{
		VkDescriptorSet os = scene_set_;
		VkDescriptorPool pool = pool_;
		ring_->deferDestroy([this, os, pool]() {
			if (os) vkFreeDescriptorSets(dev_, pool, 1, &os);
		});
	}
	scene_set_ = ns;
	cube_valid_ = false;
	cube_faces_done_ = 0;
	LOGI("renderer: level staged in %.1f ms without a GPU wait (%.1f MB vertices+indices, lightmap %ux%u copy in the "
	     "next frame)",
	     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(),
	     (vbytes + ibytes) / 1048576.0, up.w, up.h);
	return true;
}

bool
Renderer::create_render_pass()
{
	// Attachment order: 0 colour (MSAA, or the 1x HDR image itself at 1x),
	// 1 depth, [2 the 1x HDR resolve target, with MSAA], then on tile the
	// runtime's swapchain image. Nothing is ever loaded (no LOAD_OP_LOAD); the
	// only stores are the swapchain image and, on the split path, the 1x HDR
	// image the upscaling pass samples.
	const bool msaa = samples_ != VK_SAMPLE_COUNT_1_BIT;
	const bool on_tile = !split();
	VkAttachmentDescription att[4] = {};
	uint32_t n = 0;
	const uint32_t color_i = n++;
	att[color_i].format = hdr_format_;
	att[color_i].samples = samples_;
	att[color_i].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
	att[color_i].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
	att[color_i].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	att[color_i].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
	att[color_i].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	att[color_i].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	const uint32_t depth_i = n++;
	att[depth_i] = att[color_i];
	att[depth_i].format = depth_format_;
	att[depth_i].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
	uint32_t hdr_i = color_i;
	if (msaa) {
		hdr_i = n++;
		att[hdr_i] = att[color_i];
		att[hdr_i].samples = VK_SAMPLE_COUNT_1_BIT;
		att[hdr_i].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	}
	if (on_tile) {
		att[hdr_i].finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	} else {
		att[hdr_i].storeOp = VK_ATTACHMENT_STORE_OP_STORE; // sampled by the upscaling pass
		att[hdr_i].finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	}
	uint32_t swap_i = UINT32_MAX;
	VkAttachmentDescription swap_att = {};
	swap_att.format = swap_format_;
	swap_att.samples = VK_SAMPLE_COUNT_1_BIT;
	swap_att.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	swap_att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	swap_att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	swap_att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
	// Acquired and released in COLOR_ATTACHMENT_OPTIMAL (OpenXR Vulkan binding).
	swap_att.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	swap_att.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	if (on_tile) {
		swap_i = n++;
		att[swap_i] = swap_att;
	}

	VkAttachmentReference color_ref = {color_i, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
	VkAttachmentReference depth_ref = {depth_i, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
	VkAttachmentReference resolve_ref = {hdr_i, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
	VkAttachmentReference input_ref = {hdr_i, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
	VkAttachmentReference swap_ref = {swap_i, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};

	VkSubpassDescription sub[2] = {};
	sub[0].pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
	sub[0].colorAttachmentCount = 1;
	sub[0].pColorAttachments = &color_ref;
	sub[0].pResolveAttachments = msaa ? &resolve_ref : nullptr;
	sub[0].pDepthStencilAttachment = &depth_ref;
	sub[1].pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
	sub[1].inputAttachmentCount = 1;
	sub[1].pInputAttachments = &input_ref;
	sub[1].colorAttachmentCount = 1;
	sub[1].pColorAttachments = &swap_ref;

	VkSubpassDependency dep[4] = {};
	uint32_t nd = 0;
	// Previous frame (the shared targets: its depth/colour writes and its
	// tone-map read of the HDR image) before this frame's scene pass.
	dep[nd].srcSubpass = VK_SUBPASS_EXTERNAL;
	dep[nd].dstSubpass = 0;
	dep[nd].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
	                       VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
	dep[nd].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
	                       VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
	dep[nd].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	dep[nd].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
	                        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	nd++;
	if (on_tile) {
		// Scene -> tone-map input, per pixel (stays on tile).
		dep[nd].srcSubpass = 0;
		dep[nd].dstSubpass = 1;
		dep[nd].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		dep[nd].dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
		dep[nd].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
		dep[nd].dstAccessMask = VK_ACCESS_INPUT_ATTACHMENT_READ_BIT;
		dep[nd].dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT;
		nd++;
		// Swapchain image: prior use (runtime compose) before our write.
		dep[nd].srcSubpass = VK_SUBPASS_EXTERNAL;
		dep[nd].dstSubpass = 1;
		dep[nd].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		dep[nd].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		dep[nd].srcAccessMask = 0;
		dep[nd].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
		nd++;
	} else {
		// The HDR image's store before the upscaling pass samples it.
		dep[nd].srcSubpass = 0;
		dep[nd].dstSubpass = VK_SUBPASS_EXTERNAL;
		dep[nd].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		dep[nd].dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
		dep[nd].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
		dep[nd].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
		nd++;
	}

	VkRenderPassCreateInfo rpci = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
	rpci.attachmentCount = n;
	rpci.pAttachments = att;
	rpci.subpassCount = on_tile ? 2 : 1;
	rpci.pSubpasses = sub;
	rpci.dependencyCount = nd;
	rpci.pDependencies = dep;
	if (vkCreateRenderPass(dev_, &rpci, nullptr, &pass_) != VK_SUCCESS) {
		LOGE("renderer: vkCreateRenderPass failed");
		return false;
	}
	if (on_tile) return true;

	// Split path: the upscaling tone map, one subpass into the swapchain image.
	VkAttachmentReference sref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
	VkSubpassDescription ts = {};
	ts.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
	ts.colorAttachmentCount = 1;
	ts.pColorAttachments = &sref;
	VkSubpassDependency td[2] = {};
	td[0].srcSubpass = VK_SUBPASS_EXTERNAL;
	td[0].dstSubpass = 0;
	td[0].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
	td[0].dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
	td[0].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
	td[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
	td[1] = td[0];
	td[1].srcSubpass = 0;
	td[1].dstSubpass = VK_SUBPASS_EXTERNAL;
	td[1].srcStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
	td[1].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
	td[1].srcAccessMask = 0;
	td[1].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
	rpci.attachmentCount = 1;
	rpci.pAttachments = &swap_att;
	rpci.subpassCount = 1;
	rpci.pSubpasses = &ts;
	rpci.dependencyCount = 2;
	rpci.pDependencies = td;
	if (vkCreateRenderPass(dev_, &rpci, nullptr, &tone_pass_) != VK_SUCCESS) {
		LOGE("renderer: vkCreateRenderPass (upscale) failed");
		return false;
	}
	return true;
}

bool
Renderer::create_descriptors()
{
	VkDescriptorSetLayoutBinding sb[5] = {};
	sb[0].binding = 0;
	sb[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
	sb[0].descriptorCount = 1;
	sb[0].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
	for (uint32_t i = 1; i < 5; ++i) {
		sb[i].binding = i; // 1 env cube, 2 lightmap, 3 ball scuff, 4 ball dynamic cube
		sb[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		sb[i].descriptorCount = 1;
		sb[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
	}
	VkDescriptorSetLayoutCreateInfo dl = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
	dl.bindingCount = 5;
	dl.pBindings = sb;
	if (vkCreateDescriptorSetLayout(dev_, &dl, nullptr, &scene_dsl_) != VK_SUCCESS) return false;

	VkDescriptorSetLayoutBinding mb[4] = {};
	for (uint32_t i = 0; i < 4; ++i) {
		mb[i].binding = i; // albedo, normal, orm, relief
		mb[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		mb[i].descriptorCount = 1;
		mb[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
	}
	dl.bindingCount = 4;
	dl.pBindings = mb;
	if (vkCreateDescriptorSetLayout(dev_, &dl, nullptr, &mat_dsl_) != VK_SUCCESS) return false;

	VkDescriptorSetLayoutBinding tb = {};
	tb.binding = 0;
	tb.descriptorType = split() ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
	tb.descriptorCount = 1;
	tb.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
	dl.bindingCount = 1;
	dl.pBindings = &tb;
	if (vkCreateDescriptorSetLayout(dev_, &dl, nullptr, &tone_dsl_) != VK_SUCCESS) return false;

	// Room for two extra scene sets: set_level() builds a fresh one while the
	// frames in flight still read the old one (freed later).
	VkDescriptorPoolSize sizes[3] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 3},
	                                 {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 3 * 4 + 1 + 4 * kMaterialCount},
	                                 {VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 1}};
	VkDescriptorPoolCreateInfo pci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
	pci.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
	pci.maxSets = 4 + kMaterialCount;
	pci.poolSizeCount = 3;
	pci.pPoolSizes = sizes;
	if (vkCreateDescriptorPool(dev_, &pci, nullptr, &pool_) != VK_SUCCESS) return false;

	VkDescriptorSetLayout layouts[2 + kMaterialCount] = {scene_dsl_, tone_dsl_};
	for (int m = 0; m < kMaterialCount; ++m) layouts[2 + m] = mat_dsl_;
	VkDescriptorSet sets[2 + kMaterialCount];
	VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
	ai.descriptorPool = pool_;
	ai.descriptorSetCount = 2 + kMaterialCount;
	ai.pSetLayouts = layouts;
	if (vkAllocateDescriptorSets(dev_, &ai, sets) != VK_SUCCESS) return false;
	scene_set_ = sets[0];
	tone_set_ = sets[1];
	for (int m = 0; m < kMaterialCount; ++m) mat_set_[m] = sets[2 + m];

	VkDescriptorBufferInfo bi = {ubo_, 0, sizeof(FrameUboStd140)};
	VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
	w.dstSet = scene_set_;
	w.dstBinding = 0;
	w.descriptorCount = 1;
	w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
	w.pBufferInfo = &bi;
	vkUpdateDescriptorSets(dev_, 1, &w, 0, nullptr);

	VkDescriptorSetLayout scene_sets[2] = {scene_dsl_, mat_dsl_};
	VkPushConstantRange pcr = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(PushBlock)};
	VkPipelineLayoutCreateInfo pl = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
	pl.setLayoutCount = 2;
	pl.pSetLayouts = scene_sets;
	pl.pushConstantRangeCount = 1;
	pl.pPushConstantRanges = &pcr;
	if (vkCreatePipelineLayout(dev_, &pl, nullptr, &scene_layout_) != VK_SUCCESS) return false;
	VkPushConstantRange up_pcr = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(UpPush)};
	pl.setLayoutCount = 1;
	pl.pSetLayouts = &tone_dsl_;
	pl.pushConstantRangeCount = split() ? 1 : 0;
	pl.pPushConstantRanges = split() ? &up_pcr : nullptr;
	return vkCreatePipelineLayout(dev_, &pl, nullptr, &tone_layout_) == VK_SUCCESS;
}

bool
Renderer::create_cube_resources()
{
	const VkFormat fmt = VK_FORMAT_R16G16B16A16_SFLOAT;
	const VkFormatFeatureFlags blit_feats = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT |
	                                        VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
	cube_mips_ = format_supports(phys_, fmt, blit_feats | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) ? 5 : 1; // 64..4

	// Render pass: colour cleared to 0 (alpha 0 = "no geometry, use the
	// environment"), depth cleared and discarded.
	VkAttachmentDescription att[2] = {};
	att[0].format = fmt;
	att[0].samples = VK_SAMPLE_COUNT_1_BIT;
	att[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
	att[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	att[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	att[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
	att[0].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	att[0].finalLayout =
	    cube_mips_ > 1 ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	att[1] = att[0];
	att[1].format = depth_format_;
	att[1].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
	att[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
	VkAttachmentReference cref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
	VkAttachmentReference dref = {1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
	VkSubpassDescription sub = {};
	sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
	sub.colorAttachmentCount = 1;
	sub.pColorAttachments = &cref;
	sub.pDepthStencilAttachment = &dref;
	VkSubpassDependency dep[2] = {};
	// Earlier reads of this face (previous frames' main pass) and the previous
	// face's depth use, before this pass writes.
	dep[0].srcSubpass = VK_SUBPASS_EXTERNAL;
	dep[0].dstSubpass = 0;
	dep[0].srcStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
	                      VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
	dep[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
	                      VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
	dep[0].srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	dep[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
	                       VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	// Face written before the mip blits / the main pass's sampling.
	dep[1].srcSubpass = 0;
	dep[1].dstSubpass = VK_SUBPASS_EXTERNAL;
	dep[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
	dep[1].dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
	dep[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
	dep[1].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
	VkRenderPassCreateInfo rpci = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
	rpci.attachmentCount = 2;
	rpci.pAttachments = att;
	rpci.subpassCount = 1;
	rpci.pSubpasses = &sub;
	rpci.dependencyCount = 2;
	rpci.pDependencies = dep;
	if (vkCreateRenderPass(dev_, &rpci, nullptr, &cube_pass_) != VK_SUCCESS) return false;

	VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
	ici.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
	ici.imageType = VK_IMAGE_TYPE_2D;
	ici.format = fmt;
	ici.extent = {kCubeSize, kCubeSize, 1};
	ici.mipLevels = cube_mips_;
	ici.arrayLayers = 6;
	ici.samples = VK_SAMPLE_COUNT_1_BIT;
	ici.tiling = VK_IMAGE_TILING_OPTIMAL;
	ici.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
	            VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	if (vkCreateImage(dev_, &ici, nullptr, &cube_img_) != VK_SUCCESS) return false;
	VkMemoryRequirements req;
	vkGetImageMemoryRequirements(dev_, cube_img_, &req);
	VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
	mai.allocationSize = req.size;
	mai.memoryTypeIndex = find_memory(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
	if (mai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(dev_, &mai, nullptr, &cube_mem_) != VK_SUCCESS)
		return false;
	vkBindImageMemory(dev_, cube_img_, cube_mem_, 0);

	VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
	vci.image = cube_img_;
	vci.viewType = VK_IMAGE_VIEW_TYPE_CUBE;
	vci.format = fmt;
	vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, cube_mips_, 0, 6};
	if (vkCreateImageView(dev_, &vci, nullptr, &cube_view_) != VK_SUCCESS) return false;

	const VkImageAspectFlags depth_aspect =
	    (depth_format_ == VK_FORMAT_D24_UNORM_S8_UINT) ? (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)
	                                                   : VK_IMAGE_ASPECT_DEPTH_BIT;
	if (!create_image(depth_format_, kCubeSize, kCubeSize, VK_SAMPLE_COUNT_1_BIT,
	                  VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, depth_aspect, cube_depth_img_, cube_depth_mem_,
	                  cube_depth_view_, true)) {
		return false;
	}
	for (uint32_t f = 0; f < 6; ++f) {
		vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
		vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, f, 1};
		if (vkCreateImageView(dev_, &vci, nullptr, &cube_face_view_[f]) != VK_SUCCESS) return false;
		VkImageView fatt[2] = {cube_face_view_[f], cube_depth_view_};
		VkFramebufferCreateInfo fci = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
		fci.renderPass = cube_pass_;
		fci.attachmentCount = 2;
		fci.pAttachments = fatt;
		fci.width = kCubeSize;
		fci.height = kCubeSize;
		fci.layers = 1;
		if (vkCreateFramebuffer(dev_, &fci, nullptr, &cube_fb_[f]) != VK_SUCCESS) return false;
	}

	// Start cleared (alpha 0) and shader-readable.
	VkResult res = ring_->submitImmediate([&](VkCommandBuffer cmd) {
		VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
		b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		b.image = cube_img_;
		b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, cube_mips_, 0, 6};
		b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
		                     nullptr, 1, &b);
		VkClearColorValue zero = {};
		vkCmdClearColorImage(cmd, cube_img_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &b.subresourceRange);
		b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
		vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr,
		                     0, nullptr, 1, &b);
	});
	if (res != VK_SUCCESS) return false;
	write_image_descriptor(scene_set_, 4, env_sampler_, cube_view_);
	LOGI("renderer: ball cubemap %ux%u x6 RGBA16F, %u mips (%s)", kCubeSize, kCubeSize, cube_mips_,
	     cube_mips_ > 1 ? "blit chain" : "no blit support: single level");
	return true;
}

bool
Renderer::create_pipelines()
{
	VkShaderModule sv = make_module(dev_, scene_vert_spv, sizeof(scene_vert_spv));
	VkShaderModule sf = make_module(dev_, scene_frag_spv, sizeof(scene_frag_spv));
	VkShaderModule cf = make_module(dev_, cube_frag_spv, sizeof(cube_frag_spv));
	VkShaderModule tv = make_module(dev_, tonemap_vert_spv, sizeof(tonemap_vert_spv));
	VkShaderModule tf = split() ? make_module(dev_, tonemap_up_frag_spv, sizeof(tonemap_up_frag_spv))
	                            : make_module(dev_, tonemap_frag_spv, sizeof(tonemap_frag_spv));
	if (!sv || !sf || !cf || !tv || !tf) return false;

	VkPipelineShaderStageCreateInfo st[2] = {};
	st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
	st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
	st[0].pName = st[1].pName = "main";

	VkVertexInputBindingDescription vb = {0, sizeof(MeshVertex), VK_VERTEX_INPUT_RATE_VERTEX};
	VkVertexInputAttributeDescription va[5] = {
	    {0, 0, VK_FORMAT_R32G32B32_SFLOAT, (uint32_t)offsetof(MeshVertex, pos)},
	    {1, 0, VK_FORMAT_R32G32B32_SFLOAT, (uint32_t)offsetof(MeshVertex, nrm)},
	    {2, 0, VK_FORMAT_R32G32B32A32_SFLOAT, (uint32_t)offsetof(MeshVertex, tan)},
	    {3, 0, VK_FORMAT_R32G32_SFLOAT, (uint32_t)offsetof(MeshVertex, uv0)},
	    {4, 0, VK_FORMAT_R32G32_SFLOAT, (uint32_t)offsetof(MeshVertex, uv1)},
	};
	VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
	vi.vertexBindingDescriptionCount = 1;
	vi.pVertexBindingDescriptions = &vb;
	vi.vertexAttributeDescriptionCount = 5;
	vi.pVertexAttributeDescriptions = va;
	VkPipelineVertexInputStateCreateInfo vi_none = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};

	VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
	ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
	VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
	vp.viewportCount = 1;
	vp.scissorCount = 1;
	VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
	rs.polygonMode = VK_POLYGON_MODE_FILL;
	rs.cullMode = VK_CULL_MODE_NONE;
	rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
	rs.lineWidth = 1.0f;
	VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
	ms.rasterizationSamples = samples_;
	VkPipelineMultisampleStateCreateInfo ms1 = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
	ms1.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
	VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
	ds.depthTestEnable = VK_TRUE;
	ds.depthWriteEnable = VK_TRUE;
	ds.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
	VkPipelineDepthStencilStateCreateInfo ds_test = ds;
	ds_test.depthWriteEnable = VK_FALSE;
	VkPipelineDepthStencilStateCreateInfo ds_off = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
	VkPipelineColorBlendAttachmentState cba = {};
	cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT |
	                     VK_COLOR_COMPONENT_A_BIT;
	VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
	cb.attachmentCount = 1;
	cb.pAttachments = &cba;
	// Premultiplied "over" for the glass lid.
	VkPipelineColorBlendAttachmentState cba_over = cba;
	cba_over.blendEnable = VK_TRUE;
	cba_over.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
	cba_over.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
	cba_over.colorBlendOp = VK_BLEND_OP_ADD;
	cba_over.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
	cba_over.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
	cba_over.alphaBlendOp = VK_BLEND_OP_ADD;
	VkPipelineColorBlendStateCreateInfo cb_over = cb;
	cb_over.pAttachments = &cba_over;
	const VkDynamicState dyn_states[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
	VkPipelineDynamicStateCreateInfo dyn = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
	dyn.dynamicStateCount = 2;
	dyn.pDynamicStates = dyn_states;

	VkGraphicsPipelineCreateInfo gp = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
	gp.stageCount = 2;
	gp.pStages = st;
	gp.pInputAssemblyState = &ia;
	gp.pViewportState = &vp;
	gp.pRasterizationState = &rs;
	gp.pColorBlendState = &cb;
	gp.pDynamicState = &dyn;
	gp.renderPass = pass_;

	// Scene, subpass 0. Shading-lite bits as a specialisation constant.
	struct
	{
		int32_t lite, wood, crystal;
		float wood_spec;
		int32_t xray;
	} spec_vals = {(int32_t)cfg_.lite, (int32_t)cfg_.wood, (int32_t)cfg_.crystal, cfg_.wood_spec, 0};
	const VkSpecializationMapEntry lite_e[5] = {{0, 0, 4}, {1, 4, 4}, {2, 8, 4}, {3, 12, 4}, {4, 16, 4}};
	VkSpecializationInfo lite_si = {5, lite_e, sizeof(spec_vals), &spec_vals};
	st[0].module = sv;
	st[1].module = sf;
	st[1].pSpecializationInfo = &lite_si;
	gp.pVertexInputState = &vi;
	gp.pMultisampleState = &ms;
	gp.pDepthStencilState = &ds;
	gp.layout = scene_layout_;
	gp.subpass = 0;
	VkResult r1 = vkCreateGraphicsPipelines(dev_, VK_NULL_HANDLE, 1, &gp, nullptr, &scene_pipe_);

	// Glass lid, subpass 0: depth-tested, not written, blended over.
	gp.pDepthStencilState = &ds_test;
	gp.pColorBlendState = &cb_over;
	VkResult r2 = vkCreateGraphicsPipelines(dev_, VK_NULL_HANDLE, 1, &gp, nullptr, &lid_pipe_);

	// X-ray variants (specialisation constant 4, so the default pipeline keeps no
	// discard and its early-Z): 1 = opaque wood with the upper part cut away,
	// 3 = the upper part's depth pre-pass (no colour), 2 = its colour, blended over
	// and depth-tested against the pre-pass (only the nearest translucent surface).
	VkResult rx = VK_SUCCESS;
	{
		VkPipelineColorBlendAttachmentState cba_none = cba;
		cba_none.colorWriteMask = 0;
		VkPipelineColorBlendStateCreateInfo cb_none = cb;
		cb_none.pAttachments = &cba_none;
		spec_vals.xray = 1;
		gp.pDepthStencilState = &ds;
		gp.pColorBlendState = &cb;
		rx = vkCreateGraphicsPipelines(dev_, VK_NULL_HANDLE, 1, &gp, nullptr, &xray_cut_pipe_);
		spec_vals.xray = 3;
		gp.pColorBlendState = &cb_none;
		if (rx == VK_SUCCESS) rx = vkCreateGraphicsPipelines(dev_, VK_NULL_HANDLE, 1, &gp, nullptr, &xray_depth_pipe_);
		spec_vals.xray = 2;
		gp.pDepthStencilState = &ds_test;
		gp.pColorBlendState = &cb_over;
		if (rx == VK_SUCCESS) rx = vkCreateGraphicsPipelines(dev_, VK_NULL_HANDLE, 1, &gp, nullptr, &xray_color_pipe_);
		spec_vals.xray = 0;
		if (rx != VK_SUCCESS) LOGE("renderer: x-ray pipelines failed (%d); see-through deck disabled", (int)rx);
	}

	// Ball cubemap proxy, its own pass (1x, 64 px).
	st[1].module = cf;
	st[1].pSpecializationInfo = nullptr;
	gp.pColorBlendState = &cb;
	gp.pDepthStencilState = &ds;
	gp.pMultisampleState = &ms1;
	gp.renderPass = cube_pass_;
	gp.subpass = 0;
	VkResult r3 = vkCreateGraphicsPipelines(dev_, VK_NULL_HANDLE, 1, &gp, nullptr, &cube_pipe_);

	// Tone map, subpass 1.
	const VkBool32 encode = swap_srgb_ ? VK_FALSE : VK_TRUE;
	VkSpecializationMapEntry se = {0, 0, sizeof(VkBool32)};
	VkSpecializationInfo si = {1, &se, sizeof(encode), &encode};
	st[0].module = tv;
	st[1].module = tf;
	st[1].pSpecializationInfo = &si;
	gp.pVertexInputState = &vi_none;
	gp.pMultisampleState = &ms1;
	gp.pDepthStencilState = &ds_off;
	gp.layout = tone_layout_;
	gp.renderPass = split() ? tone_pass_ : pass_;
	gp.subpass = split() ? 0 : 1;
	VkResult r4 = vkCreateGraphicsPipelines(dev_, VK_NULL_HANDLE, 1, &gp, nullptr, &tone_pipe_);

	vkDestroyShaderModule(dev_, sv, nullptr);
	vkDestroyShaderModule(dev_, sf, nullptr);
	vkDestroyShaderModule(dev_, cf, nullptr);
	vkDestroyShaderModule(dev_, tv, nullptr);
	vkDestroyShaderModule(dev_, tf, nullptr);
	if (r1 != VK_SUCCESS || r2 != VK_SUCCESS || r3 != VK_SUCCESS || r4 != VK_SUCCESS) {
		LOGE("renderer: pipeline creation failed (%d, %d, %d, %d)", (int)r1, (int)r2, (int)r3, (int)r4);
		return false;
	}
	return true;
}

bool
Renderer::upload_env(const EnvMaps &env)
{
	VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
	ici.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
	ici.imageType = VK_IMAGE_TYPE_2D;
	ici.format = VK_FORMAT_R16G16B16A16_SFLOAT;
	ici.extent = {(uint32_t)kEnvBase, (uint32_t)kEnvBase, 1};
	ici.mipLevels = kEnvMips;
	ici.arrayLayers = 6;
	ici.samples = VK_SAMPLE_COUNT_1_BIT;
	ici.tiling = VK_IMAGE_TILING_OPTIMAL;
	ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	if (vkCreateImage(dev_, &ici, nullptr, &env_img_) != VK_SUCCESS) return false;
	VkMemoryRequirements req;
	vkGetImageMemoryRequirements(dev_, env_img_, &req);
	VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
	mai.allocationSize = req.size;
	mai.memoryTypeIndex = find_memory(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
	if (mai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(dev_, &mai, nullptr, &env_mem_) != VK_SUCCESS)
		return false;
	vkBindImageMemory(dev_, env_img_, env_mem_, 0);

	size_t total = 0;
	for (const auto &m : env.mips) total += m.size() * sizeof(uint16_t);
	VkBuffer stage = VK_NULL_HANDLE;
	VkDeviceMemory stage_mem = VK_NULL_HANDLE;
	void *mapped = nullptr;
	if (!create_buffer(total, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, stage, stage_mem, &mapped)) return false;
	std::vector<VkBufferImageCopy> regions;
	size_t off = 0;
	for (int m = 0; m < kEnvMips; ++m) {
		const size_t bytes = env.mips[m].size() * sizeof(uint16_t);
		std::memcpy((char *)mapped + off, env.mips[m].data(), bytes);
		VkBufferImageCopy r = {};
		r.bufferOffset = off;
		r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, (uint32_t)m, 0, 6};
		r.imageExtent = {(uint32_t)(kEnvBase >> m), (uint32_t)(kEnvBase >> m), 1};
		regions.push_back(r);
		off += bytes;
	}

	VkResult res = ring_->submitImmediate([&](VkCommandBuffer cmd) {
		VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
		b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		b.image = env_img_;
		b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, (uint32_t)kEnvMips, 0, 6};
		b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
		                     nullptr, 1, &b);
		vkCmdCopyBufferToImage(cmd, stage, env_img_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, (uint32_t)regions.size(),
		                       regions.data());
		b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
		vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr,
		                     0, nullptr, 1, &b);
	});
	vkDestroyBuffer(dev_, stage, nullptr);
	vkFreeMemory(dev_, stage_mem, nullptr);
	if (res != VK_SUCCESS) {
		LOGE("renderer: env upload failed (%d)", (int)res);
		return false;
	}

	VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
	vci.image = env_img_;
	vci.viewType = VK_IMAGE_VIEW_TYPE_CUBE;
	vci.format = VK_FORMAT_R16G16B16A16_SFLOAT;
	vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, (uint32_t)kEnvMips, 0, 6};
	if (vkCreateImageView(dev_, &vci, nullptr, &env_view_) != VK_SUCCESS) return false;

	VkDescriptorImageInfo ii = {env_sampler_, env_view_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
	VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
	w.dstSet = scene_set_;
	w.dstBinding = 1;
	w.descriptorCount = 1;
	w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	w.pImageInfo = &ii;
	vkUpdateDescriptorSets(dev_, 1, &w, 0, nullptr);

	std::memcpy(sh_, env.sh, sizeof(sh_));
	env_max_mip_ = (float)(kEnvMips - 1);
	return true;
}

bool
Renderer::set_swapchain_images(const VkImage *images, uint32_t count, uint32_t width, uint32_t height)
{
	swap_.assign(count, SwapImage{});
	swap_w_ = width;
	swap_h_ = height;
	for (uint32_t i = 0; i < count; ++i) {
		swap_[i].image = images[i];
		VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
		vci.image = images[i];
		vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
		vci.format = swap_format_;
		vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
		if (vkCreateImageView(dev_, &vci, nullptr, &swap_[i].view) != VK_SUCCESS) return false;
	}
	return true;
}

void
Renderer::destroy_targets()
{
	for (SwapImage &s : swap_) {
		if (s.fb) vkDestroyFramebuffer(dev_, s.fb, nullptr);
		s.fb = VK_NULL_HANDLE;
	}
	if (scene_fb_) vkDestroyFramebuffer(dev_, scene_fb_, nullptr);
	scene_fb_ = VK_NULL_HANDLE;
	auto kill = [&](VkImage &i, VkDeviceMemory &m, VkImageView &v) {
		if (v) vkDestroyImageView(dev_, v, nullptr);
		if (i) vkDestroyImage(dev_, i, nullptr);
		if (m) vkFreeMemory(dev_, m, nullptr);
		i = VK_NULL_HANDLE;
		m = VK_NULL_HANDLE;
		v = VK_NULL_HANDLE;
	};
	kill(msaa_img_, msaa_mem_, msaa_view_);
	kill(depth_img_, depth_mem_, depth_view_);
	kill(hdr_img_, hdr_mem_, hdr_view_);
	target_w_ = target_h_ = used_w_ = used_h_ = 0;
}

bool
Renderer::ensure_targets(uint32_t used_w, uint32_t used_h, uint32_t w, uint32_t h)
{
	if (used_w == used_w_ && used_h == used_h_ && w == target_w_ && h == target_h_ && hdr_img_ != VK_NULL_HANDLE) {
		return true;
	}
	// Rare (first frame, rotation): the targets are shared by frames in flight,
	// so drain them first. ring.waitAll() is the documented resize escape hatch.
	ring_->waitAll();
	destroy_targets();
	const bool msaa = samples_ != VK_SAMPLE_COUNT_1_BIT;
	const VkImageAspectFlags depth_aspect =
	    (depth_format_ == VK_FORMAT_D24_UNORM_S8_UINT) ? (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)
	                                                   : VK_IMAGE_ASPECT_DEPTH_BIT;
	// The 1x HDR image: transient input attachment on tile; sampled and stored
	// on the split path.
	const VkImageUsageFlags hdr_usage =
	    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | (split() ? VK_IMAGE_USAGE_SAMPLED_BIT : VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT);
	bool ok = (!msaa || create_image(hdr_format_, w, h, samples_, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
	                                 VK_IMAGE_ASPECT_COLOR_BIT, msaa_img_, msaa_mem_, msaa_view_, true)) &&
	          create_image(depth_format_, w, h, samples_, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, depth_aspect,
	                       depth_img_, depth_mem_, depth_view_, true) &&
	          create_image(hdr_format_, w, h, VK_SAMPLE_COUNT_1_BIT, hdr_usage, VK_IMAGE_ASPECT_COLOR_BIT, hdr_img_,
	                       hdr_mem_, hdr_view_, !split());
	if (!ok) {
		LOGE("renderer: target allocation failed (%ux%u)", w, h);
		destroy_targets();
		return false;
	}
	VkImageView att[4];
	uint32_t n = 0;
	att[n++] = msaa ? msaa_view_ : hdr_view_;
	att[n++] = depth_view_;
	if (msaa) att[n++] = hdr_view_;
	VkFramebufferCreateInfo fci = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
	fci.layers = 1;
	if (split()) {
		fci.renderPass = pass_;
		fci.attachmentCount = n;
		fci.pAttachments = att;
		fci.width = w;
		fci.height = h;
		if (vkCreateFramebuffer(dev_, &fci, nullptr, &scene_fb_) != VK_SUCCESS) {
			LOGE("renderer: scene framebuffer creation failed");
			return false;
		}
	}
	for (SwapImage &s : swap_) {
		if (split()) {
			fci.renderPass = tone_pass_;
			fci.attachmentCount = 1;
			fci.pAttachments = &s.view;
			fci.width = used_w;
			fci.height = used_h;
		} else {
			att[n] = s.view;
			fci.renderPass = pass_;
			fci.attachmentCount = n + 1;
			fci.pAttachments = att;
			fci.width = w;
			fci.height = h;
		}
		if (vkCreateFramebuffer(dev_, &fci, nullptr, &s.fb) != VK_SUCCESS) {
			LOGE("renderer: framebuffer creation failed");
			return false;
		}
	}
	VkDescriptorImageInfo ii = {split() ? up_sampler_ : VK_NULL_HANDLE, hdr_view_,
	                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
	VkWriteDescriptorSet wd = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
	wd.dstSet = tone_set_;
	wd.dstBinding = 0;
	wd.descriptorCount = 1;
	wd.descriptorType = split() ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
	wd.pImageInfo = &ii;
	vkUpdateDescriptorSets(dev_, 1, &wd, 0, nullptr);
	target_w_ = w;
	target_h_ = h;
	used_w_ = used_w;
	used_h_ = used_h;
	LOGI("renderer: targets %ux%u for %ux%u (%ux MSAA HDR + depth%s, %s)", w, h, used_w, used_h, cfg_.msaa,
	     split() ? ", stored 1x HDR + upscale pass" : " + 1x HDR on tile", lazy_mem_ ? "lazily allocated" : "device memory");
	return true;
}

// The glass-anchored bezel: plate on the glass plus the skirt stretched up (or
// down) to the level's depth offset. Brass material set must be bound.
void
Renderer::draw_bezel(VkCommandBuffer cmd, const FrameInputs &in, uint32_t view, float rough)
{
	if (bezel_.index_count == 0) return;
	PushBlock pb = {};
	std::memcpy(pb.model, in.glass_to_scene.m, sizeof(pb.model));
	pb.albedo[0] = cfg_.rustic_brass; // rustic strength (flag 32)
	pb.albedo[1] = pb.albedo[2] = 1;
	pb.albedo[3] = 0; // no relief
	pb.mat[0] = rough;
	pb.mat[1] = 1.0f;
	// Skirt z 0..1 -> 0..offset in scene metres, in model units (model scales by s).
	pb.mat[3] = in.level_scale > 0 ? in.z_offset / in.level_scale : 0.0f;
	pb.misc[0] = (int32_t)view;
	pb.misc[1] = 0;
	pb.misc[2] = 2 | (cfg_.rustic_brass > 0 ? 32 : 0);
	vkCmdPushConstants(cmd, scene_layout_, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pb),
	                   &pb);
	vkCmdDrawIndexed(cmd, bezel_.index_count, 1, bezel_.first_index, 0, 0);
}

void
Renderer::record_cube(VkCommandBuffer cmd, const FrameInputs &in, uint32_t dyn_off)
{
	uint32_t faces[6];
	uint32_t nf = 0;
	if (cube_faces_per_frame_ >= 6 || cube_faces_done_ < 6 || cube_faces_per_frame_ == 0) {
		for (uint32_t f = 0; f < 6; ++f) faces[nf++] = f;
	} else {
		for (uint32_t k = 0; k < cube_faces_per_frame_; ++k) faces[nf++] = (cube_next_face_ + k) % 6;
		cube_next_face_ = (cube_next_face_ + cube_faces_per_frame_) % 6;
	}

	const M4 &L2S = in.level_to_scene;
	const float s = in.level_scale;
	const float spin = in.time_s * 0.9f;
	const M3 gem_rot = mul(in.level_rot, m3_from_cols({std::cos(spin), std::sin(spin), 0},
	                                                 {-std::sin(spin), std::cos(spin), 0}, {0, 0, 1}));
	VkDeviceSize zero = 0;
	for (uint32_t k = 0; k < nf; ++k) {
		const uint32_t f = faces[k];
		VkClearValue clears[2] = {};
		clears[1].depthStencil = {1.0f, 0};
		VkRenderPassBeginInfo rp = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
		rp.renderPass = cube_pass_;
		rp.framebuffer = cube_fb_[f];
		rp.renderArea = {{0, 0}, {kCubeSize, kCubeSize}};
		rp.clearValueCount = 2;
		rp.pClearValues = clears;
		vkCmdBeginRenderPass(cmd, &rp, VK_SUBPASS_CONTENTS_INLINE);
		vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, cube_pipe_);
		VkViewport vpt = {0, 0, (float)kCubeSize, (float)kCubeSize, 0, 1};
		VkRect2D sc = {{0, 0}, {kCubeSize, kCubeSize}};
		vkCmdSetViewport(cmd, 0, 1, &vpt);
		vkCmdSetScissor(cmd, 0, 1, &sc);
		vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, scene_layout_, 0, 1, &scene_set_, 1, &dyn_off);
		vkCmdBindVertexBuffers(cmd, 0, 1, &vbuf_, &zero);
		vkCmdBindIndexBuffer(cmd, ibuf_, 0, VK_INDEX_TYPE_UINT32);

		auto draw = [&](const MeshRange &r, const M4 &model, int kind, int flags, const float albedo[3], float emissive) {
			if (r.index_count == 0) return;
			PushBlock pb = {};
			std::memcpy(pb.model, model.m, sizeof(pb.model));
			pb.albedo[0] = albedo[0];
			pb.albedo[1] = albedo[1];
			pb.albedo[2] = albedo[2];
			pb.mat[2] = emissive;
			pb.misc[0] = (int32_t)(kCubeViewBase + f);
			pb.misc[1] = kind;
			pb.misc[2] = flags;
			vkCmdPushConstants(cmd, scene_layout_, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
			                   sizeof(pb), &pb);
			vkCmdDrawIndexed(cmd, r.index_count, 1, r.first_index, 0, 0);
		};
		const float white[3] = {1, 1, 1};
		const int lm_flag = level_lightmapped_ ? 1 : 0;
		for (int m = 0; m < 4; ++m) {
			if (level_[m].index_count == 0) continue;
			vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, scene_layout_, 1, 1, &mat_set_[m], 0,
			                        nullptr);
			draw(level_[m], L2S, 0, lm_flag, white, 0);
		}
		vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, scene_layout_, 1, 1, &mat_set_[2], 0, nullptr);
		draw(frame_ext_, L2S, 0, 0, white, 0);
		draw_bezel(cmd, in, kCubeViewBase + f, 0.3f);
		const float gem_col[3] = {0.20f, 0.85f, 0.62f};
		const float exit_col[3] = {0.95f, 0.62f, 0.22f};
		if (in.gems != nullptr) {
			for (const GemDraw &g : *in.gems) {
				if (!g.visible) continue;
				draw(gem_, model_trs(xform(L2S, g.pos), gem_rot, g.radius * s), 2, 0, gem_col, 0.55f);
			}
		}
		if (in.has_exit && in.exit_radius > 0) {
			V3 p = xform(L2S, in.exit_pos);
			p.z += 0.0003f * s;
			draw(disc_, model_trs(p, in.level_rot, in.exit_radius * s), 2, 0, exit_col, 0.35f);
		}
		vkCmdEndRenderPass(cmd);
	}

	if (cube_mips_ > 1) {
		// Mip chain per updated face (mip 0 is TRANSFER_SRC after the pass).
		VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
		b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		b.image = cube_img_;
		for (uint32_t k = 0; k < nf; ++k) {
			const uint32_t f = faces[k];
			int32_t sz = (int32_t)kCubeSize;
			for (uint32_t i = 1; i < cube_mips_; ++i) {
				b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, i, 1, f, 1};
				b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
				b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
				b.srcAccessMask = 0;
				b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
				vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
				                     nullptr, 0, nullptr, 1, &b);
				VkImageBlit blit = {};
				blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, i - 1, f, 1};
				blit.srcOffsets[1] = {sz, sz, 1};
				blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, i, f, 1};
				blit.dstOffsets[1] = {sz / 2, sz / 2, 1};
				vkCmdBlitImage(cmd, cube_img_, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, cube_img_,
				               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
				b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
				b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
				b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
				b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
				vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
				                     0, nullptr, 1, &b);
				sz /= 2;
			}
			b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, cube_mips_, f, 1};
			b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
			b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
			b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
			b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
			vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0,
			                     nullptr, 0, nullptr, 1, &b);
		}
	}
	cube_faces_done_ += nf;
	if (cube_faces_done_ >= 6) cube_valid_ = true;
}

bool
Renderer::render(uint32_t image_index, const FrameInputs &in)
{
	if (image_index >= swap_.size() || vbuf_ == VK_NULL_HANDLE) return false;
	uint32_t used_w = in.tile_w * in.cols, used_h = in.tile_h * in.rows;
	if (used_w > swap_w_) used_w = swap_w_;
	if (used_h > swap_h_) used_h = swap_h_;
	if (used_w == 0 || used_h == 0) return false;
	// Scene tiles: the eye tiles times the render scale (split path only).
	const uint32_t stile_w = split() ? std::max(1u, (uint32_t)std::lround(in.tile_w * cfg_.scale)) : in.tile_w;
	const uint32_t stile_h = split() ? std::max(1u, (uint32_t)std::lround(in.tile_h * cfg_.scale)) : in.tile_h;
	const uint32_t target_w = split() ? stile_w * in.cols : used_w;
	const uint32_t target_h = split() ? stile_h * in.rows : used_h;
	if (!ensure_targets(used_w, used_h, target_w, target_h)) return false;

	VkCommandBuffer cmd = ring_->beginFrame();
	if (cmd == VK_NULL_HANDLE) return false;
	const uint32_t slot = ring_->slotIndex() % ubo_slots_;

	// ---- GPU timestamps of this slot's previous frame (its fence was waited).
	if (query_pool_ != VK_NULL_HANDLE) {
		if (ts_written_[slot]) {
			uint64_t t[kTsPerSlot] = {};
			if (vkGetQueryPoolResults(dev_, query_pool_, slot * kTsPerSlot, kTsPerSlot, sizeof(t), t,
			                          sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
				auto ms = [&](int a, int b) { return (double)((t[b] - t[a]) & ts_mask_) * ts_period_ns_ / 1e6; };
				const double frame_ms = ms(0, 3);
				const double cube_ms = ms(0, 1);
				if (frame_ms > 0 && frame_ms < 1000) {
					last_gpu_ms_ = frame_ms;
					gpu_frame_sum_ += frame_ms;
					gpu_cube_sum_ += cube_ms;
					gpu_main_sum_ += ms(1, 2);
					gpu_up_sum_ += ms(2, 3);
					gpu_frame_max_ = frame_ms > gpu_frame_max_ ? frame_ms : gpu_frame_max_;
					gpu_samples_++;
					if (cube_faces_per_frame_ == 6 && !cube_fallback_decided_) {
						gpu_cube_sum_full_ += cube_ms;
						if (++gpu_samples_full_ >= 240) {
							const double avg = gpu_cube_sum_full_ / gpu_samples_full_;
							cube_fallback_decided_ = true;
							if (avg > kCubeBudgetMs) {
								cube_faces_per_frame_ = kCubeStaggerFaces;
								LOGW("renderer: ball cubemap costs %.2f ms GPU for 6 faces (> %.1f ms): now %u faces "
								     "per frame",
								     avg, kCubeBudgetMs, kCubeStaggerFaces);
							} else {
								LOGI("renderer: ball cubemap costs %.2f ms GPU for 6 faces (budget %.1f ms): all faces "
								     "every frame",
								     avg, kCubeBudgetMs);
							}
						}
					}
				}
			}
		}
		vkCmdResetQueryPool(cmd, query_pool_, slot * kTsPerSlot, kTsPerSlot);
		vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, query_pool_, slot * kTsPerSlot + 0);
	}

	// ---- a staged level's lightmap copy (set_level), before anything samples it
	if (pending_lm_.img != VK_NULL_HANDLE) {
		VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
		b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		b.image = pending_lm_.img;
		b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
		b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
		                     nullptr, 1, &b);
		VkBufferImageCopy r = {};
		r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
		r.imageExtent = {pending_lm_.w, pending_lm_.h, 1};
		vkCmdCopyBufferToImage(cmd, pending_lm_.stage, pending_lm_.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
		b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
		vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr,
		                     0, nullptr, 1, &b);
		VkBuffer sb = pending_lm_.stage;
		VkDeviceMemory sm = pending_lm_.stage_mem;
		ring_->deferDestroy([this, sb, sm]() { // runs after THIS frame's fence
			vkDestroyBuffer(dev_, sb, nullptr);
			vkFreeMemory(dev_, sm, nullptr);
		});
		pending_lm_ = PendingUpload{};
	}

	// ---- frame UBO
	const M4 &L2S = in.level_to_scene;
	const float s = in.level_scale;
	const V3 ball_c = xform(L2S, in.ball_center);
	FrameUboStd140 &u = *reinterpret_cast<FrameUboStd140 *>((char *)ubo_mapped_ + slot * ubo_stride_);
	const uint32_t nviews = in.views.count < kRendererMaxViews ? in.views.count : kRendererMaxViews;
	for (uint32_t i = 0; i < nviews; ++i) {
		std::memcpy(u.views[i].view_proj, in.views.view_proj[i].m, sizeof(float) * 16);
		u.views[i].cam_pos[0] = in.views.cam_pos[i].x;
		u.views[i].cam_pos[1] = in.views.cam_pos[i].y;
		u.views[i].cam_pos[2] = in.views.cam_pos[i].z;
		u.views[i].cam_pos[3] = 1.0f;
	}
	const float cube_near = in.ball_radius * s * 0.9f;
	for (uint32_t f = 0; f < 6; ++f) {
		const M4 vp = cube_face_view_proj((int)f, ball_c, cube_near, 1.0f);
		std::memcpy(u.views[kCubeViewBase + f].view_proj, vp.m, sizeof(vp.m));
		u.views[kCubeViewBase + f].cam_pos[0] = ball_c.x;
		u.views[kCubeViewBase + f].cam_pos[1] = ball_c.y;
		u.views[kCubeViewBase + f].cam_pos[2] = ball_c.z;
		u.views[kCubeViewBase + f].cam_pos[3] = 1.0f;
	}
	M4 er = m4_from_m3_t(in.env_rot, {0, 0, 0});
	std::memcpy(u.env_rot, er.m, sizeof(u.env_rot));
	u.ball[0] = ball_c.x;
	u.ball[1] = ball_c.y;
	u.ball[2] = ball_c.z;
	u.ball[3] = in.ball_radius * s;
	u.key_dir[0] = kKeyDir.x;
	u.key_dir[1] = kKeyDir.y;
	u.key_dir[2] = kKeyDir.z;
	u.key_dir[3] = 0;
	u.key_color[0] = kKeyColor.x;
	u.key_color[1] = kKeyColor.y;
	u.key_color[2] = kKeyColor.z;
	u.key_color[3] = 0;
	for (int i = 0; i < 9; ++i) {
		u.sh[i][0] = sh_[i][0];
		u.sh[i][1] = sh_[i][1];
		u.sh[i][2] = sh_[i][2];
		u.sh[i][3] = 0;
	}
	u.params[0] = kExposure;
	u.params[1] = env_max_mip_;
	u.params[2] = kIblIntensity;
	u.params[3] = in.time_s;
	u.depth_ao[0] = in.floor_z * s + in.z_offset;
	u.depth_ao[1] = in.deck_bottom_z * s + in.z_offset;
	u.depth_ao[2] = kMinAmbientAtFloor;
	u.depth_ao[3] = 0;
	{
		std::memset(u.gems, 0, sizeof(u.gems));
		uint32_t gc = 0;
		if (in.gems != nullptr && (cfg_.crystal & kCrystalCaustic)) {
			for (const GemDraw &g : *in.gems) {
				if (gc >= 8) break;
				if (!g.visible) continue;
				const V3 p = xform(in.level_to_scene, g.pos);
				u.gems[gc][0] = p.x;
				u.gems[gc][1] = p.y;
				u.gems[gc][2] = p.z;
				u.gems[gc][3] = g.radius * s;
				gc++;
			}
		}
		u.gem_info[0] = (float)gc;
		u.gem_info[1] = 1.0f;
		u.gem_info[2] = u.gem_info[3] = 0;
		const bool socket = in.has_exit && in.exit_radius > 0 && (cfg_.exit & kExitSocket);
		const V3 ep = xform(in.level_to_scene, in.exit_pos);
		u.exit_pos[0] = ep.x;
		u.exit_pos[1] = ep.y;
		u.exit_pos[2] = ep.z;
		u.exit_pos[3] = (in.has_exit && in.exit_radius > 0) ? s : 0.0f;
		u.exit_state[0] = in.exit_fx.open;
		u.exit_state[1] = in.exit_fx.pulse;
		u.exit_state[2] = in.exit_fx.arrive_t;
		u.exit_state[3] = in.exit_fx.flicker;
		u.exit_marks[0] = (float)in.exit_fx.marks_lit;
		u.exit_marks[1] = socket ? (float)in.exit_fx.marks : 0.0f;
		u.exit_marks[2] = in.exit_radius;
		u.exit_marks[3] = in.ball_radius;
		const V3 gp = xform(in.level_to_scene, in.exit_fx.glint_pos);
		u.glint[0] = gp.x;
		u.glint[1] = gp.y;
		u.glint[2] = gp.z;
		u.glint[3] = in.exit_fx.glint;
		const V3 rp = xform(in.level_to_scene, in.ripple_pos);
		u.ripple[0] = rp.x;
		u.ripple[1] = rp.y;
		u.ripple[2] = rp.z;
		u.ripple[3] = in.ripple_age;
	}
	const bool xray_on = in.xray > 0.002f && xray_color_pipe_ != VK_NULL_HANDLE;
	u.xray[0] = xray_on ? in.xray : 0.0f;
	u.xray[1] = in.deck_bottom_z - 0.0002f; // the deck's underside fades too; lower walls end far below
	u.xray[2] = 0.3f;                        // lower-floor baked light x (1 + this x amount)
	u.xray[3] = 0;
	const uint32_t dyn_off = (uint32_t)(slot * ubo_stride_);

	// ---- the ball's dynamic cubemap (before the main pass, shared by all eyes)
	if (cube_faces_per_frame_ > 0 && cfg_.scene) {
		record_cube(cmd, in, dyn_off);
	} else {
		cube_valid_ = false;
	}
	u.ball_cube[0] = cube_valid_ ? 1.0f : 0.0f;
	u.ball_cube[1] = (float)(cube_mips_ - 1);
	u.ball_cube[2] = kLidGain;
	u.ball_cube[3] = 0;
	if (query_pool_ != VK_NULL_HANDLE) {
		vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, query_pool_, slot * kTsPerSlot + 1);
	}

	// ---- main render pass: the scene over the (scaled) eye tiles
	VkClearValue clears[4] = {};
	std::memcpy(clears[0].color.float32, kBackdrop, sizeof(kBackdrop));
	clears[1].depthStencil = {1.0f, 0};
	VkRenderPassBeginInfo rp = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
	rp.renderPass = pass_;
	rp.framebuffer = split() ? scene_fb_ : swap_[image_index].fb;
	rp.renderArea = {{0, 0}, {target_w, target_h}};
	rp.clearValueCount = 4;
	rp.pClearValues = clears;
	vkCmdBeginRenderPass(cmd, &rp, VK_SUBPASS_CONTENTS_INLINE);

	vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, scene_pipe_);
	vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, scene_layout_, 0, 1, &scene_set_, 1, &dyn_off);
	VkDeviceSize zero = 0;
	vkCmdBindVertexBuffers(cmd, 0, 1, &vbuf_, &zero);
	vkCmdBindIndexBuffer(cmd, ibuf_, 0, VK_INDEX_TYPE_UINT32);

	const M3 ball_rot =
	    mul(in.level_rot, m3_from_quat(in.ball_quat[0], in.ball_quat[1], in.ball_quat[2], in.ball_quat[3]));
	const M4 ball_model = model_trs(ball_c, ball_rot, in.ball_radius * s);
	const float spin = in.time_s * 0.5f;
	const M3 gem_rot = mul(in.level_rot, m3_from_cols({std::cos(spin), std::sin(spin), 0},
	                                                 {-std::sin(spin), std::cos(spin), 0}, {0, 0, 1}));

	// Relief amplitude in UV units (UV and geometry scale together, so this is
	// the real height at any level scale), times the launch-option gain.
	auto relief_uv = [&](int m) {
		// brass_floor: 0.03 mm of relief is a fraction of a pixel on the panel; no
		// parallax there (it covers the whole lower floor, so it is not free).
		if (m == 3) return 0.0f;
		return has_relief_[m] ? material_relief_mm(m) * 1e-3f / material_tile_m(m) * cfg_.relief_gain : 0.0f;
	};
	auto draw = [&](const MeshRange &r, const M4 &model, int kind, int flags, uint32_t view, const float albedo[3],
	                float rough, float metal, float emissive, float relief = 0.0f, float finish = 0.0f) {
		if (r.index_count == 0) return;
		PushBlock pb = {};
		std::memcpy(pb.model, model.m, sizeof(pb.model));
		pb.albedo[0] = albedo[0];
		pb.albedo[1] = albedo[1];
		pb.albedo[2] = albedo[2];
		pb.albedo[3] = relief;
		pb.mat[0] = rough;
		pb.mat[1] = metal;
		pb.mat[2] = emissive;
		pb.mat[3] = finish;
		pb.misc[0] = (int32_t)view;
		pb.misc[1] = kind;
		pb.misc[2] = flags;
		vkCmdPushConstants(cmd, scene_layout_, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
		                   sizeof(pb), &pb);
		vkCmdDrawIndexed(cmd, r.index_count, 1, r.first_index, 0, 0);
	};
	const float white[3] = {1, 1, 1};
	const float crystal_tint[3] = {0.62f, 0.86f, 0.80f}; // faint aqua body (was the blue-green gem colour)
	const float exit_col[3] = {0.95f, 0.62f, 0.22f};
	const int lm_flag = level_lightmapped_ ? 1 : 0;

	auto set_view = [&](uint32_t v) {
		const uint32_t tx = in.cols ? v % in.cols : 0, ty = in.cols ? v / in.cols : 0;
		VkViewport vpt = {(float)(tx * stile_w), (float)(ty * stile_h), (float)stile_w, (float)stile_h, 0, 1};
		VkRect2D sc = {{(int32_t)(tx * stile_w), (int32_t)(ty * stile_h)}, {stile_w, stile_h}};
		vkCmdSetViewport(cmd, 0, 1, &vpt);
		vkCmdSetScissor(cmd, 0, 1, &sc);
	};
	// Rustic strength per material in albedo.x of kind 0 (unused there otherwise).
	auto level_tint = [&](int m, float out[3]) {
		out[0] = m == 1 ? cfg_.rustic_oak : (m == 0 ? cfg_.rustic_walnut : 0.0f);
		out[1] = out[2] = 1.0f;
	};
	// pipe: the pipeline to restore after the wood (x-ray cut variant while x-ray is on).
	auto draw_levels = [&](uint32_t v) {
		for (int m = 0; m < 4; ++m) {
			if (level_[m].index_count == 0) continue;
			const bool wood = m <= 1;
			if (xray_on) vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, wood ? xray_cut_pipe_ : scene_pipe_);
			vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, scene_layout_, 1, 1, &mat_set_[m], 0,
			                        nullptr);
			float tint[3];
			level_tint(m, tint);
			// flag 8: brushed brass (anisotropic along U); flag 16: wood (key specular x wood_spec);
			// flag 32: rustic wood (strength in albedo.x).
			draw(level_[m], L2S, 0, lm_flag | (m == 2 ? 8 : 0) | (wood ? 16 : 0) | (tint[0] > 0 ? 32 : 0), v, tint, 0.5f,
			     0.0f, 0.0f, relief_uv(m), material_finish_weight(m));
		}
		if (xray_on) vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, scene_pipe_);
	};
	// The faded upper wood: depth pre-pass, then colour blended over (per view).
	auto draw_xray = [&](uint32_t v, bool color) {
		for (int m = 0; m <= 1; ++m) {
			if (level_[m].index_count == 0) continue;
			vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, scene_layout_, 1, 1, &mat_set_[m], 0,
			                        nullptr);
			float tint[3];
			level_tint(m, tint);
			draw(level_[m], L2S, 0, lm_flag | 16 | (tint[0] > 0 ? 32 : 0), v, tint, 0.5f, 0.0f, 0.0f,
			     color ? relief_uv(m) : 0.0f, material_finish_weight(m));
		}
	};
	const MeshRange &gem_mesh = (cfg_.crystal & kCrystalBrilliant) ? gem_brilliant_ : gem_;
	// Camera-facing disc (halo / glint sprite) for view v at p (scene), radius rad.
	auto billboard = [&](V3 p, uint32_t v, float rad) {
		V3 f = normalize(in.views.cam_pos[v] - p);
		V3 up0 = std::fabs(f.y) < 0.95f ? V3{0, 1, 0} : V3{1, 0, 0};
		V3 rt = normalize(cross(up0, f));
		V3 up = cross(f, rt);
		return model_trs(p, m3_from_cols(rt, up, f), rad);
	};
	auto draw_effects = [&](uint32_t v) {
		// exit socket: a disc on the floor, radius = the socket's outer edge
		if (in.has_exit && in.exit_radius > 0 && (cfg_.exit & kExitSocket)) {
			const float outer = (in.ball_radius * 1.1f + 0.0085f) * s;
			V3 p = xform(L2S, in.exit_pos);
			p.z += 0.00005f * s;
			draw(disc_, model_trs(p, in.level_rot, outer), 7, 0, v, white, 0.2f, 1.0f, 0.0f);
		}
		if (in.gems != nullptr) {
			const float tint[3] = {0.62f, 0.86f, 0.80f};
			for (const GemDraw &g : *in.gems) {
				const V3 p = xform(L2S, g.pos);
				if (g.visible && (cfg_.crystal & kCrystalHalo)) {
					draw(disc_, billboard(p, v, g.radius * s * 2.4f), 6, 0, v, tint, 0.0f, 0.0f, 0.22f);
				}
				if (!g.visible && g.burst >= 0) {
					const float u = g.burst / kBurstS;
					// brighten + scale up + fade (alpha in emissive slot, scale 1 -> 1.3)
					draw(gem_mesh, model_trs(p, gem_rot, g.radius * s * (1.0f + 0.3f * u)), 4, 4, v, tint, 0.05f,
					     0.0f, 1.0f - u);
					draw(disc_, billboard(p, v, g.radius * s * (2.4f + 2.0f * u)), 6, 0, v, tint, 0.0f, 0.0f,
					     0.5f * (1.0f - u));
				}
			}
		}
		if (in.exit_fx.glint > 0.01f) {
			const float warm[3] = {1.0f, 0.82f, 0.55f};
			draw(disc_, billboard(xform(L2S, in.exit_fx.glint_pos), v, 0.006f * s), 6, 0, v, warm, 0.0f, 0.0f,
			     0.45f * in.exit_fx.glint);
		}
		if (in.ripple_age >= 0) {
			V3 p = xform(L2S, in.ripple_pos);
			draw(disc_, model_trs(p, in.level_rot, 0.008f * s), 5, 0, v, white, 0.0f, 0.0f, in.ripple_age / 0.15f);
		}
		// Lift pads: lime glow ring (kind 8, flat on the floor), landing marker +
		// arc dots when the ball is on the pad, launch burst, flight streak, landing ring.
		if (in.lifts != nullptr) {
			const float lime[3] = {0.55f, 1.0f, 0.38f};
			const LiftFx &lf = *in.lifts;
			auto ring = [&](V3 p_level, float rad, float r0, float w, float strength, float dotw) {
				if (strength <= 0.003f) return;
				V3 p = xform(L2S, p_level);
				PushBlock pb = {};
				const M4 m = model_trs(p, in.level_rot, rad * s);
				std::memcpy(pb.model, m.m, sizeof(pb.model));
				pb.albedo[0] = lime[0];
				pb.albedo[1] = lime[1];
				pb.albedo[2] = lime[2];
				pb.mat[0] = r0;
				pb.mat[1] = w;
				pb.mat[2] = strength;
				pb.mat[3] = dotw;
				pb.misc[0] = (int32_t)v;
				pb.misc[1] = 8;
				vkCmdPushConstants(cmd, scene_layout_, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
				                   sizeof(pb), &pb);
				vkCmdDrawIndexed(cmd, disc_.index_count, 1, disc_.first_index, 0, 0);
			};
			for (const LiftDraw &d : lf.pads) {
				V3 pf = d.pad;
				pf.z += 0.0002f;
				// ring just outside the plate, a faint centre dot over the active spot
				ring(pf, d.plate_r * 1.7f, 0.62f, 0.12f, 0.9f * d.glow, 0.5f * d.glow);
				if (d.marker > 0.003f) {
					V3 t = d.to;
					t.z += 0.0002f;
					ring(t, in.ball_radius * 2.2f, 0.55f, 0.14f, 0.8f * d.marker, 0.35f);
					for (int k = 1; k < kLiftArcPoints - 1; ++k) {
						draw(disc_, billboard(xform(L2S, d.arc[k]), v, 0.0013f * s), 6, 0, v, lime, 0.0f, 0.0f,
						     0.30f * d.marker);
					}
				}
			}
			if (lf.burst_age >= 0 && lf.burst_age < 0.35f) {
				const float u = lf.burst_age / 0.35f;
				ring(lf.burst_pos, in.ball_radius * (1.5f + 4.0f * u), 0.6f, 0.15f, 1.4f * (1.0f - u), 0.0f);
				draw(disc_, billboard(xform(L2S, lf.burst_pos), v, in.ball_radius * s * (2.0f + 2.0f * u)), 6, 0, v,
				     lime, 0.0f, 0.0f, 0.9f * (1.0f - u));
			}
			if (lf.land_age >= 0 && lf.land_age < 0.3f) {
				const float u = lf.land_age / 0.3f;
				ring(lf.land_pos, in.ball_radius * (1.2f + 2.5f * u), 0.6f, 0.12f, 1.0f * (1.0f - u), 0.0f);
			}
			for (int k = 0; k < lf.trail_n; ++k) {
				draw(disc_, billboard(xform(L2S, lf.trail[k]), v, in.ball_radius * s * (1.1f - 0.08f * k)), 6, 0, v,
				     lime, 0.0f, 0.0f, 0.22f * (1.0f - k / 8.0f));
			}
		}
	};
	auto draw_frame_and_props = [&](uint32_t v) {
		vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, scene_layout_, 1, 1, &mat_set_[2], 0, nullptr);
		const float brass_tint[3] = {cfg_.rustic_brass, 1, 1};
		draw(frame_ext_, L2S, 0, cfg_.rustic_brass > 0 ? 32 : 0, v, brass_tint, 0.3f, 1.0f, 0.0f);
		draw_bezel(cmd, in, v, 0.3f);
		draw(sphere_, ball_model, 1, 0, v, white, 0.06f, 1.0f, 0.0f);
		if (in.gems != nullptr) {
			for (const GemDraw &g : *in.gems) {
				if (!g.visible) continue;
				draw(gem_mesh, model_trs(xform(L2S, g.pos), gem_rot, g.radius * s), 4, 0, v, crystal_tint, 0.05f, 0.0f,
				     0.0f);
			}
		}
		// Lift pads: an inlay on the lower floor (opaque): ebony ring, polished
		// brass plate, a dark groove marking the active radius, brass centre.
		if (in.lifts != nullptr) {
			const float ebony[3] = {0.055f, 0.045f, 0.035f}, brass[3] = {0.96f, 0.80f, 0.47f};
			for (const LiftDraw &d : in.lifts->pads) {
				auto layer = [&](float rad, float dz, const float *col, float rough, float metal) {
					V3 p = d.pad;
					p.z += dz;
					draw(disc_, model_trs(xform(L2S, p), in.level_rot, rad * s), 2, 0, v, col, rough, metal, 0.0f);
				};
				layer(d.plate_r, 0.00004f, ebony, 0.55f, 0.0f);
				layer(d.plate_r - 0.0011f, 0.00008f, brass, 0.14f, 1.0f);
				layer(d.active_r + 0.0005f, 0.00012f, ebony, 0.55f, 0.0f);
				layer(d.active_r, 0.00016f, brass, 0.10f, 1.0f);
			}
		}
		if (in.has_exit && in.exit_radius > 0 && !(cfg_.exit & kExitSocket)) {
			V3 p = xform(L2S, in.exit_pos);
			p.z += 0.0003f * s; // just above the floor it sits on
			draw(disc_, model_trs(p, in.level_rot, in.exit_radius * s), 2, 0, v, exit_col, 0.35f, 0.0f, 0.35f);
		}
	};

	if (cfg_.scene) {
		for (uint32_t v = 0; v < nviews; ++v) {
			set_view(v);
			// Nearest first lets early-Z reject the floor under the bezel, walls,
			// ball and props; the authored order (floor first) is kept as an option.
			if (cfg_.front_to_back) {
				draw_frame_and_props(v);
				draw_levels(v);
			} else {
				draw_levels(v);
				draw_frame_and_props(v);
			}
		}
		// Blended effects (depth-tested, not written, premultiplied over; an alpha
		// of 0 adds): the exit socket (ray-cast, opaque alpha), crystal pickup
		// bursts, halos, the travelling glint, the lid ripple. Then the glass lid.
		vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, lid_pipe_);
		vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, scene_layout_, 1, 1, &mat_set_[2], 0, nullptr);
		for (uint32_t v = 0; v < nviews; ++v) {
			set_view(v);
			draw_effects(v);
		}
		if (xray_on) {
			vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, xray_depth_pipe_);
			for (uint32_t v = 0; v < nviews; ++v) {
				set_view(v);
				draw_xray(v, false);
			}
			vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, xray_color_pipe_);
			for (uint32_t v = 0; v < nviews; ++v) {
				set_view(v);
				draw_xray(v, true);
			}
			vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, lid_pipe_);
			vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, scene_layout_, 1, 1, &mat_set_[2], 0,
			                        nullptr);
		}
		if (cfg_.lid && lid_.index_count > 0) {
			for (uint32_t v = 0; v < nviews; ++v) {
				set_view(v);
				draw(lid_, L2S, 3, 0, v, white, 0.05f, 0.0f, 0.0f);
			}
		}
	}

	if (!split()) {
		// ---- tone map over the whole render area, on tile
		vkCmdNextSubpass(cmd, VK_SUBPASS_CONTENTS_INLINE);
		VkViewport full = {0, 0, (float)used_w, (float)used_h, 0, 1};
		VkRect2D full_sc = {{0, 0}, {used_w, used_h}};
		vkCmdSetViewport(cmd, 0, 1, &full);
		vkCmdSetScissor(cmd, 0, 1, &full_sc);
		vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, tone_pipe_);
		vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, tone_layout_, 0, 1, &tone_set_, 0, nullptr);
		vkCmdDraw(cmd, 3, 1, 0, 0);
		vkCmdEndRenderPass(cmd);
		if (query_pool_ != VK_NULL_HANDLE) {
			vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, query_pool_, slot * kTsPerSlot + 2);
		}
	} else {
		vkCmdEndRenderPass(cmd);
		if (query_pool_ != VK_NULL_HANDLE) {
			vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, query_pool_, slot * kTsPerSlot + 2);
		}
		// ---- upscaling tone map: scaled HDR tiles -> full eye tiles
		VkRenderPassBeginInfo tp = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
		tp.renderPass = tone_pass_;
		tp.framebuffer = swap_[image_index].fb;
		tp.renderArea = {{0, 0}, {used_w, used_h}};
		vkCmdBeginRenderPass(cmd, &tp, VK_SUBPASS_CONTENTS_INLINE);
		VkViewport full = {0, 0, (float)used_w, (float)used_h, 0, 1};
		VkRect2D full_sc = {{0, 0}, {used_w, used_h}};
		vkCmdSetViewport(cmd, 0, 1, &full);
		vkCmdSetScissor(cmd, 0, 1, &full_sc);
		vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, tone_pipe_);
		vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, tone_layout_, 0, 1, &tone_set_, 0, nullptr);
		UpPush up = {};
		up.tile[0] = (float)in.tile_w;
		up.tile[1] = (float)in.tile_h;
		up.tile[2] = (float)stile_w;
		up.tile[3] = (float)stile_h;
		up.inv_src[0] = 1.0f / (float)target_w;
		up.inv_src[1] = 1.0f / (float)target_h;
		up.inv_src[2] = cfg_.upscale ? 1.0f : 0.0f;
		vkCmdPushConstants(cmd, tone_layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(up), &up);
		vkCmdDraw(cmd, 3, 1, 0, 0);
		vkCmdEndRenderPass(cmd);
	}
	if (query_pool_ != VK_NULL_HANDLE) {
		vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, query_pool_, slot * kTsPerSlot + 3);
		ts_written_[slot] = true;
	}
	// ONE submit, no wait (INV-4.10). The runtime composes on the same queue, so
	// the caller releases the swapchain image after this.
	VkResult r = ring_->endFrame();
	if (r != VK_SUCCESS) {
		LOGE("renderer: frame submit failed (%d)", (int)r);
		return false;
	}
	return true;
}

GpuTimes
Renderer::take_gpu_times()
{
	GpuTimes t;
	t.available = query_pool_ != VK_NULL_HANDLE;
	t.samples = gpu_samples_;
	if (gpu_samples_ > 0) {
		t.frame_ms_avg = gpu_frame_sum_ / gpu_samples_;
		t.cube_ms_avg = gpu_cube_sum_ / gpu_samples_;
		t.frame_ms_max = gpu_frame_max_;
		t.main_ms_avg = gpu_main_sum_ / gpu_samples_;
		t.up_ms_avg = gpu_up_sum_ / gpu_samples_;
	}
	gpu_frame_sum_ = gpu_cube_sum_ = gpu_frame_max_ = gpu_main_sum_ = gpu_up_sum_ = 0;
	gpu_samples_ = 0;
	return t;
}

void
Renderer::destroy()
{
	if (dev_ == VK_NULL_HANDLE) return;
	if (ring_) ring_->waitAll();
	destroy_targets();
	for (SwapImage &s : swap_) {
		if (s.view) vkDestroyImageView(dev_, s.view, nullptr);
	}
	swap_.clear();
	VkPipeline pipes[7] = {scene_pipe_, lid_pipe_, cube_pipe_, tone_pipe_, xray_cut_pipe_, xray_depth_pipe_, xray_color_pipe_};
	for (VkPipeline p : pipes)
		if (p) vkDestroyPipeline(dev_, p, nullptr);
	if (scene_layout_) vkDestroyPipelineLayout(dev_, scene_layout_, nullptr);
	if (tone_layout_) vkDestroyPipelineLayout(dev_, tone_layout_, nullptr);
	if (pool_) vkDestroyDescriptorPool(dev_, pool_, nullptr);
	if (scene_dsl_) vkDestroyDescriptorSetLayout(dev_, scene_dsl_, nullptr);
	if (mat_dsl_) vkDestroyDescriptorSetLayout(dev_, mat_dsl_, nullptr);
	if (tone_dsl_) vkDestroyDescriptorSetLayout(dev_, tone_dsl_, nullptr);
	if (pass_) vkDestroyRenderPass(dev_, pass_, nullptr);
	if (tone_pass_) vkDestroyRenderPass(dev_, tone_pass_, nullptr);
	if (pending_lm_.stage) vkDestroyBuffer(dev_, pending_lm_.stage, nullptr);
	if (pending_lm_.stage_mem) vkFreeMemory(dev_, pending_lm_.stage_mem, nullptr);
	for (int f = 0; f < 6; ++f) {
		if (cube_fb_[f]) vkDestroyFramebuffer(dev_, cube_fb_[f], nullptr);
		if (cube_face_view_[f]) vkDestroyImageView(dev_, cube_face_view_[f], nullptr);
	}
	if (cube_view_) vkDestroyImageView(dev_, cube_view_, nullptr);
	if (cube_img_) vkDestroyImage(dev_, cube_img_, nullptr);
	if (cube_mem_) vkFreeMemory(dev_, cube_mem_, nullptr);
	if (cube_depth_view_) vkDestroyImageView(dev_, cube_depth_view_, nullptr);
	if (cube_depth_img_) vkDestroyImage(dev_, cube_depth_img_, nullptr);
	if (cube_depth_mem_) vkFreeMemory(dev_, cube_depth_mem_, nullptr);
	if (cube_pass_) vkDestroyRenderPass(dev_, cube_pass_, nullptr);
	if (query_pool_) vkDestroyQueryPool(dev_, query_pool_, nullptr);
	for (int m = 0; m < kMaterialCount; ++m) {
		destroy_tex(albedo_[m]);
		destroy_tex(normal_[m]);
		destroy_tex(orm_[m]);
		destroy_tex(relief_[m]);
	}
	destroy_tex(scuff_);
	destroy_tex(lightmap_);
	if (env_view_) vkDestroyImageView(dev_, env_view_, nullptr);
	if (env_img_) vkDestroyImage(dev_, env_img_, nullptr);
	if (env_mem_) vkFreeMemory(dev_, env_mem_, nullptr);
	VkSampler samplers[4] = {env_sampler_, tex_sampler_, lm_sampler_, up_sampler_};
	for (VkSampler sm : samplers)
		if (sm) vkDestroySampler(dev_, sm, nullptr);
	if (vbuf_) vkDestroyBuffer(dev_, vbuf_, nullptr);
	if (ibuf_) vkDestroyBuffer(dev_, ibuf_, nullptr);
	if (vmem_) vkFreeMemory(dev_, vmem_, nullptr);
	if (imem_) vkFreeMemory(dev_, imem_, nullptr);
	if (ubo_) vkDestroyBuffer(dev_, ubo_, nullptr);
	if (ubo_mem_) vkFreeMemory(dev_, ubo_mem_, nullptr);
	*this = Renderer{};
}
