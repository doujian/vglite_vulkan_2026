#ifndef VG_LITE_VULKAN_H
#define VG_LITE_VULKAN_H

#include "volk.h"
#include "vg_lite.h"
#include "vg_lite_config.h"
#include <stdio.h>

#define VK_CHECK(call) do { \
    VkResult _r = (call); \
    if (_r != VK_SUCCESS) { \
        fprintf(stderr, "Vulkan error %d at %s:%d: %s\n", _r, __FILE__, __LINE__, #call); \
    } \
} while (0)

#define BG_SHADER     0
#define BG_SRC_OVER   1
#define BG_DST_OVER   2
#define BG_ADDITIVE   3
#define BG_SUBTRACT   4
#define BG_NONE       5
#define BG_NORMAL_LVGL 6
#define BG_SRC_IN     7   /* S*Da:                  DST_ALPHA / ZERO          */
#define BG_DST_IN     8   /* D*Sa:                  ZERO / SRC_ALPHA          */
#define BG_SCREEN     9   /* S + D - S*D = S + D*(1-S): ONE / ONE_MINUS_SRC_COLOR */
#define BG_ADDITIVE_LVGL 10 /* (S+D)*Sa + D*(1-Sa) = S*Sa + D: SRC_ALPHA / ONE */
#define BG_COUNT      11
void vg_lite_vulkan_get_blend_state(int blend_group, VkPipelineColorBlendAttachmentState *cba);
void vg_lite_color_to_vk_clear(vg_lite_buffer_format_t format, vg_lite_color_t color, VkClearValue *out);

typedef struct {
    VkImage image;
    VkImageView view;        /* identity swizzle - for framebuffer attachment */
    VkImageView swizzle_view; /* L8/A8 swizzle - for texture sampling */
    VkImageView a_to_r_view;  /* A->R swizzle for A8 target blit (hardware writes src.a to R8) */
    VkDeviceMemory memory;
    VkRenderPass render_pass;
    VkSampler sampler;
    void *mapped_base;       /* host mapped memory pointer for vkUnmapMemory */
    /* MSAA attachments (MSRTSS: depth is 1x-flagged, resolve scratch is the
     * 1x color attachment in scratch mode) */
    VkImage msaa_depth_image;
    VkImageView msaa_depth_view;
    VkDeviceMemory msaa_depth_memory;
    VkImage resolve_image;
    VkImageView resolve_view;
    VkDeviceMemory resolve_memory;
    int msaa_needs_seed;  /* Set when no-MSAA RP wrote to target; draw must seed MSAA before use */
    int is_optimal;       /* 1 = OPTIMAL tiling + DEVICE_LOCAL, CPU access via staging */
    int msrtss_direct;    /* 1 = OPTIMAL image created with the MSRTSS flag; when MSRTSS
                           * is enabled the target itself is the RP color attachment
                           * (no resolve scratch, no seed/resolve copies). Probe-gated. */
    int rp_mode;          /* mode stamp of cached render_pass: 0=legacy 1=msrtss scratch 2=msrtss direct */
    int clear_rp_mode;    /* mode stamp of cached clear_render_pass (same encoding) */
    int has_storage;      /* 1 = image created with STORAGE usage (compute-shader upload);
                           * 0 + is_optimal = upload via staging + CopyBufferToImage */
    void *cpu_cache;      /* cached CPU copy for OPTIMAL buffers (read-pixel support) */
    uint32_t width;
    uint32_t height;
    int msaa_dirty;
    /* Delayed clear state: fullscreen clear deferred to next RP loadOp=CLEAR.
     * Under MSRTSS a partial clear is deferred too — applied as
     * vkCmdClearAttachments inside the next RP (1x attachment, so the
     * llvmpipe 4x B5G6R5 clear bug cannot trigger). */
    int has_pending_clear;
    uint32_t pending_clear_color;
    int pending_clear_is_fullscreen;   /* 1 = consumable as loadOp=CLEAR */
    int32_t pending_clear_x, pending_clear_y;      /* clamped rect (partial) */
    int32_t pending_clear_w, pending_clear_h;
    VkRenderPass clear_render_pass;  /* lazily-created MSAA RP with loadOp=CLEAR */
    /* VG_LITE_A4 only: CPU side stays packed 4bpp (buffer->memory points at
     * a4_shadow), GPU side is an R8 image with expanded 1 byte/pixel.
     * a4_mapped = host-mapped GPU pixels (LINEAR only, includes layout offset). */
uint8_t *a4_shadow;
uint8_t *a4_mapped;
uint32_t gpu_pitch;              /* expanded row pitch on the GPU side */
int a4_gpu_dirty;                /* GPU rendered into expanded image; shadow needs repack on read */
/* VG_LITE_ARGB8888: CPU keeps the VGLite [A,R,G,B] byte layout in
 * argb_shadow; the GPU image is R8G8B8A8_UNORM holding native [R,G,B,A]
 * bytes (no sampling swizzle needed — the identity view reads correctly).
 * argb_mapped = host-mapped GPU pixels (LINEAR only, includes layout
 * offset; row pitch shared with gpu_pitch). */
uint8_t *argb_shadow;
uint8_t *argb_mapped;
int argb_gpu_dirty;
} buffer_internal_t;

/* Expand+upload the packed A4 shadow to the GPU R8 image. Call before any
 * GPU use of an A4 buffer (blit/draw source, after CPU writes). */
vg_lite_error_t vg_lite_a4_sync_to_gpu(vg_lite_buffer_t *buffer);

/* Rotate+upload the [A,R,G,B] shadow to the GPU native [R,G,B,A] image.
 * Call before any GPU use of a VG_LITE_ARGB8888 buffer. */
vg_lite_error_t vg_lite_argb_sync_to_gpu(vg_lite_buffer_t *buffer);

typedef struct {
    VkPipeline pipeline;
    VkFormat format;
    int blend_group;
    int mode;  /* 0 = blit.frag shader-blend MSAA; 1 = native no-MSAA; 2 = native + MSAA hardware-blend */
} pipeline_cache_entry_t;

typedef struct {
    VkInstance instance;
    VkPhysicalDevice physical_device;
    VkDevice device;
    VkQueue queue;
    uint32_t queue_family_index;

    VkCommandPool command_pool;
    VkDescriptorPool descriptor_pool;
    VkFence fence;

    VkFramebuffer current_fb;
    VkRenderPass render_pass;
    VkImageView current_fb_view;
    VkImage current_fb_image;
    VkImage current_resolve_image;
    uint32_t current_fb_width;
    uint32_t current_fb_height;
    int current_fb_is_no_msaa;
    buffer_internal_t *current_fb_internal;

    VkFramebuffer pending_fb[MAX_PENDING_FB];
    int pending_fb_count;
    VkRenderPass pending_rp[MAX_PENDING_FB];
    int pending_rp_count;
    VkDescriptorSet pending_desc_sets[MAX_PENDING_DESC];
    int pending_desc_count;

    VkCommandBuffer cmd_buf;
    int cmd_buf_recording;
    int cmd_buf_submitted;
    VkCommandBuffer init_cmd_buf; /* separate cmd buf for init/layout barriers */

    pipeline_cache_entry_t pipeline_cache[MAX_PIPELINE_CACHE];
    int pipeline_cache_count;

    VkPipelineLayout blit_pipeline_layout;
    VkDescriptorSetLayout blit_descriptor_layout;
    VkShaderModule vert_shader;
    VkShaderModule frag_shader;
    /* Native blend pipeline (1-binding: sampler, push constants for params) */
    VkPipelineLayout native_pipeline_layout;
    VkDescriptorSetLayout native_descriptor_layout;
    VkShaderModule native_frag_shader;       /* OBB path: no discard */
    VkShaderModule native_fs_frag_shader;    /* Fullscreen path: with discard */
    /* SSBO for blit shader parameters */
    VkBuffer blit_ssbo_buffer;
    VkDeviceMemory blit_ssbo_memory;
    void *blit_ssbo_mapped;

    /* Pattern pipeline for vg_lite_draw_pattern (cover pass only - the
     * stencil pass is the shared stencil layer below) */
    VkPipelineLayout pattern_pipeline_layout;
    VkDescriptorSetLayout pattern_descriptor_layout;
    VkShaderModule pattern_vert_shader;
    VkShaderModule pattern_frag_shader;
    VkBuffer pattern_cover_vbo;
    VkDeviceMemory pattern_cover_vbo_mem;
    VkBuffer pattern_cover_ibo;
    VkDeviceMemory pattern_cover_ibo_mem;
    pipeline_cache_entry_t pattern_pipeline_cache[MAX_PIPELINE_CACHE];
    int pattern_pipeline_cache_count;

    /* Radial gradient pipeline (cover pass only; stencil pass = shared
     * stencil layer below). Shaders compute g = gLin + sqrt(gRad)
     * per pixel and sample a 1D ramp LUT. See FIXES.md #26. */
    VkPipelineLayout    radial_pipeline_layout;
    VkDescriptorSetLayout radial_descriptor_layout;
    VkShaderModule      radial_vert_shader;
    VkShaderModule      radial_frag_shader;
    VkBuffer            radial_cover_vbo;
    VkDeviceMemory      radial_cover_vbo_mem;
    VkBuffer            radial_cover_ibo;
    VkDeviceMemory      radial_cover_ibo_mem;
    pipeline_cache_entry_t radial_pipeline_cache[MAX_PIPELINE_CACHE];
    int                 radial_pipeline_cache_count;

    /* Compute pipeline for vg_lite_upload_buffer tiled path
     * (unified formatless-integer imageStore shader: 32/16/8bpp) */
    VkPipelineLayout    upload_tiled_pipeline_layout;
    VkDescriptorSetLayout upload_tiled_descriptor_layout;
    VkPipeline          upload_tiled_pipeline;
    int                 storage_image_wo_format; /* shaderStorageImageWriteWithoutFormat */

    VkDebugUtilsMessengerEXT debug_messenger;
    
    VkBuffer clut_buffer;
    VkDeviceMemory clut_memory;
    void *clut_mapped;

    VkPipelineLayout grad_pipeline_layout;
    VkDescriptorSetLayout grad_descriptor_layout;
    VkShaderModule grad_vert_shader;
    VkShaderModule grad_frag_shader;
    VkPipeline grad_cover_pipeline;
    VkBuffer grad_cover_vbo;
    VkDeviceMemory grad_cover_vbo_mem;
    VkBuffer grad_cover_ibo;
    VkDeviceMemory grad_cover_ibo_mem;
    pipeline_cache_entry_t grad_pipeline_cache[MAX_PIPELINE_CACHE];
    int grad_pipeline_cache_count;

    /* Scissor state */
    VkRect2D scissor_rects[MAX_SCISSOR_RECTS];
    int scissor_count;
    int scissor_enabled;

    /* Shared stencil layer - ONE stencil pipeline pair for ALL draw
     * families (plain fill, pattern, linear/radial gradient). The
     * stencil pass consumes only path geometry, never paint, so the
     * layout has 0 descriptor sets and a single 48B push constant
     * (mat3 path_matrix, VERTEX stage, std140 column packing, no
     * in-shader transpose - same convention as pattern.vert).
     *   stencil_pipeline_even: EVEN_ODD - passOp INVERT, masks 0x01
     *   stencil_pipeline_nz:   NON_ZERO - front INCREMENT_AND_WRAP /
     *                          back DECREMENT_AND_WRAP, writeMask 0xFF
     * cullMode NONE + one frontFace (CLOCKWISE, matching pattern):
     * even-odd is winding-agnostic (INVERT parity), non-zero is
     * sign-agnostic (cover tests != 0).
     * Created lazily by vg_lite_vulkan_init_stencil_pipeline(),
     * destroyed (and rebuilt on next use) by
     * vg_lite_vulkan_destroy_pipelines() on close / MSAA switch. */
    VkPipelineLayout stencil_pipeline_layout;
    VkShaderModule stencil_vert_shader;
    VkShaderModule stencil_frag_shader;
    VkPipeline stencil_pipeline_even;
    VkPipeline stencil_pipeline_nz;

/* OBB blit optimization (blit.vert is the single OBB-quad vertex shader
 * shared by both the OBB and fullscreen pipeline families) */
uint8_t use_obb_blit;                /* 0 = fullscreen quad, 1 = tight OBB quad */
pipeline_cache_entry_t blit_obb_pipeline_cache[MAX_PIPELINE_CACHE];
int blit_obb_pipeline_cache_count;

/* VK_EXT_multisampled_render_to_single_sampled (MSRTSS) is the only MSAA
 * mechanism: init fails on devices without it. supported=1: device exposes
 * the extension AND it was enabled at device creation. */
int msrtss_supported;

#if VGLITE_BLIT_PERF
    /* GPU timestamp query pool */
    VkQueryPool timestamp_query_pool;
    float timestamp_period;             /* nanoseconds per timestamp tick */
    uint32_t timestamp_slot_counter;
    int timestamp_query_failed;         /* set when vkGetQueryPoolResults fails */

    /* Blit perf statistics (accumulated across blits within a batch) */
    uint32_t blit_perf_count;           /* number of timed blits in current batch */
    uint64_t blit_perf_total_ns;        /* sum of elapsed ns across all timed blits */
#endif
} vk_context_t;

/* Helper: set scissor at draw time — uses user scissor if enabled, else full framebuffer */
void vg_lite_vulkan_apply_scissor(uint32_t fb_width, uint32_t fb_height);

extern vk_context_t g_vk_ctx;

/* Runtime-configurable MSAA sample count for all MSAA render passes,
 * attachments and graphics pipelines (2x or 4x; 1x = MSAA disabled via
 * the no-msaa code paths). Defaults to 4x. Switch at runtime through
 * vg_lite_vulkan_set_msaa_samples() — it flushes pending work and
 * invalidates every cached render pass, MSAA attachment and pipeline so
 * they are lazily rebuilt with the new sample count. */
extern VkSampleCountFlagBits g_msaa_samples;
void vg_lite_vulkan_set_msaa_samples(int samples);

/* MSRTSS (multisampled render to single sampled) control. */
int vg_lite_vulkan_msrtss_enabled(void);        /* 1 = active MSRTSS path */

/* Live-buffer registry so a sample-count switch can invalidate the
 * per-buffer cached MSAA attachments/render passes of all buffers. */
void vg_lite_vulkan_register_buffer(buffer_internal_t *internal);
void vg_lite_vulkan_unregister_buffer(buffer_internal_t *internal);

int32_t find_memory_type(uint32_t type_filter, VkMemoryPropertyFlags props);

vg_lite_error_t vg_lite_vulkan_init(void);
vg_lite_error_t vg_lite_vulkan_destroy(void);

vg_lite_error_t vg_lite_vulkan_set_render_target(vg_lite_buffer_t *target);
vg_lite_error_t vg_lite_vulkan_set_render_target_ex(vg_lite_buffer_t *target, const VkClearValue *clear_value);
VkRenderPass vg_lite_vulkan_create_render_pass_clear(VkFormat format);
vg_lite_error_t vg_lite_vulkan_end_render_pass(void);
/* End the currently-active render pass (if any), resolving the MSAA color
 * attachment to the OPTIMAL intermediate and copying it to the LINEAR target.
 * Called by clear/blit/draw/pattern/grad/free/finish before starting a new
 * render pass or submitting, to flush deferred rendering and make the target's
 * host-visible memory up-to-date. */
void vg_lite_vulkan_flush_render_pass(void);

vg_lite_error_t vg_lite_vulkan_begin_command(void);
vg_lite_error_t vg_lite_vulkan_submit_command(int wait);

int vg_lite_blend_to_group(vg_lite_blend_t blend);
VkPipeline vg_lite_vulkan_get_pipeline(VkFormat format, int blend_group);
VkPipeline vg_lite_vulkan_get_pipeline_no_msaa(VkFormat format, int blend_group);
VkPipeline vg_lite_vulkan_get_pipeline_native_msaa(VkFormat format, int blend_group);
VkPipeline vg_lite_vulkan_get_pipeline_obb_no_msaa(VkFormat format, int blend_group);
VkPipeline vg_lite_vulkan_get_pipeline_obb_native_msaa(VkFormat format, int blend_group);

/* GPU timestamp utilities */
#if VGLITE_BLIT_PERF
void vg_lite_vulkan_write_timestamp(VkPipelineStageFlagBits stage);
uint64_t vg_lite_vulkan_read_timestamp(uint32_t slot);
double vg_lite_vulkan_get_elapsed_ns(uint32_t start_slot, uint32_t end_slot);
#endif

vg_lite_error_t vg_lite_vulkan_seed_msaa(vg_lite_buffer_t *target, VkSampler sampler);
vg_lite_error_t vg_lite_vulkan_set_render_target_no_msaa(vg_lite_buffer_t *target);
vg_lite_error_t vg_lite_vulkan_set_render_target_no_msaa_ex(vg_lite_buffer_t *target, const VkClearValue *clear_value);
vg_lite_error_t vg_lite_vulkan_resolve_msaa_to_target(buffer_internal_t *internal);
VkPipeline vg_lite_vulkan_get_pattern_pipeline(VkFormat format, int blend_group);
void vg_lite_vulkan_init_pattern_pipeline(VkFormat format);
/* fill_rule: 0 = EVEN_ODD (bit0 masks), 1 = NON_ZERO (8-bit winding masks) */
VkPipeline vg_lite_vulkan_get_pattern_cover_pipeline(VkFormat format, int blend_group, int fill_rule);
void vg_lite_vulkan_init_radial_pipeline(VkFormat format);
VkPipeline vg_lite_vulkan_get_radial_cover_pipeline(VkFormat format, int blend_group);
void vg_lite_vulkan_destroy_pipelines(void);

void vg_lite_vulkan_init_grad_pipeline(VkFormat format);
VkPipeline vg_lite_vulkan_get_grad_cover_pipeline(VkFormat format, int blend_group);

/* Shared stencil layer (all draw families' stencil pass). Lazily builds
 * the even-odd / non-zero pipeline pair against a render pass for
 * `format`. fill_rule nonzero selects the INCR/DECR variant. */
void vg_lite_vulkan_init_stencil_pipeline(VkFormat format);
VkPipeline vg_lite_vulkan_get_stencil_pipeline(int nonzero);

VkRenderPass vg_lite_vulkan_create_render_pass(VkFormat format);

VkSampler get_or_create_sampler(vg_lite_filter_t filter);

#endif
