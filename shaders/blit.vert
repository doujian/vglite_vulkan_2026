#version 450
#extension GL_EXT_scalar_block_layout : enable

/* OBB-driven blit vertex shader (the ONLY blit vertex shader).
 * Reads 4 corner NDC positions via push constants and generates a quad
 * via TRIANGLE_STRIP (4 vertices).
 * The tight OBB path feeds the transformed source corners; the
 * "fullscreen" path feeds an axis-aligned quad covering the target
 * ((-1,-1),(1,-1),(1,1),(-1,1)).
 * UVs computed from frag_pos via the shader matrix. */

/* Shared push constant block (92B, one vkCmdPushConstants call).
 * Uses scalar block layout: vec4 aligns to its scalar component (4B),
 * so no pad field needed — corners follows flags immediately.
 *   matrix     @0   (48B, col-major)
 *   color      @48  (FRAGMENT reads)
 *   image_mode @52  (FRAGMENT reads)
 *   flags      @56  (FRAGMENT reads)
 *   corners    @60  (32B, VERTEX reads)
 * blend_mode/filter_mode removed: handled by pipeline/sampler state. */
layout(push_constant, scalar) uniform BlitParams {
    mat3 matrix;
    uint color;
    int  image_mode;
    int  flags;
    vec4 corners[2];
} pc;

layout(location = 0) out vec2 src_uv;

void main()
{
    /* corners packed as: corners[0] = (v0.x, v0.y, v1.x, v1.y)
     *                    corners[1] = (v2.x, v2.y, v3.x, v3.y)
     * v0=src(0,0) v1=src(w,0) v2=src(w,h) v3=src(0,h) */
    vec2 v0 = pc.corners[0].xy;
    vec2 v1 = pc.corners[0].zw;
    vec2 v2 = pc.corners[1].xy;
    vec2 v3 = pc.corners[1].zw;

    /* TRIANGLE_STRIP order: v0, v3, v1, v2
     * Generates: (v0,v3,v1) + (v3,v1,v2) — both CCW, covers the quad. */
    vec2 strip[4] = vec2[4](v0, v3, v1, v2);

    vec2 pos = strip[gl_VertexIndex];
    gl_Position = vec4(pos, 0.0, 1.0);

    /* Compute UV: NDC -> screen [0,1] -> source UV */
    vec2 frag_pos = pos * 0.5 + 0.5;
    src_uv = (pc.matrix * vec3(frag_pos, 1.0)).xy;
}
