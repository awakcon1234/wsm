# Builds WSM's reims-vgpu (https://github.com/awakcon1234/reims-vgpu, branch wsm: metal2vulkan +
# reims-graphics-pci QEMU with WHPX, from awakcon1234/metal2vulkan and awakcon1234/qemu-reims-vgpu)
# using the portable MSYS2 CLANG64 toolchain at F:\WSM\toolchains\msys64.
# Uses --profile minimal for Rust to avoid extracting 55,000+ rust-docs HTML files on HDD.

$ErrorActionPreference = 'Stop'
. F:\WSM\env.ps1

$msysBash = "F:\WSM\toolchains\msys64\usr\bin\bash.exe"
if (-not (Test-Path $msysBash)) {
    throw "MSYS2 not found at F:\WSM\toolchains\msys64."
}

$env:MSYSTEM = "CLANG64"
$env:CHERE_INVOKING = "1"
$env:REIMS_INSTALL_SKIP_HOST_CHECKS = "1"

# Verify whether rustc actually works; if not, install minimal Rust toolchain cleanly
$rustcOk = $false
if (Test-Path "F:\WSM\cache\cargo\bin\rustc.exe") {
    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    cmd /c "F:\WSM\cache\cargo\bin\rustc.exe --version >nul 2>&1"
    if ($LASTEXITCODE -eq 0) { $rustcOk = $true }
    $ErrorActionPreference = $prevEap
}

if (-not $rustcOk) {
    Write-Host "==> Installing minimal Rust toolchain (x86_64-pc-windows-gnullvm, skipping rust-docs)..."
    if (Test-Path "F:\WSM\cache\rustup\tmp") { Remove-Item -Recurse -Force "F:\WSM\cache\rustup\tmp" -ErrorAction SilentlyContinue }
    if (Test-Path "F:\WSM\cache\rustup\toolchains") { Remove-Item -Recurse -Force "F:\WSM\cache\rustup\toolchains" -ErrorAction SilentlyContinue }
    $rustupInit = "F:\WSM\cache\tmp\rustup-init.exe"
    if (-not (Test-Path $rustupInit)) {
        Invoke-WebRequest -Uri "https://win.rustup.rs/x86_64" -OutFile $rustupInit
    }
    & $rustupInit -y --profile minimal --default-host x86_64-pc-windows-gnullvm --no-modify-path
    if ($LASTEXITCODE -ne 0) { throw "rustup-init failed with exit code $LASTEXITCODE" }
}

if (-not (Test-Path 'F:\WSM\upstream\reims-vgpu\.git')) {
    git clone --recurse-submodules -b wsm https://github.com/awakcon1234/reims-vgpu F:\WSM\upstream\reims-vgpu
    if ($LASTEXITCODE -ne 0) { throw "git clone failed with exit code $LASTEXITCODE" }
}

Write-Host "==> Running reims-vgpu scripts/install-ctl.sh in F:/WSM/upstream/reims-vgpu ..."
& $msysBash -lc 'export CARGO_HOME=/f/WSM/cache/cargo RUSTUP_HOME=/f/WSM/cache/rustup XDG_CACHE_HOME=/f/WSM/cache XDG_DATA_HOME=/f/WSM/runtime TMPDIR=/f/WSM/cache/tmp PATH="/f/WSM/cache/cargo/bin:$PATH" && cd /f/WSM/upstream/reims-vgpu && scripts/install-ctl.sh --yes'
if ($LASTEXITCODE -ne 0) {
    throw "reims-vgpu build failed with exit code $LASTEXITCODE"
}

Write-Host "==> reims-vgpu + QEMU WHPX build complete!"
