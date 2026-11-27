#version 450

/* Null fragment shader for the shared stencil pipelines. The stencil
 * pass writes no color (colorWriteMask = 0) - Vulkan requires a fragment
 * stage on every graphics pipeline, so this is an empty main().
 */
void main()
{
}
