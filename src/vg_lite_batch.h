#ifndef VG_LITE_BATCH_H
#define VG_LITE_BATCH_H

/*
 * vg_lite_batch.h — deferred command-emission op queue.
 *
 * All blit/draw API entry points capture their fully-resolved CPU-side
 * state (push-constant bytes, VBO/IBO handles, descriptor image data,
 * scissor snapshot, pending-clear consumption) into an op record at CALL
 * time and defer every Vulkan renderpass/draw/descriptor command to
 * flush time. CPU work (tessellation, matrices, uploads, geometry dumps)
 * stays eager.
 *
 * Flush-time synthesis (vg_lite_batch_flush) walks the queue in API
 * order, splits it into SEGMENTS of consecutive ops on the same render
 * target, and per segment picks the rasterization mode:
 *   - segment contains ANY draw op  -> 4x MSRTSS render pass
 *     (set_render_target_ex; blits bind the mode-2 native-MSAA blit
 *     pipelines, draws bind the normal draw pipelines; one subpass,
 *     ops emitted in submission order)
 *   - blit-only segment             -> 1x no-MSAA render pass
 *     (set_render_target_no_msaa; mode-1 blit pipelines)
 * Seed/resolve/pending-clear bookkeeping between segments reuses the
 * per-buffer msaa_dirty / msaa_needs_seed flags (see the emission code
 * in vg_lite_batch.c for the exact conditions).
 *
 * Flush points that drain the queue: vg_lite_finish / vg_lite_flush,
 * buffer read/download paths, vg_lite_free, upload paths that overwrite
 * a queued op's source, and the MSAA sample-count switch.
 */

#include "vg_lite_vulkan.h"

#define VG_LITE_BATCH_MAX_OPS 1024
/* Scissor snapshot capacity — mirrors the live-state cap. */
#ifndef VG_LITE_BATCH_MAX_SCISSOR_RECTS
#define VG_LITE_BATCH_MAX_SCISSOR_RECTS MAX_SCISSOR_RECTS
#endif

typedef enum {
    VG_LITE_OP_BLIT = 0,
    VG_LITE_OP_DRAW,
    VG_LITE_OP_DRAW_PATTERN,
    VG_LITE_OP_DRAW_RADIAL,
    VG_LITE_OP_DRAW_GRAD
} vg_lite_op_type_t;

typedef struct {
    vg_lite_op_type_t type;

    /* Render target (captured at call time; target->handle stays alive
     * until the queue drains — every free path drains first). */
    vg_lite_buffer_t *target;
    buffer_internal_t *target_int;

    /* Source image read by this op (blit source / pattern / radial /
     * grad image) — used for msaa_dirty resolve + host-write barrier
     * bookkeeping at segment start. NULL for plain vg_lite_draw. */
    buffer_internal_t *src_int;

    /* Pending-clear consumption captured at call time (semantics = the
     * clear applies immediately before this op, in API order). */
    int clear_consumer;          /* 1 = this op consumes a pending clear */
    int clear_fullscreen;        /* 1 = fullscreen (loadOp=CLEAR candidate) */
    uint32_t clear_color;
    int32_t clear_x, clear_y;    /* clamped rect (partial) */
    int32_t clear_w, clear_h;

    /* Scissor state snapshot (replayed via vkCmdSetScissor at emission). */
    VkRect2D scissor[VG_LITE_BATCH_MAX_SCISSOR_RECTS];
    int scissor_count;
    int scissor_enabled;

    /* ---- BLIT payload (pipeline KEY; rasterization mode resolved at
     * synthesis time from the segment's has_draw flag) ---- */
    VkFormat fmt;
    int blend_group;
    int obb;                     /* 1 = OBB quad pipeline (use_obb_blit at call) */
    VkSampler blit_sampler;
    VkImageView blit_view;
    uint8_t blit_pc[80];         /* final push-constant bytes */

    /* ---- DRAW payload (shared by the 4 draw variants) ---- */
    VkBuffer vbo;                /* path geometry (queue owns until emitted) */
    VkDeviceMemory vbo_mem;
    VkBuffer ibo;
    VkDeviceMemory ibo_mem;
    uint32_t index_count;
    VkBuffer cover_vbo;          /* per-draw cover quad VBO */
    VkDeviceMemory cover_vbo_mem;
    VkBuffer cover_ibo;          /* shared cover IBO of the variant */
    VkPipeline stencil_pipeline;   /* shared stencil layer variant (fill rule) */
    VkPipeline cover_pipeline;
    VkPipelineLayout pipeline_layout;     /* family COVER layout (desc set + family PC) */
    VkDescriptorSetLayout desc_layout;   /* NULL = no descriptor set (plain draw) */
    VkSampler draw_sampler;
    VkImageView draw_view;
    VkShaderStageFlags pc_stages;         /* family cover PC stages */
    uint8_t stencil_pc[128];              /* 48B path_matrix, shared stencil convention */
    uint32_t stencil_pc_size;             /* 48 */
    uint8_t cover_pc[128];                /* family cover push constant blob */
    uint32_t cover_pc_size;
} vg_lite_batch_op_t;

/* Capture the per-op common state (target, pending-clear consumption,
 * scissor snapshot). Called by the enqueue sites BEFORE filling the
 * type-specific payload. */
void vg_lite_batch_capture_common(vg_lite_batch_op_t *op, vg_lite_buffer_t *target,
                                   buffer_internal_t *src_int);

/* Copy the op into the queue. Forces a flush first when the queue is at
 * capacity (synthesis is order-preserving, so this only changes batch
 * boundaries — semantically allowed). */
void vg_lite_batch_enqueue(vg_lite_batch_op_t *op);

/* Synthesize + emit all queued ops. Order-preserving; leaves the last
 * segment's render pass open (same contract as the old immediate path,
 * where blit/draw left the RP open for reuse). */
void vg_lite_batch_flush(void);

/* 1 = the queue holds unemitted ops. */
int vg_lite_batch_pending(void);

/* Drain the queue when the buffer is referenced by any queued op (as
 * target or source). Used by upload/write paths that would overwrite
 * content a queued op still has to read or write. */
void vg_lite_batch_drain_if_referenced(vg_lite_buffer_t *buffer);

#endif /* VG_LITE_BATCH_H */
