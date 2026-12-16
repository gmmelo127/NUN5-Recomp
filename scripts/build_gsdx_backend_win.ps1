# Builds the GSdx (PCSX2) hardware backend for Windows and installs
# pcsx2-gsrunner.exe next to ps2run.exe (in build\native-naruto\gsdx).
#
# The backend is a separate GPL-3.0 program (third_party\pcsx2 + the patch in
# patches\pcsx2-gsdx-backend.patch). It is not linked into the MIT recomp: the
# two processes talk over the pipes/sections protocol in
# runtime\src\gs\gsdx_ipc.cpp.
#
# Requirements:
#   - Visual Studio 2022 with the "Desktop development with C++" workload
#     (MSVC v143 + Windows SDK) or the Clang/LLVM component.
#   - CMake 3.25+ and Git in PATH.
#   - PCSX2 submodules: git submodule update --init --recursive
#   - PCSX2's Windows dependencies (the usual 3rdparty prebuilt packages). If
#     CMake reports a missing package, build/install it the same way the PCSX2
#     Windows build does (see third_party\pcsx2\README.md).
#
# Usage (from the repo root, in a "x64 Native Tools Command Prompt" or any
# shell with cmake/msbuild in PATH):
#
#   powershell -ExecutionPolicy Bypass -File scripts\build_gsdx_backend_win.ps1
#
# Options:
#   -Configuration Release|Devel|Debug   (default Release)
#   -Generator "Visual Studio 17 2022"   (default; use "Ninja" with clang-cl)
#   -BuildDir    build\pcsx2-gsdx-win
#   -Out         build\native-naruto\gsdx
#   -Pcsx2Src    third_party\pcsx2        (or a matching PCSX2 checkout)
#   -DepsBin     <Pcsx2Src>\deps\bin       (PCSX2 Windows runtime DLLs)
#   -Clean                                remove the build dir first
#
# The runner must be built from the same PCSX2 revision as the patch and the
# full source checkout (third_party\pcsx2 with its submodules). If you use an
# external checkout, pass -Pcsx2Src <dir>; the patch must apply cleanly there.
#
# Output: build\native-naruto\gsdx\pcsx2-gsrunner.exe + resources\.
# The Linux script (build_gsdx_backend.sh) produces the same layout.

[CmdletBinding()]
param(
    [ValidateSet('Release', 'Devel', 'Debug')]
    [string]$Configuration = 'Release',
    [string]$Generator = 'Visual Studio 17 2022',
    [string]$BuildDir = '',
    [string]$Out = '',
    [string]$Pcsx2Src = '',
    [string]$DepsBin = '',
    [switch]$Clean
)

$ErrorActionPreference = 'Stop'
$Root = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$Src = if ($Pcsx2Src) { (Resolve-Path $Pcsx2Src).Path } else { Join-Path $Root 'third_party\pcsx2' }
if (-not $BuildDir) { $BuildDir = Join-Path $Root 'build\pcsx2-gsdx-win' }
if (-not $Out) { $Out = Join-Path $Root 'build\native-naruto\gsdx' }
if (-not $DepsBin) {
    # PCSX2's Windows prebuilt dependencies land in <src>\deps\bin.
    $candidate = Join-Path $Src 'deps\bin'
    if (Test-Path $candidate) { $DepsBin = $candidate }
}
$BuildDir = [IO.Path]::GetFullPath($BuildDir)
$Out = [IO.Path]::GetFullPath($Out)

function Fail([string]$Message) {
    Write-Host "ERRO: $Message" -ForegroundColor Red
    exit 1
}

function Need([string]$Name) {
    $cmd = Get-Command $Name -ErrorAction SilentlyContinue
    if (-not $cmd) { Fail "$Name nao encontrado no PATH" }
    return $cmd.Source
}

$cmake = Need 'cmake'
$git = Need 'git'

if (-not (Test-Path (Join-Path $Src 'pcsx2-gsrunner\Main.cpp'))) {
    Fail "third_party\pcsx2 ausente (git submodule update --init --recursive)"
}

# Apply the backend patch if this checkout does not have it yet. The handle
# protocol marker only exists in the patched file.
$mainCpp = Join-Path $Src 'pcsx2-gsrunner\Main.cpp'
if (-not (Select-String -Path $mainCpp -Pattern 'PS2_GS_FRAME_HANDLE' -Quiet)) {
    Write-Host '== aplicando patches\pcsx2-gsdx-backend.patch'
    & $git -C $Src apply (Join-Path $Root 'patches\pcsx2-gsdx-backend.patch')
    if ($LASTEXITCODE -ne 0) {
        Fail 'nao foi possivel aplicar o patch do backend (a arvore ja foi modificada?)'
    }
}

# Follow-up guard for the D3D12 texture uploads (fixes the >1080p corruption).
# Applied separately so an already-patched checkout from an older build gets it.
$gsTex12 = Join-Path $Src 'pcsx2\GS\Renderers\DX12\GSTexture12.cpp'
if (-not (Select-String -Path $gsTex12 -Pattern 'invalid update rect' -Quiet)) {
    Write-Host '== aplicando patches\pcsx2-d3d12-upscale-guard.patch'
    & $git -C $Src apply (Join-Path $Root 'patches\pcsx2-d3d12-upscale-guard.patch')
    if ($LASTEXITCODE -ne 0) {
        Write-Host 'AVISO: nao foi possivel aplicar o guard D3D12 nesta arvore; o runtime vai usar Vulkan acima de 1080p.' -ForegroundColor Yellow
    }
}

if ($Clean -and (Test-Path $BuildDir)) {
    Write-Host "== limpando $BuildDir"
    Remove-Item -Recurse -Force $BuildDir
}

$cmakeArgs = @(
    '-S', $Src,
    '-B', $BuildDir,
    '-G', $Generator,
    '-DENABLE_QT_UI=OFF',
    '-DENABLE_GSRUNNER=ON',
    '-DUSE_BACKTRACE=OFF',
    '-DUSE_SYSTEM_LIBS=OFF'
)
if ($Generator -like 'Visual Studio*') {
    $cmakeArgs += @('-A', 'x64')
}
if ($env:PCSX2_PREFIX) {
    $cmakeArgs += "-DCMAKE_PREFIX_PATH=$($env:PCSX2_PREFIX)"
}

Write-Host "== configurando ($BuildDir)"
& $cmake @cmakeArgs
if ($LASTEXITCODE -ne 0) { Fail 'cmake configure falhou' }

Write-Host '== compilando pcsx2-gsrunner'
& $cmake --build $BuildDir --config $Configuration --target pcsx2-gsrunner --parallel
if ($LASTEXITCODE -ne 0) { Fail 'build do pcsx2-gsrunner falhou' }

# Multi-config generators put the binary under bin\<Config>; Ninja under bin.
$exe = Get-ChildItem -Path $BuildDir -Recurse -Filter 'pcsx2-gsrunner.exe' -File -ErrorAction SilentlyContinue |
    Where-Object { $_.FullName -match '\\bin\\' } |
    Sort-Object LastWriteTime -Descending |
    Select-Object -First 1
if (-not $exe) {
    $exe = Get-ChildItem -Path $BuildDir -Recurse -Filter 'pcsx2-gsrunner.exe' -File -ErrorAction SilentlyContinue |
        Sort-Object LastWriteTime -Descending |
        Select-Object -First 1
}
if (-not $exe) { Fail 'pcsx2-gsrunner.exe nao encontrado na build' }

New-Item -ItemType Directory -Force -Path $Out | Out-Null
Copy-Item -Force $exe.FullName (Join-Path $Out 'pcsx2-gsrunner.exe')

# The runner needs its runtime DLLs next to the exe (SDL3, FFmpeg, shaderc,
# dxcompiler, plutovg/plutosvg, rapidyaml...). PCSX2's deps\bin has them.
function Copy-RuntimeDlls([string]$Dir) {
    if (-not $Dir -or -not (Test-Path $Dir)) { return }
    Get-ChildItem -Path $Dir -Filter '*.dll' -File | ForEach-Object {
        Copy-Item -Force $_.FullName (Join-Path $Out $_.Name)
    }
}
Copy-RuntimeDlls $DepsBin
if ($DepsBin) {
    $d3d = Join-Path $DepsBin 'D3D12'
    if (Test-Path $d3d) {
        $destD3d = Join-Path $Out 'D3D12'
        if (Test-Path $destD3d) { Remove-Item -Recurse -Force $destD3d }
        Copy-Item -Recurse -Force $d3d $destD3d
    }
}
# MSVC runtime redistributable (VCToolsRedistDir is set by the Native Tools
# prompt). Without the Native Tools prompt these may already be installed by
# the VC++ Redistributable; copying here keeps the folder self-contained.
if ($env:VCToolsRedistDir) {
    Copy-RuntimeDlls (Join-Path $env:VCToolsRedistDir 'x64\Microsoft.VC143.CRT')
    Copy-RuntimeDlls (Join-Path $env:VCToolsRedistDir 'x64\Microsoft.VC143.CPP')
}
if (-not (Test-Path (Join-Path $Out 'SDL3.dll'))) {
    Write-Host 'AVISO: DLLs de runtime do PCSX2 nao encontradas (deps\bin); o runner pode nao abrir.' -ForegroundColor Yellow
}

# GPL-3.0 notice and the corresponding source reference for the binary.
$docsSrc = Join-Path $Src 'bin\docs'
if (Test-Path $docsSrc) {
    $destDocs = Join-Path $Out 'docs'
    New-Item -ItemType Directory -Force -Path $destDocs | Out-Null
    foreach ($d in @('GPL.html', 'ThirdPartyLicenses.html')) {
        if (Test-Path (Join-Path $docsSrc $d)) {
            Copy-Item -Force (Join-Path $docsSrc $d) $destDocs
        }
    }
}

# The Vulkan renderer needs PCSX2's shader/translation resources next to the
# binary; the backend looks for <exe_dir>\resources.
$resCandidates = @(
    (Join-Path $BuildDir "bin\$Configuration\resources"),
    (Join-Path $BuildDir 'bin\resources'),
    (Join-Path $Src 'bin\resources'),
    (Join-Path (Split-Path $exe.FullName) 'resources')
)
$res = $resCandidates | Where-Object { Test-Path $_ } | Select-Object -First 1
if ($res) {
    $destRes = Join-Path $Out 'resources'
    if (Test-Path $destRes) { Remove-Item -Recurse -Force $destRes }
    Copy-Item -Recurse -Force $res $destRes
}
else {
    Write-Host "AVISO: resources\ nao encontrado; o backend procura em $Out\resources" -ForegroundColor Yellow
}

$srcRev = (& $git -C $Src rev-parse --short HEAD 2>$null)
$sourceNote = @"
PCSX2 GSdx runner - $Out\pcsx2-gsrunner.exe
Licenca: GPL-3.0 (veja docs\GPL.html e docs\ThirdPartyLicenses.html)
Fonte: PCSX2 upstream, revisao $srcRev, + patches\pcsx2-gsdx-backend.patch
Build: scripts\build_gsdx_backend_win.ps1 ($Configuration, MSVC)
"@
Set-Content -Path (Join-Path $Out 'SOURCE.txt') -Value $sourceNote -Encoding ASCII

Write-Host "== instalado: $Out\pcsx2-gsrunner.exe" -ForegroundColor Green
Write-Host '   (GPL-3.0; sem este arquivo o recomp usa o raster por software/WebGPU)'
