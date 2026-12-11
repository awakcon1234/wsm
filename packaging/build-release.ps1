# WSM release packager.
#
# Builds dist\WSM-<ver>-win64\ (and a .zip of it): everything a clean Windows PC needs to set up
# the macOS runtime and run Mac apps, and nothing from this machine (no runtime disk, no apps
# list, no browser cache, no keys). macOS itself is never shipped: setup downloads it from Apple
# on the user's PC.
#
# Layout (paths the code resolves relative to the install root):
#   bin\                      wsm.exe, wsmd.exe, WsmManager.exe, wsmlaunch.exe
#   ui\                       the WSM library and setup wizard
#   remote\                   the browser page of `wsm remote` (docs/REMOTE.md)
#   src\wsm-guest\...         scripts WSM copies into macOS (install, trim, shrink, first boot)
#   cache\cargo\bin\          reims-ctl.exe + reims-util.exe (runtime owner, OpenCore builder)
#   runtime\reims-ctl\qemu\current\   QEMU with reims-vgpu, x86-64 only, debug info stripped
#   runtime\reims-ctl\prebuilt\       the GPU option ROM and macOS GPU kexts (reims-ctl writes them
#                                     there from its own binary where they're missing)
#   licenses\                 with licenses\runtime\: the runtime's VERSION (the commits it was
#                             built from), THIRD-PARTY.txt and licences (-RuntimeDir)
#   wsm-portable              -Portable only: the marker that keeps all state in this folder
#                             (docs/PORTABLE.md); the package is then WSM-<ver>-win64-portable
# -RuntimeDir: an unpacked wsm-runtime archive (WSM's reims-vgpu, .github/workflows/wsm-runtime.yml).
param([string]$Version = "0.2.0", [switch]$NoZip, [string]$BinDir = "", [string]$QemuDir = "", [switch]$Portable,
      [string]$RuntimeDir = "")

$ErrorActionPreference = 'Stop'
$root  = Split-Path -Parent $PSScriptRoot
if ($Version -notmatch '^[0-9A-Za-z][0-9A-Za-z._-]*$') { throw 'Invalid package version' }
$flavor = if ($Portable) { '-portable' } else { '' }
$stage = Join-Path $root "dist\WSM-$Version-win64$flavor"
$zip   = Join-Path $root "dist\WSM-$Version-win64$flavor.zip"
$strip = Join-Path $root "toolchains\msys64\clang64\bin\llvm-strip.exe"
if (-not $BinDir) { $BinDir = Join-Path $root 'build\native\bin' }

function Copy-Dir($from, $to, [string[]]$excludeFiles = @(), [string[]]$excludeDirs = @()) {
    New-Item -ItemType Directory -Force -Path $to | Out-Null
    $args = @($from, $to, '/E', '/NFL', '/NDL', '/NJH', '/NJS', '/NP', '/R:1', '/W:1')
    if ($excludeFiles.Count) { $args += '/XF'; $args += $excludeFiles }
    if ($excludeDirs.Count)  { $args += '/XD'; $args += $excludeDirs }
    & robocopy @args | Out-Null
    if ($LASTEXITCODE -ge 8) { throw "copy failed: $from -> $to (robocopy $LASTEXITCODE)" }
}

# Fresh stage every time: an old stage once picked up a WebView2 browser cache.
$distRoot = [IO.Path]::GetFullPath((Join-Path $root 'dist')) + [IO.Path]::DirectorySeparatorChar
if (-not [IO.Path]::GetFullPath($stage).StartsWith($distRoot, [StringComparison]::OrdinalIgnoreCase)) { throw 'Stage must remain inside dist' }
if (Test-Path $stage) { Remove-Item -LiteralPath $stage -Recurse -Force }
New-Item -ItemType Directory -Force -Path "$stage\bin", "$stage\ui", "$stage\licenses" | Out-Null

# 1. WSM itself.
foreach ($exe in 'wsm.exe', 'wsmd.exe', 'WsmManager.exe', 'wsmlaunch.exe') {
    $p = Join-Path $BinDir $exe
    if (-not (Test-Path $p)) { throw "missing $exe - build first (cmake --build build\native)" }
    Copy-Item $p "$stage\bin\" -Force
}
Copy-Dir (Join-Path $root 'src\wsm-manager') "$stage\ui"
Copy-Dir (Join-Path $root 'src\wsm-remote') "$stage\remote"
foreach ($d in 'agent', 'provision') {
    Copy-Dir (Join-Path $root "src\wsm-guest\$d") "$stage\src\wsm-guest\$d"
}

# 2. The runtime owner.
New-Item -ItemType Directory -Force -Path "$stage\cache\cargo\bin" | Out-Null
foreach ($exe in 'reims-ctl.exe', 'reims-util.exe') { Copy-Item (Join-Path $root "cache\cargo\bin\$exe") "$stage\cache\cargo\bin\" -Force }
Copy-Dir (Join-Path $root 'runtime\reims-ctl\prebuilt') "$stage\runtime\reims-ctl\prebuilt"

# 3. QEMU, as a real folder (reims-ctl loads qemu\current\bin\qemu-system-x86_64.exe).
#    Only what an x86-64 macOS guest uses: no firmware for other CPUs, no second (windowless)
#    QEMU build, no developer tools.
if (-not $QemuDir) { $QemuDir = Join-Path $root 'runtime\reims-ctl\qemu\current' }
$qemu = (Get-Item -LiteralPath $QemuDir).FullName
$t = (Get-Item $qemu).Target; if ($t) { $qemu = @($t)[0] }
$otherCpus = @('edk2-aarch64-*', 'edk2-riscv64-*', 'edk2-loongarch64-*', 'hexagon*', 'hppa-firmware*', 'openbios-*',
               's390-ccw.img', 'slof.bin', 'skiboot.lid', 'u-boot*', 'palcode-clipper', 'opensbi-*', 'npcm*',
               'ast27x0_bootrom.bin', 'QEMU,*.bin', 'vof*.bin', 'pnv-pnor.bin', 'qemu_vga.ndrv', 'dtb')
$devTools  = @('qemu-system-x86_64w.exe', 'qemu-io.exe', 'qemu-nbd.exe', 'qemu-storage-daemon.exe', 'qemu-edid.exe',
               'elf2dmp.exe', '*.exe.debug-orig', '*.pdb', '*.log', '*.jsonl')
Copy-Dir $qemu "$stage\runtime\reims-ctl\qemu\current" ($otherCpus + $devTools) @('include')
# These two files are required by the bundled x86-64 QEMU command line. A package
# without them starts reims-ctl but fails before the guest is created (issue #38).
foreach ($asset in 'share\kvmvapic.bin', 'share\efi-virtio.rom') {
    $p = Join-Path "$stage\runtime\reims-ctl\qemu\current" $asset
    if (-not (Test-Path $p -PathType Leaf)) { throw "missing required QEMU runtime asset in package: $asset" }
}
# The QEMU build must carry WSM's WHPX fixes (nested-virtualization fallback, startup IPIs for
# the extra vCPUs). 0.2.5 was packaged from an older build without them and failed with
# "WHPX: Failed to create a virtual processor" on some PCs (issue #138). The strings are the
# fixes' messages in WSM's QEMU (awakcon1234/qemu-reims-vgpu, branch wsm).
$qexe = [System.IO.File]::ReadAllBytes("$stage\runtime\reims-ctl\qemu\current\bin\qemu-system-x86_64.exe")
$qtext = [System.Text.Encoding]::ASCII.GetString($qexe)
foreach ($marker in 'failed to forward startup IPI', 'Failed to enable nested virtualization') {
    if (-not $qtext.Contains($marker)) { throw "bundled QEMU lacks the WHPX fix '$marker': build from the fixed QEMU (-QemuDir)" }
}
if (Test-Path $strip) {
    Get-ChildItem "$stage\runtime\reims-ctl\qemu\current\bin\*.exe" | ForEach-Object { & $strip --strip-debug $_.FullName }
} else { Write-Warning "llvm-strip not found: QEMU ships with debug info (~170 MB more)" }

# 4. Licences (QEMU is GPL-2.0: its source is the reims-vgpu checkout's QEMU tree).
& (Join-Path $PSScriptRoot 'copy-licenses.ps1') -Root $root -Stage $stage -QemuDir $qemu
foreach ($l in @(@('upstream\reims-vgpu\LICENSE', 'LICENSE-reims-vgpu.txt'), @('upstream\metal2vulkan\LICENSE', 'LICENSE-metal2vulkan.txt'),
                 @('upstream\maclator\LICENSE', 'LICENSE-maclator.txt'), @('upstream\rebar\LICENSE', 'LICENSE-rebar.txt'))) {
    $p = Join-Path $root $l[0]; if (Test-Path $p) { Copy-Item $p (Join-Path "$stage\licenses" $l[1]) }
}
foreach ($l in Get-ChildItem $qemu -File -Filter 'COPYING*' -ErrorAction SilentlyContinue) { Copy-Item $l.FullName "$stage\licenses\QEMU-$($l.Name).txt" }
foreach ($l in @('edk2-licenses.txt')) { $p = Join-Path $qemu "share\$l"; if (Test-Path $p) { Copy-Item $p "$stage\licenses\$l" } }
if ($QemuDir -and (Test-Path (Join-Path $PSScriptRoot 'patches\QEMU-SOURCES.txt'))) {
    Copy-Item (Join-Path $PSScriptRoot 'patches\QEMU-SOURCES.txt') "$stage\licenses\QEMU-SOURCES.txt"
}
# The runtime's own record: the commits of reims-vgpu, its QEMU and metal2vulkan it was built from,
# what it bundles, and the licences (GPL: their sources are those commits).
if ($RuntimeDir) {
    $rt = (Get-Item -LiteralPath $RuntimeDir).FullName
    New-Item -ItemType Directory -Force -Path "$stage\licenses\runtime" | Out-Null
    foreach ($f in 'VERSION', 'THIRD-PARTY.txt', 'LICENSE') { Copy-Item (Join-Path $rt $f) "$stage\licenses\runtime\$f" }
    foreach ($d in 'LICENSES', 'third-party') { Copy-Dir (Join-Path $rt $d) "$stage\licenses\runtime\$d" }
}

# 4b. Portable: the marker (its presence is what counts), with a note for whoever opens the folder.
if ($Portable) {
    Set-Content -LiteralPath "$stage\wsm-portable" -Encoding ascii -Value @(
        'This WSM is portable: it keeps macOS, apps, settings and keys in this folder and writes',
        'nothing to the PC (no shortcuts, file associations, startup entry or self-updates).',
        'Delete this file to make it a normal WSM. See docs/PORTABLE.md in the WSM sources.')
}

# 5. Nothing personal may be in the package.
$leaks = Get-ChildItem $stage -Recurse -Force | Where-Object {
    $_.FullName -match '\\(webview2|EBWebView|vms|installers|base|snapshots)(\\|$)' -or
    $_.Name -in @('apps.json', 'id_ed25519', 'id_ed25519.pub', 'password', 'runtime-ready.json', 'license-acceptance.json', 'recent-apps.txt', 'remote-token', 'remote-state.json') -or
    $_.Extension -in @('.qcow2', '.img', '.dmg')
}
if ($leaks) { $leaks | ForEach-Object { Write-Host "  leak: $($_.FullName)" }; throw "the package contains files from this machine" }

$size = (Get-ChildItem $stage -Recurse -File | Measure-Object Length -Sum).Sum
Write-Host ("Staged {0} ({1:N0} MB)" -f $stage, ($size / 1MB))
if (-not $NoZip) {
    if (Test-Path $zip) { Remove-Item -Force $zip }
    & "$env:SystemRoot\System32\tar.exe" -a -cf $zip -C (Split-Path $stage) (Split-Path $stage -Leaf)
    if ($LASTEXITCODE -ne 0) { throw "zip failed" }
    Write-Host ("Packaged {0} ({1:N0} MB)" -f $zip, ((Get-Item $zip).Length / 1MB))
}
