# Runtime Feature Switches Design (Tiling × OBB)

**Date:** 2026-11-03
**Status:** Implemented

> **Update (blit-MSAA axis removed):** the blit-MSAA runtime axis described
> below was later removed entirely — per spec, `vg_lite_blit` is now fixed
> 1x (plain no-MSAA render pass + mode-1 no-msaa pipelines). The
> `VGLITE_BLIT_MSAA` env var, `vg_lite_set/get_blit_msaa()` API and
> `g_blit_msaa` global are deleted. Only the Tiling and OBB axes remain
> (2 axes × 4 configurations). The draw path still renders MSRTSS and
> `seed_msaa` still uses the mode-2 native-msaa pipelines. Read the
> blit-MSAA sections below as the historical record of the original design.

## Problem

The feature axes were compile-time macros (`VGLITE_TARGET_OPTIMAL`,
`VGLITE_BLIT_MSAA`, `VGLITE_BLIT_OBB`), which forced a multi-way build matrix
(8 build directories, 8 test sweeps) for full regression coverage:

- MSVC-only CMake `option()`s (they were not even declared on MinGW/Linux,
  which required hand-written `-DCMAKE_C_FLAGS` workarounds).
- Long iteration cycle: any change needed 8 rebuilds for the full matrix.
- Dump routing was macro-pasted into `vg_lite_util.c`, tying test output
  organization to the build.

## Design

One build; the axes become runtime switches. Both the initial value
(env var, read once at `vg_lite_init`) and mid-session switching (public
API) are supported:

| Axis | Env (initial) | API (switch) | Getter | Default |
|------|---------------|--------------|--------|---------|
| Target tiling | `VGLITE_TARGET_OPTIMAL=0\|1` | `vg_lite_set_target_tiling(0\|1)` | `vg_lite_get_target_tiling()` → `VG_LITE_TILED`/`VG_LITE_LINEAR` | 0 (LINEAR) |
| Blit geometry | `VGLITE_BLIT_OBB=0\|1` | `vg_lite_set_blit_obb_mode(0\|1)` (pre-existing) | `vg_lite_get_blit_obb_mode()` | 1 (OBB) |

(The former blit-path MSAA row — `VGLITE_BLIT_MSAA` /
`vg_lite_set/get_blit_msaa()`, default 1 (MSRTSS) — was removed with the axis.)

### Why each axis is safe to switch at runtime

- **OBB** was already runtime-switchable (`g_vk_ctx.use_obb_blit`); the macro
  only set the initial value. The macro is gone; init hardcodes 1.
- **Blit MSAA** *(axis later removed — historical)*: both code paths were
  always compiled — the no-MSAA helpers
  (`vg_lite_vulkan_get_pipeline_no_msaa`,
  `vg_lite_vulkan_get_pipeline_obb_no_msaa`,
  `vg_lite_vulkan_set_render_target_no_msaa`) are used by internal paths
  (seed, clear) even in MSAA builds. The five `#if VGLITE_BLIT_MSAA` sites
  in `vg_lite_blit` became `if (g_blit_msaa)` branches (later, when the axis
  was removed, the MSAA branch was deleted and the no-MSAA path became
  unconditional). Semantics preserved: the switch affected **only**
  `vg_lite_blit`; `vg_lite_draw` always renders MSRTSS (same as the old
  compile axis).
  Switching called `invalidate_all_msaa_state()` (flush + submit + drop
  current-FB binding + destroy per-buffer MSRTSS RPs/attachments + destroy
  all pipelines), reusing the exact teardown the 2x/4x sample-count switch
  uses; everything rebuilt lazily in the new mode.
- **Tiling**: `vg_lite_allocate` already selects tiling per buffer from
  `buffer->tiled`. The macro only fixed what tests meant by "the tiling
  under test" (`VGLITE_TARGET_TILING`). Tests now assign
  `buffer.tiled = vg_lite_get_target_tiling()`; the setter flips that
  default for future allocations.

### Pending-clear handling in `vg_lite_blit`

- MSRTSS mode *(historical — removed with the axis)*: fullscreen pending
  clear was consumed as the blit RP's `loadOp=CLEAR`, partial as
  `vkCmdClearAttachments` inside the RP.
- no-MSAA mode (now the only blit mode): the pending clear is merged into
  the blit's plain RP (`set_render_target_no_msaa` +
  `vkCmdClearAttachments`, then `goto blit_draw_setup`).

### Dump routing

`dump_subdir()` in `util/vg_lite_util.c` composes
`dump_<lin|opt>_<obb|noobb>` from the **live** switch state at
save time via the public getters, so an env-swept run routes its outputs
into the same per-config directories as before (single static buffer; the
library is single-threaded).

### Test flow (former multi-build matrix)

`run-tests.ps1 -All -Matrix` sweeps the 4 configurations against one build
by setting `VGLITE_TARGET_OPTIMAL` / `VGLITE_BLIT_OBB`
per sweep iteration. `-Config <name>` pins a single configuration. The
script also auto-selects the lavapipe ICD when `VK_DRIVER_FILES` is unset
(MSRTSS is required; typical Windows HW drivers lack the extension).

## Files changed

- `inc/vg_lite.h` — `vg_lite_set/get_target_tiling` declarations (the former `vg_lite_set/get_blit_msaa` pair was removed with the axis)
- `inc/vg_lite_config.h` — axis macros removed, migration note added
- `src/vg_lite_vulkan.h/.c` — (historical: `g_blit_msaa` + `vg_lite_vulkan_set_blit_msaa()` invalidate-on-toggle — deleted with the axis), OBB init hardcoded ON
- `src/vg_lite.c` — 5 `#if` sites → runtime branches (later: MSAA branch deleted, no-MSAA path unconditional); env-var initial values in `vg_lite_init`; public switch APIs
- `util/vg_lite_util.c` — runtime-composed dump directory name
- `tests/*.c` (28 files) — `VGLITE_TARGET_TILING` → `vg_lite_get_target_tiling()`
- `CMakeLists.txt` — the three `option()`s removed
- `run-tests.ps1` — `-Config` / `-Matrix` sweep support, lavapipe auto-setup, stderr-safe test invocation
- `AGENTS.md` / `README.md` — matrix redefined as runtime configs of one build (4 after the blit-MSAA axis removal)

## Compatibility notes

- Old build directories configured with `-DCMAKE_C_FLAGS=-DVGLITE_...` still
  build: the stray `-D` definitions are simply unused now.
- The env vars intentionally keep the old macro names, so existing CI /
  shell scripts that set them as CMake flags must be updated to export them
  as environment variables instead.
