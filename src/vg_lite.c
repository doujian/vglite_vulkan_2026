#include "vg_lite.h"
#include "vg_lite_config.h"
#include "vg_lite_vulkan.h"
#include "vg_lite_format.h"
#include "vg_lite_util.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "vg_lite_math.h"
#include "shader_loader.h"
#include "geom_dump.h"

/* Global pointer to the buffer with a pending fullscreen clear.
 * Set by vg_lite_clear, consumed by blit/draw, flushed by finish/read_ptr.
 * NOTE: single-slot legacy convenience only — the authoritative multi-buffer
 * tracking is g_pending_clear_list below (a second clear on another buffer
 * used to silently drop the first one's clear at finish/read_ptr time). */
vg_lite_buffer_t *g_pending_clear_buffer = NULL;

/* Multi-buffer pending-clear tracking: every buffer whose clear is deferred
 * (has_pending_clear) is registered here, so finish/read_ptr can materialize
 * ALL pending clears, not just the most recent one. */
static vg_lite_buffer_t **g_pending_clear_list = NULL;
static int g_pending_clear_count = 0;
static int g_pending_clear_cap   = 0;

static void pending_clear_track(vg_lite_buffer_t *target)
{
    for (int i = 0; i < g_pending_clear_count; i++)
        if (g_pending_clear_list[i] == target) return;
    if (g_pending_clear_count == g_pending_clear_cap) {
        int new_cap = g_pending_clear_cap ? g_pending_clear_cap * 2 : 8;
        vg_lite_buffer_t **nl =
            (vg_lite_buffer_t **)realloc(g_pending_clear_list,
                                         new_cap * sizeof(*nl));
        if (!nl) return;
        g_pending_clear_list = nl;
        g_pending_clear_cap = new_cap;
    }
    g_pending_clear_list[g_pending_clear_count++] = target;
}

static void pending_clear_untrack(vg_lite_buffer_t *target)
{
    for (int i = 0; i < g_pending_clear_count; i++) {
        if (g_pending_clear_list[i] == target) {
            g_pending_clear_list[i] = g_pending_clear_list[--g_pending_clear_count];
            return;
        }
    }
}

/* Forward declarations */
void flush_pending_clear_on_target(vg_lite_buffer_t *target);
static void flush_pending_clear_global(void);

#if VGLITE_BLIT_PERF
#define BOTTOM_OF_PIPE_BIT 0x00002000

/* CPU fallback timer for environments without GPU timestamp support (e.g. cmodel) */
static int blit_perf_use_cpu_timer = 0;
static int blit_perf_gpu_checked   = 0;

#if defined(_WIN32)
  #include <windows.h>
  static LARGE_INTEGER blit_perf_cpu_start;
  static LARGE_INTEGER blit_perf_cpu_freq;
  static void blit_perf_cpu_record_start(void) {
      QueryPerformanceFrequency(&blit_perf_cpu_freq);
      QueryPerformanceCounter(&blit_perf_cpu_start);
  }
  static uint64_t blit_perf_cpu_read_ns(void) {
      LARGE_INTEGER now;
      QueryPerformanceCounter(&now);
      return (uint64_t)((double)(now.QuadPart - blit_perf_cpu_start.QuadPart)
                        * 1e9 / blit_perf_cpu_freq.QuadPart);
  }
#else
  #include <time.h>
  static struct timespec blit_perf_cpu_start;
  static void blit_perf_cpu_record_start(void) {
      clock_gettime(CLOCK_MONOTONIC, &blit_perf_cpu_start);
  }
  static uint64_t blit_perf_cpu_read_ns(void) {
      struct timespec now;
      clock_gettime(CLOCK_MONOTONIC, &now);
      return (uint64_t)(now.tv_sec - blit_perf_cpu_start.tv_sec) * 1000000000ULL
           + (uint64_t)(now.tv_nsec - blit_perf_cpu_start.tv_nsec);
  }
#endif
#endif

extern vg_lite_error_t vg_lite_draw_impl(vg_lite_buffer_t *t, vg_lite_path_t *p, 
                                         vg_lite_fill_t fl, vg_lite_matrix_t *m, 
                                         vg_lite_blend_t b, vg_lite_color_t c);
extern void vg_lite_draw_cleanup(void);
extern void vg_lite_draw_cleanup_pending_buffers(void);

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static int g_initialized = 0;

/* Debug: when enabled, OPTIMAL images are allocated from HOST_VISIBLE memory
 * so vg_lite_dump_raw can map them (see vg_lite_dump_enable_host_optimal). */
static int g_dump_host_optimal = 0;

static VkSampler s_sampler_point = VK_NULL_HANDLE;
static VkSampler s_sampler_linear = VK_NULL_HANDLE;

VkSampler get_or_create_sampler(vg_lite_filter_t filter)
{
    VkSampler *sampler_ptr = (filter == VG_LITE_FILTER_POINT) ? &s_sampler_point : &s_sampler_linear;
    if (*sampler_ptr != VK_NULL_HANDLE) return *sampler_ptr;
    
    VkSamplerCreateInfo ci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    ci.magFilter = (filter == VG_LITE_FILTER_POINT) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
    ci.minFilter = (filter == VG_LITE_FILTER_POINT) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
    ci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    ci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    ci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    ci.anisotropyEnable = VK_FALSE;
    ci.maxAnisotropy = 1.0f;
    ci.borderColor = VK_BORDER_COLOR_INT_OPAQUE_BLACK;
    ci.unnormalizedCoordinates = VK_FALSE;
    ci.compareEnable = VK_FALSE;
    ci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    VK_CHECK(vkCreateSampler(g_vk_ctx.device, &ci, NULL, sampler_ptr));
    return *sampler_ptr;
}

static void destroy_sampler(void)
{
    if (s_sampler_point != VK_NULL_HANDLE && g_vk_ctx.device) {
        vkDestroySampler(g_vk_ctx.device, s_sampler_point, NULL);
        s_sampler_point = VK_NULL_HANDLE;
    }
    if (s_sampler_linear != VK_NULL_HANDLE && g_vk_ctx.device) {
        vkDestroySampler(g_vk_ctx.device, s_sampler_linear, NULL);
        s_sampler_linear = VK_NULL_HANDLE;
    }
}

vg_lite_error_t vg_lite_init(vg_lite_uint32_t tess_width, vg_lite_uint32_t tess_height)
{
    (void)tess_width; (void)tess_height;
    if (g_initialized) return VG_LITE_SUCCESS;
    vg_lite_error_t err = vg_lite_vulkan_init();
    if (err != VG_LITE_SUCCESS) return err;
    g_initialized = 1;
    const char *env;
    /* Optional initial MSAA sample count override: VGLITE_MSAA_SAMPLES=2|4.
     * Can also be changed later at runtime via vg_lite_set_msaa_samples(). */
    env = getenv("VGLITE_MSAA_SAMPLES");
    if (env && (strcmp(env, "2") == 0 || strcmp(env, "4") == 0))
        vg_lite_vulkan_set_msaa_samples(atoi(env));
    /* Runtime feature switches (former compile-time axes) — initial value
     * from environment so one build can sweep all 8 configurations; tests
     * may flip them later via the public APIs:
     *   VGLITE_TARGET_OPTIMAL = 0|1  target-buffer tiling (default 0 = LINEAR)
     *   VGLITE_BLIT_MSAA      = 0|1  blit-path MSAA   (default 1 = MSRTSS)
     *   VGLITE_BLIT_OBB       = 0|1  blit geometry    (default 1 = OBB quad) */
    env = getenv("VGLITE_BLIT_MSAA");
    if (env && (strcmp(env, "0") == 0 || strcmp(env, "1") == 0))
        vg_lite_vulkan_set_blit_msaa(atoi(env));
    env = getenv("VGLITE_BLIT_OBB");
    if (env && (strcmp(env, "0") == 0 || strcmp(env, "1") == 0))
        vg_lite_set_blit_obb_mode((vg_lite_uint32_t)atoi(env));
    env = getenv("VGLITE_TARGET_OPTIMAL");
    if (env && (strcmp(env, "0") == 0 || strcmp(env, "1") == 0))
        vg_lite_set_target_tiling((vg_lite_uint32_t)atoi(env));
    return VG_LITE_SUCCESS;
}

vg_lite_error_t vg_lite_set_msaa_samples(int samples)
{
    if (!g_initialized) return VG_LITE_NO_CONTEXT;
    if (samples != 2 && samples != 4) return VG_LITE_INVALID_ARGUMENT;
    vg_lite_vulkan_set_msaa_samples(samples);
    return ((int)g_msaa_samples == samples) ? VG_LITE_SUCCESS : VG_LITE_NOT_SUPPORT;
}

vg_lite_error_t vg_lite_close(void)
{
    if (!g_initialized) return VG_LITE_SUCCESS;
    vg_lite_draw_cleanup();
    destroy_sampler();
    vg_lite_vulkan_destroy();
    g_initialized = 0;
    return VG_LITE_SUCCESS;
}

vg_lite_error_t vg_lite_get_info(vg_lite_info_t *info)
{
    if (!info) return VG_LITE_INVALID_ARGUMENT;
    info->api_version = VGLITE_API_VERSION_3_0;
    info->header_version = VGLITE_HEADER_VERSION;
    info->release_version = VGLITE_RELEASE_VERSION;
    info->reserved = 0;
    return VG_LITE_SUCCESS;
}

vg_lite_uint32_t vg_lite_get_product_info(vg_lite_char *name, vg_lite_uint32_t *chip_id, vg_lite_uint32_t *chip_rev)
{
    if (name) strncpy(name, "Vulkan_llvmpipe", 64);
    if (chip_id) *chip_id = 0x1234;
    if (chip_rev) *chip_rev = 0x0001;
    return VG_LITE_SUCCESS;
}

vg_lite_uint32_t vg_lite_query_feature(vg_lite_feature_t feature)
{
    switch (feature) {
    case gcFEATURE_BIT_VG_PE_CLEAR:     return VGL_TRUE;
    case gcFEATURE_BIT_VG_IM_INPUT:     return VGL_TRUE;
    case gcFEATURE_BIT_VG_NEW_BLEND_MODE: return VGL_TRUE;
    case gcFEATURE_BIT_VG_BORDER_CULLING: return VGL_TRUE;
    case gcFEATURE_BIT_VG_SCISSOR:      return VGL_TRUE;
    case gcFEATURE_BIT_VG_RADIAL_GRADIENT: return VGL_TRUE;
    default:                            return VGL_FALSE;
    }
}

vg_lite_error_t vg_lite_allocate(vg_lite_buffer_t *buffer)
{
    if (!buffer) return VG_LITE_INVALID_ARGUMENT;
    if (!g_initialized) return VG_LITE_NO_CONTEXT;

    buffer->stride = vg_lite_format_stride(buffer->format, buffer->width);
    if (buffer->tiled != VG_LITE_TILED)
        buffer->tiled = VG_LITE_LINEAR;
    else if (vg_lite_is_yuv_format(buffer->format) ||
             buffer->format == VG_LITE_INDEX_1 ||
             buffer->format == VG_LITE_INDEX_2 ||
             buffer->format == VG_LITE_INDEX_4)
        return VG_LITE_NOT_SUPPORT; /* tiled allocation: single-plane formats with full-byte CPU layout only */
    VkFormat vkfmt = vg_lite_format_to_vk(buffer->format);
    VkImageTiling tiling = (buffer->tiled == VG_LITE_TILED) ? VK_IMAGE_TILING_OPTIMAL : VK_IMAGE_TILING_LINEAR;
    int tiled_alloc = (tiling == VK_IMAGE_TILING_OPTIMAL);

    /* Some packed 16bpp formats (e.g. B5G6R5) lack STORAGE support on OPTIMAL
     * tiling on many devices. Create the image as R16_UINT (same 16-bit
     * format-compatibility class; MUTABLE_FORMAT allows sampling views in the
     * original format) so compute-shader upload still works. */
    VkFormat image_fmt = vkfmt;
    if (tiled_alloc && vg_lite_format_bpp(buffer->format) == 16)
        image_fmt = VK_FORMAT_R16_UINT;

    VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                              VK_IMAGE_USAGE_SAMPLED_BIT |
                              VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                              VK_IMAGE_USAGE_TRANSFER_DST_BIT;

    /* Decide the buffer shape ONCE here (never per-upload):
     *  1) OPTIMAL + STORAGE + MUTABLE_FORMAT  -> compute-shader upload
     *  2) OPTIMAL + base usage                -> upload via staging + CopyBufferToImage
     *  3) LINEAR fallback                     -> direct memory-alias upload
     * Devices without OPTIMAL+STORAGE support land on (2) and still get tiled
     * rendering; only the upload mechanism changes. */
    int has_storage = 0;
    if (tiled_alloc) {
        VkImageFormatProperties img_fmt_props;
        VkImageUsageFlags storage_usage = usage | VK_IMAGE_USAGE_STORAGE_BIT;
        VkImageCreateFlags storage_flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        int env_disable = getenv("VGLITE_DISABLE_STORAGE_UPLOAD") != NULL;
        int env_force_alt = getenv("VGLITE_FORCE_ALT_STORAGE_FMT") != NULL;
        if (!env_disable && !env_force_alt &&
            vkGetPhysicalDeviceImageFormatProperties(g_vk_ctx.physical_device, image_fmt,
                VK_IMAGE_TYPE_2D, tiling, storage_usage, storage_flags,
                &img_fmt_props) == VK_SUCCESS) {
            has_storage = 1;
            usage = storage_usage;
        } else if (!env_disable && vg_lite_format_bpp(buffer->format) == 32) {
            /* Some chips reject B8G8R8A8 + OPTIMAL + STORAGE. R8G8B8A8 is in
             * the same 32-bit format-compatibility class (identical bit
             * patterns) and STORAGE-capable almost everywhere: create the
             * image as R8G8B8A8 and keep sampling views in the original
             * format via MUTABLE_FORMAT — same trick as 16bpp/R16_UINT.
             * VGLITE_FORCE_ALT_STORAGE_FMT skips the primary probe to test
             * this branch on devices where it is not required. */
            if (vkGetPhysicalDeviceImageFormatProperties(g_vk_ctx.physical_device,
                    VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_TYPE_2D, tiling,
                    storage_usage, storage_flags, &img_fmt_props) == VK_SUCCESS) {
                image_fmt = VK_FORMAT_R8G8B8A8_UNORM;
                has_storage = 1;
                usage = storage_usage;
            }
        }
        if (!has_storage) {
            /* No compute upload on this device/format: drop STORAGE/MUTABLE and
             * the 16bpp R16_UINT trick (views no longer need format mutability). */
            image_fmt = vkfmt;
            if (vkGetPhysicalDeviceImageFormatProperties(g_vk_ctx.physical_device, image_fmt,
                    VK_IMAGE_TYPE_2D, tiling, usage, 0,
                    &img_fmt_props) != VK_SUCCESS) {
                /* Base OPTIMAL combo rejected too: degrade to LINEAR. */
                printf("[alloc] OPTIMAL tiling unsupported for fmt=%d, falling back to LINEAR\n",
                       (int)vkfmt);
                tiling = VK_IMAGE_TILING_LINEAR;
                tiled_alloc = 0;
                buffer->tiled = VG_LITE_LINEAR;
            }
        }
    }
    int storage_flags_out = has_storage ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0;

    /* MSRTSS direct mode: a target created with the MSRTSS image
     * flag (VUID-VkFramebufferCreateInfo-samples-06881) can be used directly
     * as the 1x color attachment of the MSRTSS render pass — the resolve
     * scratch, the seed copy and the resolve copy all disappear. Probe the
     * exact image-creation combo (format + tiling + flags + usage); on
     * failure the target silently keeps the resolve-scratch path. The probe
     * covers OPTIMAL and LINEAR tiling alike — whether LINEAR + the MSRTSS
     * flag + color attachment usage is supported is driver-reported via
     * vkGetPhysicalDeviceImageFormatProperties, not spec-forbidden. Skipped
     * for g_dump_host_optimal (HOST_VISIBLE mapped CPU reads stay
     * staging-based). */
    int msrtss_direct = 0;
    if (!g_dump_host_optimal && g_vk_ctx.msrtss_supported) {
        VkImageFormatProperties msrtss_props;
        if (vkGetPhysicalDeviceImageFormatProperties(g_vk_ctx.physical_device, image_fmt,
                VK_IMAGE_TYPE_2D, tiling, usage,
                storage_flags_out | VK_IMAGE_CREATE_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_BIT_EXT,
                &msrtss_props) == VK_SUCCESS)
            msrtss_direct = 1;
    }

    VkImageCreateInfo img_ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    img_ci.imageType = VK_IMAGE_TYPE_2D;
    img_ci.format = image_fmt;
    img_ci.extent.width = buffer->width;
    img_ci.extent.height = buffer->height;
    img_ci.extent.depth = 1;
    img_ci.mipLevels = 1;
    img_ci.arrayLayers = 1;
    img_ci.samples = VK_SAMPLE_COUNT_1_BIT;
    img_ci.tiling = tiling;
    img_ci.usage = usage;
    img_ci.flags = storage_flags_out |
        (msrtss_direct ? VK_IMAGE_CREATE_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_BIT_EXT : 0);
    img_ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    img_ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    buffer_internal_t *internal = calloc(1, sizeof(buffer_internal_t));
    if (vkCreateImage(g_vk_ctx.device, &img_ci, NULL, &internal->image) != VK_SUCCESS) {
        free(internal); return VG_LITE_OUT_OF_MEMORY;
    }

    VkMemoryRequirements mem_req;
    vkGetImageMemoryRequirements(g_vk_ctx.device, internal->image, &mem_req);
    VkMemoryAllocateInfo alloc_ci = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    alloc_ci.allocationSize = mem_req.size;
    int32_t mem_type;
    if (tiled_alloc && !g_dump_host_optimal) {
        /* OPTIMAL: prefer DEVICE_LOCAL, fall back to HOST_VISIBLE */
        mem_type = find_memory_type(mem_req.memoryTypeBits,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (mem_type < 0)
            mem_type = find_memory_type(mem_req.memoryTypeBits,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    } else {
        /* LINEAR: HOST_VISIBLE + HOST_COHERENT for CPU direct access */
        mem_type = find_memory_type(mem_req.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    }
    if (mem_type < 0) {
        vkDestroyImage(g_vk_ctx.device, internal->image, NULL);
        free(internal); return VG_LITE_OUT_OF_MEMORY;
    }
    alloc_ci.memoryTypeIndex = (uint32_t)mem_type;
    if (vkAllocateMemory(g_vk_ctx.device, &alloc_ci, NULL, &internal->memory) != VK_SUCCESS) {
        vkDestroyImage(g_vk_ctx.device, internal->image, NULL);
        free(internal); return VG_LITE_OUT_OF_MEMORY;
    }
    VK_CHECK(vkBindImageMemory(g_vk_ctx.device, internal->image, internal->memory, 0));

    VkImageViewCreateInfo view_ci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view_ci.image = internal->image;
    view_ci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view_ci.format = vkfmt;
    view_ci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    view_ci.subresourceRange.levelCount = 1;
    view_ci.subresourceRange.layerCount = 1;

    VK_CHECK(vkCreateImageView(g_vk_ctx.device, &view_ci, NULL, &internal->view));
    internal->msrtss_direct = msrtss_direct;
    internal->swizzle_view = VK_NULL_HANDLE;
    internal->a_to_r_view = VK_NULL_HANDLE;

    if (buffer->format == VG_LITE_L8) {
        view_ci.components.r = VK_COMPONENT_SWIZZLE_R;
        view_ci.components.g = VK_COMPONENT_SWIZZLE_R;
        view_ci.components.b = VK_COMPONENT_SWIZZLE_R;
        view_ci.components.a = VK_COMPONENT_SWIZZLE_ONE;
        VK_CHECK(vkCreateImageView(g_vk_ctx.device, &view_ci, NULL, &internal->swizzle_view));
    } else if (buffer->format == VG_LITE_A8 || buffer->format == VG_LITE_A4) {
        /* Both are R8 on the GPU with alpha in R: sample as (0,0,0,a). */
        view_ci.components.r = VK_COMPONENT_SWIZZLE_ZERO;
        view_ci.components.g = VK_COMPONENT_SWIZZLE_ZERO;
        view_ci.components.b = VK_COMPONENT_SWIZZLE_ZERO;
        view_ci.components.a = VK_COMPONENT_SWIZZLE_R;
        VK_CHECK(vkCreateImageView(g_vk_ctx.device, &view_ci, NULL, &internal->swizzle_view));
    } else if (buffer->format == VG_LITE_RGB565 || buffer->format == VG_LITE_BGR565) {
        view_ci.components.r = VK_COMPONENT_SWIZZLE_R;
        view_ci.components.g = VK_COMPONENT_SWIZZLE_G;
        view_ci.components.b = VK_COMPONENT_SWIZZLE_B;
        view_ci.components.a = VK_COMPONENT_SWIZZLE_ONE;
        VK_CHECK(vkCreateImageView(g_vk_ctx.device, &view_ci, NULL, &internal->swizzle_view));
    } else if (buffer->format == VG_LITE_RGBA4444) {
        /* VK R4G4B4A4: R=15:12, G=11:8, B=7:4, A=3:0
         * VGLite RGBA4444: A=15:12, B=11:8, G=7:4, R=3:0
         * Swizzle: shader.r=vkA, shader.g=vkB, shader.b=vkG, shader.a=vkR */
        view_ci.components.r = VK_COMPONENT_SWIZZLE_A;
        view_ci.components.g = VK_COMPONENT_SWIZZLE_B;
        view_ci.components.b = VK_COMPONENT_SWIZZLE_G;
        view_ci.components.a = VK_COMPONENT_SWIZZLE_R;
        VK_CHECK(vkCreateImageView(g_vk_ctx.device, &view_ci, NULL, &internal->swizzle_view));
    } else if (buffer->format == VG_LITE_BGRA4444) {
        /* VK B4G4R4A4: B=15:12, G=11:8, R=7:4, A=3:0
         * VGLite BGRA4444: A=15:12, R=11:8, G=7:4, B=3:0
         * Swizzle: shader.r=vkR, shader.g=vkG, shader.b=vkA, shader.a=vkB */
        view_ci.components.r = VK_COMPONENT_SWIZZLE_R;
        view_ci.components.g = VK_COMPONENT_SWIZZLE_G;
        view_ci.components.b = VK_COMPONENT_SWIZZLE_A;
        view_ci.components.a = VK_COMPONENT_SWIZZLE_B;
        VK_CHECK(vkCreateImageView(g_vk_ctx.device, &view_ci, NULL, &internal->swizzle_view));
    } else if (buffer->format == VG_LITE_RGBX8888 || buffer->format == VG_LITE_BGRX8888) {
        /* X byte is don't-care (pack_pixel writes 0x00). Force opaque alpha
         * so sampling treats the source as fully visible under SRC_OVER. */
        view_ci.components.r = VK_COMPONENT_SWIZZLE_R;
        view_ci.components.g = VK_COMPONENT_SWIZZLE_G;
        view_ci.components.b = VK_COMPONENT_SWIZZLE_B;
        view_ci.components.a = VK_COMPONENT_SWIZZLE_ONE;
        VK_CHECK(vkCreateImageView(g_vk_ctx.device, &view_ci, NULL, &internal->swizzle_view));
    }

    view_ci.components.r = VK_COMPONENT_SWIZZLE_A;
    view_ci.components.g = VK_COMPONENT_SWIZZLE_ZERO;
    view_ci.components.b = VK_COMPONENT_SWIZZLE_ZERO;
    view_ci.components.a = VK_COMPONENT_SWIZZLE_A;
    VK_CHECK(vkCreateImageView(g_vk_ctx.device, &view_ci, NULL, &internal->a_to_r_view));

    internal->render_pass = VK_NULL_HANDLE;
    internal->sampler = VK_NULL_HANDLE;
    internal->mapped_base = NULL;
    internal->is_optimal = (tiling == VK_IMAGE_TILING_OPTIMAL) ? 1 : 0;
    internal->has_storage = has_storage;
    internal->width = buffer->width;
    internal->height = buffer->height;
    internal->msaa_dirty = 0;

    /* Layout transition on a separate command buffer (does not interrupt main cmd_buf render pass) */
    {
        VkCommandBuffer icb = g_vk_ctx.init_cmd_buf;
        VK_CHECK(vkResetCommandBuffer(icb, 0));
        VkCommandBufferBeginInfo bi = {0};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        VK_CHECK(vkBeginCommandBuffer(icb, &bi));
        VkImageMemoryBarrier init_bar = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        init_bar.srcAccessMask = 0;
        init_bar.dstAccessMask = internal->is_optimal
            ? VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT
            : (VK_ACCESS_HOST_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT);
        init_bar.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        init_bar.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        init_bar.image = internal->image;
        init_bar.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        init_bar.subresourceRange.levelCount = 1;
        init_bar.subresourceRange.layerCount = 1;
        vkCmdPipelineBarrier(icb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            internal->is_optimal ? VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT : VK_PIPELINE_STAGE_HOST_BIT,
            0, 0, NULL, 0, NULL, 1, &init_bar);
        VK_CHECK(vkEndCommandBuffer(icb));
        VkSubmitInfo si = {0};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &icb;
        VK_CHECK(vkResetFences(g_vk_ctx.device, 1, &g_vk_ctx.fence));
        VK_CHECK(vkQueueSubmit(g_vk_ctx.queue, 1, &si, g_vk_ctx.fence));
        VK_CHECK(vkWaitForFences(g_vk_ctx.device, 1, &g_vk_ctx.fence, VK_TRUE, UINT64_MAX));
    }

    buffer->handle = internal;

    if (internal->is_optimal) {
        /* OPTIMAL: no direct CPU access, stride from format_stride (already set) */
        buffer->memory = NULL;
    } else {
        /* LINEAR: get subresource layout for CPU direct access */
        VkImageSubresource sub = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
        VkSubresourceLayout layout;
        vkGetImageSubresourceLayout(g_vk_ctx.device, internal->image, &sub, &layout);

        void *mapped = NULL;
        VK_CHECK(vkMapMemory(g_vk_ctx.device, internal->memory, 0, VK_WHOLE_SIZE, 0, &mapped));
        internal->mapped_base = mapped;

        if (buffer->format == VG_LITE_A4) {
            /* A4: CPU keeps the VGLite packed 4bpp layout in a shadow buffer;
             * the GPU image holds expanded 1B/px rows at layout.rowPitch. */
            internal->a4_mapped = (uint8_t *)mapped + layout.offset;
            internal->gpu_pitch = (uint32_t)layout.rowPitch;
            internal->a4_shadow = calloc(1, (size_t)buffer->stride * buffer->height);
            if (!internal->a4_shadow) return VG_LITE_OUT_OF_MEMORY;
            buffer->memory = internal->a4_shadow;
            /* buffer->stride stays the packed stride from vg_lite_format_stride */
        } else if (buffer->format == OPENVG_sRGBA_8888) {
            /* sRGBA: CPU keeps the VGLite [A,B,G,R] words in a shadow buffer;
             * the GPU image holds rotated [R,G,B,A] words (R8G8B8A8_SRGB) at
             * layout.rowPitch so the hardware sRGB decode hits R,G,B only. */
            internal->srgb_mapped = (uint8_t *)mapped + layout.offset;
            internal->gpu_pitch = (uint32_t)layout.rowPitch;
            internal->srgb_shadow = calloc(1, (size_t)buffer->stride * buffer->height);
            if (!internal->srgb_shadow) return VG_LITE_OUT_OF_MEMORY;
            buffer->memory = internal->srgb_shadow;
        } else if (buffer->format == VG_LITE_ARGB8888) {
            /* ARGB8888: CPU keeps the VGLite [A,R,G,B] bytes in a shadow
             * buffer; the GPU image holds native [R,G,B,A] words at
             * layout.rowPitch. */
            internal->argb_mapped = (uint8_t *)mapped + layout.offset;
            internal->gpu_pitch = (uint32_t)layout.rowPitch;
            internal->argb_shadow = calloc(1, (size_t)buffer->stride * buffer->height);
            if (!internal->argb_shadow) return VG_LITE_OUT_OF_MEMORY;
            buffer->memory = internal->argb_shadow;
        } else {
            buffer->stride = layout.rowPitch;
            buffer->memory = (uint8_t *)mapped + layout.offset;
        }
    }

    if (buffer->format == VG_LITE_A4 && internal->is_optimal) {
        /* OPTIMAL A4: shadow for packed CPU layout; staging rows are tightly
         * packed (gpu_pitch = width texels). */
        internal->a4_shadow = calloc(1, (size_t)buffer->stride * buffer->height);
        if (!internal->a4_shadow) return VG_LITE_OUT_OF_MEMORY;
        buffer->memory = internal->a4_shadow;
        internal->gpu_pitch = buffer->width;
    }

    if (buffer->format == OPENVG_sRGBA_8888 && internal->is_optimal) {
        /* OPTIMAL sRGBA: shadow for the VGLite [A,B,G,R] CPU layout; staging
         * rows are tightly packed rotated [R,G,B,A] words. */
        internal->srgb_shadow = calloc(1, (size_t)buffer->stride * buffer->height);
        if (!internal->srgb_shadow) return VG_LITE_OUT_OF_MEMORY;
        buffer->memory = internal->srgb_shadow;
    }

    if (buffer->format == VG_LITE_ARGB8888 && internal->is_optimal) {
        /* OPTIMAL ARGB8888: shadow for the VGLite [A,R,G,B] CPU layout;
         * staging rows are tightly packed native [R,G,B,A] words. */
        internal->argb_shadow = calloc(1, (size_t)buffer->stride * buffer->height);
        if (!internal->argb_shadow) return VG_LITE_OUT_OF_MEMORY;
        buffer->memory = internal->argb_shadow;
    }

    buffer->address = 0;
    buffer->image_mode = VG_LITE_NORMAL_IMAGE_MODE;
    vg_lite_vulkan_register_buffer(internal);  /* for MSAA sample-count switches */
    return VG_LITE_SUCCESS;
}

vg_lite_error_t vg_lite_free(vg_lite_buffer_t *buffer)
{
    if (!buffer || !buffer->handle) return VG_LITE_INVALID_ARGUMENT;
    pending_clear_untrack(buffer);
    vg_lite_vulkan_flush_render_pass();
    vg_lite_vulkan_begin_command();
    buffer_internal_t *internal = (buffer_internal_t *)buffer->handle;
    if (internal->msaa_dirty)
        vg_lite_vulkan_resolve_msaa_to_target(internal);
    if (g_vk_ctx.current_fb_internal == internal)
        g_vk_ctx.current_fb_internal = NULL;
    vg_lite_vulkan_submit_command(1);
    vg_lite_vulkan_unregister_buffer(internal);
    if (internal->msaa_depth_view) vkDestroyImageView(g_vk_ctx.device, internal->msaa_depth_view, NULL);
    if (internal->msaa_depth_image) vkDestroyImage(g_vk_ctx.device, internal->msaa_depth_image, NULL);
    if (internal->msaa_depth_memory) vkFreeMemory(g_vk_ctx.device, internal->msaa_depth_memory, NULL);
    if (internal->resolve_view) vkDestroyImageView(g_vk_ctx.device, internal->resolve_view, NULL);
    if (internal->resolve_image) vkDestroyImage(g_vk_ctx.device, internal->resolve_image, NULL);
    if (internal->resolve_memory) vkFreeMemory(g_vk_ctx.device, internal->resolve_memory, NULL);
    if (internal->view) vkDestroyImageView(g_vk_ctx.device, internal->view, NULL);
    if (internal->swizzle_view) vkDestroyImageView(g_vk_ctx.device, internal->swizzle_view, NULL);
    if (internal->a_to_r_view) vkDestroyImageView(g_vk_ctx.device, internal->a_to_r_view, NULL);
    if (internal->render_pass) vkDestroyRenderPass(g_vk_ctx.device, internal->render_pass, NULL);
    if (internal->clear_render_pass) vkDestroyRenderPass(g_vk_ctx.device, internal->clear_render_pass, NULL);
    if (internal->image) vkDestroyImage(g_vk_ctx.device, internal->image, NULL);
    if (internal->mapped_base) vkUnmapMemory(g_vk_ctx.device, internal->memory);
    if (internal->cpu_cache) free(internal->cpu_cache);
    if (internal->a4_shadow) free(internal->a4_shadow);
    if (internal->srgb_shadow) free(internal->srgb_shadow);
    if (internal->argb_shadow) free(internal->argb_shadow);
    if (internal->memory) vkFreeMemory(g_vk_ctx.device, internal->memory, NULL);
    free(internal);
    buffer->handle = NULL;
    buffer->memory = NULL;
    return VG_LITE_SUCCESS;
}

void vg_lite_buffer_flush(vg_lite_buffer_t *buffer)
{
    if (!buffer || !buffer->handle) return;
    buffer_internal_t *internal = (buffer_internal_t *)buffer->handle;
    if (buffer->format == VG_LITE_A4) {
        vg_lite_a4_sync_to_gpu(buffer);  /* performs its own flush */
        return;
    }
    if (buffer->format == OPENVG_sRGBA_8888) {
        vg_lite_srgb_sync_to_gpu(buffer);  /* performs its own flush */
        return;
    }
    if (buffer->format == VG_LITE_ARGB8888) {
        vg_lite_argb_sync_to_gpu(buffer);  /* performs its own flush */
        return;
    }
    if (!internal->mapped_base) return;
    VkMappedMemoryRange range = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
    range.memory = internal->memory;
    range.offset = 0;
    range.size = VK_WHOLE_SIZE;
    vkFlushMappedMemoryRanges(g_vk_ctx.device, 1, &range);
}

/* Upload pixel data to OPTIMAL-tiled image via staging buffer.
 * src_data must be buffer->stride * buffer->height bytes in LINEAR layout.
 * A4 uses upload_staging directly with an expanded tightly-packed staging. */
static vg_lite_error_t upload_staging(buffer_internal_t *internal, const void *src_data,
                                      uint32_t image_size, uint32_t row_px,
                                      uint32_t w, uint32_t h)
{
    /* 1. Create staging buffer */
    VkBufferCreateInfo buf_ci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    buf_ci.size = image_size;
    buf_ci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    buf_ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkBuffer staging_buf;
    VK_CHECK(vkCreateBuffer(g_vk_ctx.device, &buf_ci, NULL, &staging_buf));

    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(g_vk_ctx.device, staging_buf, &req);
    VkMemoryAllocateInfo alloc = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    alloc.allocationSize = req.size;
    int32_t mt = find_memory_type(req.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (mt < 0) { vkDestroyBuffer(g_vk_ctx.device, staging_buf, NULL); return VG_LITE_OUT_OF_MEMORY; }
    alloc.memoryTypeIndex = (uint32_t)mt;
    VkDeviceMemory staging_mem;
    VK_CHECK(vkAllocateMemory(g_vk_ctx.device, &alloc, NULL, &staging_mem));
    VK_CHECK(vkBindBufferMemory(g_vk_ctx.device, staging_buf, staging_mem, 0));

    /* 2. Fill staging with data */
    void *mapped;
    VK_CHECK(vkMapMemory(g_vk_ctx.device, staging_mem, 0, image_size, 0, &mapped));
    memcpy(mapped, src_data, image_size);
    vkUnmapMemory(g_vk_ctx.device, staging_mem);

    /* 3. Record copy on init_cmd_buf (doesn't interrupt main render pass) */
    VkCommandBuffer icb = g_vk_ctx.init_cmd_buf;
    VK_CHECK(vkResetCommandBuffer(icb, 0));
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VK_CHECK(vkBeginCommandBuffer(icb, &bi));

    /* Barrier: image GENERAL -> TRANSFER_DST */
    VkImageMemoryBarrier dst_bar = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    dst_bar.srcAccessMask = 0;
    dst_bar.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    dst_bar.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    dst_bar.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    dst_bar.image = internal->image;
    dst_bar.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    dst_bar.subresourceRange.levelCount = 1;
    dst_bar.subresourceRange.layerCount = 1;
    vkCmdPipelineBarrier(icb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &dst_bar);

    /* Copy buffer to image */
    VkBufferImageCopy region = {0};
    region.bufferOffset = 0;
    region.bufferRowLength = row_px;
    region.bufferImageHeight = h;
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.layerCount = 1;
    region.imageExtent.width = w;
    region.imageExtent.height = h;
    region.imageExtent.depth = 1;
    vkCmdCopyBufferToImage(icb, staging_buf, internal->image,
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    /* Barrier: image TRANSFER_DST -> GENERAL */
    VkImageMemoryBarrier gen_bar = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    gen_bar.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    gen_bar.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
    gen_bar.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    gen_bar.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    gen_bar.image = internal->image;
    gen_bar.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    gen_bar.subresourceRange.levelCount = 1;
    gen_bar.subresourceRange.layerCount = 1;
    vkCmdPipelineBarrier(icb, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
        0, 0, NULL, 0, NULL, 1, &gen_bar);

    VK_CHECK(vkEndCommandBuffer(icb));
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &icb;
    VK_CHECK(vkResetFences(g_vk_ctx.device, 1, &g_vk_ctx.fence));
    VK_CHECK(vkQueueSubmit(g_vk_ctx.queue, 1, &si, g_vk_ctx.fence));
    VK_CHECK(vkWaitForFences(g_vk_ctx.device, 1, &g_vk_ctx.fence, VK_TRUE, UINT64_MAX));

    /* 4. Cleanup staging */
    vkDestroyBuffer(g_vk_ctx.device, staging_buf, NULL);
    vkFreeMemory(g_vk_ctx.device, staging_mem, NULL);
    return VG_LITE_SUCCESS;
}

static vg_lite_error_t upload_to_image(vg_lite_buffer_t *buffer, const void *src_data)
{
    buffer_internal_t *internal = (buffer_internal_t *)buffer->handle;
    uint32_t image_size = buffer->stride * buffer->height;
    uint32_t row_px = buffer->stride / ((vg_lite_format_bpp(buffer->format) + 7) / 8);
    return upload_staging(internal, src_data, image_size, row_px,
                          buffer->width, buffer->height);
}

/* ------------------------------------------------------------------ */
/* VG_LITE_A4: CPU layout is VGLite packed 4bpp (2 pixels per byte,
 * high nibble = even x), GPU layout is R8_UNORM expanded 1 byte/pixel
 * via bit replication (n<<4)|n. The shadow buffer holds the packed
 * bytes (buffer->memory points at it); sync expands to the GPU image,
 * readback packs back. Both nibbles of a byte are independent alpha
 * samples, so nibble order matters and is fixed by this convention
 * on both the CPU model (util) and the GPU expansion below.         */
/* ------------------------------------------------------------------ */
static vg_lite_error_t download_staging(buffer_internal_t *internal, void *dst_data,
                                        uint32_t image_size, uint32_t row_px,
                                        uint32_t w, uint32_t h);
static void a4_expand_row(const uint8_t *packed, uint32_t w, uint8_t *out)
{
    for (uint32_t x = 0; x < w; x++) {
        uint8_t byte = packed[x >> 1];
        uint8_t n = (x & 1) ? (byte & 0x0F) : (byte >> 4);
        out[x] = (uint8_t)((n << 4) | n);
    }
}

static void a4_pack_row(const uint8_t *exp, uint32_t w, uint8_t *out)
{
    for (uint32_t x = 0; x + 1 < w; x += 2)
        out[x >> 1] = (uint8_t)((exp[x] & 0xF0) | (exp[x + 1] >> 4));
    if (w & 1)
        out[w >> 1] = (uint8_t)(exp[w - 1] & 0xF0);
}

vg_lite_error_t vg_lite_a4_sync_to_gpu(vg_lite_buffer_t *buffer)
{
    if (!buffer || !buffer->handle) return VG_LITE_INVALID_ARGUMENT;
    if (buffer->format != VG_LITE_A4) return VG_LITE_SUCCESS;
    buffer_internal_t *internal = (buffer_internal_t *)buffer->handle;
    uint8_t *shadow = internal->a4_shadow;
    if (!shadow) return VG_LITE_INVALID_ARGUMENT;

    if (!internal->is_optimal) {
        /* LINEAR: expand rows directly into the mapped image memory, then flush */
        for (uint32_t y = 0; y < buffer->height; y++)
            a4_expand_row(shadow + (size_t)y * buffer->stride, buffer->width,
                          internal->a4_mapped + (size_t)y * internal->gpu_pitch);
        VkMappedMemoryRange range = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
        range.memory = internal->memory;
        range.offset = 0;
        range.size = VK_WHOLE_SIZE;
        vkFlushMappedMemoryRanges(g_vk_ctx.device, 1, &range);
    } else {
        /* OPTIMAL: expand into a tight staging image, upload, drop stale cache */
        uint32_t size = buffer->width * buffer->height;
        uint8_t *tmp = malloc(size);
        if (!tmp) return VG_LITE_OUT_OF_MEMORY;
        for (uint32_t y = 0; y < buffer->height; y++)
            a4_expand_row(shadow + (size_t)y * buffer->stride, buffer->width,
                          tmp + (size_t)y * buffer->width);
        if (internal->cpu_cache) { free(internal->cpu_cache); internal->cpu_cache = NULL; }
        vg_lite_error_t err = upload_staging(internal, tmp, size, 0,
                                             buffer->width, buffer->height);
        free(tmp);
        if (err != VG_LITE_SUCCESS) return err;
    }
    return VG_LITE_SUCCESS;
}

/* Pack the expanded GPU pixels back into the packed shadow layout. */
static vg_lite_error_t a4_download_packed(vg_lite_buffer_t *buffer, uint8_t *dst_packed)
{
    buffer_internal_t *internal = (buffer_internal_t *)buffer->handle;
    if (!internal->is_optimal) {
        for (uint32_t y = 0; y < buffer->height; y++)
            a4_pack_row(internal->a4_mapped + (size_t)y * internal->gpu_pitch,
                        buffer->width, dst_packed + (size_t)y * buffer->stride);
        return VG_LITE_SUCCESS;
    }
    uint32_t size = buffer->width * buffer->height;
    uint8_t *tmp = malloc(size);
    if (!tmp) return VG_LITE_OUT_OF_MEMORY;
    vg_lite_error_t err = download_staging(internal, tmp, size, 0,
                                           buffer->width, buffer->height);
    if (err == VG_LITE_SUCCESS)
        for (uint32_t y = 0; y < buffer->height; y++)
            a4_pack_row(tmp + (size_t)y * buffer->width, buffer->width,
                        dst_packed + (size_t)y * buffer->stride);
    free(tmp);
    return err;
}

/* ------------------------------------------------------------------ */
/* OPENVG_sRGBA_8888 shadow sync                                       */
/*                                                                     */
/* The GPU image is R8G8B8A8_SRGB and stores rotated [R,G,B,A] words:  */
/* the physical RGB channels carry the VGLite R,G,B so the Vulkan      */
/* sRGB->linear auto-decode (which llvmpipe applies BEFORE the view    */
/* swizzle) hits exactly those channels, while the VGLite alpha rides  */
/* the physical A channel and passes through untouched. The CPU shadow */
/* keeps the VGLite contract layout [A,B,G,R] per word.                */
/* cpu word = 0xRRGGBBAA, gpu word = 0xAABBGGRR (full byte reverse). */
/* ------------------------------------------------------------------ */
static uint32_t srgb_bswap(uint32_t v)
{
    return ((v & 0x000000FFu) << 24) | ((v & 0x0000FF00u) << 8) |
           ((v & 0x00FF0000u) >> 8)  |  (v >> 24);
}

static void srgb_rotate_row_fwd(const uint8_t *cpu, uint32_t w, uint8_t *gpu)
{
    const uint32_t *s = (const uint32_t *)cpu;
    uint32_t *d = (uint32_t *)gpu;
    for (uint32_t x = 0; x < w; x++)
        d[x] = srgb_bswap(s[x]);            /* [A,B,G,R] -> [R,G,B,A] */
}

static void srgb_rotate_row_inv(const uint8_t *gpu, uint32_t w, uint8_t *cpu)
{
    srgb_rotate_row_fwd(gpu, w, cpu);       /* byte reverse is self-inverse */
}

vg_lite_error_t vg_lite_srgb_sync_to_gpu(vg_lite_buffer_t *buffer)
{
    if (!buffer || !buffer->handle) return VG_LITE_INVALID_ARGUMENT;
    if (buffer->format != OPENVG_sRGBA_8888) return VG_LITE_SUCCESS;
    buffer_internal_t *internal = (buffer_internal_t *)buffer->handle;
    uint8_t *shadow = internal->srgb_shadow;
    if (!shadow) return VG_LITE_INVALID_ARGUMENT;

    if (!internal->is_optimal) {
        /* LINEAR: rotate rows directly into the mapped image memory, flush */
        for (uint32_t y = 0; y < buffer->height; y++)
            srgb_rotate_row_fwd(shadow + (size_t)y * buffer->stride, buffer->width,
                                internal->srgb_mapped + (size_t)y * internal->gpu_pitch);
        VkMappedMemoryRange range = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
        range.memory = internal->memory;
        range.offset = 0;
        range.size = VK_WHOLE_SIZE;
        vkFlushMappedMemoryRanges(g_vk_ctx.device, 1, &range);
    } else {
        /* OPTIMAL: rotate into a tight staging image, upload, drop stale cache */
        uint32_t size = buffer->width * buffer->height * 4;
        uint8_t *tmp = malloc(size);
        if (!tmp) return VG_LITE_OUT_OF_MEMORY;
        for (uint32_t y = 0; y < buffer->height; y++)
            srgb_rotate_row_fwd(shadow + (size_t)y * buffer->stride, buffer->width,
                                tmp + (size_t)y * buffer->width * 4);
        if (internal->cpu_cache) { free(internal->cpu_cache); internal->cpu_cache = NULL; }
        vg_lite_error_t err = upload_staging(internal, tmp, size, 0,
                                             buffer->width, buffer->height);
        free(tmp);
        if (err != VG_LITE_SUCCESS) return err;
    }
    return VG_LITE_SUCCESS;
}

/* Rotate the GPU [R,G,B,A] pixels back into the VGLite [A,B,G,R] layout. */
static vg_lite_error_t srgb_download_vglite(vg_lite_buffer_t *buffer, uint8_t *dst)
{
    buffer_internal_t *internal = (buffer_internal_t *)buffer->handle;
    if (!internal->is_optimal) {
        for (uint32_t y = 0; y < buffer->height; y++)
            srgb_rotate_row_inv(internal->srgb_mapped + (size_t)y * internal->gpu_pitch,
                                buffer->width, dst + (size_t)y * buffer->stride);
        return VG_LITE_SUCCESS;
    }
    uint32_t size = buffer->width * buffer->height * 4;
    uint8_t *tmp = malloc(size);
    if (!tmp) return VG_LITE_OUT_OF_MEMORY;
    vg_lite_error_t err = download_staging(internal, tmp, size, 0,
                                           buffer->width, buffer->height);
    if (err == VG_LITE_SUCCESS)
        for (uint32_t y = 0; y < buffer->height; y++)
            srgb_rotate_row_inv(tmp + (size_t)y * buffer->width * 4, buffer->width,
                                dst + (size_t)y * buffer->stride);
    free(tmp);
    return err;
}

/* ------------------------------------------------------------------ */
/* VG_LITE_ARGB8888 shadow sync                                       */
/*                                                                     */
/* The GPU image is R8G8B8A8_UNORM and stores native [R,G,B,A] bytes. */
/* The CPU shadow keeps the VGLite contract layout [A,R,G,B] bytes.   */
/* Rotation by one byte — NOT self-inverse (unlike the sRGB bswap).   */
/* ------------------------------------------------------------------ */
static void argb_rotate_row_fwd(const uint8_t *cpu, uint32_t w, uint8_t *gpu)
{
    const uint32_t *s = (const uint32_t *)cpu;
    uint32_t *d = (uint32_t *)gpu;
    for (uint32_t x = 0; x < w; x++)
        d[x] = (s[x] >> 8) | (s[x] << 24);   /* [A,R,G,B] -> [R,G,B,A] */
}

static void argb_rotate_row_inv(const uint8_t *gpu, uint32_t w, uint8_t *cpu)
{
    const uint32_t *s = (const uint32_t *)gpu;
    uint32_t *d = (uint32_t *)cpu;
    for (uint32_t x = 0; x < w; x++)
        d[x] = (s[x] << 8) | (s[x] >> 24);   /* [R,G,B,A] -> [A,R,G,B] */
}

vg_lite_error_t vg_lite_argb_sync_to_gpu(vg_lite_buffer_t *buffer)
{
    if (!buffer || !buffer->handle) return VG_LITE_INVALID_ARGUMENT;
    if (buffer->format != VG_LITE_ARGB8888) return VG_LITE_SUCCESS;
    buffer_internal_t *internal = (buffer_internal_t *)buffer->handle;
    uint8_t *shadow = internal->argb_shadow;
    if (!shadow) return VG_LITE_INVALID_ARGUMENT;

    if (!internal->is_optimal) {
        /* LINEAR: rotate rows directly into the mapped image memory, flush */
        for (uint32_t y = 0; y < buffer->height; y++)
            argb_rotate_row_fwd(shadow + (size_t)y * buffer->stride, buffer->width,
                                internal->argb_mapped + (size_t)y * internal->gpu_pitch);
        VkMappedMemoryRange range = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
        range.memory = internal->memory;
        range.offset = 0;
        range.size = VK_WHOLE_SIZE;
        vkFlushMappedMemoryRanges(g_vk_ctx.device, 1, &range);
    } else {
        /* OPTIMAL: rotate into a tight staging image, upload, drop stale cache */
        uint32_t size = buffer->width * buffer->height * 4;
        uint8_t *tmp = malloc(size);
        if (!tmp) return VG_LITE_OUT_OF_MEMORY;
        for (uint32_t y = 0; y < buffer->height; y++)
            argb_rotate_row_fwd(shadow + (size_t)y * buffer->stride, buffer->width,
                                tmp + (size_t)y * buffer->width * 4);
        if (internal->cpu_cache) { free(internal->cpu_cache); internal->cpu_cache = NULL; }
        vg_lite_error_t err = upload_staging(internal, tmp, size, 0,
                                             buffer->width, buffer->height);
        free(tmp);
        if (err != VG_LITE_SUCCESS) return err;
    }
    return VG_LITE_SUCCESS;
}

/* Rotate the GPU native [R,G,B,A] pixels back into the VGLite [A,R,G,B] layout. */
static vg_lite_error_t argb_download_vglite(vg_lite_buffer_t *buffer, uint8_t *dst)
{
    buffer_internal_t *internal = (buffer_internal_t *)buffer->handle;
    if (!internal->is_optimal) {
        for (uint32_t y = 0; y < buffer->height; y++)
            argb_rotate_row_inv(internal->argb_mapped + (size_t)y * internal->gpu_pitch,
                                buffer->width, dst + (size_t)y * buffer->stride);
        return VG_LITE_SUCCESS;
    }
    uint32_t size = buffer->width * buffer->height * 4;
    uint8_t *tmp = malloc(size);
    if (!tmp) return VG_LITE_OUT_OF_MEMORY;
    vg_lite_error_t err = download_staging(internal, tmp, size, 0,
                                           buffer->width, buffer->height);
    if (err == VG_LITE_SUCCESS)
        for (uint32_t y = 0; y < buffer->height; y++)
            argb_rotate_row_inv(tmp + (size_t)y * buffer->width * 4, buffer->width,
                                dst + (size_t)y * buffer->stride);
    free(tmp);
    return err;
}

/* Download pixel data from OPTIMAL-tiled image via staging buffer.
 * dst_data receives image_size bytes in LINEAR layout with row_px texels
 * per row (0 = tightly packed / width). */
static vg_lite_error_t download_staging(buffer_internal_t *internal, void *dst_data,
                                        uint32_t image_size, uint32_t row_px,
                                        uint32_t w, uint32_t h)
{
    /* 1. Create staging buffer */
    VkBufferCreateInfo buf_ci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    buf_ci.size = image_size;
    buf_ci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    buf_ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkBuffer staging_buf;
    VK_CHECK(vkCreateBuffer(g_vk_ctx.device, &buf_ci, NULL, &staging_buf));

    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(g_vk_ctx.device, staging_buf, &req);
    VkMemoryAllocateInfo alloc = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    alloc.allocationSize = req.size;
    int32_t mt = find_memory_type(req.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (mt < 0) { vkDestroyBuffer(g_vk_ctx.device, staging_buf, NULL); return VG_LITE_OUT_OF_MEMORY; }
    alloc.memoryTypeIndex = (uint32_t)mt;
    VkDeviceMemory staging_mem;
    VK_CHECK(vkAllocateMemory(g_vk_ctx.device, &alloc, NULL, &staging_mem));
    VK_CHECK(vkBindBufferMemory(g_vk_ctx.device, staging_buf, staging_mem, 0));

    /* 2. Flush render pass first to ensure GPU writes are visible */
    vg_lite_vulkan_flush_render_pass();
    vg_lite_vulkan_submit_command(1);

    /* 3. Record copy on init_cmd_buf */
    VkCommandBuffer icb = g_vk_ctx.init_cmd_buf;
    VK_CHECK(vkResetCommandBuffer(icb, 0));
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VK_CHECK(vkBeginCommandBuffer(icb, &bi));

    /* Barrier: image GENERAL -> TRANSFER_SRC */
    VkImageMemoryBarrier src_bar = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    src_bar.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    src_bar.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    src_bar.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    src_bar.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    src_bar.image = internal->image;
    src_bar.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    src_bar.subresourceRange.levelCount = 1;
    src_bar.subresourceRange.layerCount = 1;
    vkCmdPipelineBarrier(icb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &src_bar);

    /* Copy image to buffer */
    VkBufferImageCopy region = {0};
    region.bufferOffset = 0;
    region.bufferRowLength = row_px;
    region.bufferImageHeight = h;
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.layerCount = 1;
    region.imageExtent.width = w;
    region.imageExtent.height = h;
    region.imageExtent.depth = 1;
    vkCmdCopyImageToBuffer(icb, internal->image,
        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, staging_buf, 1, &region);

    /* Barrier: image TRANSFER_SRC -> GENERAL */
    VkImageMemoryBarrier gen_bar = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    gen_bar.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    gen_bar.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
    gen_bar.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    gen_bar.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    gen_bar.image = internal->image;
    gen_bar.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    gen_bar.subresourceRange.levelCount = 1;
    gen_bar.subresourceRange.layerCount = 1;
    vkCmdPipelineBarrier(icb, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
        0, 0, NULL, 0, NULL, 1, &gen_bar);

    VK_CHECK(vkEndCommandBuffer(icb));
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &icb;
    VK_CHECK(vkResetFences(g_vk_ctx.device, 1, &g_vk_ctx.fence));
    VK_CHECK(vkQueueSubmit(g_vk_ctx.queue, 1, &si, g_vk_ctx.fence));
    VK_CHECK(vkWaitForFences(g_vk_ctx.device, 1, &g_vk_ctx.fence, VK_TRUE, UINT64_MAX));

    /* 4. Read back data */
    void *mapped;
    VK_CHECK(vkMapMemory(g_vk_ctx.device, staging_mem, 0, image_size, 0, &mapped));
    memcpy(dst_data, mapped, image_size);
    vkUnmapMemory(g_vk_ctx.device, staging_mem);

    /* 5. Cleanup staging */
    vkDestroyBuffer(g_vk_ctx.device, staging_buf, NULL);
    vkFreeMemory(g_vk_ctx.device, staging_mem, NULL);
    return VG_LITE_SUCCESS;
}

static vg_lite_error_t download_from_image(vg_lite_buffer_t *buffer, void *dst_data)
{
    buffer_internal_t *internal = (buffer_internal_t *)buffer->handle;
    uint32_t image_size = buffer->stride * buffer->height;
    uint32_t row_px = buffer->stride / ((vg_lite_format_bpp(buffer->format) + 7) / 8);
    return download_staging(internal, dst_data, image_size, row_px,
                            buffer->width, buffer->height);
}

/* Public API: upload CPU data to buffer (handles both LINEAR and OPTIMAL) */
/* MSAA/MSRTSS read-side guard (defined near vg_lite_buffer_read_ptr) */
static void resolve_dirty_before_cpu_read(vg_lite_buffer_t *buffer);

vg_lite_error_t vg_lite_buffer_write(vg_lite_buffer_t *buffer, const void *src_data)
{
    if (!buffer || !buffer->handle || !src_data) return VG_LITE_INVALID_ARGUMENT;
    buffer_internal_t *internal = (buffer_internal_t *)buffer->handle;
    if (buffer->format == VG_LITE_A4) {
        /* Write packed bytes into the shadow, then expand to the GPU image */
        memcpy(internal->a4_shadow, src_data, buffer->stride * buffer->height);
        return vg_lite_a4_sync_to_gpu(buffer);
    }
    if (buffer->format == OPENVG_sRGBA_8888) {
        /* Write [A,B,G,R] words into the shadow, then rotate to the GPU */
        memcpy(internal->srgb_shadow, src_data, buffer->stride * buffer->height);
        return vg_lite_srgb_sync_to_gpu(buffer);
    }
    if (buffer->format == VG_LITE_ARGB8888) {
        /* Write [A,R,G,B] bytes into the shadow, then rotate to the GPU */
        memcpy(internal->argb_shadow, src_data, buffer->stride * buffer->height);
        return vg_lite_argb_sync_to_gpu(buffer);
    }
    if (internal->is_optimal) {
        /* Invalidate cached CPU data before upload */
        if (internal->cpu_cache) { free(internal->cpu_cache); internal->cpu_cache = NULL; }
        return upload_to_image(buffer, src_data);
    } else {
        memcpy(buffer->memory, src_data, buffer->stride * buffer->height);
        vg_lite_buffer_flush(buffer);
        return VG_LITE_SUCCESS;
    }
}

/* Public API: download buffer data to CPU (handles both LINEAR and OPTIMAL) */
vg_lite_error_t vg_lite_buffer_download(vg_lite_buffer_t *buffer, void *dst_data)
{
    if (!buffer || !buffer->handle || !dst_data) return VG_LITE_INVALID_ARGUMENT;
    buffer_internal_t *internal = (buffer_internal_t *)buffer->handle;
    /* MSAA/MSRTSS: resolve pending scratch content before reading */
    resolve_dirty_before_cpu_read(buffer);
    if (buffer->format == VG_LITE_A4) {
        /* Pack the expanded GPU pixels back into the packed layout */
        vg_lite_finish();
        return a4_download_packed(buffer, dst_data);
    }
    if (buffer->format == OPENVG_sRGBA_8888) {
        /* Rotate the GPU [R,G,B,A] pixels back into [A,B,G,R] */
        vg_lite_finish();
        return srgb_download_vglite(buffer, dst_data);
    }
    if (buffer->format == VG_LITE_ARGB8888) {
        /* Rotate the GPU native [R,G,B,A] pixels back into [A,R,G,B] */
        vg_lite_finish();
        return argb_download_vglite(buffer, dst_data);
    }
    if (internal->is_optimal) {
        return download_from_image(buffer, dst_data);
    } else {
        memcpy(dst_data, buffer->memory, buffer->stride * buffer->height);
        return VG_LITE_SUCCESS;
    }
}

/* Public API (alternative path): download via vkCmdCopyImage into a
 * host-visible LINEAR staging image, then map and repack rows by the
 * driver-reported rowPitch. Output contract identical to
 * vg_lite_buffer_download: dst rows at buffer->stride, VGLite layout. */
vg_lite_error_t vg_lite_buffer_download_image(vg_lite_buffer_t *buffer, void *dst_data)
{
    if (!buffer || !buffer->handle || !dst_data) return VG_LITE_INVALID_ARGUMENT;
    buffer_internal_t *internal = (buffer_internal_t *)buffer->handle;

    /* Shadow-layout formats keep their pack/rotate download contract */
    if (buffer->format == VG_LITE_A4 || buffer->format == OPENVG_sRGBA_8888 ||
        buffer->format == VG_LITE_ARGB8888)
        return vg_lite_buffer_download(buffer, dst_data);

    /* MSAA/MSRTSS: resolve pending scratch content before reading */
    resolve_dirty_before_cpu_read(buffer);

    if (!internal->is_optimal) {
        /* LINEAR target is already host-mapped in VGLite layout */
        memcpy(dst_data, buffer->memory, buffer->stride * buffer->height);
        return VG_LITE_SUCCESS;
    }

    /* 1. Create host-visible LINEAR staging image (same VkFormat) */
    VkImageCreateInfo img_ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    img_ci.imageType = VK_IMAGE_TYPE_2D;
    img_ci.format = vg_lite_format_to_vk(buffer->format);
    img_ci.extent.width = buffer->width;
    img_ci.extent.height = buffer->height;
    img_ci.extent.depth = 1;
    img_ci.mipLevels = 1;
    img_ci.arrayLayers = 1;
    img_ci.samples = VK_SAMPLE_COUNT_1_BIT;
    img_ci.tiling = VK_IMAGE_TILING_LINEAR;
    img_ci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    img_ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    img_ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImage staging_img;
    VK_CHECK(vkCreateImage(g_vk_ctx.device, &img_ci, NULL, &staging_img));

    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(g_vk_ctx.device, staging_img, &req);
    VkMemoryAllocateInfo alloc = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    alloc.allocationSize = req.size;
    int32_t mt = find_memory_type(req.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (mt < 0) { vkDestroyImage(g_vk_ctx.device, staging_img, NULL); return VG_LITE_OUT_OF_MEMORY; }
    alloc.memoryTypeIndex = (uint32_t)mt;
    VkDeviceMemory staging_mem;
    VK_CHECK(vkAllocateMemory(g_vk_ctx.device, &alloc, NULL, &staging_mem));
    VK_CHECK(vkBindImageMemory(g_vk_ctx.device, staging_img, staging_mem, 0));

    /* 2. Flush render pass first to ensure GPU writes are visible */
    vg_lite_vulkan_flush_render_pass();
    vg_lite_vulkan_submit_command(1);

    /* 3. Record image->image copy on init_cmd_buf */
    VkCommandBuffer icb = g_vk_ctx.init_cmd_buf;
    VK_CHECK(vkResetCommandBuffer(icb, 0));
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VK_CHECK(vkBeginCommandBuffer(icb, &bi));

    /* Barrier: source image GENERAL -> TRANSFER_SRC */
    VkImageMemoryBarrier src_bar = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    src_bar.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    src_bar.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    src_bar.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    src_bar.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    src_bar.image = internal->image;
    src_bar.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    src_bar.subresourceRange.levelCount = 1;
    src_bar.subresourceRange.layerCount = 1;
    /* Barrier: staging image UNDEFINED -> TRANSFER_DST */
    VkImageMemoryBarrier dst_bar = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    dst_bar.srcAccessMask = 0;
    dst_bar.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    dst_bar.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    dst_bar.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    dst_bar.image = staging_img;
    dst_bar.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    dst_bar.subresourceRange.levelCount = 1;
    dst_bar.subresourceRange.layerCount = 1;
    vkCmdPipelineBarrier(icb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 2,
        (VkImageMemoryBarrier[]){src_bar, dst_bar});

    /* Copy image -> image (no pitch control: staging layout is driver-chosen) */
    VkImageCopy region = {0};
    region.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.srcSubresource.layerCount = 1;
    region.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.dstSubresource.layerCount = 1;
    region.extent.width = buffer->width;
    region.extent.height = buffer->height;
    region.extent.depth = 1;
    vkCmdCopyImage(icb, internal->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   staging_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    /* Barrier: source image TRANSFER_SRC -> GENERAL */
    VkImageMemoryBarrier gen_bar = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    gen_bar.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    gen_bar.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
    gen_bar.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    gen_bar.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    gen_bar.image = internal->image;
    gen_bar.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    gen_bar.subresourceRange.levelCount = 1;
    gen_bar.subresourceRange.layerCount = 1;
    vkCmdPipelineBarrier(icb, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
        0, 0, NULL, 0, NULL, 1, &gen_bar);

    VK_CHECK(vkEndCommandBuffer(icb));
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &icb;
    VK_CHECK(vkResetFences(g_vk_ctx.device, 1, &g_vk_ctx.fence));
    VK_CHECK(vkQueueSubmit(g_vk_ctx.queue, 1, &si, g_vk_ctx.fence));
    VK_CHECK(vkWaitForFences(g_vk_ctx.device, 1, &g_vk_ctx.fence, VK_TRUE, UINT64_MAX));

    /* 4. Map staging image, repack rows from driver rowPitch to VGLite stride */
    VkImageSubresource sub = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
    VkSubresourceLayout layout;
    vkGetImageSubresourceLayout(g_vk_ctx.device, staging_img, &sub, &layout);

    uint8_t *mapped;
    VK_CHECK(vkMapMemory(g_vk_ctx.device, staging_mem, 0, VK_WHOLE_SIZE, 0, (void **)&mapped));
    uint8_t *src_rows = mapped + layout.offset;
    uint32_t bytes_pp = (vg_lite_format_bpp(buffer->format) + 7) / 8;
    uint32_t row_bytes = buffer->width * bytes_pp;
    for (uint32_t y = 0; y < buffer->height; y++)
        memcpy((uint8_t *)dst_data + (size_t)y * buffer->stride,
               src_rows + (size_t)y * layout.rowPitch, row_bytes);
    vkUnmapMemory(g_vk_ctx.device, staging_mem);

    /* 5. Cleanup staging */
    vkDestroyImage(g_vk_ctx.device, staging_img, NULL);
    vkFreeMemory(g_vk_ctx.device, staging_mem, NULL);
    return VG_LITE_SUCCESS;
}

/* Public API: acquire read-only CPU pointer (LINEAR: zero-copy, OPTIMAL: cached download) */
/* MSAA/MSRTSS read-side guard: a dirty target's latest GPU content lives
 * in its 1x resolve scratch, not the LINEAR image. Resolve (and submit)
 * before any CPU-side read of the buffer, or the reader sees content that
 * is one render operation stale (looks like a lost final blit/draw). */
static void resolve_dirty_before_cpu_read(vg_lite_buffer_t *buffer)
{
    buffer_internal_t *internal = (buffer_internal_t *)buffer->handle;
    if (!internal->msaa_dirty) return;
    vg_lite_vulkan_flush_render_pass();
    vg_lite_vulkan_begin_command();
    vg_lite_vulkan_resolve_msaa_to_target(internal);
    vg_lite_vulkan_submit_command(1);
}

const void *vg_lite_buffer_read_ptr(vg_lite_buffer_t *buffer)
{
    if (!buffer) return NULL;
    if (!buffer->handle) return buffer->memory;  /* unallocated: use raw memory if set */
    buffer_internal_t *internal = (buffer_internal_t *)buffer->handle;

    /* If there's a pending clear on this buffer, flush it before reading */
    if (internal->has_pending_clear) {
        flush_pending_clear_global();
        vg_lite_finish();
    }

    resolve_dirty_before_cpu_read(buffer);

    if (!internal->is_optimal) {
        if (buffer->format == VG_LITE_A4 && internal->a4_gpu_dirty) {
            /* GPU rendered into the expanded mapped image since last pack —
             * refresh the packed shadow once, then hand out the CPU pointer */
            vg_lite_finish();
            for (uint32_t y = 0; y < buffer->height; y++)
                a4_pack_row(internal->a4_mapped + (size_t)y * internal->gpu_pitch,
                            buffer->width,
                            internal->a4_shadow + (size_t)y * buffer->stride);
            internal->a4_gpu_dirty = 0;
        }
        if (buffer->format == OPENVG_sRGBA_8888 && internal->srgb_gpu_dirty) {
            /* GPU rendered into the rotated mapped image since last rotate —
             * refresh the [A,B,G,R] shadow once */
            vg_lite_finish();
            for (uint32_t y = 0; y < buffer->height; y++)
                srgb_rotate_row_inv(internal->srgb_mapped + (size_t)y * internal->gpu_pitch,
                                    buffer->width,
                                    internal->srgb_shadow + (size_t)y * buffer->stride);
            internal->srgb_gpu_dirty = 0;
        }
        if (buffer->format == VG_LITE_ARGB8888 && internal->argb_gpu_dirty) {
            /* GPU rendered into the native mapped image since last rotate —
             * refresh the [A,R,G,B] shadow once */
            vg_lite_finish();
            for (uint32_t y = 0; y < buffer->height; y++)
                argb_rotate_row_inv(internal->argb_mapped + (size_t)y * internal->gpu_pitch,
                                    buffer->width,
                                    internal->argb_shadow + (size_t)y * buffer->stride);
            internal->argb_gpu_dirty = 0;
        }
        return buffer->memory;
    }
    /* OPTIMAL: download once, cache */
    if (!internal->cpu_cache) {
        if (buffer->format == VG_LITE_A4) {
            internal->cpu_cache = malloc(buffer->stride * buffer->height);
            if (!internal->cpu_cache) return NULL;
            if (a4_download_packed(buffer, internal->cpu_cache) != VG_LITE_SUCCESS) {
                free(internal->cpu_cache);
                internal->cpu_cache = NULL;
                return NULL;
            }
            return internal->cpu_cache;
        }
        if (buffer->format == OPENVG_sRGBA_8888) {
            internal->cpu_cache = malloc(buffer->stride * buffer->height);
            if (!internal->cpu_cache) return NULL;
            if (srgb_download_vglite(buffer, internal->cpu_cache) != VG_LITE_SUCCESS) {
                free(internal->cpu_cache);
                internal->cpu_cache = NULL;
                return NULL;
            }
            return internal->cpu_cache;
        }
        if (buffer->format == VG_LITE_ARGB8888) {
            internal->cpu_cache = malloc(buffer->stride * buffer->height);
            if (!internal->cpu_cache) return NULL;
            if (argb_download_vglite(buffer, internal->cpu_cache) != VG_LITE_SUCCESS) {
                free(internal->cpu_cache);
                internal->cpu_cache = NULL;
                return NULL;
            }
            return internal->cpu_cache;
        }
        internal->cpu_cache = malloc(buffer->stride * buffer->height);
        if (!internal->cpu_cache) return NULL;
        if (download_from_image(buffer, internal->cpu_cache) != VG_LITE_SUCCESS) {
            free(internal->cpu_cache);
            internal->cpu_cache = NULL;
            return NULL;
        }
    }
    return internal->cpu_cache;
}

/* Public API: release read-only CPU pointer.
 * For OPTIMAL buffers, the cache persists until the next write or free,
 * so repeated read_ptr calls in a loop don't trigger repeated downloads. */
void vg_lite_buffer_read_ptr_release(vg_lite_buffer_t *buffer)
{
    if (!buffer || !buffer->handle) return;
    /* Cache persists; invalidated on next write or vg_lite_free */
}

/* Short format tag for dump filenames. */
static const char *dump_fmt_name(vg_lite_buffer_format_t fmt)
{
    switch (fmt) {
    case VG_LITE_RGBA8888:    return "rgba8888";
    case VG_LITE_BGRA8888:    return "bgra8888";
    case VG_LITE_RGBX8888:    return "rgbx8888";
    case VG_LITE_BGRX8888:    return "bgrx8888";
    case VG_LITE_RGBA5551:    return "rgba5551";
    case VG_LITE_RGBA4444:    return "rgba4444";
    case VG_LITE_BGRA4444:    return "bgra4444";
    case VG_LITE_RGB565:      return "rgb565";
    case VG_LITE_BGRA5658:    return "bgra5658";
    case VG_LITE_A8:          return "a8";
    case VG_LITE_A4:          return "a4";
    case VG_LITE_ABGR8888:    return "abgr8888";
    case VG_LITE_XBGR8888:    return "xbgr8888";
    case VG_LITE_ARGB8888:    return "argb8888";
    case OPENVG_sRGBA_8888:   return "srgba8888";
    case VG_LITE_INDEX_8:     return "index8";
    case VG_LITE_INDEX_4:     return "index4";
    case VG_LITE_INDEX_2:     return "index2";
    case VG_LITE_INDEX_1:     return "index1";
    case VG_LITE_L8:          return "l8";
    default:                   return "fmt?";
    }
}

/* Debug helper: dump raw GPU-side memory to the config dump directory.
 * See inc/vg_lite_util.h for the contract. */

/* When enabled, OPTIMAL images are allocated from HOST_VISIBLE memory so
 * vg_lite_dump_raw can map them (debug aid; costs performance). */
void vg_lite_dump_enable_host_optimal(int enable) { g_dump_host_optimal = enable; }

vg_lite_error_t vg_lite_dump_raw(const char *tag, vg_lite_buffer_t *buffer)
{
    if (!tag || !buffer || !buffer->handle) return VG_LITE_INVALID_ARGUMENT;

    buffer_internal_t *internal = (buffer_internal_t *)buffer->handle;
    uint8_t *data = NULL;
    uint32_t row_pitch = 0, size = 0, offset = 0;
    int is_opt = internal->is_optimal;

    if (is_opt && internal->image != VK_NULL_HANDLE) {
        /* Drain pending GPU work before peeking at physical memory. */
        vg_lite_finish();
        /* NOTE: vkGetImageSubresourceLayout is illegal on OPTIMAL images
         * (VUID-vkGetImageSubresourceLayout-image-07790), so dump the whole
         * allocation; rowPitch/offset are driver-private and reported as 0. */
        VkMemoryRequirements req;
        vkGetImageMemoryRequirements(g_vk_ctx.device, internal->image, &req);

        void *mapped = NULL;
        if (vkMapMemory(g_vk_ctx.device, internal->memory, 0, VK_WHOLE_SIZE, 0,
                        &mapped) != VK_SUCCESS) {
            return VG_LITE_NOT_SUPPORT; /* device-local, not host-visible */
        }
        data = malloc(req.size ? (size_t)req.size : 1);
        if (!data) {
            vkUnmapMemory(g_vk_ctx.device, internal->memory);
            return VG_LITE_OUT_OF_MEMORY;
        }
        memcpy(data, mapped, (size_t)req.size);
        vkUnmapMemory(g_vk_ctx.device, internal->memory);
        size = (uint32_t)req.size;
    } else {
        /* LINEAR: API-contract bytes (A4/sRGBA: VGLite-layout shadow). */
        if (!buffer->memory) return VG_LITE_NOT_SUPPORT;
        size = buffer->stride * buffer->height;
        data = malloc(size ? size : 1);
        if (!data) return VG_LITE_OUT_OF_MEMORY;
        memcpy(data, buffer->memory, size);
        row_pitch = buffer->stride;
    }

    char name[256];
    snprintf(name, sizeof(name), "raw_%s_%s_%ux%u_%s_rp%u_off%u_sz%u.bin",
             tag, dump_fmt_name(buffer->format),
             (unsigned)buffer->width, (unsigned)buffer->height,
             is_opt ? "opt" : "lin", row_pitch, offset, size);

    char outpath[512];
    snprintf(outpath, sizeof(outpath), "%s/%s", vg_lite_dump_dir(), name);
    FILE *fp = fopen(outpath, "wb");
    if (!fp) { free(data); return VG_LITE_NOT_SUPPORT; }
    fwrite(data, 1, size, fp);
    fclose(fp);
    free(data);
    return VG_LITE_SUCCESS;
}

/* Convert VGLite color (0xAABBGGRR) to VkClearValue based on target format.
 * Used by both vg_lite_clear (immediate path) and delayed clear (loadOp=CLEAR path). */
void vg_lite_color_to_vk_clear(vg_lite_buffer_format_t format, vg_lite_color_t color, VkClearValue *out)
{
    uint8_t a = (color >> 24) & 0xFF;
    uint8_t b = (color >> 16) & 0xFF;
    uint8_t g = (color >> 8)  & 0xFF;
    uint8_t r = (color)       & 0xFF;

    float *f = out->color.float32;
    f[1] = f[2] = 0.0f;
    f[3] = 1.0f;

    if (format == VG_LITE_L8) {
        float lum = 0.2126f * r + 0.7152f * g + 0.0722f * b;
        f[0] = lum / 255.0f;
    } else if (format == VG_LITE_A8 || format == VG_LITE_A4) {
        f[0] = (float)a / 255.0f;
    } else if (format == VG_LITE_BGRA4444) {
        /* VK_FORMAT_B4G4R4A4: [0]=B, [1]=G, [2]=R, [3]=A */
        f[0] = (float)b / 255.0f;
        f[1] = (float)g / 255.0f;
        f[2] = (float)r / 255.0f;
        f[3] = (float)a / 255.0f;
    } else {
        /* All other formats (RGB565, RGBA4444, BGRA8888, etc.): [0]=R, [1]=G, [2]=B, [3]=A */
        f[0] = (float)r / 255.0f;
        f[1] = (float)g / 255.0f;
        f[2] = (float)b / 255.0f;
        f[3] = (float)a / 255.0f;
    }
}

/* Flush a pending fullscreen clear by performing an actual GPU clear via no-MSAA RP.
 * Called when we need the clear to be actually executed but no blit/draw will consume it. */
void flush_pending_clear_on_target(vg_lite_buffer_t *target)
{
    buffer_internal_t *internal = (buffer_internal_t *)target->handle;
    if (!internal->has_pending_clear) {
        /* Already consumed elsewhere (e.g. loadOp=CLEAR at a draw site that
         * only nulled the legacy single-slot pointer) — drop any stale
         * tracking entry so the global flush loop terminates. */
        pending_clear_untrack(target);
        return;
    }

    VkClearAttachment l_clear_att = {0};
    l_clear_att.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    l_clear_att.colorAttachment = 0;
    vg_lite_color_to_vk_clear(target->format, internal->pending_clear_color, &l_clear_att.clearValue);

    vg_lite_vulkan_begin_command();
    {
        buffer_internal_t *ci = (buffer_internal_t *)target->handle;
        if (!(g_vk_ctx.current_fb_image == ci->image && g_vk_ctx.current_fb_is_no_msaa))
            vg_lite_vulkan_flush_render_pass();
    }
    vg_lite_vulkan_set_render_target_no_msaa(target);

    VkClearRect l_clear_rect = {0};
    if (internal->pending_clear_is_fullscreen) {
        l_clear_rect.rect.extent.width = target->width;
        l_clear_rect.rect.extent.height = target->height;
    } else {
        /* MSRTSS-deferred partial clear: use the clamped rect stored at
         * vg_lite_clear() time. */
        l_clear_rect.rect.offset.x = internal->pending_clear_x;
        l_clear_rect.rect.offset.y = internal->pending_clear_y;
        l_clear_rect.rect.extent.width = internal->pending_clear_w;
        l_clear_rect.rect.extent.height = internal->pending_clear_h;
    }
    l_clear_rect.baseArrayLayer = 0;
    l_clear_rect.layerCount = 1;
    vkCmdClearAttachments(g_vk_ctx.cmd_buf, 1, &l_clear_att, 1, &l_clear_rect);

    internal->has_pending_clear = 0;
    pending_clear_untrack(target);
    g_pending_clear_buffer = NULL;
}

/* Flush any pending clear globally. Called at finish/read_ptr.
 * Materializes ALL buffers with deferred clears (multi-buffer safe). */
static void flush_pending_clear_global(void)
{
    /* flush_pending_clear_on_target always untracks (even on early return),
     * so draining from the head terminates. */
    while (g_pending_clear_count > 0)
        flush_pending_clear_on_target(g_pending_clear_list[0]);
}

vg_lite_error_t vg_lite_clear(vg_lite_buffer_t *target, vg_lite_rectangle_t *rect, vg_lite_color_t color)
{
    if (!target) return VG_LITE_INVALID_ARGUMENT;
    if (!g_initialized) return VG_LITE_NO_CONTEXT;

    buffer_internal_t *internal = (buffer_internal_t *)target->handle;
    if (internal->cpu_cache) { free(internal->cpu_cache); internal->cpu_cache = NULL; }
    if (target->format == VG_LITE_A4) internal->a4_gpu_dirty = 1;
    if (target->format == OPENVG_sRGBA_8888) internal->srgb_gpu_dirty = 1;
    if (target->format == VG_LITE_ARGB8888) internal->argb_gpu_dirty = 1;

    int is_fullscreen = (!rect ||
        (rect->x <= 0 && rect->y <= 0 &&
         rect->x + rect->width >= (int32_t)target->width &&
         rect->y + rect->height >= (int32_t)target->height));

    if (is_fullscreen) {
        internal->has_pending_clear = 1;
        internal->pending_clear_color = color;
        internal->pending_clear_is_fullscreen = 1;
        internal->msaa_needs_seed = 1;
        internal->msaa_dirty = 0;
        g_pending_clear_buffer = target;
        pending_clear_track(target);
        return VG_LITE_SUCCESS;
    }

    /* Partial clear path — flush any pending fullscreen clear first */
    if (internal->has_pending_clear) {
        flush_pending_clear_on_target(target);
    }

    /* Clamp the rect up front (both deferred and immediate paths need it). */
    int32_t x, y, r_bound, b_bound;
    {
        x = rect->x < 0 ? 0 : rect->x;
        y = rect->y < 0 ? 0 : rect->y;
        r_bound = (rect->x + rect->width) > (int32_t)target->width ? (int32_t)target->width : (rect->x + rect->width);
        b_bound = (rect->y + rect->height) > (int32_t)target->height ? (int32_t)target->height : (rect->y + rect->height);
        if (x >= r_bound || y >= b_bound) return VG_LITE_SUCCESS;
    }

    /* MSRTSS: defer the partial clear into the next render pass —
     * applied as vkCmdClearAttachments right after RP begin. All MSRTSS
     * attachments are 1x, so the llvmpipe 4x B5G6R5 clear bug cannot
     * trigger; this saves the no-MSAA clear RP + seed copy (1 RP, 0 copy
     * instead of 2 RP + 1 copy). */
    internal->has_pending_clear = 1;
    internal->pending_clear_color = color;
    internal->pending_clear_is_fullscreen = 0;
    internal->pending_clear_x = x;
    internal->pending_clear_y = y;
    internal->pending_clear_w = r_bound - x;
    internal->pending_clear_h = b_bound - y;
    /* The latest content lives in the 1x resolve scratch when an MSRTSS
     * RP is currently open on this target or it is msaa_dirty — then the
     * next RP loads/continues from the scratch and NO seed is wanted
     * (seeding would copy the stale LINEAR target over it). Otherwise
     * the target image is authoritative and must be seeded. Direct-mode
     * targets are themselves the attachment — always current, no seed. */
    int resolve_current = internal->msrtss_direct || internal->msaa_dirty ||
        (g_vk_ctx.current_fb != VK_NULL_HANDLE &&
         g_vk_ctx.current_fb_image == internal->image &&
         !g_vk_ctx.current_fb_is_no_msaa);
    if (!resolve_current) internal->msaa_needs_seed = 1;
    g_pending_clear_buffer = target;
    pending_clear_track(target);
    return VG_LITE_SUCCESS;
}

static void compute_blit_shader_matrix(vg_lite_matrix_t *matrix,
    int src_w, int src_h, int dst_w, int dst_h,
    float shader_mat[3][3])
{
    vg_lite_matrix_t inv;
    memset(&inv, 0, sizeof(inv));
    mat3_inverse(matrix->m, inv.m);

    float s_inv[3][3] = {{1.0f/src_w, 0, 0}, {0, 1.0f/src_h, 0}, {0, 0, 1}};
    float d_scl[3][3] = {{(float)dst_w, 0, 0}, {0, (float)dst_h, 0}, {0, 0, 1}};
    float temp[3][3];

    mat3_multiply(inv.m, d_scl, temp);
    mat3_multiply(s_inv, temp, shader_mat);
}

/* Compute OBB (oriented bounding box) of the blit destination region.
 * Transforms source 4 corners through blit matrix to target pixel space,
 * adds 1px margin, converts to NDC.
 * Output: corners_ndc[8] = 4 corner NDC xy pairs for TRIANGLE_LIST quad.
 * UVs computed in vertex shader via shader matrix (same as fullscreen path). */
static void compute_blit_obb(vg_lite_matrix_t *matrix,
    int src_w, int src_h, int dst_w, int dst_h,
    float corners_ndc[8])
{
    float m = 0.0f;
    float corners_src[4][2] = {
        {-m, -m}, {(float)src_w + m, -m}, {(float)src_w + m, (float)src_h + m}, {-m, (float)src_h + m}
    };
    float px[4], py[4];

    for (int i = 0; i < 4; i++) {
        float cx = corners_src[i][0], cy = corners_src[i][1];
        px[i] = matrix->m[0][0] * cx + matrix->m[0][1] * cy + matrix->m[0][2];
        py[i] = matrix->m[1][0] * cx + matrix->m[1][1] * cy + matrix->m[1][2];
    }

    /* Convert to NDC: [0,dst] -> [-1,1] */
    for (int i = 0; i < 4; i++) {
        corners_ndc[i * 2 + 0] = 2.0f * px[i] / dst_w - 1.0f;
        corners_ndc[i * 2 + 1] = 2.0f * py[i] / dst_h - 1.0f;
    }
}

/* Shader blend (mode 0) disabled — create_temp_copy_image no longer called.
static vg_lite_error_t create_temp_copy_image(VkFormat vkfmt,
    vg_lite_buffer_t *target, buffer_internal_t *target_int,
    VkImage *out_image, VkDeviceMemory *out_memory, VkImageView *out_view)
{
    VkImage tmp_image = VK_NULL_HANDLE;
    VkDeviceMemory tmp_memory = VK_NULL_HANDLE;
    VkImageView tmp_view = VK_NULL_HANDLE;

    VkImageCreateInfo tmp_ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    tmp_ci.imageType = VK_IMAGE_TYPE_2D;
    tmp_ci.format = vkfmt;
    tmp_ci.extent.width = target->width;
    tmp_ci.extent.height = target->height;
    tmp_ci.extent.depth = 1;
    tmp_ci.mipLevels = 1;
    tmp_ci.arrayLayers = 1;
    tmp_ci.samples = VK_SAMPLE_COUNT_1_BIT;
    tmp_ci.tiling = VK_IMAGE_TILING_LINEAR;
    tmp_ci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    tmp_ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    tmp_ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(g_vk_ctx.device, &tmp_ci, NULL, &tmp_image) != VK_SUCCESS)
        return VG_LITE_OUT_OF_MEMORY;

    VkMemoryRequirements tmp_req;
    vkGetImageMemoryRequirements(g_vk_ctx.device, tmp_image, &tmp_req);
    VkMemoryAllocateInfo tmp_alloc = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    tmp_alloc.allocationSize = tmp_req.size;
    int32_t tmp_mem_type = find_memory_type(tmp_req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (tmp_mem_type < 0) {
        vkDestroyImage(g_vk_ctx.device, tmp_image, NULL);
        return VG_LITE_OUT_OF_MEMORY;
    }
    tmp_alloc.memoryTypeIndex = (uint32_t)tmp_mem_type;
    if (vkAllocateMemory(g_vk_ctx.device, &tmp_alloc, NULL, &tmp_memory) != VK_SUCCESS) {
        vkDestroyImage(g_vk_ctx.device, tmp_image, NULL);
        return VG_LITE_OUT_OF_MEMORY;
    }
    VK_CHECK(vkBindImageMemory(g_vk_ctx.device, tmp_image, tmp_memory, 0));

    VkImageViewCreateInfo tmpv_ci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    tmpv_ci.image = tmp_image;
    tmpv_ci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    tmpv_ci.format = vkfmt;
    tmpv_ci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    tmpv_ci.subresourceRange.levelCount = 1;
    tmpv_ci.subresourceRange.layerCount = 1;

    if (target->format == VG_LITE_L8) {
        tmpv_ci.components.r = VK_COMPONENT_SWIZZLE_R;
        tmpv_ci.components.g = VK_COMPONENT_SWIZZLE_R;
        tmpv_ci.components.b = VK_COMPONENT_SWIZZLE_R;
        tmpv_ci.components.a = VK_COMPONENT_SWIZZLE_ONE;
    } else if (target->format == VG_LITE_A8 || target->format == VG_LITE_A4) {
        tmpv_ci.components.r = VK_COMPONENT_SWIZZLE_ZERO;
        tmpv_ci.components.g = VK_COMPONENT_SWIZZLE_ZERO;
        tmpv_ci.components.b = VK_COMPONENT_SWIZZLE_ZERO;
        tmpv_ci.components.a = VK_COMPONENT_SWIZZLE_R;
    }

    if (vkCreateImageView(g_vk_ctx.device, &tmpv_ci, NULL, &tmp_view) != VK_SUCCESS) {
        vkDestroyImage(g_vk_ctx.device, tmp_image, NULL);
        vkFreeMemory(g_vk_ctx.device, tmp_memory, NULL);
        return VG_LITE_OUT_OF_MEMORY;
    }

    VkImageMemoryBarrier barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    barrier.image = tmp_image;
    barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    barrier.subresourceRange.levelCount = 1;
    barrier.subresourceRange.layerCount = 1;
    vkCmdPipelineBarrier(g_vk_ctx.cmd_buf, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &barrier);

    if (target_int->msaa_dirty)
        vg_lite_vulkan_resolve_msaa_to_target(target_int);

    VkImageCopy cp = {0};
    cp.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    cp.srcSubresource.layerCount = 1;
    cp.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    cp.dstSubresource.layerCount = 1;
    cp.extent.width = target->width;
    cp.extent.height = target->height;
    cp.extent.depth = 1;
    vkCmdCopyImage(g_vk_ctx.cmd_buf,
        target_int->image, VK_IMAGE_LAYOUT_GENERAL,
        tmp_image, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);

    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    barrier.image = tmp_image;
    vkCmdPipelineBarrier(g_vk_ctx.cmd_buf, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &barrier);

    *out_image = tmp_image;
    *out_memory = tmp_memory;
    *out_view = tmp_view;
    return VG_LITE_SUCCESS;
}
*/

vg_lite_error_t vg_lite_blit(vg_lite_buffer_t *target,
                             vg_lite_buffer_t *source,
                             vg_lite_matrix_t *matrix,
                             vg_lite_blend_t blend,
                             vg_lite_color_t color,
                             vg_lite_filter_t filter)
{
    if (!target || !source) return VG_LITE_INVALID_ARGUMENT;
    if (!g_initialized) return VG_LITE_NO_CONTEXT;

    /* A4 sources keep packed 4bpp on the CPU side — expand to the GPU R8
     * image before sampling. sRGBA sources keep [A,B,G,R] words on the CPU
     * side — rotate to the GPU [R,G,B,A] _SRGB image before sampling. */
    if (source->format == VG_LITE_A4) {
        vg_lite_error_t a4_err = vg_lite_a4_sync_to_gpu(source);
        if (a4_err != VG_LITE_SUCCESS) return a4_err;
    }
    if (source->format == OPENVG_sRGBA_8888) {
        vg_lite_error_t s_err = vg_lite_srgb_sync_to_gpu(source);
        if (s_err != VG_LITE_SUCCESS) return s_err;
    }
    if (source->format == VG_LITE_ARGB8888) {
        vg_lite_error_t r_err = vg_lite_argb_sync_to_gpu(source);
        if (r_err != VG_LITE_SUCCESS) return r_err;
    }

    buffer_internal_t *target_int = (buffer_internal_t *)target->handle;
    buffer_internal_t *src_int = (buffer_internal_t *)source->handle;
    /* Invalidate cached CPU data — GPU will render to this target */
    if (target_int->cpu_cache) { free(target_int->cpu_cache); target_int->cpu_cache = NULL; }
    if (target->format == VG_LITE_A4) target_int->a4_gpu_dirty = 1;
    if (target->format == OPENVG_sRGBA_8888) target_int->srgb_gpu_dirty = 1;
    if (target->format == VG_LITE_ARGB8888) target_int->argb_gpu_dirty = 1;
    VkFormat vkfmt = vg_lite_format_to_vk(target->format);

    int blend_group = vg_lite_blend_to_group(blend);
    /* Shader blend (mode 0) disabled — all formats use native blend path.
    if (blend_group != BG_SHADER && target->format != VG_LITE_BGRA8888 && target->format != VG_LITE_BGR565
        && target->format != VG_LITE_RGBA8888 && target->format != VG_LITE_RGB565
        && target->format != VG_LITE_A8 && target->format != VG_LITE_A4 && target->format != VG_LITE_L8)
        blend_group = BG_SHADER;
    */
    int native_blend = 1; /* always native blend (was: blend_group != BG_SHADER) */

    VkPipeline pipeline;
    /* Shader blend pipeline (mode 0) disabled
    if (native_blend)
    */
    {
        if (g_blit_msaa)
            pipeline = vg_lite_vulkan_get_pipeline_native_msaa(vkfmt, blend_group);
        else
            pipeline = vg_lite_vulkan_get_pipeline_no_msaa(vkfmt, blend_group);
    }
    /* Shader blend pipeline (mode 0) disabled
    else
        pipeline = vg_lite_vulkan_get_pipeline(vkfmt, blend_group);
    */
    if (!pipeline) return VG_LITE_OUT_OF_MEMORY;
    VkPipeline obb_pipeline = VK_NULL_HANDLE;
    /* native_blend is always true — use_obb_blit check simplified */
    if (g_vk_ctx.use_obb_blit) {
        if (g_blit_msaa)
            obb_pipeline = vg_lite_vulkan_get_pipeline_obb_native_msaa(vkfmt, blend_group);
        else
            obb_pipeline = vg_lite_vulkan_get_pipeline_obb_no_msaa(vkfmt, blend_group);
        if (!obb_pipeline) return VG_LITE_OUT_OF_MEMORY;
    }
    vg_lite_vulkan_begin_command();
    /* Shader blend: no need to flush/end RP (native blend only)
    if (!native_blend) {
        vg_lite_vulkan_flush_render_pass();
        vg_lite_vulkan_end_render_pass();
    }
    */

    /* Shader blend temp image (mode 0) disabled
    VkImage tmp_image = VK_NULL_HANDLE;
    VkDeviceMemory tmp_memory = VK_NULL_HANDLE;
    VkImageView tmp_view = VK_NULL_HANDLE;

    if (!native_blend) {
        vg_lite_error_t err = create_temp_copy_image(vkfmt, target, target_int, &tmp_image, &tmp_memory, &tmp_view);
        if (err != VG_LITE_SUCCESS) return err;
    }
    */

    VkSampler sampler = get_or_create_sampler(filter);

    /* Only flush + resolve when the source or target has pending MSAA
     * writes that haven't been copied to the LINEAR image yet.
     * For consecutive native-blend blits to the same target with simple
     * CPU-filled sources (msaa_dirty=0), this is a no-op �?RP stays open
     * and set_render_target's reuse path fires (L500). */
    int need_flush = (src_int->msaa_dirty || target_int->msaa_dirty);
    if (need_flush) {
        vg_lite_vulkan_flush_render_pass();
        if (src_int->msaa_dirty)
            vg_lite_vulkan_resolve_msaa_to_target(src_int);
        if (target_int->msaa_dirty)
            vg_lite_vulkan_resolve_msaa_to_target(target_int);
    }

    /* Source image barrier: ensures CPU writes to the source are visible
     * to the fragment shader. Runs outside any render pass (after flush
     * if dirty, or when no RP is active). On RP reuse (consecutive blits,
     * current_fb != NULL, no dirty source), the prior vkQueueSubmit's
     * implicit host barrier already guarantees visibility �?skip it. */
    if (need_flush || !g_vk_ctx.current_fb) {
        VkImageMemoryBarrier src_bar = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        src_bar.srcAccessMask = VK_ACCESS_HOST_WRITE_BIT;
        src_bar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        src_bar.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        src_bar.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        src_bar.image = src_int->image;
        src_bar.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        src_bar.subresourceRange.levelCount = 1;
        src_bar.subresourceRange.layerCount = 1;
        vkCmdPipelineBarrier(g_vk_ctx.cmd_buf,
            VK_PIPELINE_STAGE_HOST_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0,
            0, NULL, 0, NULL, 1, &src_bar);
    }

    if (g_blit_msaa) {
    /* Captured BEFORE the pending-clear flush below: it binds a no-MSAA RP
     * on this target and overwrites current_fb_is_no_msaa. */
    int prev_was_no_msaa = g_vk_ctx.current_fb_is_no_msaa;
    buffer_internal_t *prev_internal = g_vk_ctx.current_fb_internal;

    /* Consume pending clear (MSRTSS path: keep pending — fullscreen is
     * consumed as the blit RP's loadOp=CLEAR, partial as
     * vkCmdClearAttachments inside the RP; all attachments are 1x, so the
     * llvmpipe 4x B5G6R5 clear bug cannot trigger). */
    VkClearValue pending_cv;
    int clear_loadop = 0;
    buffer_internal_t *t_int = (buffer_internal_t *)target->handle;
    {
        if (t_int->has_pending_clear && t_int->pending_clear_is_fullscreen) {
            /* Fullscreen clear → this blit RP's loadOp=CLEAR (1x
             * attachments — the llvmpipe 4x clear bug cannot trigger).
             * Content fully replaced: no seed, no no-MSAA clear RP. */
            clear_loadop = 1;
            vg_lite_color_to_vk_clear(target->format, t_int->pending_clear_color, &pending_cv);
            t_int->has_pending_clear = 0;
            g_pending_clear_buffer = NULL;
            t_int->msaa_needs_seed = 0;
            if (g_vk_ctx.current_fb != VK_NULL_HANDLE)
                vg_lite_vulkan_flush_render_pass();
        } else {
        /* MSRTSS: seed is an RP-external vkCmdCopyImage — must run BEFORE
         * set_render_target begins the MSRTSS RP. Seed only when needed
         * (previous RP was no-MSAA, a seed is pending, or the previously-
         * bound target differs); otherwise keep the RP open so consecutive
         * blits reuse one RP instance — every MSRTSS RP instance costs a
         * full 4x load-replicate + resolve-store of the target. */
        if (prev_was_no_msaa || t_int->msaa_needs_seed ||
            prev_internal != t_int) {
            if (g_vk_ctx.current_fb != VK_NULL_HANDLE)
                vg_lite_vulkan_flush_render_pass();
            /* The flush left the previous target msaa_dirty: its latest
             * content lives in the 1x resolve scratch, not the LINEAR
             * image. Resolve now — this blit may sample it (A->B copy)
             * and a CPU readback must not see stale content. */
            if (prev_internal && prev_internal->msaa_dirty)
                vg_lite_vulkan_resolve_msaa_to_target(prev_internal);
            vg_lite_vulkan_seed_msaa(target, sampler);
            t_int->msaa_needs_seed = 0;
        }
        /* A clean target switch without seed is handled inside
         * set_render_target_ex (ends the old RP + resolves it there). */
        }
    }
    if (clear_loadop)
        vg_lite_vulkan_set_render_target_ex(target, &pending_cv);
    else
        vg_lite_vulkan_set_render_target(target);
    if (t_int->has_pending_clear) {
        /* Deferred partial clear: apply inside the open MSRTSS RP before
         * the blit draw (1x color attachment — the llvmpipe 4x B5G6R5
         * clear bug cannot trigger). */
        VkClearAttachment pclr = {0};
        pclr.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        pclr.colorAttachment = 0;
        vg_lite_color_to_vk_clear(target->format, t_int->pending_clear_color, &pclr.clearValue);
        VkClearRect prect = {0};
        prect.rect.offset.x = t_int->pending_clear_x;
        prect.rect.offset.y = t_int->pending_clear_y;
        prect.rect.extent.width = t_int->pending_clear_w;
        prect.rect.extent.height = t_int->pending_clear_h;
        prect.baseArrayLayer = 0;
        prect.layerCount = 1;
        vkCmdClearAttachments(g_vk_ctx.cmd_buf, 1, &pclr, 1, &prect);
        t_int->has_pending_clear = 0;
        g_pending_clear_buffer = NULL;
    }
    } else {
        /* no-MSAA path: merge any pending clear into the blit's RP — single
         * RP open/close instead of two (one for clear, one for blit). Uses
         * the stored pending rect (fullscreen flag ⇒ full extent; MSRTSS
         * may have deferred a partial clear even in this mode). */
        buffer_internal_t *tgt_int = (buffer_internal_t *)target->handle;
        if (tgt_int->has_pending_clear) {
            VkClearValue cv;
            vg_lite_color_to_vk_clear(target->format, tgt_int->pending_clear_color, &cv);
            VkClearRect cr = {0};
            if (tgt_int->pending_clear_is_fullscreen) {
                cr.rect.extent.width = target->width;
                cr.rect.extent.height = target->height;
            } else {
                cr.rect.offset.x = tgt_int->pending_clear_x;
                cr.rect.offset.y = tgt_int->pending_clear_y;
                cr.rect.extent.width = tgt_int->pending_clear_w;
                cr.rect.extent.height = tgt_int->pending_clear_h;
            }
            cr.baseArrayLayer = 0;
            cr.layerCount = 1;
            tgt_int->has_pending_clear = 0;
            g_pending_clear_buffer = NULL;
            vg_lite_vulkan_set_render_target_no_msaa(target);
            {
                VkClearAttachment ca = {0};
                ca.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                ca.colorAttachment = 0;
                ca.clearValue = cv;
                vkCmdClearAttachments(g_vk_ctx.cmd_buf, 1, &ca, 1, &cr);
            }
            goto blit_draw_setup;
        }
        vg_lite_vulkan_set_render_target_no_msaa(target);
    }

blit_draw_setup:

    float shader_mat[3][3];
    compute_blit_shader_matrix(matrix, source->width, source->height, target->width, target->height, shader_mat);

    VkDescriptorSetAllocateInfo ds_alloc = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ds_alloc.descriptorPool = g_vk_ctx.descriptor_pool;
    ds_alloc.descriptorSetCount = 1;
    ds_alloc.pSetLayouts = &g_vk_ctx.native_descriptor_layout; /* always native */
    VkDescriptorSet desc_set;
    if (vkAllocateDescriptorSets(g_vk_ctx.device, &ds_alloc, &desc_set) != VK_SUCCESS)
        return VG_LITE_OUT_OF_MEMORY;

    /* Source view: per-format swizzle (A8 -> (0,0,0,a); 565/RGBX -> alpha=ONE;
     * 4444/ARGB8888 -> channel order). A8/L8 targets rely on the shader
     * FLAG_OUTPUT_A8/L8 block (writes src.a / luminance into R), so sources
     * without a real alpha channel correctly sample a=1 via their swizzle view.
     * (a_to_r_view is unsuitable here: it reads the A component, which is 0
     * for RGB565/RGBX sources.) */
    VkImageView src_view = (src_int->swizzle_view ? src_int->swizzle_view : src_int->view);
    VkDescriptorImageInfo si = {sampler, src_view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo di;
    di = si; /* native blend: dst = src (same sampler+view). Shader blend used tmp_view. */
    
    /* Push constant struct (80B, scalar layout): matrix@0(36B, stride 12) +
     * color@36 + image_mode@40 + flags@44 + corners@48(32B).
     * One vkCmdPushConstants call. blend/filter removed — handled by pipeline/sampler state. */
    struct { float m[9]; unsigned color; int im_mode; int flags; float corners[8]; } pc = {0};
    for (int col = 0; col < 3; col++) {
        for (int row = 0; row < 3; row++) {
            pc.m[col * 3 + row] = shader_mat[row][col];
        }
    }
    pc.color = color;
    pc.im_mode = (int)source->image_mode;
    pc.flags = 0;
    if (target->format == VG_LITE_L8)  pc.flags |= 1;
    if (target->format == VG_LITE_A8 || target->format == VG_LITE_A4) pc.flags |= 2;
    if (source->format == VG_LITE_A8 || source->format == VG_LITE_A4) pc.flags |= 8;
    if (source->format == VG_LITE_INDEX_8) pc.flags |= 16;
    
    /* Default fullscreen triangle corners; OBB path overrides below */
    float default_corners[8] = {-1.0f, -1.0f, 3.0f, -1.0f, 3.0f, 3.0f, -1.0f, 3.0f};
    memcpy(pc.corners, default_corners, sizeof(default_corners));
    if (g_vk_ctx.use_obb_blit) {
        compute_blit_obb(matrix, source->width, source->height,
                         target->width, target->height, pc.corners);
    }

    /* Geometry dump: pure CPU-side snapshot of the rasterized geometry in
     * destination pixel space. No Vulkan state is touched. */
    if (geom_dump_active()) {
        float corners_px[8];
        if (g_vk_ctx.use_obb_blit) {
            /* Same corner transform as compute_blit_obb, pre-NDC (pixel space) */
            float m = 0.0f;
            float corners_src[4][2] = {
                {-m, -m}, {(float)source->width + m, -m},
                {(float)source->width + m, (float)source->height + m},
                {-m, (float)source->height + m}
            };
            for (int i = 0; i < 4; i++) {
                float cxs = corners_src[i][0], cys = corners_src[i][1];
                corners_px[i * 2 + 0] = matrix->m[0][0] * cxs + matrix->m[0][1] * cys + matrix->m[0][2];
                corners_px[i * 2 + 1] = matrix->m[1][0] * cxs + matrix->m[1][1] * cys + matrix->m[1][2];
            }
            geom_dump_blit(corners_px, 1, target->width, target->height, NULL);
        } else {
            /* The fullscreen triangle actually rasterized by blit.vert is
             * NDC (-1,-1), (3,-1), (-1,3) (TRIANGLE_LIST, 3 verts).
             * default_corners is the 4-corner OBB array and is NOT the
             * triangle - map the real 3 positions back to pixel space. */
            static const float fs_tri_ndc[6] = {
                -1.0f, -1.0f,  3.0f, -1.0f,  -1.0f, 3.0f
            };
            for (int i = 0; i < 3; i++) {
                corners_px[i * 2 + 0] = (fs_tri_ndc[i * 2 + 0] + 1.0f) * 0.5f * (float)target->width;
                corners_px[i * 2 + 1] = (fs_tri_ndc[i * 2 + 1] + 1.0f) * 0.5f * (float)target->height;
            }
            geom_dump_blit(corners_px, 0, target->width, target->height, NULL);
        }
    }

    /* Single push: 80B covering vertex (matrix+corners) + fragment (color/im_mode/flags) */
    vkCmdPushConstants(g_vk_ctx.cmd_buf, g_vk_ctx.native_pipeline_layout,
        VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), &pc);

    /* Shader blend SSBO path (mode 0) disabled
    VkDescriptorBufferInfo ssbo_info = {g_vk_ctx.blit_ssbo_buffer, 0, sizeof(pc)};
    VkDescriptorBufferInfo clut_info = {g_vk_ctx.clut_buffer, 0, 256 * 4};
    */

    {
        VkWriteDescriptorSet ws[1] = {
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, desc_set, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &si, NULL, NULL},
        };
        vkUpdateDescriptorSets(g_vk_ctx.device, 1, ws, 0, NULL);
    }

    vkCmdBindPipeline(g_vk_ctx.cmd_buf, VK_PIPELINE_BIND_POINT_GRAPHICS,
        g_vk_ctx.use_obb_blit ? obb_pipeline : pipeline);
    vkCmdBindDescriptorSets(g_vk_ctx.cmd_buf, VK_PIPELINE_BIND_POINT_GRAPHICS,
        g_vk_ctx.native_pipeline_layout,
        0, 1, &desc_set, 0, NULL);

    VkViewport vp = {0, 0, (float)target->width, (float)target->height, 0, 1};
    vkCmdSetViewport(g_vk_ctx.cmd_buf, 0, 1, &vp);
    vg_lite_vulkan_apply_scissor(target->width, target->height);
#if VGLITE_BLIT_PERF
    uint32_t perf_slot0 = g_vk_ctx.timestamp_slot_counter;
    if (perf_slot0 + 1 < VGLITE_TIMESTAMP_QUERY_COUNT)
        vkCmdWriteTimestamp(g_vk_ctx.cmd_buf, BOTTOM_OF_PIPE_BIT,
            g_vk_ctx.timestamp_query_pool, perf_slot0);
#endif
    vkCmdDraw(g_vk_ctx.cmd_buf, g_vk_ctx.use_obb_blit ? 4 : 3, 1, 0, 0);
#if VGLITE_BLIT_PERF
    if (perf_slot0 + 1 < VGLITE_TIMESTAMP_QUERY_COUNT) {
        vkCmdWriteTimestamp(g_vk_ctx.cmd_buf, BOTTOM_OF_PIPE_BIT,
            g_vk_ctx.timestamp_query_pool, perf_slot0 + 1);
        g_vk_ctx.timestamp_slot_counter += 2;
        g_vk_ctx.blit_perf_count++;
    }
#endif

    /* Native blend: defer — RP stays open, desc set freed after submit */
    {
        if (g_vk_ctx.pending_desc_count < MAX_PENDING_DESC) {
            g_vk_ctx.pending_desc_sets[g_vk_ctx.pending_desc_count++] = desc_set;
        } else {
            /* Overflow safety: flush everything, then track current desc set */
            vg_lite_vulkan_flush_render_pass();
            vg_lite_vulkan_submit_command(1);
            for (int i = 0; i < g_vk_ctx.pending_desc_count; i++)
                VK_CHECK(vkFreeDescriptorSets(g_vk_ctx.device, g_vk_ctx.descriptor_pool, 1, &g_vk_ctx.pending_desc_sets[i]));
            g_vk_ctx.pending_desc_count = 0;
            g_vk_ctx.pending_desc_sets[g_vk_ctx.pending_desc_count++] = desc_set;
        }
    }
    return VG_LITE_SUCCESS;
}

vg_lite_error_t vg_lite_finish(void)
{
    /* Flush any deferred fullscreen clear that wasn't consumed by blit/draw */
    flush_pending_clear_global();
#if VGLITE_BLIT_PERF
    /* Always record CPU start before submit �?cheap, used if GPU timestamps fail */
    if (g_vk_ctx.blit_perf_count > 0)
        blit_perf_cpu_record_start();
#endif

    vg_lite_vulkan_end_render_pass();
    if (g_vk_ctx.current_fb_internal && g_vk_ctx.current_fb_internal->msaa_dirty)
        vg_lite_vulkan_resolve_msaa_to_target(g_vk_ctx.current_fb_internal);
    vg_lite_vulkan_submit_command(1);
    vg_lite_draw_cleanup_pending_buffers();

#if VGLITE_BLIT_PERF
    if (g_vk_ctx.blit_perf_count > 0) {
        uint64_t batch_ns = 0;

        if (!blit_perf_gpu_checked && g_vk_ctx.timestamp_query_pool) {
            /* First time: try reading one GPU timestamp to check support */
            vg_lite_vulkan_read_timestamp(0);
            blit_perf_gpu_checked = 1;
            if (g_vk_ctx.timestamp_query_failed) {
                blit_perf_use_cpu_timer = 1;
                fprintf(stderr, "[BLIT_PERF] GPU timestamps unavailable, falling back to CPU timer\n");
            }
        }

        if (blit_perf_use_cpu_timer || g_vk_ctx.timestamp_query_failed) {
            /* CPU timer: measure total wall-clock time for the batch */
            batch_ns = blit_perf_cpu_read_ns();
            g_vk_ctx.blit_perf_total_ns += batch_ns;
            printf("[BLIT_PERF] batch blits=%u  cpu_ns=%llu  avg_ns/blit=%.0f  total_ns=%llu\n",
                   g_vk_ctx.blit_perf_count,
                   (unsigned long long)batch_ns,
                   g_vk_ctx.blit_perf_count ? (double)batch_ns / g_vk_ctx.blit_perf_count : 0.0,
                   (unsigned long long)g_vk_ctx.blit_perf_total_ns);
        } else if (g_vk_ctx.timestamp_query_pool) {
            /* GPU timer: read back timestamps */
            for (uint32_t i = 0; i < g_vk_ctx.blit_perf_count; i++) {
                uint32_t s0 = i * 2, s1 = i * 2 + 1;
                uint64_t t0 = vg_lite_vulkan_read_timestamp(s0);
                uint64_t t1 = vg_lite_vulkan_read_timestamp(s1);
                if (t1 > t0)
                    batch_ns += (t1 - t0);
            }
            g_vk_ctx.blit_perf_total_ns += batch_ns;
            printf("[BLIT_PERF] batch blits=%u  gpu_ns=%llu  avg_ns/blit=%.0f  total_ns=%llu\n",
                   g_vk_ctx.blit_perf_count,
                   (unsigned long long)batch_ns,
                   g_vk_ctx.blit_perf_count ? (double)batch_ns / g_vk_ctx.blit_perf_count : 0.0,
                   (unsigned long long)g_vk_ctx.blit_perf_total_ns);
        }

        g_vk_ctx.blit_perf_count = 0;
        g_vk_ctx.timestamp_slot_counter = 0;
    }
#endif
    return VG_LITE_SUCCESS;
}

vg_lite_error_t vg_lite_flush(void)
{
    vg_lite_vulkan_end_render_pass();
    if (g_vk_ctx.current_fb_internal && g_vk_ctx.current_fb_internal->msaa_dirty)
        vg_lite_vulkan_resolve_msaa_to_target(g_vk_ctx.current_fb_internal);
    vg_lite_vulkan_submit_command(0);
    return VG_LITE_SUCCESS;
}

vg_lite_error_t vg_lite_identity(vg_lite_matrix_t *matrix)
{
    if (!matrix) return VG_LITE_INVALID_ARGUMENT;
    memset(matrix, 0, sizeof(*matrix));
    matrix->m[0][0] = 1.0f;
    matrix->m[1][1] = 1.0f;
    matrix->m[2][2] = 1.0f;
    matrix->scaleX = 1.0f;
    matrix->scaleY = 1.0f;
    matrix->angle = 0.0f;
    return VG_LITE_SUCCESS;
}

vg_lite_error_t vg_lite_translate(vg_lite_float_t x, vg_lite_float_t y, vg_lite_matrix_t *matrix)
{
    if (!matrix) return VG_LITE_INVALID_ARGUMENT;
    vg_lite_matrix_t t;
    vg_lite_identity(&t);
    t.m[0][2] = x;
    t.m[1][2] = y;
    vg_lite_matrix_t result = {0};
    mat3_multiply(matrix->m, t.m, result.m);
    *matrix = result;
    return VG_LITE_SUCCESS;
}

vg_lite_error_t vg_lite_scale(vg_lite_float_t sx, vg_lite_float_t sy, vg_lite_matrix_t *matrix)
{
    if (!matrix) return VG_LITE_INVALID_ARGUMENT;
    vg_lite_matrix_t t;
    vg_lite_identity(&t);
    t.m[0][0] = sx;
    t.m[1][1] = sy;
    vg_lite_matrix_t result = {0};
    mat3_multiply(matrix->m, t.m, result.m);
    *matrix = result;
    matrix->scaleX = sx;
    matrix->scaleY = sy;
    return VG_LITE_SUCCESS;
}

vg_lite_error_t vg_lite_rotate(vg_lite_float_t degrees, vg_lite_matrix_t *matrix)
{
    if (!matrix) return VG_LITE_INVALID_ARGUMENT;
    float rad = degrees * (float)M_PI / 180.0f;
    float c = cosf(rad), s = sinf(rad);
    vg_lite_matrix_t t;
    vg_lite_identity(&t);
    t.m[0][0] = c;  t.m[0][1] = -s;
    t.m[1][0] = s;  t.m[1][1] = c;
    vg_lite_matrix_t result = {0};
    mat3_multiply(matrix->m, t.m, result.m);
    *matrix = result;
    matrix->angle = degrees;
    return VG_LITE_SUCCESS;
}

/* Stub APIs - return NOT_SUPPORT */
vg_lite_error_t vg_lite_blit_rect(vg_lite_buffer_t *t, vg_lite_buffer_t *s, vg_lite_rectangle_t *r,
    vg_lite_matrix_t *m, vg_lite_blend_t b, vg_lite_color_t c, vg_lite_filter_t f)
{ (void)t;(void)s;(void)r;(void)m;(void)b;(void)c;(void)f; return VG_LITE_NOT_SUPPORT; }

vg_lite_error_t vg_lite_blit2(vg_lite_buffer_t *t, vg_lite_buffer_t *s0, vg_lite_buffer_t *s1,
    vg_lite_matrix_t *m0, vg_lite_matrix_t *m1, vg_lite_blend_t b, vg_lite_filter_t f)
{ (void)t;(void)s0;(void)s1;(void)m0;(void)m1;(void)b;(void)f; return VG_LITE_NOT_SUPPORT; }

/* Forward declaration — full implementation now in vg_lite_draw.c */
extern vg_lite_error_t vg_lite_draw_impl(vg_lite_buffer_t *target, vg_lite_path_t *path,
                                         vg_lite_fill_t fill_rule, vg_lite_matrix_t *matrix,
                                         vg_lite_blend_t blend, vg_lite_color_t color);

vg_lite_error_t vg_lite_draw(vg_lite_buffer_t *t, vg_lite_path_t *p, vg_lite_fill_t fl,
    vg_lite_matrix_t *m, vg_lite_blend_t b, vg_lite_color_t c)
{
    vg_lite_error_t error = VG_LITE_SUCCESS;

    if (!t || !p)
        return VG_LITE_INVALID_ARGUMENT;

    /* Dispatch by path_type.
     * Bitmask semantics (vg_lite_path_type_t): bit0=stroke, bit1=fill.
     *   VG_LITE_DRAW_ZERO             = 0  → fill only (matches official: ZERO is treated as FILL_PATH)
     *   VG_LITE_DRAW_FILL_PATH        = 2  → fill only
     *   VG_LITE_DRAW_STROKE_PATH      = 1  → stroke only
     *   VG_LITE_DRAW_FILL_STROKE_PATH = 3  → fill then stroke (official order: fill-first)
     * NOTE: Official gpu-vglite treats ZERO identically to FILL_PATH at all 12 dispatch
     * sites (gpu-vglite/VGLite/vg_lite_path.c L1044/1458/2623/2923/3018/etc.). The name
     * "ZERO" refers to bit0(stroke)=0, NOT "render nothing". Do NOT early-return on ZERO.
     *
     * ORDER: Official does FILL loop first (vg_lite_path.c L1044), then STROKE loop (L1065).
     * We match this: for FILL_STROKE_PATH, call fill draw_impl first, then stroke.
     */
    int has_fill   = (p->path_type == VG_LITE_DRAW_ZERO ||
                      p->path_type == VG_LITE_DRAW_FILL_PATH ||
                      p->path_type == VG_LITE_DRAW_FILL_STROKE_PATH);
    int has_stroke = (p->path_type == VG_LITE_DRAW_STROKE_PATH ||
                      p->path_type == VG_LITE_DRAW_FILL_STROKE_PATH);

    /* ---- FILL pass (first, matches official order) ---- */
    if (has_fill) {
        error = vg_lite_draw_impl(t, p, fl, m, b, c);
        if (error != VG_LITE_SUCCESS)
            return error;
    }

    /* ---- STROKE pass (second) ---- */
    if (has_stroke) {
        if (p->stroke_path && p->stroke_size > 0) {
            vg_lite_path_t stroke_tmp;
            memset(&stroke_tmp, 0, sizeof(stroke_tmp));
            stroke_tmp.format      = VG_LITE_FP32;
            stroke_tmp.quality     = p->quality;
            stroke_tmp.path_length = p->stroke_size;
            stroke_tmp.path        = p->stroke_path;
            stroke_tmp.path_changed = 1;

            /* Expand stroke bbox by 1.5*(line_width + miter_limit_if_miter).
             * Official formula: gpu-vglite/VGLite/vg_lite_path.c L973-982.
             * Without this, the Vulkan cover quad (built from bbox) clips stroke
             * edges that extend beyond the original path outline. */
            if (p->stroke) {
                float add_w = p->stroke->line_width;
                if (p->stroke->join_style == VG_LITE_JOIN_MITER)
                    add_w += p->stroke->miter_limit;
                add_w = 1.5f * add_w;
                stroke_tmp.bounding_box[0] = p->bounding_box[0] - add_w;
                stroke_tmp.bounding_box[1] = p->bounding_box[1] - add_w;
                stroke_tmp.bounding_box[2] = p->bounding_box[2] + add_w;
                stroke_tmp.bounding_box[3] = p->bounding_box[3] + add_w;
            } else {
                stroke_tmp.bounding_box[0] = p->bounding_box[0];
                stroke_tmp.bounding_box[1] = p->bounding_box[1];
                stroke_tmp.bounding_box[2] = p->bounding_box[2];
                stroke_tmp.bounding_box[3] = p->bounding_box[3];
            }

            error = vg_lite_draw_impl(t, &stroke_tmp, fl, m, b, p->stroke_color);
            if (error != VG_LITE_SUCCESS)
                return error;
        } else {
            fprintf(stderr, "[DRAW] WARNING: STROKE requested but stroke_path is NULL/empty "
                    "(did you call vg_lite_update_stroke?)\n");
        }
    }

    return error;
}

vg_lite_error_t vg_lite_set_color_key(vg_lite_color_key4_t ck) { (void)ck; return VG_LITE_NOT_SUPPORT; }

/* vg_lite_clear_path is now implemented in vg_lite_path.c (full stroke cleanup). */

vg_lite_error_t vg_lite_init_path(vg_lite_path_t *path,
                                  vg_lite_format_t format,
                                  vg_lite_quality_t quality,
                                  vg_lite_uint32_t length,
                                  vg_lite_pointer data,
                                  vg_lite_float_t min_x,
                                  vg_lite_float_t min_y,
                                  vg_lite_float_t max_x,
                                  vg_lite_float_t max_y)
{
    if (path == NULL)
        return VG_LITE_INVALID_ARGUMENT;

    memset(path, 0, sizeof(vg_lite_path_t));
    path->bounding_box[0] = min_x;
    path->bounding_box[1] = min_y;
    path->bounding_box[2] = max_x;
    path->bounding_box[3] = max_y;
    path->quality     = quality;
    path->format      = format;
    path->path_length = length;
    path->path        = data;
    path->path_changed = 1;

    return VG_LITE_SUCCESS;
}
vg_lite_error_t vg_lite_enable_dither(void) { return VG_LITE_NOT_SUPPORT; }
vg_lite_error_t vg_lite_disable_dither(void) { return VG_LITE_NOT_SUPPORT; }
vg_lite_error_t vg_lite_source_global_alpha(vg_lite_global_alpha_t m, vg_lite_uint8_t v) { (void)m;(void)v; return VG_LITE_NOT_SUPPORT; }
vg_lite_error_t vg_lite_dest_global_alpha(vg_lite_global_alpha_t m, vg_lite_uint8_t v) { (void)m;(void)v; return VG_LITE_NOT_SUPPORT; }
vg_lite_error_t vg_lite_set_CLUT(vg_lite_uint32_t c, vg_lite_uint32_t *cl)
{
    extern vk_context_t g_vk_ctx;
    
    if (c != 256) return VG_LITE_INVALID_ARGUMENT;
    if (!g_vk_ctx.clut_mapped) return VG_LITE_NO_CONTEXT;
    if (!cl) return VG_LITE_INVALID_ARGUMENT;
    
    uint32_t *dst = (uint32_t *)g_vk_ctx.clut_mapped;
    memcpy(dst, cl, 256 * 4);
    
    return VG_LITE_SUCCESS;
}
vg_lite_error_t vg_lite_gaussian_filter(vg_lite_float_t w0, vg_lite_float_t w1, vg_lite_float_t w2) { (void)w0;(void)w1;(void)w2; return VG_LITE_NOT_SUPPORT; }
/* vg_lite_upload_buffer implemented in vg_lite_upload.c (compute shader path). */
vg_lite_error_t vg_lite_map(vg_lite_buffer_t *b, vg_lite_map_flag_t f, int32_t fd) { (void)b;(void)f;(void)fd; return VG_LITE_NOT_SUPPORT; }
vg_lite_error_t vg_lite_unmap(vg_lite_buffer_t *b) { (void)b; return VG_LITE_NOT_SUPPORT; }
vg_lite_error_t vg_lite_flush_mapped_buffer(vg_lite_buffer_t *b) { (void)b; return VG_LITE_NOT_SUPPORT; }
vg_lite_error_t vg_lite_dump_png(const char *fn, vg_lite_buffer_t *b) { (void)fn;(void)b; return VG_LITE_NOT_SUPPORT; }
vg_lite_error_t vg_lite_wrap_user_memory(vg_lite_buffer_t *b, vg_lite_uint8_t *m, vg_lite_uint32_t s, vg_lite_uint32_t w, vg_lite_uint32_t h, vg_lite_buffer_format_t f) { (void)b;(void)m;(void)s;(void)w;(void)h;(void)f; return VG_LITE_NOT_SUPPORT; }

/* --- Blit OBB optimization and GPU timestamp public API --- */

vg_lite_error_t vg_lite_set_blit_obb_mode(vg_lite_uint32_t mode) {
    g_vk_ctx.use_obb_blit = (mode != 0) ? 1 : 0;
    return VG_LITE_SUCCESS;
}

vg_lite_uint32_t vg_lite_get_blit_obb_mode(void) {
    return g_vk_ctx.use_obb_blit;
}

/* --- Runtime feature switches (former compile-time axes) --- */

/* Default target-buffer tiling flag (former VGLITE_TARGET_OPTIMAL macro).
 * Read by tests via vg_lite_get_target_tiling() when they allocate a buffer
 * with "the tiling under test". Only affects future allocations that ask
 * for the default tiling; buffers with an explicit .tiled value are not
 * touched. Initial value from the VGLITE_TARGET_OPTIMAL=0|1 env var. */
static int g_target_optimal = 0;

vg_lite_error_t vg_lite_set_target_tiling(vg_lite_uint32_t optimal) {
    g_target_optimal = (optimal != 0) ? 1 : 0;
    return VG_LITE_SUCCESS;
}

vg_lite_uint32_t vg_lite_get_target_tiling(void) {
    return g_target_optimal ? (vg_lite_uint32_t)VG_LITE_TILED
                            : (vg_lite_uint32_t)VG_LITE_LINEAR;
}

vg_lite_error_t vg_lite_set_blit_msaa(vg_lite_uint32_t enable) {
    vg_lite_vulkan_set_blit_msaa((int)(enable != 0));
    return VG_LITE_SUCCESS;
}

vg_lite_uint32_t vg_lite_get_blit_msaa(void) {
    return (vg_lite_uint32_t)g_blit_msaa;
}

#if VGLITE_BLIT_PERF
vg_lite_uint32_t vg_lite_write_timestamp(vg_lite_uint32_t stage) {
    /* Ensure command buffer is recording before writing timestamp.
     * With delayed clear, the cmd buffer may not be started yet. */
    vg_lite_vulkan_begin_command();
    /* Map vg_lite_uint32_t to VkPipelineStageFlagBits */
    vg_lite_vulkan_write_timestamp((VkPipelineStageFlagBits)stage);
    return g_vk_ctx.timestamp_slot_counter - 1;
}

vg_lite_uint64_t vg_lite_read_timestamp(vg_lite_uint32_t slot) {
    return vg_lite_vulkan_read_timestamp(slot);
}

double vg_lite_get_elapsed_ns(vg_lite_uint32_t start_slot, vg_lite_uint32_t end_slot) {
    return vg_lite_vulkan_get_elapsed_ns(start_slot, end_slot);
}
#endif
