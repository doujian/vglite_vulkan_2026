#version 450

/* Shared stencil pass vertex shader (all draw families: plain fill,
 * pattern, linear/radial gradient). The stencil pass consumes ONLY path
 * geometry - never paint - so the push constant is a single mat3
 * path_matrix (48B, std140 = 3 vec4 columns, column-major, NO transpose
 * in the shader; the CPU packs path_m[j*4+i] = combined[i][j]).
 * Color write is disabled on the stencil pipelines; every pipeline needs
 * a fragment stage (shaders/stencil.frag, empty main()).
 */
layout(push_constant) uniform StencilPushConstants {
    mat3 path_matrix;
} pc;

layout(location = 0) in vec2 in_pos;

void main()
{
    vec3 transformed = pc.path_matrix * vec3(in_pos, 1.0);
    gl_Position = vec4(transformed.xy, 0.0, 1.0);
}
