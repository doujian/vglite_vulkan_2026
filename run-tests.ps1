# run-tests.ps1 - Run vglite_vulkan_2026 test executables
# Usage:
#   .\run-tests.ps1                       # list available tests
#   .\run-tests.ps1 tiger                 # run one test (test_tiger.exe)
#   .\run-tests.ps1 clear, tiger          # run several tests
#   .\run-tests.ps1 tiger -KeepGoing      # don't stop on first failure
#   .\run-tests.ps1 tiger -Full           # show full output (default: last 20 lines)
#   .\run-tests.ps1 -All                  # run ALL tests (default runtime config)
#   .\run-tests.ps1 -All -Config opt_nomsaa_obb        # run all tests with one runtime config
#   .\run-tests.ps1 -All -Matrix                        # sweep ALL 8 runtime configs (single build)
#   .\run-tests.ps1 tiger,clock -Matrix                 # sweep 8 configs for selected tests
#
# Runtime configurations (former compile-time matrix, now env vars read at
# vg_lite_init — one build covers all 8):
#   lin_msaa_obb      VGLITE_TARGET_OPTIMAL=0 VGLITE_BLIT_MSAA=1 VGLITE_BLIT_OBB=1   (default)
#   lin_msaa_noobb    0 1 0
#   lin_nomsaa_obb    0 0 1
#   lin_nomsaa_noobb  0 0 0
#   opt_msaa_obb      1 1 1
#   opt_msaa_noobb    1 1 0
#   opt_nomsaa_obb    1 0 1
#   opt_nomsaa_noobb  1 0 0
# PNG/raw dumps route into dump_<config>/ automatically.
#
# Not part of the repository - dev-only convenience script.

param(
    [Parameter(Position=0)]
    [string[]]$Tests = @(),

    [switch]$All,
    [switch]$KeepGoing,
    [switch]$Full,

    [ValidateSet('', 'lin_msaa_obb', 'lin_msaa_noobb', 'lin_nomsaa_obb',
                      'lin_nomsaa_noobb', 'opt_msaa_obb', 'opt_msaa_noobb',
                      'opt_nomsaa_obb', 'opt_nomsaa_noobb')]
    [string]$Config = '',

    [switch]$Matrix
)

$ErrorActionPreference = "Stop"

# --- Runtime configuration table: name -> env triple (optimal, msaa, obb) ---
$ConfigTable = [ordered]@{
    'lin_msaa_obb'      = @(0, 1, 1)
    'lin_msaa_noobb'    = @(0, 1, 0)
    'lin_nomsaa_obb'    = @(0, 0, 1)
    'lin_nomsaa_noobb'  = @(0, 0, 0)
    'opt_msaa_obb'      = @(1, 1, 1)
    'opt_msaa_noobb'    = @(1, 1, 0)
    'opt_nomsaa_obb'    = @(1, 0, 1)
    'opt_nomsaa_noobb'  = @(1, 0, 0)
}

function Set-RunConfig([string]$name) {
    $c = $ConfigTable[$name]
    if ($null -eq $c) { return }
    $env:VGLITE_TARGET_OPTIMAL = "$($c[0])"
    $env:VGLITE_BLIT_MSAA      = "$($c[1])"
    $env:VGLITE_BLIT_OBB       = "$($c[2])"
}

# --- Paths ---
$ScriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$TestsDir  = Join-Path $ScriptDir "build\tests"

# --- Toolchain PATH (MinGW runtime DLLs needed by .exe, Vulkan loader, etc.) ---
$ToolchainPath = @(
    "C:\Users\HUAWEI\tools\mingw64\bin",
    "C:\Users\HUAWEI\tools\glslang\bin"
) -join ";"
$env:Path = "$ToolchainPath;$env:Path"

# --- Vulkan driver: default to lavapipe (MSRTSS required; most Windows HW
#     drivers, e.g. Intel, lack VK_EXT_multisampled_render_to_single_sampled).
#     Same auto-setup as tests/run_blit_vis.ps1; override by presetting
#     VK_DRIVER_FILES before calling this script.
if (-not $env:VK_DRIVER_FILES) {
    $env:VK_DRIVER_FILES = "$env:USERPROFILE\tools\mesa\extracted\x64\lvp_icd.x86_64.json"
    if (-not (Test-Path $env:VK_DRIVER_FILES)) {
        # Legacy/alternate location used on other dev machines
        $env:VK_DRIVER_FILES = 'D:\tools\mesa\lvp\x64\lvp_icd.x86_64.json'
    }
}

if (-not (Test-Path $TestsDir)) {
    Write-Host "[ERROR] build\tests not found. Run .\build.local.ps1 first." -ForegroundColor Red
    exit 1
}

# --- Discover available tests ---
$allExes = Get-ChildItem -Path $TestsDir -Filter "test_*.exe" |
           Sort-Object Name
$available = $allExes | ForEach-Object { $_.BaseName -replace "^test_", "" }

# --- Decide which to run ---
if ($All -or $Tests.Count -gt 0) {
    if ($All) {
        $toRun = $available
    } else {
        $toRun = @()
        foreach ($t in $Tests) {
            $t = $t.Trim() -replace "^test_", ""
            if ($available -contains $t) {
                $toRun += $t
            } else {
                Write-Host "[WARN] test '$t' not found, skipping." -ForegroundColor Yellow
            }
        }
    }
} else {
    # No args: just list and exit
    Write-Host "Available tests in $TestsDir" -ForegroundColor Cyan
    Write-Host ("  {0} tests total" -f $available.Count)
    $available | ForEach-Object { Write-Host "  - $_" }
    Write-Host ""
    Write-Host "Usage:" -ForegroundColor Cyan
    Write-Host "  .\run-tests.ps1 <name>[,<name>...]"
    Write-Host "  .\run-tests.ps1 -All"
    Write-Host "  .\run-tests.ps1 -All -Config <lin|opt>_<msaa|nomsaa>_<obb|noobb>"
    Write-Host "  .\run-tests.ps1 -All -Matrix   # sweep all 8 runtime configs"
    Write-Host "  .\run-tests.ps1 tiger -KeepGoing -Full"
    exit 0
}

if ($toRun.Count -eq 0) {
    Write-Host "[ERROR] No matching tests to run." -ForegroundColor Red
    exit 1
}

# --- Which configurations to run ---
$configsToRun = @()
if ($Matrix) {
    $configsToRun = @($ConfigTable.Keys)
} elseif ($Config -ne '') {
    $configsToRun = @($Config)
} else {
    $configsToRun = @('')   # default env (whatever is inherited; switches default ON)
}

# --- Run ---
function Invoke-TestSet([string[]]$names, [string]$configName) {
    Push-Location $TestsDir
    $passed = 0
    $failed = 0
    $results = @()
    try {
        $label = if ($configName -ne '') { " [$configName]" } else { "" }
        Write-Host ("Running {0} test(s) from {1}{2}`n" -f $names.Count, $TestsDir, $label) -ForegroundColor Cyan

        foreach ($name in $names) {
            $exe = "test_$name.exe"
            Write-Host ("=== {0}{1} ===" -f $exe, $label) -ForegroundColor Cyan

            # Capture output. Native test exes log to stderr ([vglite]/[msaa]/...);
            # with EAP=Stop those ErrorRecords would abort the script — relax here.
            $output = $null
            $prevEap = $ErrorActionPreference
            $ErrorActionPreference = 'Continue'
            try {
                $output = & cmd /c "`".\$exe`" 2>&1" | Out-String
            } finally {
                $ErrorActionPreference = $prevEap
            }
            $exit   = $LASTEXITCODE

            if ($Full) {
                Write-Host $output
            } else {
                $lines = $output -split "`r?`n"
                if ($lines.Count -gt 20) {
                    Write-Host "[... $($lines.Count - 20) lines truncated, use -Full to see all ...]" -ForegroundColor DarkGray
                    $lines | Select-Object -Last 20 | ForEach-Object { Write-Host $_ }
                } else {
                    Write-Host $output
                }
            }

            if ($exit -eq 0) {
                Write-Host ("[PASS] {0}{1} (exit 0)`n" -f $exe, $label) -ForegroundColor Green
                $script:grandPassed++
                $passed++
                $results += [pscustomobject]@{ Test=$name; Result="PASS"; Exit=$exit }
            } else {
                Write-Host ("[FAIL] {0}{1} (exit {2})`n" -f $exe, $label, $exit) -ForegroundColor Red
                $script:grandFailed++
                $failed++
                $results += [pscustomobject]@{ Test=$name; Result="FAIL"; Exit=$exit }
                # In matrix/sweep mode always keep going; honor -KeepGoing otherwise.
                if (-not $Matrix -and -not $KeepGoing) {
                    Write-Host "Stopping (use -KeepGoing to continue past failures)" -ForegroundColor Yellow
                    break
                }
            }
        }

        # --- Per-config summary ---
        Write-Host "=== Summary${label} ===" -ForegroundColor Cyan
        $results | Format-Table -AutoSize
        Write-Host ("Total: {0}  Passed: {1}  Failed: {2}" -f $names.Count, $passed, $failed)
    }
    finally {
        Pop-Location
    }
}

$grandPassed = 0
$grandFailed = 0
foreach ($cfg in $configsToRun) {
    Set-RunConfig $cfg
    Invoke-TestSet $toRun $cfg
}

# --- Grand summary (matrix mode) ---
if ($configsToRun.Count -gt 1) {
    Write-Host "=== Matrix Summary ===" -ForegroundColor Cyan
    Write-Host ("Configs: {0}  Runs: {1}  Passed: {2}  Failed: {3}" -f `
        $configsToRun.Count, ($grandPassed + $grandFailed), $grandPassed, $grandFailed)
}
if ($grandFailed -gt 0) { exit 1 }
