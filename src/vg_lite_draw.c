#include "vg_lite_vulkan.h"
#include "vg_lite_format.h"
#include "vg_lite_math.h"
#include "vlc_parser.h"
#include "tessellator.h"
#include "geom_dump.h"
#include "shader_loader.h"
#include "vg_lite_batch.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdio.h>

/* Declared in vg_lite.c - tracks buffer with pending deferred clear */
extern vg_lite_buffer_t *g_pending_clear_buffer;
/* Declared in vg_lite.c - flushes pending fullscreen clear to target via no-MSAA RP */
extern void flush_pending_clear_on_target(vg_lite_buffer_t *target);

/* Deferred-op queue can hold many draws before a flush emits them; each
 * draw registers 2 entries (path VBO/IBO + cover VBO), and blit-only ops
 * in between force nothing. 4096 covers a full 1024-op queue plus the
 * shared cover IBOs etc. Overflow degrades to immediate destroy (the op
 * was already emitted — content is correct, only early-free). */
#define MAX_PENDING_BUFFERS 4096

typedef struct {
    VkBuffer vbo;
    VkDeviceMemory vbo_mem;
    VkBuffer ibo;
    VkDeviceMemory ibo_mem;
} pending_buffer_t;

typedef struct {
    VkShaderModule vert_shader;
    VkShaderModule frag_shader;
    VkPipelineLayout pipeline_layout;
    VkPipeline fill_pipeline;
    VkPipeline cover_pipeline;
    VkBuffer cover_vbo;
    VkDeviceMemory cover_vbo_mem;
    VkBuffer cover_ibo;
    VkDeviceMemory cover_ibo_mem;
    pending_buffer_t pending_buffers[MAX_PENDING_BUFFERS];
    int pending_count;
} draw_pipeline_t;

static draw_pipeline_t g_draw_pipeline = {0};

/* Per-(format, blend_group) draw cover pipeline cache.
 * BG_NONE reuses the fixed cover_pipeline created in init_draw_pipeline;
 * other blend groups are created on demand with hardware blend enabled. */
#define MAX_DRAW_COVER_PIPELINES 32
typedef struct { VkFormat format; int blend_group; VkPipeline pipeline; } draw_cover_entry_t;
static draw_cover_entry_t s_draw_cover_cache[MAX_DRAW_COVER_PIPELINES];
static int s_draw_cover_cache_count = 0;

static VkPipeline get_draw_cover_pipeline(VkFormat format, int blend_group)
{
    if (blend_group == BG_NONE)
        return g_draw_pipeline.cover_pipeline;

    for (int i = 0; i < s_draw_cover_cache_count; i++) {
        if (s_draw_cover_cache[i].format == format &&
            s_draw_cover_cache[i].blend_group == blend_group)
            return s_draw_cover_cache[i].pipeline;
    }

    if (!g_draw_pipeline.vert_shader || !g_draw_pipeline.frag_shader)
        return VK_NULL_HANDLE;

    VkPipelineColorBlendAttachmentState cba;
    vg_lite_vulkan_get_blend_state(blend_group, &cba);
    if (blend_group == BG_SRC_OVER) {
        cba.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
        cba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    }

    VkPipelineDepthStencilStateCreateInfo cover_ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    cover_ds.stencilTestEnable = VK_TRUE;
    cover_ds.front.failOp = VK_STENCIL_OP_KEEP;
    cover_ds.front.passOp = VK_STENCIL_OP_ZERO;
    cover_ds.front.depthFailOp = VK_STENCIL_OP_KEEP;
    cover_ds.front.compareOp = VK_COMPARE_OP_NOT_EQUAL;
    cover_ds.front.compareMask = 0x01;
    cover_ds.front.writeMask = 0x01;
    cover_ds.front.reference = 0;
    cover_ds.back = cover_ds.front;

    VkPipelineInputAssemblyStateCreateInfo cover_ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    cover_ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = 1;
    cb.pAttachments = &cba;

    VkVertexInputBindingDescription binding = {0, 8, VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription attr = {0, 0, VK_FORMAT_R32G32_SFLOAT, 0};
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vi.vertexBindingDescriptionCount = 1;
    vi.pVertexBindingDescriptions = &binding;
    vi.vertexAttributeDescriptionCount = 1;
    vi.pVertexAttributeDescriptions = &attr;

    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.lineWidth = 1.0f;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;

    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = g_msaa_samples;

    VkPipelineViewportStateCreateInfo vs = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vs.viewportCount = 1;
    vs.scissorCount = 1;

    VkDynamicState dyn_states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dyn_ci = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dyn_ci.dynamicStateCount = 2;
    dyn_ci.pDynamicStates = dyn_states;

    VkPipelineShaderStageCreateInfo stages[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, g_draw_pipeline.vert_shader, "main", NULL},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, g_draw_pipeline.frag_shader, "main", NULL},
    };

    VkRenderPass rp = vg_lite_vulkan_create_render_pass(format);

    VkGraphicsPipelineCreateInfo gp_ci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gp_ci.stageCount = 2;
    gp_ci.pStages = stages;
    gp_ci.pVertexInputState = &vi;
    gp_ci.pInputAssemblyState = &cover_ia;
    gp_ci.pViewportState = &vs;
    gp_ci.pRasterizationState = &rs;
    gp_ci.pMultisampleState = &ms;
    gp_ci.pColorBlendState = &cb;
    gp_ci.pDepthStencilState = &cover_ds;
    gp_ci.pDynamicState = &dyn_ci;
    gp_ci.layout = g_draw_pipeline.pipeline_layout;
    gp_ci.renderPass = rp;
    gp_ci.subpass = 0;

    VkPipeline pipeline = VK_NULL_HANDLE;
    VK_CHECK(vkCreateGraphicsPipelines(g_vk_ctx.device, VK_NULL_HANDLE, 1, &gp_ci, NULL, &pipeline));
    vkDestroyRenderPass(g_vk_ctx.device, rp, NULL);

    if (pipeline && s_draw_cover_cache_count < MAX_DRAW_COVER_PIPELINES) {
        s_draw_cover_cache[s_draw_cover_cache_count].format = format;
        s_draw_cover_cache[s_draw_cover_cache_count].blend_group = blend_group;
        s_draw_cover_cache[s_draw_cover_cache_count].pipeline = pipeline;
        s_draw_cover_cache_count++;
    }
    return pipeline;
}

static void init_draw_pipeline(VkFormat format)
{
    if (g_draw_pipeline.fill_pipeline) {
        // Already initialized, skip
        return;
    }

    g_draw_pipeline.vert_shader = load_shader_module(g_vk_ctx.device, "draw_vert");
    g_draw_pipeline.frag_shader = load_shader_module(g_vk_ctx.device, "draw_frag");

    /* Stencil pass is the shared stencil layer (all draw families). */
    vg_lite_vulkan_init_stencil_pipeline(format);

    VkPushConstantRange pc_range = {0};
    pc_range.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
    pc_range.offset = 0;
    pc_range.size = 56;

    VkPipelineLayoutCreateInfo pl_ci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl_ci.pushConstantRangeCount = 1;
    pl_ci.pPushConstantRanges = &pc_range;
    VK_CHECK(vkCreatePipelineLayout(g_vk_ctx.device, &pl_ci, NULL, &g_draw_pipeline.pipeline_layout));

    VkPipelineShaderStageCreateInfo stages[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, g_draw_pipeline.vert_shader, "main", NULL},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, g_draw_pipeline.frag_shader, "main", NULL},
    };

    VkVertexInputBindingDescription binding = {0, sizeof(float) * 2, VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription attr = {0, 0, VK_FORMAT_R32G32_SFLOAT, 0};
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vi.vertexBindingDescriptionCount = 1;
    vi.pVertexBindingDescriptions = &binding;
    vi.vertexAttributeDescriptionCount = 1;
    vi.pVertexAttributeDescriptions = &attr;

    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.lineWidth = 1.0f;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;

    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = g_msaa_samples;

    VkPipelineColorBlendAttachmentState cba = {0};
    cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    cba.blendEnable = VK_FALSE;
    cba.colorBlendOp = VK_BLEND_OP_ADD;
    cba.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
    cba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    cba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    cba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = 1;
    cb.pAttachments = &cba;

    VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    ds.depthTestEnable = VK_FALSE;
    ds.depthWriteEnable = VK_FALSE;
    ds.stencilTestEnable = VK_FALSE;

    VkPipelineViewportStateCreateInfo vs = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vs.viewportCount = 1;
    vs.scissorCount = 1;

    VkDynamicState dyn_states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dyn_ci = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dyn_ci.dynamicStateCount = 2;
    dyn_ci.pDynamicStates = dyn_states;

    VkRenderPass rp = vg_lite_vulkan_create_render_pass(format);

    VkGraphicsPipelineCreateInfo gp_ci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gp_ci.stageCount = 2;
    gp_ci.pStages = stages;
    gp_ci.pVertexInputState = &vi;
    gp_ci.pInputAssemblyState = &ia;
    gp_ci.pViewportState = &vs;
    gp_ci.pRasterizationState = &rs;
    gp_ci.pMultisampleState = &ms;
    gp_ci.pColorBlendState = &cb;
    gp_ci.pDepthStencilState = &ds;
    gp_ci.pDynamicState = &dyn_ci;
    gp_ci.layout = g_draw_pipeline.pipeline_layout;
    gp_ci.renderPass = rp;
    gp_ci.subpass = 0;

    VK_CHECK(vkCreateGraphicsPipelines(g_vk_ctx.device, VK_NULL_HANDLE, 1, &gp_ci, NULL, &g_draw_pipeline.fill_pipeline));

    VkPipelineDepthStencilStateCreateInfo cover_ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    cover_ds.depthTestEnable = VK_FALSE;
    cover_ds.depthWriteEnable = VK_FALSE;
    cover_ds.stencilTestEnable = VK_TRUE;
    cover_ds.front.failOp = VK_STENCIL_OP_KEEP;
    cover_ds.front.passOp = VK_STENCIL_OP_ZERO;  /* Reset stencil after cover */
    cover_ds.front.depthFailOp = VK_STENCIL_OP_KEEP;
    cover_ds.front.compareOp = VK_COMPARE_OP_NOT_EQUAL;  /* Pass if stencil LSB != 0 */
    cover_ds.front.compareMask = 0x01;
    cover_ds.front.writeMask = 0x01;
    cover_ds.front.reference = 0;
    cover_ds.back.failOp = VK_STENCIL_OP_KEEP;
    cover_ds.back.passOp = VK_STENCIL_OP_ZERO;
    cover_ds.back.depthFailOp = VK_STENCIL_OP_KEEP;
    cover_ds.back.compareOp = VK_COMPARE_OP_NOT_EQUAL;
    cover_ds.back.compareMask = 0x01;
    cover_ds.back.writeMask = 0x01;
    cover_ds.back.reference = 0;

    VkPipelineInputAssemblyStateCreateInfo cover_ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    cover_ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    gp_ci.pInputAssemblyState = &cover_ia;
    gp_ci.pColorBlendState = &cb;
    gp_ci.pDepthStencilState = &cover_ds;
    VK_CHECK(vkCreateGraphicsPipelines(g_vk_ctx.device, VK_NULL_HANDLE, 1, &gp_ci, NULL, &g_draw_pipeline.cover_pipeline));

    gp_ci.pInputAssemblyState = &ia;

    vkDestroyRenderPass(g_vk_ctx.device, rp, NULL);

    VkBufferCreateInfo cover_ci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    cover_ci.size = 256;
    cover_ci.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
    VK_CHECK(vkCreateBuffer(g_vk_ctx.device, &cover_ci, NULL, &g_draw_pipeline.cover_vbo));

    VkMemoryRequirements cover_req;
    vkGetBufferMemoryRequirements(g_vk_ctx.device, g_draw_pipeline.cover_vbo, &cover_req);
    VkMemoryAllocateInfo cover_alloc = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    cover_alloc.allocationSize = cover_req.size;
    cover_alloc.memoryTypeIndex = (uint32_t)find_memory_type(cover_req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VK_CHECK(vkAllocateMemory(g_vk_ctx.device, &cover_alloc, NULL, &g_draw_pipeline.cover_vbo_mem));
    vkBindBufferMemory(g_vk_ctx.device, g_draw_pipeline.cover_vbo, g_draw_pipeline.cover_vbo_mem, 0);

    VkBufferCreateInfo cover_ibo_ci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    cover_ibo_ci.size = 6 * sizeof(uint32_t);
    cover_ibo_ci.usage = VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
    VK_CHECK(vkCreateBuffer(g_vk_ctx.device, &cover_ibo_ci, NULL, &g_draw_pipeline.cover_ibo));

    VkMemoryRequirements cover_ibo_req;
    vkGetBufferMemoryRequirements(g_vk_ctx.device, g_draw_pipeline.cover_ibo, &cover_ibo_req);
    VkMemoryAllocateInfo cover_ibo_alloc = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    cover_ibo_alloc.allocationSize = cover_ibo_req.size;
    cover_ibo_alloc.memoryTypeIndex = (uint32_t)find_memory_type(cover_ibo_req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VK_CHECK(vkAllocateMemory(g_vk_ctx.device, &cover_ibo_alloc, NULL, &g_draw_pipeline.cover_ibo_mem));
    VK_CHECK(vkBindBufferMemory(g_vk_ctx.device, g_draw_pipeline.cover_ibo, g_draw_pipeline.cover_ibo_mem, 0));

    uint32_t cover_indices[6] = {0, 1, 2, 0, 2, 3};
    void* ibo_ptr;
    VK_CHECK(vkMapMemory(g_vk_ctx.device, g_draw_pipeline.cover_ibo_mem, 0, 6 * sizeof(uint32_t), 0, &ibo_ptr));
    memcpy(ibo_ptr, cover_indices, 6 * sizeof(uint32_t));
    vkUnmapMemory(g_vk_ctx.device, g_draw_pipeline.cover_ibo_mem);

    /* Test: map and write to cover VBO immediately */
    void* test_ptr;
    VkResult map_result = vkMapMemory(g_vk_ctx.device, g_draw_pipeline.cover_vbo_mem, 0, 256, 0, &test_ptr);
    if (map_result == VK_SUCCESS && test_ptr) {
        float test_data[8] = {-1, -1, 1, -1, 1, 1, -1, 1};
        memcpy(test_ptr, test_data, sizeof(test_data));
        vkUnmapMemory(g_vk_ctx.device, g_draw_pipeline.cover_vbo_mem);
    }
}

static void create_vertex_buffer(int vertex_count, int index_count, VkBuffer* vbo, VkDeviceMemory* vbo_mem, VkBuffer* ibo, VkDeviceMemory* ibo_mem)
{
    if (vertex_count == 0) return;

    VkBufferCreateInfo vbo_ci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    vbo_ci.size = vertex_count * sizeof(float) * 2;
    vbo_ci.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
    VK_CHECK(vkCreateBuffer(g_vk_ctx.device, &vbo_ci, NULL, vbo));

    VkMemoryRequirements vbo_req;
    vkGetBufferMemoryRequirements(g_vk_ctx.device, *vbo, &vbo_req);
    VkMemoryAllocateInfo vbo_alloc = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    vbo_alloc.allocationSize = vbo_req.size;
    vbo_alloc.memoryTypeIndex = (uint32_t)find_memory_type(vbo_req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VK_CHECK(vkAllocateMemory(g_vk_ctx.device, &vbo_alloc, NULL, vbo_mem));
    VK_CHECK(vkBindBufferMemory(g_vk_ctx.device, *vbo, *vbo_mem, 0));

    if (index_count == 0) return;

    VkBufferCreateInfo ibo_ci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    ibo_ci.size = index_count * sizeof(uint32_t);
    ibo_ci.usage = VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
    VK_CHECK(vkCreateBuffer(g_vk_ctx.device, &ibo_ci, NULL, ibo));

    VkMemoryRequirements ibo_req;
    vkGetBufferMemoryRequirements(g_vk_ctx.device, *ibo, &ibo_req);
    VkMemoryAllocateInfo ibo_alloc = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ibo_alloc.allocationSize = ibo_req.size;
    ibo_alloc.memoryTypeIndex = (uint32_t)find_memory_type(ibo_req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VK_CHECK(vkAllocateMemory(g_vk_ctx.device, &ibo_alloc, NULL, ibo_mem));
    VK_CHECK(vkBindBufferMemory(g_vk_ctx.device, *ibo, *ibo_mem, 0));
}

static void upload_geom(VkBuffer vbo, VkDeviceMemory vbo_mem, VkBuffer ibo, VkDeviceMemory ibo_mem, TessGeometry* geom)
{
    void* ptr;
    VK_CHECK(vkMapMemory(g_vk_ctx.device, vbo_mem, 0, geom->vertex_count * sizeof(float) * 2, 0, &ptr));
    for (int i = 0; i < geom->vertex_count; i++) {
        ((float*)ptr)[i*2] = geom->vertices[i].x;
        ((float*)ptr)[i*2+1] = geom->vertices[i].y;
    }
    vkUnmapMemory(g_vk_ctx.device, vbo_mem);

    VK_CHECK(vkMapMemory(g_vk_ctx.device, ibo_mem, 0, geom->index_count * sizeof(uint32_t), 0, &ptr));
    memcpy(ptr, geom->indices, geom->index_count * sizeof(uint32_t));
    vkUnmapMemory(g_vk_ctx.device, ibo_mem);
}

/* Create a 32-byte vertex buffer for a bounding-box cover quad (4 verts × 2 floats).
 * Follows the same pattern as create_vertex_buffer() but fixed-size for cover geometry.
 * Does NOT create an IBO - the cover index buffer is shared/global. */
static void create_cover_vbo(float ndc_verts[8], VkBuffer* vbo, VkDeviceMemory* vbo_mem)
{
    VkBufferCreateInfo ci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    ci.size = 32; /* 4 vertices × 2 floats × 4 bytes */
    ci.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
    VK_CHECK(vkCreateBuffer(g_vk_ctx.device, &ci, NULL, vbo));

    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(g_vk_ctx.device, *vbo, &req);
    VkMemoryAllocateInfo alloc = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    alloc.allocationSize = req.size;
    alloc.memoryTypeIndex = (uint32_t)find_memory_type(req.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VK_CHECK(vkAllocateMemory(g_vk_ctx.device, &alloc, NULL, vbo_mem));
    VK_CHECK(vkBindBufferMemory(g_vk_ctx.device, *vbo, *vbo_mem, 0));

    void* ptr;
    VK_CHECK(vkMapMemory(g_vk_ctx.device, *vbo_mem, 0, 32, 0, &ptr));
    memcpy(ptr, ndc_verts, 32);
    vkUnmapMemory(g_vk_ctx.device, *vbo_mem);
}

static void destroy_buffer(VkBuffer buf, VkDeviceMemory mem)
{
    if (buf) vkDestroyBuffer(g_vk_ctx.device, buf, NULL);
    if (mem) vkFreeMemory(g_vk_ctx.device, mem, NULL);
}

static void add_pending_buffer(VkBuffer vbo, VkDeviceMemory vbo_mem, VkBuffer ibo, VkDeviceMemory ibo_mem)
{
    if (g_draw_pipeline.pending_count < MAX_PENDING_BUFFERS) {
        g_draw_pipeline.pending_buffers[g_draw_pipeline.pending_count].vbo = vbo;
        g_draw_pipeline.pending_buffers[g_draw_pipeline.pending_count].vbo_mem = vbo_mem;
        g_draw_pipeline.pending_buffers[g_draw_pipeline.pending_count].ibo = ibo;
        g_draw_pipeline.pending_buffers[g_draw_pipeline.pending_count].ibo_mem = ibo_mem;
        g_draw_pipeline.pending_count++;
    } else {
        destroy_buffer(vbo, vbo_mem);
        destroy_buffer(ibo, ibo_mem);
    }
}

void vg_lite_draw_cleanup_pending_buffers(void)
{
    for (int i = 0; i < g_draw_pipeline.pending_count; i++) {
        destroy_buffer(g_draw_pipeline.pending_buffers[i].vbo,
                       g_draw_pipeline.pending_buffers[i].vbo_mem);
        destroy_buffer(g_draw_pipeline.pending_buffers[i].ibo,
                       g_draw_pipeline.pending_buffers[i].ibo_mem);
    }
    g_draw_pipeline.pending_count = 0;
}

/* Called from vg_lite_batch.c at EMISSION time — the op queue owns the
 * geometry buffers from creation (enqueue) until emission; this hands
 * them to the pending list so vg_lite_finish destroys them after submit. */
void vg_lite_draw_track_pending_buffer(VkBuffer vbo, VkDeviceMemory vbo_mem,
                                       VkBuffer ibo, VkDeviceMemory ibo_mem)
{
    add_pending_buffer(vbo, vbo_mem, ibo, ibo_mem);
}

vg_lite_error_t vg_lite_draw_impl(vg_lite_buffer_t *target, vg_lite_path_t *path,
                             vg_lite_fill_t fill_rule, vg_lite_matrix_t *matrix,
                             vg_lite_blend_t blend, vg_lite_color_t color)
{
    /* fill_rule: NON_ZERO routes the stencil pass through the shared
     * non-zero (INCR/DECR) stencil pipeline variant; anything else keeps
     * the even-odd (INVERT) variant. Previously ignored (always even-odd). */
    int nonzero = (fill_rule == VG_LITE_FILL_NON_ZERO);

    if (!target || !path) return VG_LITE_INVALID_ARGUMENT;
    if (!path->path || path->path_length == 0) return VG_LITE_INVALID_ARGUMENT;

    VlcPath vlc_path;
    vlc_path_init(&vlc_path);
    int cmd_count = vlc_parse_path(path, &vlc_path);
    if (cmd_count <= 0) {
        vlc_path_free(&vlc_path);
        return VG_LITE_INVALID_ARGUMENT;
    }

    TessGeometry geom;
    tess_geometry_init(&geom);
    int vtx_count = tessellate_path(&vlc_path, &geom);
    if (vtx_count <= 0 || geom.vertex_count == 0 || geom.index_count == 0) {
        tess_geometry_free(&geom);
        vlc_path_free(&vlc_path);
        return VG_LITE_SUCCESS;
    }
    geom_dump_tessellation(&geom, matrix, target->width, target->height, "fill");

    VkFormat vkfmt = vg_lite_format_to_vk(target->format);
    init_draw_pipeline(vkfmt);

    VkBuffer vbo = VK_NULL_HANDLE, ibo = VK_NULL_HANDLE;
    VkDeviceMemory vbo_mem = VK_NULL_HANDLE, ibo_mem = VK_NULL_HANDLE;
    create_vertex_buffer(geom.vertex_count, geom.index_count, &vbo, &vbo_mem, &ibo, &ibo_mem);
    upload_geom(vbo, vbo_mem, ibo, ibo_mem, &geom);

    buffer_internal_t *internal = (buffer_internal_t *)target->handle;
    /* Invalidate cached CPU data - GPU will render to this buffer */
    if (internal->cpu_cache) { free(internal->cpu_cache); internal->cpu_cache = NULL; }
    if (target->format == VG_LITE_A4) internal->a4_gpu_dirty = 1;
    if (target->format == VG_LITE_ARGB8888) internal->argb_gpu_dirty = 1;

    /* RP-open / seed / pending-clear consumption moved to vg_lite_batch
     * (capture_common + emit_segment) — deferred to flush time. */

    /* Stencil-clear / pending-clear / viewport / scissor replay moved to
     * vg_lite_batch emit_draw_op (first-draw-in-segment gets the stencil
     * loadOp=CLEAR; later draws get explicit stencil clears). */


    float w = (float)target->width;
    float h = (float)target->height;

    float screen_to_ndc[3][3] = {
        {2.0f/w, 0, -1.0f},
        {0, 2.0f/h, -1.0f},
        {0, 0, 1.0f}
    };

    float combined[3][3] = {0};

    if (matrix) {
        mat3_multiply(screen_to_ndc, matrix->m, combined);
    } else {
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++)
                combined[i][j] = (i == j) ? 1.0f : 0.0f;  // Identity matrix for full-screen test
    }
    /* Pass 1: Stencil pass - shared stencil layer; push constant is the
     * 48B path_matrix only (shared std140-column convention, no
     * in-shader transpose in stencil.vert - NOT draw.vert's row-packed
     * 56B cover convention). */
    struct { float path_m[12]; } stencil_pc = {0};
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            stencil_pc.path_m[j*4+i] = combined[i][j];

    /* Pass 2: Cover pass - draw bounding-box-scoped cover quad, test stencil, write color */
    /* Compute bbox NDC corners using path_combined matrix (same as stencil pass) */
    float cover_verts[8];
    float corners[4][2] = {
        {(float)path->bounding_box[0], (float)path->bounding_box[1]},
        {(float)path->bounding_box[2], (float)path->bounding_box[1]},
        {(float)path->bounding_box[2], (float)path->bounding_box[3]},
        {(float)path->bounding_box[0], (float)path->bounding_box[3]}
    };
    for (int i = 0; i < 4; i++) {
        cover_verts[i*2]   = combined[0][0]*corners[i][0] + combined[0][1]*corners[i][1] + combined[0][2];
        cover_verts[i*2+1] = combined[1][0]*corners[i][0] + combined[1][1]*corners[i][1] + combined[1][2];
    }

    VkBuffer cover_vbo;
    VkDeviceMemory cover_vbo_mem;
    create_cover_vbo(cover_verts, &cover_vbo, &cover_vbo_mem);

    /* Cover push constant: path_m = identity (bbox verts are already NDC) */
    struct {
        float m0[4];
        float m1[4];
        float m2[4];
        int blend;
        uint32_t color;
    } cover_pc = {0};
    cover_pc.m0[0] = 1; cover_pc.m0[1] = 0; cover_pc.m0[2] = 0;
    cover_pc.m1[0] = 0; cover_pc.m1[1] = 1; cover_pc.m1[2] = 0;
    cover_pc.m2[0] = 0; cover_pc.m2[1] = 0; cover_pc.m2[2] = 1;
    cover_pc.m0[3] = 0; cover_pc.m1[3] = 0; cover_pc.m2[3] = 0;
    cover_pc.blend = 0;
    cover_pc.color = color;
    /* Pass 2: Cover pass - bbox-scoped quad, stencil-tested (emitted at
     * flush time from cover_pc + cover_vbo). */
    VkPipeline cover = get_draw_cover_pipeline(vkfmt, vg_lite_blend_to_group(blend));

    uint32_t index_count = geom.index_count;
    tess_geometry_free(&geom);
    vlc_path_free(&vlc_path);

    /* ---- Enqueue: capture all CPU-side state; Vulkan emission (4x
     * MSRTSS segment synthesis, stencil clear, pending-clear merge,
     * descriptor-free two-pass draw) is deferred to vg_lite_batch_flush. ---- */
    vg_lite_batch_op_t op;
    vg_lite_batch_capture_common(&op, target, NULL);
    op.type = VG_LITE_OP_DRAW;
    op.vbo = vbo;
    op.vbo_mem = vbo_mem;
    op.ibo = ibo;
    op.ibo_mem = ibo_mem;
    op.index_count = index_count;
    op.cover_vbo = cover_vbo;
    op.cover_vbo_mem = cover_vbo_mem;
    op.cover_ibo = g_draw_pipeline.cover_ibo;
    op.stencil_pipeline = vg_lite_vulkan_get_stencil_pipeline(nonzero);
    op.cover_pipeline = cover;
    op.pipeline_layout = g_draw_pipeline.pipeline_layout;
    op.desc_layout = VK_NULL_HANDLE;   /* plain draw: no descriptor set */
    op.pc_stages = VK_SHADER_STAGE_VERTEX_BIT;
    memcpy(op.stencil_pc, &stencil_pc, sizeof(stencil_pc));
    op.stencil_pc_size = sizeof(stencil_pc);
    memcpy(op.cover_pc, &cover_pc, sizeof(cover_pc));
    op.cover_pc_size = sizeof(cover_pc);
    vg_lite_batch_enqueue(&op);

    return VG_LITE_SUCCESS;
}

void vg_lite_draw_cleanup(void)
{
    if (g_draw_pipeline.fill_pipeline) {
        vkDestroyPipeline(g_vk_ctx.device, g_draw_pipeline.fill_pipeline, NULL);
        g_draw_pipeline.fill_pipeline = VK_NULL_HANDLE;
    }
    if (g_draw_pipeline.cover_pipeline) {
        vkDestroyPipeline(g_vk_ctx.device, g_draw_pipeline.cover_pipeline, NULL);
        g_draw_pipeline.cover_pipeline = VK_NULL_HANDLE;
    }
    for (int i = 0; i < s_draw_cover_cache_count; i++) {
        if (s_draw_cover_cache[i].pipeline)
            vkDestroyPipeline(g_vk_ctx.device, s_draw_cover_cache[i].pipeline, NULL);
    }
    s_draw_cover_cache_count = 0;
    if (g_draw_pipeline.cover_vbo) {
        vkDestroyBuffer(g_vk_ctx.device, g_draw_pipeline.cover_vbo, NULL);
        g_draw_pipeline.cover_vbo = VK_NULL_HANDLE;
    }
    if (g_draw_pipeline.cover_vbo_mem) {
        vkFreeMemory(g_vk_ctx.device, g_draw_pipeline.cover_vbo_mem, NULL);
        g_draw_pipeline.cover_vbo_mem = VK_NULL_HANDLE;
    }
    if (g_draw_pipeline.cover_ibo) {
        vkDestroyBuffer(g_vk_ctx.device, g_draw_pipeline.cover_ibo, NULL);
        g_draw_pipeline.cover_ibo = VK_NULL_HANDLE;
    }
    if (g_draw_pipeline.cover_ibo_mem) {
        vkFreeMemory(g_vk_ctx.device, g_draw_pipeline.cover_ibo_mem, NULL);
        g_draw_pipeline.cover_ibo_mem = VK_NULL_HANDLE;
    }
    if (g_draw_pipeline.pipeline_layout) {
        vkDestroyPipelineLayout(g_vk_ctx.device, g_draw_pipeline.pipeline_layout, NULL);
        g_draw_pipeline.pipeline_layout = VK_NULL_HANDLE;
    }
    if (g_draw_pipeline.vert_shader) {
        vkDestroyShaderModule(g_vk_ctx.device, g_draw_pipeline.vert_shader, NULL);
        g_draw_pipeline.vert_shader = VK_NULL_HANDLE;
    }
    if (g_draw_pipeline.frag_shader) {
        vkDestroyShaderModule(g_vk_ctx.device, g_draw_pipeline.frag_shader, NULL);
        g_draw_pipeline.frag_shader = VK_NULL_HANDLE;
    }
}

vg_lite_error_t vg_lite_draw_pattern(vg_lite_buffer_t *target,
                                     vg_lite_path_t *path,
                                     vg_lite_fill_t fill_rule,
                                     vg_lite_matrix_t *path_matrix,
                                     vg_lite_buffer_t *pattern_image,
                                     vg_lite_matrix_t *pattern_matrix,
                                     vg_lite_blend_t blend,
                                     vg_lite_pattern_mode_t pattern_mode,
                                     vg_lite_color_t pattern_color,
                                     vg_lite_color_t color,
                                     vg_lite_filter_t filter)
{
    /* fill_rule: NON_ZERO gets the INCR/DECR stencil pipeline (8-bit winding
     * count); anything else keeps the legacy INVERT even-odd pipeline.
     * color: tint modulated into the sampled texel in pattern.frag
     * (0 = identity passthrough). See docs/pattern_fillrule_color_design.md */
    int nonzero = (fill_rule == VG_LITE_FILL_NON_ZERO);

    if (!target || !path || !pattern_image) return VG_LITE_INVALID_ARGUMENT;
    if (!path->path || path->path_length == 0) return VG_LITE_INVALID_ARGUMENT;
    /* R8G8B8_SRGB is source-only: it cannot be a color attachment. */
    if (target->format == VG_LITE_R8G8B8_SRGB) return VG_LITE_NOT_SUPPORT;

    buffer_internal_t *pattern_int = (buffer_internal_t *)pattern_image->handle;
    if (!pattern_int) return VG_LITE_INVALID_ARGUMENT;

    /* A4 pattern sources keep packed 4bpp on the CPU side — expand first. */
    if (pattern_image->format == VG_LITE_A4) {
        vg_lite_error_t a4_err = vg_lite_a4_sync_to_gpu(pattern_image);
        if (a4_err != VG_LITE_SUCCESS) return a4_err;
    }
    if (pattern_image->format == VG_LITE_ARGB8888) {
        vg_lite_error_t r_err = vg_lite_argb_sync_to_gpu(pattern_image);
        if (r_err != VG_LITE_SUCCESS) return r_err;
    }

    VlcPath vlc_path;
    vlc_path_init(&vlc_path);
    int cmd_count = vlc_parse_path(path, &vlc_path);
    if (cmd_count <= 0) {
        vlc_path_free(&vlc_path);
        return VG_LITE_INVALID_ARGUMENT;
    }

    TessGeometry geom;
    tess_geometry_init(&geom);
    int vtx_count = tessellate_path(&vlc_path, &geom);
    if (vtx_count <= 0 || geom.vertex_count == 0 || geom.index_count == 0) {
        tess_geometry_free(&geom);
        vlc_path_free(&vlc_path);
        return VG_LITE_SUCCESS;
    }
    geom_dump_tessellation(&geom, path_matrix, target->width, target->height, "pattern");

    VkFormat vkfmt = vg_lite_format_to_vk(target->format);
    vg_lite_vulkan_init_pattern_pipeline(vkfmt);

    VkBuffer vbo = VK_NULL_HANDLE, ibo = VK_NULL_HANDLE;
    VkDeviceMemory vbo_mem = VK_NULL_HANDLE, ibo_mem = VK_NULL_HANDLE;
    create_vertex_buffer(geom.vertex_count, geom.index_count, &vbo, &vbo_mem, &ibo, &ibo_mem);
    upload_geom(vbo, vbo_mem, ibo, ibo_mem, &geom);

    buffer_internal_t *target_int = (buffer_internal_t *)target->handle;
    /* Invalidate cached CPU data - GPU will render to this buffer */
    if (target_int->cpu_cache) { free(target_int->cpu_cache); target_int->cpu_cache = NULL; }
    if (target->format == VG_LITE_A4) target_int->a4_gpu_dirty = 1;
    if (target->format == VG_LITE_ARGB8888) target_int->argb_gpu_dirty = 1;

    /* ---- Enqueue: capture all CPU-side state; Vulkan emission (4x MSRTSS
     * segment synthesis, descriptor set, pending-clear merge) is deferred
     * to vg_lite_batch_flush. ---- */
    vg_lite_batch_op_t op;
    vg_lite_batch_capture_common(&op, target, pattern_int);
    op.type = VG_LITE_OP_DRAW_PATTERN;

    /* RP-open / seed / pending-clear consumption moved to vg_lite_batch
     * (capture_common + emit_segment) - deferred to flush time. */

    float w = (float)target->width;
    float h = (float)target->height;

    /* Compute screen-to-ndc and path_combined matrices */
    float path_screen_to_ndc[3][3] = {{2.0f/w, 0, -1.0f}, {0, 2.0f/h, -1.0f}, {0, 0, 1.0f}};
    float path_combined[3][3] = {0};

    vg_lite_matrix_t identity = {0};
    vg_lite_identity(&identity);
    if (!path_matrix) path_matrix = &identity;

    mat3_multiply(path_screen_to_ndc, path_matrix->m, path_combined);

    if (!pattern_matrix) pattern_matrix = &identity;

    /* Compute inverse of pattern_matrix, then normalize by pattern dimensions.
     * This gives a matrix that transforms screen pixel coords to normalized UV [0,1].
     * Pattern matrix is screen-space - do NOT chain through path_matrix inverse. */
    float pattern_inv[3][3] = {0};
    float m[3][3];
    for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) m[i][j] = pattern_matrix->m[i][j];

    if (!mat3_inverse(m, pattern_inv)) {
        pattern_inv[0][0] = 1.0f / pattern_image->width;
        pattern_inv[1][1] = 1.0f / pattern_image->height;
    } else {
        pattern_inv[0][0] /= pattern_image->width;
        pattern_inv[0][1] /= pattern_image->width;
        pattern_inv[0][2] /= pattern_image->width;
        pattern_inv[1][0] /= pattern_image->height;
        pattern_inv[1][1] /= pattern_image->height;
        pattern_inv[1][2] /= pattern_image->height;
    }

    /* Filter: POINT -> NEAREST fetch; LINEAR/BI_LINEAR/GAUSSIAN -> bilinear
     * filtering (shared sampler cache with blit/draw_image). The descriptor
     * set itself is allocated at emission time (vg_lite_batch emit_draw_op). */
    VkSampler sampler = get_or_create_sampler(filter);
    VkImageView pattern_view = pattern_int->swizzle_view ? pattern_int->swizzle_view : pattern_int->view;

    /* Push constant struct: matches pattern.vert/frag layout (128B) */
    struct {
        float path_m[12];      /* mat3 as 3 vec4 columns (std140) */
        float pattern_m[12];   /* mat3 as 3 vec4 columns (std140) */
        int pattern_mode;
        uint32_t pattern_color;
        int target_width;
        int target_height;
        int pattern_width;
        int pattern_height;
        int blend_mode;
        uint32_t color;        /* tint (0 = identity) */
    } pc_data = {0};

    /* Convert vg_lite pattern mode to shader internal mode:
     * VG_LITE_PATTERN_COLOR   = 0x1D00 -> shader mode 0
     * VG_LITE_PATTERN_PAD     = 0x1D01 -> shader mode 1
     * VG_LITE_PATTERN_REPEAT  = 0x1D02 -> shader mode 2
     * VG_LITE_PATTERN_REFLECT = 0x1D03 -> shader mode 3
     */
    int shader_pattern_mode = 0;
    switch (pattern_mode) {
        case VG_LITE_PATTERN_COLOR:   shader_pattern_mode = 0; break;
        case VG_LITE_PATTERN_PAD:     shader_pattern_mode = 1; break;
        case VG_LITE_PATTERN_REPEAT:  shader_pattern_mode = 2; break;
        case VG_LITE_PATTERN_REFLECT: shader_pattern_mode = 3; break;
        default: shader_pattern_mode = 0; break;
    }

    pc_data.pattern_mode = shader_pattern_mode;
    pc_data.pattern_color = pattern_color;
    pc_data.target_width = target->width;
    pc_data.target_height = target->height;
    pc_data.pattern_width = pattern_image->width;
    pc_data.pattern_height = pattern_image->height;
    pc_data.blend_mode = (int)blend;
    pc_data.color = color;

    /* path_m = screen_to_ndc * path_matrix (std140 column packing, shared
     * stencil + pattern.vert convention); pattern_m = pattern_inv for the
     * cover snapshot below. */
    for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) {
        pc_data.path_m[j*4+i] = path_combined[i][j];
        pc_data.pattern_m[j*4+i] = pattern_inv[i][j];
    }

    /* Stencil pass: shared stencil layer - push constant is the 48B
     * path_matrix only (first member of pc_data, std140 column packing,
     * no in-shader transpose in stencil.vert). */
    memcpy(op.stencil_pc, &pc_data, 48);
    op.stencil_pc_size = 48;

    /* Compute bbox NDC corners using path_combined matrix for cover pass */
    float cover_verts[8];
    float corners[4][2] = {
        {(float)path->bounding_box[0], (float)path->bounding_box[1]},
        {(float)path->bounding_box[2], (float)path->bounding_box[1]},
        {(float)path->bounding_box[2], (float)path->bounding_box[3]},
        {(float)path->bounding_box[0], (float)path->bounding_box[3]}
    };
    for (int i = 0; i < 4; i++) {
        cover_verts[i*2]   = path_combined[0][0]*corners[i][0] + path_combined[0][1]*corners[i][1] + path_combined[0][2];
        cover_verts[i*2+1] = path_combined[1][0]*corners[i][0] + path_combined[1][1]*corners[i][1] + path_combined[1][2];
    }

    VkBuffer cover_vbo;
    VkDeviceMemory cover_vbo_mem;
    create_cover_vbo(cover_verts, &cover_vbo, &cover_vbo_mem);

    /* Cover pass: path_m = identity (bbox verts are already NDC), pattern_m = pattern_inv */
    memset(&pc_data, 0, sizeof(pc_data));
    pc_data.pattern_mode = shader_pattern_mode;
    pc_data.pattern_color = pattern_color;
    pc_data.target_width = target->width;
    pc_data.target_height = target->height;
    pc_data.pattern_width = pattern_image->width;
    pc_data.pattern_height = pattern_image->height;
    pc_data.blend_mode = (int)blend;
    pc_data.color = color;
    pc_data.path_m[0] = 1.0f;   /* identity col0 */
    pc_data.path_m[5] = 1.0f;   /* identity col1 */
    pc_data.path_m[10] = 1.0f;  /* identity col2 */
    for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) {
        pc_data.pattern_m[j*4+i] = pattern_inv[i][j];
    }

    memcpy(op.cover_pc, &pc_data, sizeof(pc_data));
    op.cover_pc_size = sizeof(pc_data);

    VkPipeline cover_pipeline = vg_lite_vulkan_get_pattern_cover_pipeline(vkfmt, vg_lite_blend_to_group(blend), nonzero);
    if (!cover_pipeline) {
        destroy_buffer(vbo, vbo_mem);
        destroy_buffer(ibo, ibo_mem);
        destroy_buffer(cover_vbo, cover_vbo_mem);
        tess_geometry_free(&geom);
        vlc_path_free(&vlc_path);
        return VG_LITE_OUT_OF_MEMORY;
    }

    uint32_t index_count = geom.index_count;
    tess_geometry_free(&geom);
    vlc_path_free(&vlc_path);

    op.vbo = vbo;
    op.vbo_mem = vbo_mem;
    op.ibo = ibo;
    op.ibo_mem = ibo_mem;
    op.index_count = index_count;
    op.cover_vbo = cover_vbo;
    op.cover_vbo_mem = cover_vbo_mem;
    op.cover_ibo = g_vk_ctx.pattern_cover_ibo;
    op.stencil_pipeline = vg_lite_vulkan_get_stencil_pipeline(nonzero);
    op.cover_pipeline = cover_pipeline;
    op.pipeline_layout = g_vk_ctx.pattern_pipeline_layout;
    op.desc_layout = g_vk_ctx.pattern_descriptor_layout;
    op.draw_sampler = sampler;
    op.draw_view = pattern_view;
    op.pc_stages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    vg_lite_batch_enqueue(&op);

    return VG_LITE_SUCCESS;
}

/* Radial-gradient dedicated draw path.
 *
 * Mirrors vg_lite_draw_pattern()'s stencil + cover dual-pass structure but
 * drives a separate radial pipeline whose fragment shader evaluates the
 * OpenVG radial-gradient equation g = gLin + sqrt(gRad) per pixel and applies
 * the spread mode in the normalized [0,1] domain (1.0 == r boundary), then
 * samples a 1D ramp LUT. This matches the official gpu-vglite architecture
 * (vg_lite_path.c radial path) and avoids the double-spread bug that arose
 * when the CPU baked spread into a 2D texture and the GPU re-applied it in
 * the 2D UV domain. See FIXES.md #26.
 *
 * The nine gLin/gRad coefficients are computed by the caller
 * (vg_lite_draw_radial_grad) from the radial gradient parameters and the
 * inverse of grad->matrix, following gpu-vglite vg_lite_path.c L4759-4991.
 */
static vg_lite_error_t draw_radial_internal(
    vg_lite_buffer_t *target,
    vg_lite_path_t *path,
    vg_lite_fill_t fill_rule,
    vg_lite_matrix_t *path_matrix,
    vg_lite_buffer_t *lut_image,
    const float radial_coef[9],
    int spread_mode,
    vg_lite_blend_t blend)
{
    /* fill_rule: NON_ZERO routes the stencil pass through the shared
     * non-zero (INCR/DECR) stencil pipeline variant. Previously ignored
     * (always even-odd). */
    int nonzero = (fill_rule == VG_LITE_FILL_NON_ZERO);

    if (!target || !path || !lut_image) return VG_LITE_INVALID_ARGUMENT;
    if (!path->path || path->path_length == 0) return VG_LITE_INVALID_ARGUMENT;

    buffer_internal_t *lut_int = (buffer_internal_t *)lut_image->handle;
    if (!lut_int) return VG_LITE_INVALID_ARGUMENT;

    VlcPath vlc_path;
    vlc_path_init(&vlc_path);
    int cmd_count = vlc_parse_path(path, &vlc_path);
    if (cmd_count <= 0) {
        vlc_path_free(&vlc_path);
        return VG_LITE_INVALID_ARGUMENT;
    }

    TessGeometry geom;
    tess_geometry_init(&geom);
    int vtx_count = tessellate_path(&vlc_path, &geom);
    if (vtx_count <= 0 || geom.vertex_count == 0 || geom.index_count == 0) {
        tess_geometry_free(&geom);
        vlc_path_free(&vlc_path);
        return VG_LITE_SUCCESS;
    }
    geom_dump_tessellation(&geom, path_matrix, target->width, target->height, "radial");

    VkFormat vkfmt = vg_lite_format_to_vk(target->format);
    vg_lite_vulkan_init_radial_pipeline(vkfmt);

    VkBuffer vbo = VK_NULL_HANDLE, ibo = VK_NULL_HANDLE;
    VkDeviceMemory vbo_mem = VK_NULL_HANDLE, ibo_mem = VK_NULL_HANDLE;
    create_vertex_buffer(geom.vertex_count, geom.index_count, &vbo, &vbo_mem, &ibo, &ibo_mem);
    upload_geom(vbo, vbo_mem, ibo, ibo_mem, &geom);

    buffer_internal_t *target_int = (buffer_internal_t *)target->handle;
    /* Invalidate cached CPU data - GPU will render to this buffer */
    if (target_int->cpu_cache) { free(target_int->cpu_cache); target_int->cpu_cache = NULL; }
    if (target->format == VG_LITE_A4) target_int->a4_gpu_dirty = 1;
    if (target->format == VG_LITE_ARGB8888) target_int->argb_gpu_dirty = 1;

    /* ---- Enqueue: capture all CPU-side state; Vulkan emission (4x MSRTSS
     * segment synthesis, descriptor set, pending-clear merge) is deferred
     * to vg_lite_batch_flush. ---- */
    vg_lite_batch_op_t op;
    vg_lite_batch_capture_common(&op, target, lut_int);
    op.type = VG_LITE_OP_DRAW_RADIAL;

    /* RP-open / seed / pending-clear consumption moved to vg_lite_batch
     * (capture_common + emit_segment) - deferred to flush time. */

    float w = (float)target->width;
    float h = (float)target->height;

    /* Compute screen-to-ndc * path_matrix for stencil pass */
    float path_screen_to_ndc[3][3] = {{2.0f/w, 0, -1.0f}, {0, 2.0f/h, -1.0f}, {0, 0, 1.0f}};
    float path_combined[3][3] = {0};

    vg_lite_matrix_t identity = {0};
    vg_lite_identity(&identity);
    if (!path_matrix) path_matrix = &identity;

    mat3_multiply(path_screen_to_ndc, path_matrix->m, path_combined);

    /* Radial LUT entries are pre-quantized ramp stops - nearest fetch.
     * The descriptor set itself is allocated at emission time
     * (vg_lite_batch emit_draw_op). */
    VkSampler sampler = get_or_create_sampler(VG_LITE_FILTER_POINT);
    VkImageView lut_view = lut_int->swizzle_view ? lut_int->swizzle_view : lut_int->view;

    /* Push constant struct: matches radial.vert/frag layout (124B) */
    struct {
        float path_m[12];       /* mat3 as 3 vec4 columns (std140) - 48B */
        float radial_coef[12];  /* mat3 as 3 vec4 columns (std140) - 48B */
        int   spread_mode;      /* 4B */
        uint32_t paint_color;   /* 4B */
        int   target_width;     /* 4B */
        int   target_height;    /* 4B */
        int   lut_width;        /* 4B */
        int   lut_height;       /* 4B */
        int   blend_mode;       /* 4B */
    } pc_data = {0};

    pc_data.spread_mode = spread_mode;
    pc_data.target_width = target->width;
    pc_data.target_height = target->height;
    pc_data.lut_width = lut_image->width;
    pc_data.lut_height = lut_image->height;
    pc_data.blend_mode = (int)blend;

    /* Stencil pass: path_m = path_combined, radial_coef packed column-major */
    for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) {
        pc_data.path_m[j*4+i] = path_combined[i][j];
    }
    /* radial_coef[9] -> mat3 column-major:
     *   col0 = (StepXLin,    StepYLin,    ConstantLin)    = radial_coef[0..2]
     *   col1 = (StepXXRad,   StepYYRad,   StepXYRad)      = radial_coef[3..5]
     *   col2 = (StepXRad,    StepYRad,    ConstantRad)    = radial_coef[6..8] */
    for (int j = 0; j < 3; j++) for (int i = 0; i < 3; i++) {
        pc_data.radial_coef[j*4+i] = radial_coef[j*3 + i];
    }

    /* Stencil pass: shared stencil layer - push constant is the 48B
     * path_matrix only (first member of pc_data, std140 column packing,
     * no in-shader transpose in stencil.vert). */
    memcpy(op.stencil_pc, &pc_data, 48);
    op.stencil_pc_size = 48;

    /* Cover pass: bbox NDC corners via path_combined */
    float cover_verts[8];
    float corners[4][2] = {
        {(float)path->bounding_box[0], (float)path->bounding_box[1]},
        {(float)path->bounding_box[2], (float)path->bounding_box[1]},
        {(float)path->bounding_box[2], (float)path->bounding_box[3]},
        {(float)path->bounding_box[0], (float)path->bounding_box[3]}
    };
    for (int i = 0; i < 4; i++) {
        cover_verts[i*2]   = path_combined[0][0]*corners[i][0] + path_combined[0][1]*corners[i][1] + path_combined[0][2];
        cover_verts[i*2+1] = path_combined[1][0]*corners[i][0] + path_combined[1][1]*corners[i][1] + path_combined[1][2];
    }

    VkBuffer cover_vbo;
    VkDeviceMemory cover_vbo_mem;
    create_cover_vbo(cover_verts, &cover_vbo, &cover_vbo_mem);

    /* Cover pass: path_m = identity (bbox verts already NDC), radial_coef same */
    memset(&pc_data, 0, sizeof(pc_data));
    pc_data.spread_mode = spread_mode;
    pc_data.target_width = target->width;
    pc_data.target_height = target->height;
    pc_data.lut_width = lut_image->width;
    pc_data.lut_height = lut_image->height;
    pc_data.blend_mode = (int)blend;
    pc_data.path_m[0] = 1.0f;   /* identity col0 */
    pc_data.path_m[5] = 1.0f;   /* identity col1 */
    pc_data.path_m[10] = 1.0f;  /* identity col2 */
    for (int j = 0; j < 3; j++) for (int i = 0; i < 3; i++) {
        pc_data.radial_coef[j*4+i] = radial_coef[j*3 + i];
    }

    memcpy(op.cover_pc, &pc_data, sizeof(pc_data));
    op.cover_pc_size = sizeof(pc_data);

    VkPipeline cover_pipeline = vg_lite_vulkan_get_radial_cover_pipeline(vkfmt, vg_lite_blend_to_group(blend));
    if (!cover_pipeline) {
        destroy_buffer(vbo, vbo_mem);
        destroy_buffer(ibo, ibo_mem);
        destroy_buffer(cover_vbo, cover_vbo_mem);
        tess_geometry_free(&geom);
        vlc_path_free(&vlc_path);
        return VG_LITE_OUT_OF_MEMORY;
    }

    uint32_t index_count = geom.index_count;
    tess_geometry_free(&geom);
    vlc_path_free(&vlc_path);

    op.vbo = vbo;
    op.vbo_mem = vbo_mem;
    op.ibo = ibo;
    op.ibo_mem = ibo_mem;
    op.index_count = index_count;
    op.cover_vbo = cover_vbo;
    op.cover_vbo_mem = cover_vbo_mem;
    op.cover_ibo = g_vk_ctx.radial_cover_ibo;
    op.stencil_pipeline = vg_lite_vulkan_get_stencil_pipeline(nonzero);
    op.cover_pipeline = cover_pipeline;
    op.pipeline_layout = g_vk_ctx.radial_pipeline_layout;
    op.desc_layout = g_vk_ctx.radial_descriptor_layout;
    op.draw_sampler = sampler;
    op.draw_view = lut_view;
    op.pc_stages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    vg_lite_batch_enqueue(&op);

    return VG_LITE_SUCCESS;
}

static vg_lite_error_t draw_grad_internal(
    vg_lite_buffer_t *target,
    vg_lite_path_t *path,
    vg_lite_fill_t fill_rule,
    vg_lite_matrix_t *matrix,
    vg_lite_buffer_t *grad_image,
    vg_lite_matrix_t *grad_matrix,
    vg_lite_blend_t blend,
    int pattern_mode,
    vg_lite_color_t pattern_color)
{
    /* fill_rule: NON_ZERO routes the stencil pass through the shared
     * non-zero (INCR/DECR) stencil pipeline variant. Previously ignored
     * (always even-odd). */
    int nonzero = (fill_rule == VG_LITE_FILL_NON_ZERO);

    if (!target || !path || !grad_image) return VG_LITE_INVALID_ARGUMENT;
    if (!path->path || path->path_length == 0) return VG_LITE_INVALID_ARGUMENT;
    (void)pattern_color; /* unused - no COLOR mode in gradient shader */

    buffer_internal_t *grad_int = (buffer_internal_t *)grad_image->handle;
    if (!grad_int) return VG_LITE_INVALID_ARGUMENT;

    VlcPath vlc_path;
    vlc_path_init(&vlc_path);
    int cmd_count = vlc_parse_path(path, &vlc_path);
    if (cmd_count <= 0) {
        vlc_path_free(&vlc_path);
        return VG_LITE_INVALID_ARGUMENT;
    }

    TessGeometry geom;
    tess_geometry_init(&geom);
    int vtx_count = tessellate_path(&vlc_path, &geom);
    if (vtx_count <= 0 || geom.vertex_count == 0 || geom.index_count == 0) {
        tess_geometry_free(&geom);
        vlc_path_free(&vlc_path);
        return VG_LITE_SUCCESS;
    }
    geom_dump_tessellation(&geom, grad_matrix, target->width, target->height, "grad");

    VkFormat vkfmt = vg_lite_format_to_vk(target->format);
    vg_lite_vulkan_init_grad_pipeline(vkfmt);

    VkBuffer vbo = VK_NULL_HANDLE, ibo = VK_NULL_HANDLE;
    VkDeviceMemory vbo_mem = VK_NULL_HANDLE, ibo_mem = VK_NULL_HANDLE;
    create_vertex_buffer(geom.vertex_count, geom.index_count, &vbo, &vbo_mem, &ibo, &ibo_mem);
    upload_geom(vbo, vbo_mem, ibo, ibo_mem, &geom);

    buffer_internal_t *internal = (buffer_internal_t *)target->handle;
    /* Invalidate cached CPU data - GPU will render to this buffer */
    if (internal->cpu_cache) { free(internal->cpu_cache); internal->cpu_cache = NULL; }
    if (target->format == VG_LITE_A4) internal->a4_gpu_dirty = 1;
    if (target->format == VG_LITE_ARGB8888) internal->argb_gpu_dirty = 1;

    /* ---- Enqueue: capture all CPU-side state; Vulkan emission (4x MSRTSS
     * segment synthesis, descriptor set, pending-clear merge) is deferred
     * to vg_lite_batch_flush. ---- */
    vg_lite_batch_op_t op;
    vg_lite_batch_capture_common(&op, target, grad_int);
    op.type = VG_LITE_OP_DRAW_GRAD;

    /* RP-open / seed / pending-clear consumption moved to vg_lite_batch
     * (capture_common + emit_segment) - deferred to flush time. */

    float w = (float)target->width;
    float h = (float)target->height;
    float screen_to_ndc[3][3] = {{2.0f/w, 0, -1.0f}, {0, 2.0f/h, -1.0f}, {0, 0, 1.0f}};
    float path_combined[3][3] = {0};

    vg_lite_matrix_t identity = {0};
    vg_lite_identity(&identity);
    if (!matrix) matrix = &identity;
    mat3_multiply(screen_to_ndc, matrix->m, path_combined);

    /* Push constant struct: matches gradient.vert/frag layout.
     * mat3 stored as 3 vec4 columns (std140), path_m[j*4+i] = path_combined[i][j] */
    struct {
        float path_m[12];
        float grad_m[12];
        int   target_width;
        int   target_height;
        int   grad_width;
        int   grad_height;
        int   spread_mode;  /* 0=FILL, 1=PAD, 2=REPEAT, 3=REFLECT */
    } pc_data = {0};

    pc_data.target_width = target->width;
    pc_data.target_height = target->height;
    pc_data.grad_width = grad_image->width;
    pc_data.grad_height = grad_image->height;
    pc_data.spread_mode = pattern_mode;

    /* Stencil pass push constants: path_matrix = screen_to_ndc * user_matrix */
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            pc_data.path_m[j*4+i] = path_combined[i][j];

    /* Stencil pass: shared stencil layer - push constant is the 48B
     * path_matrix only (first member of pc_data, std140 column packing,
     * no in-shader transpose in stencil.vert). */
    memcpy(op.stencil_pc, &pc_data, 48);
    op.stencil_pc_size = 48;

    /* Gradient LUT: nearest fetch (pre-quantized ramp). The descriptor
     * set itself is allocated at emission time (vg_lite_batch
     * emit_draw_op). */
    VkSampler sampler = get_or_create_sampler(VG_LITE_FILTER_POINT);
    VkImageView grad_view = grad_int->swizzle_view ? grad_int->swizzle_view : grad_int->view;

    /* Cover pass: path_matrix = identity, grad_matrix maps screen pixel coords to texture UV.
     */

    if (!grad_matrix) grad_matrix = &identity;

    float grad_inv[3][3] = {0};
    float gm[3][3];
    for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) gm[i][j] = grad_matrix->m[i][j];
    if (!mat3_inverse(gm, grad_inv)) {
        grad_inv[0][0] = 1.0f; grad_inv[1][1] = 1.0f; grad_inv[2][2] = 1.0f;
    }

    float grad_norm[3][3] = {0};
    grad_norm[0][0] = grad_inv[0][0] / grad_image->width;
    grad_norm[0][1] = grad_inv[0][1] / grad_image->width;
    grad_norm[0][2] = grad_inv[0][2] / grad_image->width;
    grad_norm[1][0] = grad_inv[1][0] / grad_image->height;
    grad_norm[1][1] = grad_inv[1][1] / grad_image->height;
    grad_norm[1][2] = grad_inv[1][2] / grad_image->height;
    grad_norm[2][2] = 1.0f;

    float combined_pattern[3][3] = {0};
    memcpy(combined_pattern, grad_norm, sizeof(grad_norm));

    /* Compute bbox NDC corners using path_combined matrix for cover pass */
    float cover_verts[8];
    float corners[4][2] = {
        {(float)path->bounding_box[0], (float)path->bounding_box[1]},
        {(float)path->bounding_box[2], (float)path->bounding_box[1]},
        {(float)path->bounding_box[2], (float)path->bounding_box[3]},
        {(float)path->bounding_box[0], (float)path->bounding_box[3]}
    };
    for (int i = 0; i < 4; i++) {
        cover_verts[i*2]   = path_combined[0][0]*corners[i][0] + path_combined[0][1]*corners[i][1] + path_combined[0][2];
        cover_verts[i*2+1] = path_combined[1][0]*corners[i][0] + path_combined[1][1]*corners[i][1] + path_combined[1][2];
    }

    VkBuffer cover_vbo;
    VkDeviceMemory cover_vbo_mem;
    create_cover_vbo(cover_verts, &cover_vbo, &cover_vbo_mem);

    /* Cover pass push constants: path_matrix = identity (bbox verts are already NDC),
     * grad_matrix = combined_pattern */
    memset(&pc_data, 0, sizeof(pc_data));
    pc_data.target_width = target->width;
    pc_data.target_height = target->height;
    pc_data.grad_width = grad_image->width;
    pc_data.grad_height = grad_image->height;
    pc_data.spread_mode = pattern_mode;
    /* Cover pass */
    pc_data.path_m[0] = 1.0f;  /* identity col0 */
    pc_data.path_m[5] = 1.0f;  /* identity col1 */
    pc_data.path_m[10] = 1.0f; /* identity col2 */
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            pc_data.grad_m[j*4+i] = combined_pattern[i][j];

    memcpy(op.cover_pc, &pc_data, sizeof(pc_data));
    op.cover_pc_size = sizeof(pc_data);

    VkPipeline cover_pipeline = vg_lite_vulkan_get_grad_cover_pipeline(vkfmt, vg_lite_blend_to_group(blend));
    if (!cover_pipeline) {
        destroy_buffer(vbo, vbo_mem);
        destroy_buffer(ibo, ibo_mem);
        destroy_buffer(cover_vbo, cover_vbo_mem);
        tess_geometry_free(&geom);
        vlc_path_free(&vlc_path);
        return VG_LITE_OUT_OF_MEMORY;
    }

    uint32_t index_count = geom.index_count;
    tess_geometry_free(&geom);
    vlc_path_free(&vlc_path);

    op.vbo = vbo;
    op.vbo_mem = vbo_mem;
    op.ibo = ibo;
    op.ibo_mem = ibo_mem;
    op.index_count = index_count;
    op.cover_vbo = cover_vbo;
    op.cover_vbo_mem = cover_vbo_mem;
    op.cover_ibo = g_vk_ctx.grad_cover_ibo;
    op.stencil_pipeline = vg_lite_vulkan_get_stencil_pipeline(nonzero);
    op.cover_pipeline = cover_pipeline;
    op.pipeline_layout = g_vk_ctx.grad_pipeline_layout;
    op.desc_layout = g_vk_ctx.grad_descriptor_layout;
    op.draw_sampler = sampler;
    op.draw_view = grad_view;
    op.pc_stages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    vg_lite_batch_enqueue(&op);

    return VG_LITE_SUCCESS;
}

vg_lite_error_t vg_lite_draw_grad(vg_lite_buffer_t *target,
                                   vg_lite_path_t *path,
                                   vg_lite_fill_t fill_rule,
                                   vg_lite_matrix_t *matrix,
                                   vg_lite_linear_gradient_t *grad,
                                   vg_lite_blend_t blend)
{
    if (!grad || !grad->image.handle) return VG_LITE_INVALID_ARGUMENT;

    /* Linear gradient API has no spread_mode field; default to PAD.
     * Pass grad->matrix through unchanged - pattern API uses it
     * identically to draw_grad_internal (grad-local - screen).
     * Filter: the ramp LUT is pre-quantized - POINT (nearest) keeps the
     * byte-exact CPU-reference match; LINEAR would blur between entries. */
    return vg_lite_draw_pattern(target, path, fill_rule, matrix,
                                &grad->image, &grad->matrix, blend,
                                VG_LITE_PATTERN_PAD,
                                0, 0, VG_LITE_FILTER_POINT);
}

vg_lite_error_t vg_lite_draw_radial_grad(vg_lite_buffer_t *target,
                                          vg_lite_path_t *path,
                                          vg_lite_fill_t fill_rule,
                                          vg_lite_matrix_t *matrix,
                                          vg_lite_radial_gradient_t *grad,
                                          vg_lite_color_t paint_color,
                                          vg_lite_blend_t blend,
                                          vg_lite_filter_t filter)
{
    (void)paint_color; (void)filter;

    if (!target || !path || !grad) return VG_LITE_INVALID_ARGUMENT;
    if (!grad->image.handle) return VG_LITE_INVALID_ARGUMENT;
    if (!path->path || path->path_length == 0) return VG_LITE_INVALID_ARGUMENT;

    /* Compute the nine GPU coefficients for g = gLin + sqrt(gRad).
     * Follows gpu-vglite vg_lite_path.c L4759-4991. The GPU evaluates this
     * per pixel (px = screen-space pixel coordinate) and then applies the
     * spread mode in the normalized [0,1] domain (1.0 == r boundary),
     * matching the official hardware behavior and ThorVG's software path.
     *
     * The coefficient math uses the INVERSE of grad->matrix to map screen
     * pixels back into gradient-local space before applying the focal-point
     * radial equation. See FIXES.md #26. */
    float r  = grad->radial_grad.r;
    float fx = grad->radial_grad.fx;
    float fy = grad->radial_grad.fy;
    float centerX = grad->radial_grad.cx;
    float centerY = grad->radial_grad.cy;
    if (r <= 0.0f) r = 1.0f;

    /* inverse(grad->matrix): screen pixel -> gradient-local coord */
    float m[3][3];
    for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) m[i][j] = grad->matrix.m[i][j];
    float inv_m[3][3] = {0};
    if (!mat3_inverse(m, inv_m)) {
        inv_m[0][0] = 1.0f; inv_m[1][1] = 1.0f; inv_m[2][2] = 1.0f;
    }
    float m00 = inv_m[0][0], m01 = inv_m[0][1], m02 = inv_m[0][2];
    float m10 = inv_m[1][0], m11 = inv_m[1][1], m12 = inv_m[1][2];

    /* fx/fy here are focal offset from center (gpu-vglite convention) */
    float ofx = fx - centerX;
    float ofy = fy - centerY;

    /* Clamp focal point into the circle if it lies outside (vg11 spec pg125,
     * gpu-vglite L4733-4744): scale the offset by 0.9 * r / |offset|. */
    float focal_r2 = ofx*ofx + ofy*ofy;
    float r2 = r * r;
    if (focal_r2 > r2) {
        float scale = 0.9f * r / sqrtf(focal_r2);
        ofx *= scale;
        ofy *= scale;
    }

    float r2_fx2 = r2 - ofx*ofx;
    float r2_fy2 = r2 - ofy*ofy;
    float r2_fx2_2 = 2.0f * r2_fx2;
    float r2_fy2_2 = 2.0f * r2_fy2;
    float fxfy_2   = 2.0f * ofx * ofy;
    float r2_fx2_fy2   = r2_fx2 - ofy*ofy;
    if (fabsf(r2_fx2_fy2) < 1e-12f) r2_fx2_fy2 = (r2_fx2_fy2 >= 0) ? 1e-12f : -1e-12f;
    float r2_fx2_fy2sq = r2_fx2_fy2 * r2_fx2_fy2;

    /* cx/cy are the gradient-local coord of screen pixel (0,0) center, minus
     * focal, i.e. the constant term of (F(x) - focalX) at pixel origin. */
    float cx = 0.5f*(m00 + m01) + m02 - fx;
    float cy = 0.5f*(m10 + m11) + m12 - fy;

    /* gLin coefficients (3) */
    float rgStepXLin    = (m00*ofx + m10*ofy) / r2_fx2_fy2;
    float rgStepYLin    = (m01*ofx + m11*ofy) / r2_fx2_fy2;
    float rgConstantLin = (cx*ofx + cy*ofy) / r2_fx2_fy2;

    /* gRad coefficients (6) */
    float rgStepXXRad = (m00*m00*r2_fy2 + m10*m10*r2_fx2 + m00*m10*fxfy_2) / r2_fx2_fy2sq;
    float rgStepYYRad = (m01*m01*r2_fy2 + m11*m11*r2_fx2 + m01*m11*fxfy_2) / r2_fx2_fy2sq;
    float rgStepXYRad = (m00*m01*r2_fy2_2 + m10*m11*r2_fx2_2 + (m00*m11 + m01*m10)*fxfy_2) / r2_fx2_fy2sq;
    float rgStepXRad  = (m00*cx*r2_fy2_2 + m10*cy*r2_fx2_2 + (m00*cy + m10*cx)*fxfy_2) / r2_fx2_fy2sq;
    float rgStepYRad  = (m01*cx*r2_fy2_2 + m11*cy*r2_fx2_2 + (m01*cy + m11*cx)*fxfy_2) / r2_fx2_fy2sq;
    float rgConstantRad = (cx*cx*r2_fy2 + cy*cy*r2_fx2 + cx*cy*fxfy_2) / r2_fx2_fy2sq;

    /* Pack into radial_coef[9] in mat3 column-major order (matches radial.frag):
     *   col0 = (StepXLin,    StepYLin,    ConstantLin)
     *   col1 = (StepXXRad,   StepYYRad,   StepXYRad)
     *   col2 = (StepXRad,    StepYRad,    ConstantRad) */
    float radial_coef[9];
    radial_coef[0] = rgStepXLin;     radial_coef[1] = rgStepYLin;     radial_coef[2] = rgConstantLin;
    radial_coef[3] = rgStepXXRad;    radial_coef[4] = rgStepYYRad;    radial_coef[5] = rgStepXYRad;
    radial_coef[6] = rgStepXRad;     radial_coef[7] = rgStepYRad;     radial_coef[8] = rgConstantRad;

    /* Map public spread mode enum to shader internal mode:
     *   VG_LITE_GRADIENT_SPREAD_FILL    = 0     -> shader 0
     *   VG_LITE_GRADIENT_SPREAD_PAD     = 0x1C00-> shader 1
     *   VG_LITE_GRADIENT_SPREAD_REPEAT  = 0x1C01-> shader 2
     *   VG_LITE_GRADIENT_SPREAD_REFLECT = 0x1C02-> shader 3 */
    int shader_spread = 0;
    switch (grad->spread_mode) {
        case VG_LITE_GRADIENT_SPREAD_FILL:    shader_spread = 0; break;
        case VG_LITE_GRADIENT_SPREAD_PAD:     shader_spread = 1; break;
        case VG_LITE_GRADIENT_SPREAD_REPEAT:  shader_spread = 2; break;
        case VG_LITE_GRADIENT_SPREAD_REFLECT: shader_spread = 3; break;
        default: shader_spread = 0; break;
    }

    return draw_radial_internal(target, path, fill_rule, matrix,
                                &grad->image, radial_coef, shader_spread, blend);
}
