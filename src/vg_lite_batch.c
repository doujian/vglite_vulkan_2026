/*
 * vg_lite_batch.c — op queue storage + flush-time renderpass synthesis.
 *
 * See vg_lite_batch.h for the architecture overview. The emission code
 * here reproduces, per rasterization mode, the two historically
 * test-proven paths:
 *   - 4x MSRTSS segments: the former VGLITE_BLIT_MSAA=1 blit path
 *     (set_render_target_ex MSRTSS RP + mode-2 pipelines + seed
 *     conditions) merged with the current draw emission
 *     (stencil clear between draws, cover pass, per-variant
 *     descriptors).
 *   - 1x blit-only segments: the current unconditional no-MSAA blit
 *     path (set_render_target_no_msaa + pending-clear merge via
 *     vkCmdClearAttachments).
 */

#include "vg_lite_batch.h"
#include "vg_lite_format.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Legacy single-slot pending-clear pointer (vg_lite.c). */
extern vg_lite_buffer_t *g_pending_clear_buffer;
/* Pending VBO/IBO tracking (vg_lite_draw.c) — buffers are registered at
 * EMISSION time here (the queue owns them from creation until emitted;
 * vg_lite_finish destroys them after submit). */
extern void vg_lite_draw_track_pending_buffer(VkBuffer vbo, VkDeviceMemory vbo_mem,
                                              VkBuffer ibo, VkDeviceMemory ibo_mem);

static vg_lite_batch_op_t *s_ops = NULL;
static int s_op_count = 0;
static int s_op_cap = 0;

/* ------------------------------------------------------------------ */
/* Capture + enqueue                                                   */
/* ------------------------------------------------------------------ */

void vg_lite_batch_capture_common(vg_lite_batch_op_t *op, vg_lite_buffer_t *target,
                                   buffer_internal_t *src_int)
{
    memset(op, 0, sizeof(*op));
    op->target = target;
    op->target_int = (buffer_internal_t *)target->handle;
    op->src_int = src_int;

    /* Consume any pending (delayed) clear on the target AT CALL TIME so
     * the clear composes immediately before this op in API order — the
     * same consume point the old immediate paths used. A fullscreen
     * clear fully replaces content, so the clear-induced seed flag is
     * dropped (mirrors both old paths). */
    buffer_internal_t *internal = op->target_int;
    if (internal->has_pending_clear) {
        op->clear_consumer = 1;
        op->clear_fullscreen = internal->pending_clear_is_fullscreen;
        op->clear_color = internal->pending_clear_color;
        op->clear_x = internal->pending_clear_x;
        op->clear_y = internal->pending_clear_y;
        op->clear_w = internal->pending_clear_w;
        op->clear_h = internal->pending_clear_h;
        internal->has_pending_clear = 0;
        g_pending_clear_buffer = NULL;
        if (op->clear_fullscreen)
            internal->msaa_needs_seed = 0;
    }

    /* Scissor snapshot — replayed per op at emission. */
    op->scissor_count = g_vk_ctx.scissor_count;
    op->scissor_enabled = g_vk_ctx.scissor_enabled;
    if (op->scissor_count > VG_LITE_BATCH_MAX_SCISSOR_RECTS)
        op->scissor_count = VG_LITE_BATCH_MAX_SCISSOR_RECTS;
    memcpy(op->scissor, g_vk_ctx.scissor_rects,
           (size_t)op->scissor_count * sizeof(VkRect2D));
}

void vg_lite_batch_enqueue(vg_lite_batch_op_t *op)
{
    if (s_op_count >= VG_LITE_BATCH_MAX_OPS) {
        /* Queue pressure: synthesize what is queued first (order-
         * preserving, so this only moves a batch boundary). */
        vg_lite_batch_flush();
    }
    if (s_op_count >= s_op_cap) {
        int new_cap = s_op_cap ? s_op_cap * 2 : 64;
        vg_lite_batch_op_t *nl =
            (vg_lite_batch_op_t *)realloc(s_ops, (size_t)new_cap * sizeof(*nl));
        if (!nl) {
            fprintf(stderr, "[batch] op queue alloc failed (cap=%d)\n", s_op_cap);
            return;
        }
        s_ops = nl;
        s_op_cap = new_cap;
    }
    s_ops[s_op_count++] = *op;
}

int vg_lite_batch_pending(void)
{
    return s_op_count;
}

void vg_lite_batch_drain_if_referenced(vg_lite_buffer_t *buffer)
{
    if (s_op_count == 0 || !buffer || !buffer->handle) return;
    buffer_internal_t *internal = (buffer_internal_t *)buffer->handle;
    for (int i = 0; i < s_op_count; i++) {
        if (s_ops[i].target == buffer || s_ops[i].src_int == internal) {
            vg_lite_batch_flush();
            return;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Emission helpers                                                    */
/* ------------------------------------------------------------------ */

static void apply_scissor_snapshot(const vg_lite_batch_op_t *op)
{
    if (op->scissor_enabled && op->scissor_count > 0) {
        vkCmdSetScissor(g_vk_ctx.cmd_buf, 0, op->scissor_count, op->scissor);
    } else {
        VkRect2D full = {{0, 0},
                         {op->target->width, op->target->height}};
        vkCmdSetScissor(g_vk_ctx.cmd_buf, 0, 1, &full);
    }
}

static void set_full_viewport(const vg_lite_batch_op_t *op)
{
    VkViewport vp = {0, 0, (float)op->target->width, (float)op->target->height, 0, 1};
    vkCmdSetViewport(g_vk_ctx.cmd_buf, 0, 1, &vp);
}

/* Blit-style source barrier: CPU (host-mapped) writes -> fragment
 * shader reads, GENERAL -> GENERAL, outside any render pass. */
static void emit_source_barrier(buffer_internal_t *src_int)
{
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

/* vkCmdClearAttachments for an op's consumed pending clear (partial or
 * fullscreen; the fullscreen-as-loadOp=CLEAR case is handled at RP open
 * and skips this). Mirrors the in-RP clear both old paths used. */
static void emit_pending_clear_rect(const vg_lite_batch_op_t *op)
{
    VkClearAttachment ca = {0};
    ca.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    ca.colorAttachment = 0;
    vg_lite_color_to_vk_clear(op->target->format, op->clear_color, &ca.clearValue);
    VkClearRect cr = {0};
    if (op->clear_fullscreen) {
        cr.rect.extent.width = op->target->width;
        cr.rect.extent.height = op->target->height;
    } else {
        cr.rect.offset.x = op->clear_x;
        cr.rect.offset.y = op->clear_y;
        cr.rect.extent.width = op->clear_w;
        cr.rect.extent.height = op->clear_h;
    }
    cr.baseArrayLayer = 0;
    cr.layerCount = 1;
    vkCmdClearAttachments(g_vk_ctx.cmd_buf, 1, &ca, 1, &cr);
}

/* Stencil reset between draws inside one segment — the RP's stencil
 * loadOp=CLEAR covers the first draw; every later draw needs an
 * explicit clear (the old per-draw code got this from the
 * current_fb == prev_fb check on RP reuse). */
static void emit_stencil_clear(const vg_lite_batch_op_t *op)
{
    VkClearAttachment clr = {0};
    clr.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
    VkClearRect rect = {0};
    rect.rect.extent.width = op->target->width;
    rect.rect.extent.height = op->target->height;
    rect.layerCount = 1;
    vkCmdClearAttachments(g_vk_ctx.cmd_buf, 1, &clr, 1, &rect);
}

/* Blit op emission — identical to the blit_draw_setup flow of the old
 * immediate paths; only the pipeline mode (1x vs native-MSAA) depends
 * on the segment mode. */
static void emit_blit_op(vg_lite_batch_op_t *op, int use_msaa)
{
    VkPipeline pipeline = op->obb
        ? (use_msaa ? vg_lite_vulkan_get_pipeline_obb_native_msaa(op->fmt, op->blend_group)
                    : vg_lite_vulkan_get_pipeline_obb_no_msaa(op->fmt, op->blend_group))
        : (use_msaa ? vg_lite_vulkan_get_pipeline_native_msaa(op->fmt, op->blend_group)
                    : vg_lite_vulkan_get_pipeline_no_msaa(op->fmt, op->blend_group));
    if (!pipeline) {
        fprintf(stderr, "[batch] blit pipeline creation failed (fmt=%d bg=%d)\n",
                (int)op->fmt, op->blend_group);
        return;
    }

    VkDescriptorSetAllocateInfo ds_alloc = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ds_alloc.descriptorPool = g_vk_ctx.descriptor_pool;
    ds_alloc.descriptorSetCount = 1;
    ds_alloc.pSetLayouts = &g_vk_ctx.native_descriptor_layout;
    VkDescriptorSet desc_set;
    if (vkAllocateDescriptorSets(g_vk_ctx.device, &ds_alloc, &desc_set) != VK_SUCCESS) {
        fprintf(stderr, "[batch] blit descriptor set allocation failed\n");
        return;
    }

    VkDescriptorImageInfo si = {op->blit_sampler, op->blit_view, VK_IMAGE_LAYOUT_GENERAL};
    {
        VkWriteDescriptorSet ws[1] = {
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, desc_set, 0, 0, 1,
             VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &si, NULL, NULL},
        };
        vkUpdateDescriptorSets(g_vk_ctx.device, 1, ws, 0, NULL);
    }

    /* Single push: 80B covering vertex (matrix+corners) + fragment
     * (color/im_mode/flags). */
    vkCmdPushConstants(g_vk_ctx.cmd_buf, g_vk_ctx.native_pipeline_layout,
        VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
        0, sizeof(op->blit_pc), op->blit_pc);

    vkCmdBindPipeline(g_vk_ctx.cmd_buf, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    vkCmdBindDescriptorSets(g_vk_ctx.cmd_buf, VK_PIPELINE_BIND_POINT_GRAPHICS,
        g_vk_ctx.native_pipeline_layout, 0, 1, &desc_set, 0, NULL);

    set_full_viewport(op);
    apply_scissor_snapshot(op);

#if VGLITE_BLIT_PERF
    uint32_t perf_slot0 = g_vk_ctx.timestamp_slot_counter;
    if (perf_slot0 + 1 < VGLITE_TIMESTAMP_QUERY_COUNT)
        vkCmdWriteTimestamp(g_vk_ctx.cmd_buf, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
            g_vk_ctx.timestamp_query_pool, perf_slot0);
#endif
    /* blit.vert (OBB quad) always draws a 4-vertex TRIANGLE_STRIP —
     * tight OBB corners or the fullscreen target-covering quad. */
    vkCmdDraw(g_vk_ctx.cmd_buf, 4, 1, 0, 0);
#if VGLITE_BLIT_PERF
    if (perf_slot0 + 1 < VGLITE_TIMESTAMP_QUERY_COUNT) {
        vkCmdWriteTimestamp(g_vk_ctx.cmd_buf, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
            g_vk_ctx.timestamp_query_pool, perf_slot0 + 1);
        g_vk_ctx.timestamp_slot_counter += 2;
        g_vk_ctx.blit_perf_count++;
    }
#endif

    /* Defer — RP stays open, desc set freed after submit (same pending
     * tracking + overflow handling as the old immediate path). */
    if (g_vk_ctx.pending_desc_count < MAX_PENDING_DESC) {
        g_vk_ctx.pending_desc_sets[g_vk_ctx.pending_desc_count++] = desc_set;
    } else {
        vg_lite_vulkan_flush_render_pass();
        vg_lite_vulkan_submit_command(1);
        for (int i = 0; i < g_vk_ctx.pending_desc_count; i++)
            VK_CHECK(vkFreeDescriptorSets(g_vk_ctx.device, g_vk_ctx.descriptor_pool, 1,
                                          &g_vk_ctx.pending_desc_sets[i]));
        g_vk_ctx.pending_desc_count = 0;
        g_vk_ctx.pending_desc_sets[g_vk_ctx.pending_desc_count++] = desc_set;
    }
}

/* Draw op emission (all 4 variants): stencil pass + cover pass, with
 * per-variant descriptor set / push-constant blobs captured at enqueue. */
static void emit_draw_op(vg_lite_batch_op_t *op, int needs_stencil_clear)
{
    if (needs_stencil_clear)
        emit_stencil_clear(op);

    set_full_viewport(op);
    apply_scissor_snapshot(op);

    /* Pass 1: stencil pass — the SHARED stencil layer. Pipeline layout
     * has 0 descriptor sets and one 48B VERTEX push constant range
     * (path_matrix, std140 column convention, no in-shader transpose),
     * so the push goes through g_vk_ctx.stencil_pipeline_layout, NOT the
     * family cover layout. */
    vkCmdPushConstants(g_vk_ctx.cmd_buf, g_vk_ctx.stencil_pipeline_layout,
        VK_SHADER_STAGE_VERTEX_BIT, 0, op->stencil_pc_size, op->stencil_pc);
    VkDeviceSize offset = 0;
    vkCmdBindVertexBuffers(g_vk_ctx.cmd_buf, 0, 1, &op->vbo, &offset);
    vkCmdBindIndexBuffer(g_vk_ctx.cmd_buf, op->ibo, 0, VK_INDEX_TYPE_UINT32);
    vkCmdBindPipeline(g_vk_ctx.cmd_buf, VK_PIPELINE_BIND_POINT_GRAPHICS,
        op->stencil_pipeline);
    vkCmdDrawIndexed(g_vk_ctx.cmd_buf, op->index_count, 1, 0, 0, 0);

    /* Pass 2: cover pass (bbox-scoped quad, stencil-tested) — family
     * cover pipeline + layout (descriptor set + family push constants). */
    VkDescriptorSet desc_set = VK_NULL_HANDLE;
    if (op->desc_layout) {
        VkDescriptorSetAllocateInfo ds_alloc = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ds_alloc.descriptorPool = g_vk_ctx.descriptor_pool;
        ds_alloc.descriptorSetCount = 1;
        ds_alloc.pSetLayouts = &op->desc_layout;
        if (vkAllocateDescriptorSets(g_vk_ctx.device, &ds_alloc, &desc_set) != VK_SUCCESS) {
            fprintf(stderr, "[batch] draw descriptor set allocation failed\n");
            desc_set = VK_NULL_HANDLE;
        } else {
            VkDescriptorImageInfo img_info = {op->draw_sampler, op->draw_view,
                                              VK_IMAGE_LAYOUT_GENERAL};
            VkWriteDescriptorSet ws = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            ws.dstSet = desc_set;
            ws.dstBinding = 0;
            ws.dstArrayElement = 0;
            ws.descriptorCount = 1;
            ws.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            ws.pImageInfo = &img_info;
            vkUpdateDescriptorSets(g_vk_ctx.device, 1, &ws, 0, NULL);
            vkCmdBindDescriptorSets(g_vk_ctx.cmd_buf, VK_PIPELINE_BIND_POINT_GRAPHICS,
                op->pipeline_layout, 0, 1, &desc_set, 0, NULL);
        }
    }

    vkCmdPushConstants(g_vk_ctx.cmd_buf, op->pipeline_layout, op->pc_stages,
        0, op->cover_pc_size, op->cover_pc);
    VkDeviceSize cover_offset = 0;
    vkCmdBindVertexBuffers(g_vk_ctx.cmd_buf, 0, 1, &op->cover_vbo, &cover_offset);
    vkCmdBindIndexBuffer(g_vk_ctx.cmd_buf, op->cover_ibo, 0, VK_INDEX_TYPE_UINT32);
    vkCmdBindPipeline(g_vk_ctx.cmd_buf, VK_PIPELINE_BIND_POINT_GRAPHICS,
        op->cover_pipeline);
    vkCmdDrawIndexed(g_vk_ctx.cmd_buf, 6, 1, 0, 0, 0);

    /* Geometry buffers live until after submit — register them with the
     * pending list (destroyed by vg_lite_finish / draw cleanup). */
    vg_lite_draw_track_pending_buffer(op->vbo, op->vbo_mem, op->ibo, op->ibo_mem);
    vg_lite_draw_track_pending_buffer(op->cover_vbo, op->cover_vbo_mem,
                                      VK_NULL_HANDLE, VK_NULL_HANDLE);
}

/* ------------------------------------------------------------------ */
/* Segment synthesis                                                   */
/* ------------------------------------------------------------------ */

static int op_is_draw(const vg_lite_batch_op_t *op)
{
    return op->type != VG_LITE_OP_BLIT;
}

static void emit_segment(vg_lite_batch_op_t *ops, int n,
                          int *io_prev_was_no_msaa,
                          buffer_internal_t **io_prev_internal)
{
    vg_lite_buffer_t *target = ops[0].target;
    buffer_internal_t *internal = ops[0].target_int;
    int has_draw = 0;
    for (int k = 0; k < n; k++)
        if (op_is_draw(&ops[k])) { has_draw = 1; break; }

    /* 1. End any open RP (set_render_target_* would do this too, but
     *    the source resolves + barriers below must run OUTSIDE a RP). */
    if (g_vk_ctx.current_fb != VK_NULL_HANDLE)
        vg_lite_vulkan_flush_render_pass();
    /* Mirror the prev-target resolve the old set_render_target_* paths
     * performed after ending the previous RP. */
    if (*io_prev_internal && (*io_prev_internal)->msaa_dirty)
        vg_lite_vulkan_resolve_msaa_to_target(*io_prev_internal);
    /* Resolve the segment target itself when dirty (its newest content
     * lives in the 1x MSRTSS scratch): a blit-only 1x segment renders
     * directly into the target image, and the seed decision below
     * expects the flag cleared — the old call-time paths resolved the
     * target first too. resolve clears the flag, so the source loop
     * below cannot double-resolve it. */
    if (internal->msaa_dirty)
        vg_lite_vulkan_resolve_msaa_to_target(internal);

    /* 2. Resolve msaa_dirty sources read by this segment (case c: any
     *    op reading a target written by an earlier unresolved 4x
     *    segment must see resolved content). Dedup by internal. */
    for (int k = 0; k < n; k++) {
        buffer_internal_t *src = ops[k].src_int;
        if (!src || !src->msaa_dirty) continue;
        int dup = 0;
        for (int j = 0; j < k; j++)
            if (ops[j].src_int == src) { dup = 1; break; }
        if (!dup)
            vg_lite_vulkan_resolve_msaa_to_target(src);
    }

    /* 3. Conservative source barriers (host-write visibility), one per
     *    unique source image, outside the RP. */
    for (int k = 0; k < n; k++) {
        buffer_internal_t *src = ops[k].src_int;
        if (!src) continue;
        int dup = 0;
        for (int j = 0; j < k; j++)
            if (ops[j].src_int == src) { dup = 1; break; }
        if (!dup)
            emit_source_barrier(src);
    }

    /* 4. Open the segment's render pass. */
    int clear_loadop = 0;
    VkClearValue pending_cv;
    if (has_draw) {
        if (ops[0].clear_consumer && ops[0].clear_fullscreen) {
            /* Fullscreen clear consumed as this RP's loadOp=CLEAR (1x
             * attachments — the llvmpipe 4x B5G6R5 clear bug cannot
             * trigger). Content fully replaced: no seed. */
            clear_loadop = 1;
            vg_lite_color_to_vk_clear(target->format, ops[0].clear_color, &pending_cv);
        } else if (!internal->msaa_dirty &&
                   (*io_prev_was_no_msaa || internal->msaa_needs_seed ||
                    *io_prev_internal != internal)) {
            /* Seed (RP-external copy target -> resolve scratch) when the
             * target was written outside MSRTSS since the last resolve,
             * a seed is pending, or the previously-bound target differs.
             * msaa_dirty (case b: earlier 4x segment in this flush left
             * the scratch current) suppresses the re-seed — the RP's
             * load-replicate handles it. */
            vg_lite_vulkan_seed_msaa(target, VK_NULL_HANDLE);
            internal->msaa_needs_seed = 0;
        }
        if (clear_loadop)
            vg_lite_vulkan_set_render_target_ex(target, &pending_cv);
        else
            vg_lite_vulkan_set_render_target(target);
    } else {
        /* 1x blit-only segment — plain no-MSAA RP. */
        vg_lite_vulkan_set_render_target_no_msaa(target);
    }

    /* 5. Emit ops in submission order. */
    int first_draw_emitted = 0;
    for (int k = 0; k < n; k++) {
        vg_lite_batch_op_t *op = &ops[k];

        if (op->clear_consumer && !(k == 0 && clear_loadop))
            emit_pending_clear_rect(op);

        if (op_is_draw(op)) {
            emit_draw_op(op, first_draw_emitted);
            first_draw_emitted = 1;
        } else {
            emit_blit_op(op, has_draw);
        }
    }

    /* Track segment state for the next segment's seed decision. */
    *io_prev_internal = internal;
    *io_prev_was_no_msaa = has_draw ? 0 : 1;

    /* A 1x segment wrote the target outside MSRTSS — a later 4x segment
     * (possibly in a later flush, when the prev-target heuristics are
     * stale) must seed from the target (case d). */
    if (!has_draw)
        internal->msaa_needs_seed = 1;
}

void vg_lite_batch_flush(void)
{
    if (s_op_count == 0) return;

    vg_lite_vulkan_begin_command();

    int prev_was_no_msaa = g_vk_ctx.current_fb_is_no_msaa;
    buffer_internal_t *prev_internal = g_vk_ctx.current_fb_internal;

    int i = 0;
    while (i < s_op_count) {
        int j = i;
        while (j < s_op_count && s_ops[j].target == s_ops[i].target)
            j++;
        emit_segment(&s_ops[i], j - i, &prev_was_no_msaa, &prev_internal);
        i = j;
    }

    s_op_count = 0;
}
