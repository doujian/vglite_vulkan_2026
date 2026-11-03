# Project Guidelines

## Test Requirement

Every code change MUST be followed by running the test cases to ensure no regression compared to the previous state.

### Full Test Matrix (3 runtime axes × 8 configs, single build)

ALL code changes MUST pass all 8 runtime configurations (3 runtime-switch axes: Tiling × blit-MSAA × OBB). There is **one build** — the former compile-time macros (`VGLITE_TARGET_OPTIMAL` / `VGLITE_BLIT_MSAA` / `VGLITE_BLIT_OBB`) are environment variables now, read once at `vg_lite_init`; in-test switching is available via `vg_lite_set_target_tiling()` / `vg_lite_set_blit_msaa()` / `vg_lite_set_blit_obb_mode()`.

| Config | VGLITE_TARGET_OPTIMAL | VGLITE_BLIT_MSAA | VGLITE_BLIT_OBB | Dump Dir | Description |
|--------|-----------------------|-------------------|------------------|----------|-------------|
| 1 | 0 | 1 | 1 | `dump_lin_msaa_obb/` | LINEAR + 4x MSAA + OBB (default) |
| 2 | 0 | 1 | 0 | `dump_lin_msaa_noobb/` | LINEAR + 4x MSAA + fullscreen tri |
| 3 | 0 | 0 | 1 | `dump_lin_nomsaa_obb/` | LINEAR + 1x + OBB quad |
| 4 | 0 | 0 | 0 | `dump_lin_nomsaa_noobb/` | LINEAR + 1x + fullscreen tri |
| 5 | 1 | 1 | 1 | `dump_opt_msaa_obb/` | OPTIMAL + 4x MSAA + OBB |
| 6 | 1 | 1 | 0 | `dump_opt_msaa_noobb/` | OPTIMAL + 4x MSAA + fullscreen tri |
| 7 | 1 | 0 | 1 | `dump_opt_nomsaa_obb/` | OPTIMAL + 1x + OBB quad |
| 8 | 1 | 0 | 0 | `dump_opt_nomsaa_noobb/` | OPTIMAL + 1x + fullscreen tri |

Build and test commands:
```
# One-time build (no feature flags — everything is runtime-switchable)
cmake -B build
cmake --build build          # or: .\build.local.ps1 (MinGW, sets toolchain paths)

# Windows (PowerShell): sweep all 8 runtime configs against the single build
.\run-tests.ps1 -All -Matrix
# ...or run one config
.\run-tests.ps1 -All -Config opt_nomsaa_noobb

# Linux / manual: set the env vars and run the tests from build/tests/
VGLITE_TARGET_OPTIMAL=1 VGLITE_BLIT_MSAA=0 VGLITE_BLIT_OBB=1 ./test_clear
```

All 8 configs must show **48/49 PASS** (only `test_sft_blit` pre-existing crash allowed).

PNG/raw outputs are automatically routed to configuration-specific subdirectories (e.g. `dump_lin_msaa_obb/`, `dump_opt_nomsaa_noobb/`) based on the switch state at save time, for visual comparison.

## Bugfix Logging

Every bug fix MUST be recorded in `FIXES.md` with three sections: **Symptom** (what went wrong), **Root Cause** (why it happened), and **Solution** (what was changed and where). Append new entries at the bottom.

## Pre-Push Checklist

Before every `git push`, check whether `README.md` needs updating (new features, test status changes, usage instructions, etc.). If changes are needed, update and commit before pushing.

## Reference Resources

- **CTS Test Cases**: `/home/panda/VGLite_Tests` — Original VGLite CTS test cases used for validation.
- **Reference Implementation**: `/home/panda/gpu-vglite` — Original VGLite implementation, available for reference.
