# vglite_by_vulkan

VGLite API implementation based on Vulkan. Provides `vg_lite_clear`, `vg_lite_blit`, `vg_lite_draw`, and related functionality using Vulkan graphics pipeline, compatible with the VGLite API interface.

## Architecture

```
inc/vg_lite.h            - VGLite public API declarations
inc/vg_lite_util.h       - Utility API declarations
src/vg_lite.c            - Main API implementation (clear, blit, init, finish, matrix, vg_lite_init_path)
src/vg_lite_vulkan.c     - Vulkan device/context/pipeline/scissor managementsrc/vg_lite_vulkan.h     - Vulkan context, buffer_internal_t, scissor state
src/vg_lite_draw.c       - Path drawing (fill, stroke, pattern, gradient)
src/vg_lite_batch.c      - Deferred command emission (op queue + flush-time renderpass synthesis)
src/vg_lite_batch.h      - Batch op types/struct and queue API
src/vg_lite_gradient.c   - Linear/radial gradient texture generation
src/vg_lite_format.c     - Pixel format conversion (format→Vulkan mapping, bpp)
src/vg_lite_math.h       - 3x3 matrix helpers (mat3_multiply, mat3_inverse)
src/vlc_parser.c         - VLC path data parser (S8/S16/S32/FP32, absolute+relative opcodes)
src/tessellator.c        - Path tessellation (triangulation, even-odd/non-zero fill)
src/shader_loader.c      - Runtime .spv file loader (multi-path search, replaces embedded headers)
src/shader_loader.h      - Shader loader API: load_shader_module()
shaders/blit.vert        - Blit vertex shader (the ONLY one: OBB quad, TRIANGLE_STRIP 4 verts from push-constant corners; the "fullscreen" blit feeds an axis-aligned target-covering quad)
shaders/blit_native.frag - Blit fragment shader (OBB quad pipelines, no UV discard)
shaders/blit_native_fs.frag - Blit fragment shader (fullscreen-quad pipelines, discards out-of-bounds UVs)
shaders/draw.vert        - Draw vertex shader (cover pass)
shaders/draw.frag        - Draw fragment shader
shaders/stencil.vert     - Shared stencil pass vertex shader (ALL draw families; PC = single 48B mat3 path_matrix, std140 columns, no transpose)
shaders/stencil.frag     - Null stencil fragment shader (empty main - colorWriteMask=0; every pipeline needs a frag stage)
shaders/gradient.vert    - Linear gradient vertex shader
shaders/gradient.frag    - Linear gradient fragment shader
shaders/pattern.vert     - Pattern fill vertex shader
shaders/pattern.frag     - Pattern fill fragment shader
shaders/radial.vert      - Radial gradient vertex shader (dedicated pipeline)
shaders/radial.frag      - Radial gradient fragment shader (GPU g = gLin + sqrt(gRad) + [0,1] spread + 1D LUT)
shaders/upload_tiled.comp - Unified tiled upload compute shader (src SSBO byte reads -> formatless uimage2D imageStore, requires shaderStorageImageWriteWithoutFormat)
util/util.c              - Test utility: expected buffer, gen_image, pack/read pixel, CPU gradient sim
util/vg_lite_util.c      - PNG save/load, buffer allocation helper
util/Common.h            - Shared test macros (CHECK_ERROR, IS_ERROR)
docs/vg_lite_draw.md     - vg_lite_draw API documentation
```

## Supported Features

- **vg_lite_init / vg_lite_close** - Vulkan device initialization and cleanup
- **vg_lite_allocate / vg_lite_free** - Buffer allocation via Vulkan memory
- **vg_lite_clear** - Full or rectangle clear with solid color
- **vg_lite_blit** - Blit with 3x3 matrix transform, format conversion, blend modes
- **OBB blit optimization** - All blits rasterize an OBB quad via the single `blit.vert` vertex shader; with the OBB switch on, the quad is the tight transformed source OBB, reducing rasterized fragments by up to 17x for small sources (runtime switch via `vg_lite_set_blit_obb_mode()`; off = axis-aligned quad covering the target)
- **vg_lite_draw** - Path fill with tessellation (EVEN_ODD / NON_ZERO fill rules; blend modes via per-blend cover pipeline)
- **vg_lite_init_path** - Programmatic path creation (bounding box, quality, format, data)
- **vg_lite_draw_grad** - Linear gradient fill with dedicated Vulkan shaders
- **vg_lite_draw_radial_grad** - Radial gradient fill
- **vg_lite_draw_pattern** - Pattern image fill with transform and blend; fill rules EVEN_ODD/NON_ZERO (non-zero via front/back stencil INCR/DECR, see docs/pattern_fillrule_color_design.md); `color` parameter tints the sampled texel (0 = identity)
- **vg_lite_set_CLUT** - 256-entry color lookup table for INDEX_8 format
- **Scissor clip** - vg_lite_set_scissor, vg_lite_scissor_rects (multi-rect), enable/disable
- **Matrix ops** - identity, translate, scale, rotate
- **Blend modes**: NONE, SRC_OVER, DST_OVER, SRC_IN, DST_IN, MULTIPLY, SCREEN, DARKEN, LIGHTEN, ADDITIVE, SUBTRACT, NORMAL_LVGL, ADDITIVE_LVGL, SUBTRACT_LVGL, MULTIPLY_LVGL, OpenVG premultiplied modes
- **Image modes**: NONE (color only), NORMAL, MULTIPLY, STENCIL, RECOLOR
- **Pixel formats**: RGBA8888, BGRA8888, ARGB8888, ABGR8888, RGBX8888, BGRX8888, RGB565, BGR565, RGBA4444, BGRA4444, RGBA5551, BGRA5551, ARGB1555, ABGR1555, A8, A4, L8, INDEX_8, VG_LITE_R8G8B8_SRGB (true 24bpp: packed [R,G,B] bytes, byte layout identical to the Vulkan image, no alpha — opaque; hardware sRGB→linear decode on sample; source-only — not a render target. NO shadow buffer: LINEAR = direct host mapping per rowPitch, OPTIMAL = staging upload/download. No fallback: `vg_lite_allocate` FAILS with `VG_LITE_NOT_SUPPORT` and a clear message when the device has no VK_FORMAT_R8G8B8_SRGB image for the requested tiling — e.g. lavapipe)
- **Filters**: POINT, LINEAR, BI_LINEAR
- **VLC path opcodes**: MOVE/LINE/QUAD/CUBIC (absolute + relative), END (auto-close)

### Blit Path

All blits use the native path with a single OBB-quad vertex shader (`blit.vert`): the `VGLITE_BLIT_OBB`-on path feeds the transformed source-OBB corners, the off path an axis-aligned quad covering the whole target; both are 4-vertex TRIANGLE_STRIP quads. The fragment shader is `blit_native.frag` for OBB quads / `blit_native_fs.frag` (UV discard) for fullscreen quads, with Vulkan hardware pipeline blend (e.g. SRC_OVER = ONE, ONE_MINUS_SRC_ALPHA). `vg_lite_blit` is fixed 1x: blit-only segments render in a plain no-MSAA render pass with mode-1 no-msaa pipelines; mixed draw+blit segments render in the 4x MSRTSS render pass with mode-2 native-MSAA blit pipelines. Pipelines are cached per (VkFormat, blend group); render passes are generic per format. Single-channel targets are handled by shader output flags (A8 -> alpha, L8 -> luminance) and seed through identity views. The legacy shader-blend path (`blit.frag`) was deleted (dead since the native-blend migration).

### Shared Stencil Layer

All four draw families (plain fill, pattern, linear gradient, radial gradient) share ONE stencil layer for the first pass of the two-pass stencil→cover scheme: a single pipeline pair (`shaders/stencil.vert` + null `shaders/stencil.frag`) whose layout has 0 descriptor sets and one 48B push constant — the `path_matrix` (std140 column packing, no in-shader transpose). The stencil pass consumes only path geometry, never paint, so no per-family shader/layout cloning is needed. The fill rule selects the variant: EVEN_ODD = passOp INVERT with 0x01 masks; NON_ZERO = front INCREMENT_AND_WRAP / back DECREMENT_AND_WRAP with writeMask 0xFF (sign-agnostic under cull NONE). All families honor `fill_rule` this way (plain draw / gradient previously ignored it). The pair is invalidated with every other pipeline on the MSAA sample-count switch and rebuilt lazily.

### Deferred Batch Emission (op queue)

`vg_lite_blit` / `vg_lite_draw*` calls do **not** emit Vulkan commands directly. Each call captures all CPU-side state (matrices/push constants, pipeline handles, buffer handles, scissor, pending-clear snapshot) into a `vg_lite_batch_op_t` and enqueues it (`src/vg_lite_batch.c`). Emission happens at flush time (`vg_lite_finish`, `vg_lite_flush`, `vg_lite_close`, or a forced drain), where the queue is split into same-target segments:

- **Blit-only segments** render in one 1x no-MSAA render pass (mode-1 no-msaa pipelines) — consecutive blits to the same target share a single RP.
- **Segments containing any draw op** render in ONE 4x MSRTSS render pass (mode-2 native-MSAA blit pipelines + draw pipelines, single subpass).
- Per segment: MSAA state of the target and all sources is resolved (dedup by buffer), host-write → shader-read barriers are inserted per unique source image, and the MSRTSS seed (`vkCmdCopyImage`, still used by the draw path and `seed_msaa`) runs before RP begin when needed. A 1x segment marks the next MSRTSS segment for re-seed.
- Safety drains (`vg_lite_batch_drain_if_referenced`) flush ops referencing a buffer before `vg_lite_free`, CPU sync/read paths (`vg_lite_buffer_write`, `vg_lite_buffer_read_ptr`, A4/ARGB sync), `vg_lite_upload_buffer(s)` and MSAA state invalidation — preserving API-order semantics.

### Delayed Clear Optimization

Fullscreen `vg_lite_clear` (rect==NULL or covers entire target) is deferred — no GPU operations are executed immediately. The clear color is stored as pending state on the target buffer. When the next `vg_lite_blit` or `vg_lite_draw` targets the same buffer, the clear is snapshotted into the enqueued op and merged into the segment's render pass at flush time:

- **no-MSAA segments (blit-only)**: clear and blits share a single render pass (saves 1 RP open/close).
- **MSRTSS segments (any draw op)**: the pending clear is consumed by the render pass itself — fullscreen clear via `loadOp=CLEAR`, partial clear via `vkCmdClearAttachments` right after RP begin (all MSRTSS attachments are 1x).
- **Flush points**: `vg_lite_finish`, `vg_lite_flush` and `vg_lite_buffer_read_ptr` automatically flush any unconsumed pending clear (and any queued ops).
- **Partial clear** (rect != fullscreen): also deferred into the next render pass; unconsumed ones are flushed at the flush points above.

### Runtime MSAA Sample Count (2x / 4x)

The MSAA sample count is runtime-configurable between 2x and 4x (default 4x):

- `vg_lite_set_msaa_samples(2|4)` — public API. Switching tears down all cached MSAA render passes, per-buffer MSAA attachments (tracked via a buffer registry) and pipelines; they are rebuilt lazily on the next draw. Requests are clamped to what the device supports (`framebufferColor/Depth/StencilSampleCounts`).
- Env var `VGLITE_MSAA_SAMPLES=2|4` — selects the sample count at `vg_lite_init` time.
- Render passes, MSAA attachments and pipeline multisample state all read the global `g_msaa_samples`; shaders have no sample-count assumptions.

### Runtime Feature Switches (Tiling × OBB — single build)

The two remaining former compile-time feature axes are **runtime switches** now — one build covers all 4 configurations (see `docs/runtime_switch_design.md`; the blit-MSAA axis was removed: `vg_lite_blit` is fixed 1x):

| Axis | Env var (initial value at `vg_lite_init`) | Runtime API | Getter | Default |
|------|-------------------------------------------|-------------|--------|---------|
| Target tiling | `VGLITE_TARGET_OPTIMAL=0\|1` | `vg_lite_set_target_tiling()` | `vg_lite_get_target_tiling()` → `VG_LITE_TILED`/`VG_LITE_LINEAR` | LINEAR |
| Blit geometry | `VGLITE_BLIT_OBB=0\|1` | `vg_lite_set_blit_obb_mode()` | `vg_lite_get_blit_obb_mode()` | OBB quad |

Notes:
- Tests that want "the tiling under test" assign `buffer.tiled = vg_lite_get_target_tiling()` before `vg_lite_allocate`; the tiling switch only affects later allocations.
- Dump routing (`dump_lin_obb/` … `dump_opt_noobb/`) composes the directory name from the live switch state at save time.
- Sweep all 4 runtime configurations against one build: `.\run-tests.ps1 -All -Matrix` (Windows) or set the two env vars per run.

### MSRTSS (Multisampled Render to Single Sampled) — required

MSRTSS via `VK_EXT_multisampled_render_to_single_sampled` is the **only** MSAA mechanism: the backend renders with N-sample rasterization into 1x attachments (the hardware loads the 1x content replicated to all samples at render-pass begin and resolves back to 1x at store). The legacy 4x sidecar path (4x color attachment + explicit fullscreen-triangle seed) has been removed.

- `vg_lite_init` **fails** with a clear error message when the driver does not expose `VK_EXT_multisampled_render_to_single_sampled` (e.g. the Intel Windows driver). Run the tests on a driver that has it — e.g. lavapipe (Mesa software rasterizer): `VK_DRIVER_FILES=<path>\lvp_icd.x86_64.json` (`run-tests.ps1` auto-detects `%USERPROFILE%\tools\mesa\extracted\x64\`).
- Verified on lavapipe: full suite passes on all 4 runtime configurations of the single build (swept via env vars). One confirm run on a real tile-based GPU is still recommended before production.


## Build

Requirements:
- CMake 3.16+
- Vulkan SDK (or llvmpipe software renderer)
- glslangValidator (for SPIR-V shader compilation)

```bash
./build.sh          # Build
./build.sh clean    # Clean rebuild
./build.sh test     # Build and run tests with Vulkan validation layer
./build.sh run      # Build and run tests
```

There are **no feature compile flags** — Tiling / OBB are runtime switches (see above). A single build covers the full 4-configuration matrix (`vg_lite_blit` is fixed 1x).

### Buffer Tiling Mode

The backend supports two image tiling modes, selected at runtime via `vg_lite_set_target_tiling()` (initial value: env `VGLITE_TARGET_OPTIMAL=0|1`, read at `vg_lite_init`):

| Mode | Switch | Memory Type | Description |
|------|--------|-------------|-------------|
| LINEAR (default) | `vg_lite_set_target_tiling(0)` | HOST_VISIBLE | CPU-direct pointer access, original behavior |
| OPTIMAL | `vg_lite_set_target_tiling(1)` | DEVICE_LOCAL | GPU-private memory, staging transfer for CPU access |

```bash
# Single build; pick the tiling per run via env (or API inside the test)
cmake -B build
cmake --build build
VGLITE_TARGET_OPTIMAL=1 ./build/tests/test_optimal_roundtrip
```

In OPTIMAL mode, CPU access to buffer pixels goes through staging buffers via:
- `vg_lite_buffer_write(buf, src)` — upload
- `vg_lite_buffer_download(buf, dst)` — download
- `vg_lite_buffer_read_ptr(buf)` — cached read-only pointer

Test PNG/raw outputs are automatically routed to configuration-specific subdirectories (`dump_<lin|opt>_<obb|noobb>/`, composed from the live switch state at save time).

### Shader System

Shaders are compiled from `shaders/*.vert`, `shaders/*.frag` and `shaders/*.comp` to SPIR-V `.spv` files at build time (output: `build/spv/`). At runtime, `shader_loader.c` loads `.spv` files via `load_shader_module()` with multi-path search:

1. `SPV_SEARCH_PATH` environment variable
2. `./spv/` (current working directory)
3. `<exe_dir>/spv/`
4. `<exe_dir>/../spv/`
5. `<exe_dir>/../../spv/`

This allows shader modifications without recompiling C code �?just rebuild shaders and rerun.

## Tests

| Test | Description | Status |
|------|-------------|--------|
| test_clear | Full buffer clear with golden verification | PASS (100%) |
| test_clear_unit | Clear unit test with expected buffer | PASS (100%) |
| test_clear_dl | 1920x1080 RGB565 clear | PASS |
| test_align16 | 16-pixel alignment check | PASS |
| test_draw_image | 475 cases: 5x5 src/tgt format matrix x image modes x filters x blends (NONE, SRC_OVER) | PASS (0 pixel failures) |
| test_recolor | RECOLOR mode with rotate/scale/translate | PASS |
| test_tiled | Tiled rendering test | PASS |
| test_gfx1 | Full buffer clear | PASS |
| test_gfx2 / test_gfx3 | Scale/rotate path draw | PASS |
| test_gfx21 | Golden image verification | PASS |
| test_blend_premultiply | Premultiply SRC_OVER blend | PASS |
| test_patternFill | Pattern fill with image transform | PASS |
| test_imgIndex | INDEX_8 CLUT blit | PASS |
| test_uploadBuffer | vg_lite_upload_buffer (BGRA8888/RGB565/L8, odd user stride; LINEAR buffers go through the staging + CopyBufferToImage path) | PASS |
| test_uploadTiled | vg_lite_upload_buffer into TILED (OPTIMAL) buffers: single formatless-imageStore compute path, verified identical to linear upload (BGRA8888/RGBA8888/RGB565/L8) | PASS |
| test_sft_clear | 3 cases: rectangle clear, multi-clear | PASS |
| test_tiger | Tiger vector rendering with golden comparison | PASS |
| test_linearGrad | Linear gradient with CPU-vs-GPU verification | PASS (153600/153600 = 100%) |
| test_gradient | 5 blend modes + 18 color count variations | PASS (23/23) |
| test_scissor | Scissor clip test: clear + draw within scissor region | PASS |
| test_radialGrad | Radial gradient, 4 spread modes (PAD/REPEAT/REFLECT/FILL) | PASS (307200/307200 each) |
| test_imgA8 | A8 source image blit | PASS |
| test_imgA4 | A4 packed alpha mask blit (GPU-expanded to R8) | PASS |
| test_imgSrgb | sRGB-class source blit (VG_LITE_R8G8B8_SRGB + OPENVG_s* formats; R8G8B8_SRGB case skips-with-PASS when the driver lacks VK_FORMAT_R8G8B8_SRGB images, e.g. lavapipe) | PASS |
| test_optimal_roundtrip | landscape.raw upload (OPTIMAL) → download → byte-exact compare + png dump; download path switchable via `VGLITE_DOWNLOAD_COPY_IMAGE` macro (0=staging buffer, 1=`vkCmdCopyImage`→host-visible LINEAR staging image via `vg_lite_buffer_download_image`) | PASS (480000/480000 both paths, 4 configs) |
| test_optimal_dump_recover | landscape.raw → OPTIMAL → raw memory dump → de-tile (linear/microtile autodetect) → byte-exact compare | PASS (480000/480000, 4 configs) |
| test_rotate | Rotate blit (RGB565) | PASS (fixed: discard out-of-bounds UVs) |
| test_scale | Scale blit with golden comparison | PASS |
| test_blit_multi | Multiple blits to single target | PASS |
| test_blit_accum | Blit accumulation (deferred batching) | PASS |
| test_blit_chain | Sequential blit chain A→B→C | PASS |
| test_blit_mixed | Mixed format blits to shared target | PASS |
| test_blit_switch | 9 blits to A, then blit A→B | PASS |
| test_blit_perf | OBB vs fullscreen perf comparison (GPU timestamps) | PASS |
| test_blit_draw | Blit→draw seed_msaa RP transition | PASS |
| test_multi_draw | Multi-path draw with gradient (RGB565→BGR565 fallback on Windows) | PASS |
| test_bgr565_clear | BGR565 color encoding self-check (skips RGB565 if unsupported) | PASS |
| test_glyphs2 | CTS glyphs rendering | PASS |
| test_sft_blit | Full blend mode coverage | FAIL (pre-existing, crash) |
| test_vector | CTS vector polygon (256x256, golden .raw compare) | PASS (100%) |
| test_clock | CTS clock face (320x480, golden .raw compare) | PASS (100%) |
| test_ui | CTS ui icons + translucent highlight (golden .raw compare) | PASS (100%) |
| test_uploadBatch | vg_lite_upload_buffers batch API: mixed 6-buffer batch (linear/tiled × formats), single staging + single submit, byte-exact download compare | PASS |
| test_msaaSwitch | Runtime MSAA 2x/4x switching (vg_lite_set_msaa_samples): pipeline/attachment invalidation, draw across switches | PASS |
| test_roundrect | Rounded-rect path fill (identity/rotate 30°+scale 0.8/translucent SRC_OVER) + inner-rect multi-path draw | PASS |
| test_fillrule_pattern | draw_pattern fill_rule (EVEN_ODD/NON_ZERO: overlap/donut/triple-nesting/mirror) + color tint (0/identity/half), analytic point sampling | PASS |

**Summary: 48 PASS / 1 FAIL**

Note: on some machines test_gfx3 and test_imgIndex also fail locally (pre-existing, unrelated to current HEAD).

Tiled buffers: `vg_lite_allocate` with `buffer->tiled = VG_LITE_TILED` (single-plane >=8bpp formats) creates a `VK_IMAGE_TILING_OPTIMAL`, device-local, unmapped image. The creation combo is decided once at allocate time by a capability probe chain, so upload never re-probes: (1) if the device supports OPTIMAL+STORAGE+MUTABLE_FORMAT, the image carries STORAGE usage (packed 16bpp images are created as R16_UINT views-compat so STORAGE is available, sampling views keep the original format) and `vg_lite_upload_buffer` fills it via the single `shaders/upload_tiled.comp`: user rows are packed into a staging SSBO, the compute shader reads bytes/halfwords/words per `bytes_per_pixel` and writes them through a formatless `uimage2D` (R32/R16/R8_UINT storage view, requires `shaderStorageImageWriteWithoutFormat`) — the hardware resolves tile addressing; 32bpp, 16bpp (RGB565 family) and 8bpp formats are supported. (2) On devices without OPTIMAL+STORAGE support the image is created in the real format with base usage and upload goes through a staging + `vkCmdCopyBufferToImage` path. (3) If even base OPTIMAL is rejected, allocation degrades to LINEAR. Set `VGLITE_DISABLE_STORAGE_UPLOAD=1` to force path (2) for testing.

## Geometry Dump & Visualizer

Optional debugging tooling for `vg_lite_draw` path rendering (tessellation output) and `vg_lite_blit` rasterized geometry:

1. **Dump** — set `VGLITE_DUMP_GEOMETRY` before running a test:
   - unset/empty: inactive (zero overhead)
   - `1`/`on`: records appended to `<dumpdir>/geometry_dump.txt`
   - `<name>`: records appended to `<dumpdir>/<name>`

   Each draw call appends a `DRAW` record with the post-transform tessellation result of one draw call (`fill`/`pattern`/`radial`/`grad` call site): vertices (`V`), triangle indices (`T`), the cover-pass oriented quad (`C`, path-bbox corners transformed by the user matrix — exactly what the shader's cover pass rasterizes), its axis-aligned envelope (`B`), and the target framebuffer size (`F`).

   Each blit call appends a `BLIT` record with the geometry actually rasterized, in destination pixel space (y-down, 1:1 with the framebuffer):
   - `BLIT <seq> obb` — the 4 source corners (0,0)(w,0)(w,h)(0,h) transformed by the blit matrix (same math as `compute_blit_obb`, before NDC conversion): `V 4` + `T 2 0 3 1 1 3 2` — triangles (v0,v3,v1) and (v1,v3,v2), exactly what Vulkan rasterizes (`blit.vert` feeds the 4 corners as a TRIANGLE_STRIP in order v0,v3,v1,v2; diagonal v1–v3), `C` = the same 4 corners, `B` = their AABB.
   - `BLIT <seq> fullscreen` — the fullscreen quad's corners mapped back from NDC to pixels: `V 4` + `T 2 0 3 1 1 3 2` (the `blit.vert` quad (-1,-1),(1,-1),(1,1),(-1,1) in NDC — the target bounds (0,0)(w,0)(w,h)(0,h) in pixels), `C` = the 4 screen corners, `B` = the full target.

   Per-record triangle count in any dump file = the first number after the `T` (e.g. `T 2 ...` = 2 triangles), so counts can be read straight from the dump without running the visualizer.

   `DRAW` and `BLIT` records share one increasing sequence counter and interleave in the same dump file.

2. **Visualizer** — `geom_visualizer <dump_file> [output.png] [selection] [noaabb]` (pure C99, builds on Linux/Windows):
   - `all` (default): all records aggregated into one PNG
   - `each`: one PNG per record (`<base>_<seq>.png`)
   - list, e.g. `1,3` or `1-2`: only those records (DRAW or BLIT) aggregated
   - `blit`: only BLIT records aggregated (DRAW records skipped)
   - `noaabb`: optional flag token (case-insensitive), combinable with any selection token in any order (e.g. `... out.png blit noaabb`) — suppresses the orange dashed AABB rectangles. Default (absent) keeps drawing them.

   Every rendered PNG also gets a sidecar summary `<outpng-basename>.txt` with per-kind counts (`DRAW records/triangles`, `BLIT records/triangles`), the total, and one line per selected record (`seq <n> <kind>: <triangles> triangles`). The same summary is printed to stdout.

   Canvas size comes from the `F` line with 1:1 coordinate-to-pixel mapping, so the PNG aligns pixel-perfect with the test's own framebuffer output (triangles translucent + wireframe, AABB orange dashed, cover quad yellow, vertices white dots). For BLIT records the triangle fill/wireframe shows the rasterized blit area and the yellow quad the OBB (or screen) corners.

3. **One-command blit visualization** — `tests/run_blit_vis.ps1` (Windows PowerShell) runs a single test with geometry dumping enabled (lavapipe ICD set automatically if unset), then renders only that run's BLIT records into one PNG:
   ```
   powershell -File tests/run_blit_vis.ps1 -Test test_blit_switch [-OutDir <dir>]
   ```
   The PNG lands at a predictable path next to the test exe: `build/tests/Debug/<test>_blit_vis.png` (pass `-OutDir` to redirect). The script deletes stale `geometry_dump.txt` files first so the PNG is guaranteed to show only this run's blit OBBs, and prints the absolute PNG and dump paths on success.
   On Linux use `tests/run_blit_vis.sh` (bash equivalent: `tests/run_blit_vis.sh -Test <name> [-OutDir <dir>]`, or positional `tests/run_blit_vis.sh <name>`; `RUN_BLIT_VIS_ROOT` overrides the repo root). It never sets `VK_DRIVER_FILES` itself — for a software driver (lavapipe/swiftshader) export it before running.

## Expected Buffer Tracker

The test framework includes a CPU-side `vg_lite_expected_buffer_t` that mirrors GPU operations for pixel-accurate verification:

```c
vg_lite_expected_buffer_t *eb = vg_lite_expected_create(width, height, format);
vg_lite_expected_clear(eb, rect, color);
vg_lite_expected_blit(eb, &src, &matrix, blend, filter, image_mode, flags, color, clut);
vg_lite_expected_draw_grad(eb, &path, fill_rule, &path_matrix, &grad_image, &grad_matrix, blend);
int result = vg_lite_expected_verify(eb, &gpu_buf, tolerance);
vg_lite_expected_destroy(eb);
```

`vg_lite_expected_draw_grad` provides CPU-side gradient simulation with point-in-polygon fill test, matrix transform chain, LINEAR texture sampling, and blend mode support for verification against GPU output.

## License

Proprietary
