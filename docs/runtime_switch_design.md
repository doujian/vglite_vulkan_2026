# Runtime Feature Switches Design (Tiling × blit-MSAA × OBB)

**Date:** 2026-11-03
**Status:** Implemented

## Problem

The three feature axes were compile-time macros (`VGLITE_TARGET_OPTIMAL`,
`VGLITE_BLIT_MSAA`, `VGLITE_BLIT_OBB`), which forced an 8-way build matrix
(8 build directories, 8 test sweeps) for full regression coverage:

- MSVC-only CMake `option()`s (they were not even declared on MinGW/Linux,
  which required hand-written `-DCMAKE_C_FLAGS` workarounds).
- Long iteration cycle: any change needed 8 rebuilds for the full matrix.
- Dump routing was macro-pasted into `vg_lite_util.c`, tying test output
  organization to the build.

## Design

One build; all three axes become runtime switches. Both the initial value
(env var, read once at `vg_lite_init`) and mid-session switching (public
API) are supported:

| Axis | Env (initial) | API (switch) | Getter | Default |
|------|---------------|--------------|--------|---------|
| Target tiling | `VGLITE_TARGET_OPTIMAL=0\|1` | `vg_lite_set_target_tiling(0\|1)` | `vg_lite_get_target_tiling()` → `VG_LITE_TILED`/`VG_LITE_LINEAR` | 0 (LINEAR) |
| Blit-path MSAA | `VGLITE_BLIT_MSAA=0\|1` | `vg_lite_set_blit_msaa(0\|1)` | `vg_lite_get_blit_msaa()` | 1 (MSRTSS) |
| Blit geometry | `VGLITE_BLIT_OBB=0\|1` | `vg_lite_set_blit_obb_mode(0\|1)` (pre-existing) | `vg_lite_get_blit_obb_mode()` | 1 (OBB) |

### Why each axis is safe to switch at runtime

- **OBB** was already runtime-switchable (`g_vk_ctx.use_obb_blit`); the macro
  only set the initial value. The macro is gone; init hardcodes 1.
- **Blit MSAA**: both code paths were always compiled — the no-MSAA helpers
  (`vg_lite_vulkan_get_pipeline_no_msaa`,
  `vg_lite_vulkan_get_pipeline_obb_no_msaa`,
  `vg_lite_vulkan_set_render_target_no_msaa`) are used by internal paths
  (seed, clear) even in MSAA builds. The five `#if VGLITE_BLIT_MSAA` sites
  in `vg_lite_blit` became `if (g_blit_msaa)` branches. Semantics preserved:
  the switch affects **only** `vg_lite_blit`; `vg_lite_draw` always renders
  MSRTSS (same as the old compile axis).
  Switching calls `invalidate_all_msaa_state()` (flush + submit + drop
  current-FB binding + destroy per-buffer MSRTSS RPs/attachments + destroy
  all pipelines), reusing the exact teardown the 2x/4x sample-count switch
  uses; everything rebuilds lazily in the new mode.
- **Tiling**: `vg_lite_allocate` already selects tiling per buffer from
  `buffer->tiled`. The macro only fixed what tests meant by "the tiling
  under test" (`VGLITE_TARGET_TILING`). Tests now assign
  `buffer.tiled = vg_lite_get_target_tiling()`; the setter flips that
  default for future allocations.

### Pending-clear handling in `vg_lite_blit`

- MSRTSS mode: unchanged — fullscreen pending clear is consumed as the blit
  RP's `loadOp=CLEAR`, partial as `vkCmdClearAttachments` inside the RP.
- no-MSAA mode: unchanged — the pending clear is merged into the blit's
  plain RP (`set_render_target_no_msaa` + `vkCmdClearAttachments`, then
  `goto blit_draw_setup`).

### Dump routing

`dump_subdir()` in `util/vg_lite_util.c` composes
`dump_<lin|opt>_<msaa|nomsaa>_<obb|noobb>` from the **live** switch state at
save time via the public getters, so an env-swept run routes its outputs
into the same per-config directories as before (single static buffer; the
library is single-threaded).

### Test flow (former 8-build matrix)

`run-tests.ps1 -All -Matrix` sweeps the 8 configurations against one build
by setting `VGLITE_TARGET_OPTIMAL` / `VGLITE_BLIT_MSAA` / `VGLITE_BLIT_OBB`
per sweep iteration. `-Config <name>` pins a single configuration. The
script also auto-selects the lavapipe ICD when `VK_DRIVER_FILES` is unset
(MSRTSS is required; typical Windows HW drivers lack the extension).

## Files changed

- `inc/vg_lite.h` — `vg_lite_set/get_blit_msaa`, `vg_lite_set/get_target_tiling` declarations
- `inc/vg_lite_config.h` — axis macros removed, migration note added
- `src/vg_lite_vulkan.h/.c` — `g_blit_msaa` + `vg_lite_vulkan_set_blit_msaa()` (invalidate-on-toggle), OBB init hardcoded ON
- `src/vg_lite.c` — 5 `#if` sites → runtime branches; env-var initial values in `vg_lite_init`; public switch APIs
- `util/vg_lite_util.c` — runtime-composed dump directory name
- `tests/*.c` (28 files) — `VGLITE_TARGET_TILING` → `vg_lite_get_target_tiling()`
- `CMakeLists.txt` — the three `option()`s removed
- `run-tests.ps1` — `-Config` / `-Matrix` sweep support, lavapipe auto-setup, stderr-safe test invocation
- `AGENTS.md` / `README.md` — matrix redefined as 8 runtime configs of one build

## Compatibility notes

- Old build directories configured with `-DCMAKE_C_FLAGS=-DVGLITE_...` still
  build: the stray `-D` definitions are simply unused now.
- The env vars intentionally keep the old macro names, so existing CI /
  shell scripts that set them as CMake flags must be updated to export them
  as environment variables instead.
