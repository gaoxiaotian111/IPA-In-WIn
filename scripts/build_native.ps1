# Builds native/ (ipa-runner.exe, dynarmic JIT core) with MSVC + Ninja from
# the local Visual Studio. Output: .build/native/<Config>/ipa-runner.exe
# Dependencies must already be in .build/native-deps/ (see native/README.md).
param(
    [ValidateSet('Release', 'RelWithDebInfo', 'Debug')]
    [string]$Config = 'Release',
    [switch]$Clean,
    [switch]$StageRunner
)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$sdkPython = Join-Path $root '.venv/Scripts/python.exe'
if (!(Test-Path -LiteralPath $sdkPython)) { $sdkPython = 'python' }
& $sdkPython (Join-Path $root 'scripts/prepare_d3d12_sdk.py')
if ($LASTEXITCODE -ne 0) { throw 'Direct3D 12 Agility SDK preparation failed' }

# PowerVR Native SDK's MIT-licensed reference decoder. Verify the pinned
# source and license before adding them to the D3D12 target.
$pvrDir = Join-Path $root '.build/native-deps/powervr-63f0098'
$revision = '63f0098acdc11ec9a072c30000d2fa670a955bee'
$pvrFiles = @{
    'framework/PVRCore/texture/PVRTDecompress.cpp' = '74559C5A4B8161AAFCE1EBE984BF8060896FEAA81276B614491DBEE755D6E4C7'
    'framework/PVRCore/texture/PVRTDecompress.h'   = '67123A36B99DF380AF76A65F3DFA3A7F368A153F5401B36A9FF1ED233CEE6F5F'
    'LICENSE.md' = 'B1AEA79AFAB593649EDE742ECCBB7FEB74D216D52D120B99C4D349133871BA9F'
}
New-Item -ItemType Directory -Force $pvrDir | Out-Null
foreach ($entry in $pvrFiles.GetEnumerator()) {
    $path = Join-Path $pvrDir (Split-Path $entry.Key -Leaf)
    if (!(Test-Path -LiteralPath $path)) {
        $partial = "$path.$([guid]::NewGuid().ToString('N')).tmp"
        try {
            Invoke-WebRequest -TimeoutSec 45 -Uri "https://raw.githubusercontent.com/powervr-graphics/Native_SDK/$revision/$($entry.Key)" -OutFile $partial
            if ((Get-FileHash -LiteralPath $partial).Hash -ne $entry.Value) { throw "PowerVR download digest mismatch: $path" }
            Move-Item -LiteralPath $partial -Destination $path
        } finally {
            if (Test-Path -LiteralPath $partial) { Remove-Item -LiteralPath $partial }
        }
    }
    if ((Get-FileHash -LiteralPath $path).Hash -ne $entry.Value) { throw "PowerVR dependency digest mismatch: $path" }
}

# detex ETC2/EAC block decoders (ISC). Keep the verified upstream files in
# native-deps alongside the other CPU texture decoders.
$detexRevision = 'cab11584d9be140602a66fd9a88ef0b99f08a97a'
$detexDir = Join-Path $root '.build/native-deps/detex-cab1158'
New-Item -ItemType Directory -Force $detexDir | Out-Null
$detexFiles = @{
    'decompress-eac.c' = '3CE53076E7EB85D7EECFA83A5971F19EEFE60D64FD76032A1C8E123793AA13B8'
    'decompress-etc.c' = '99C7F62EC5CA5B4DAB54DBB984A5649F552827160332DBBF5A60FF7259FD7988'
    'clamp.c' = '0BD2F31AD599BB05637D7481985986818FA71448005B730B34FB17767E8A62D4'
    'detex.h' = '4621B899B0EFCDFA53B8776110016E6B21E43C15936F3446F46B6889D735A48B'
    'LICENSE' = '226C3E9C2B76A872D4E90733AC0293CF4BD66FFBDDF654C69ACE09E4EC89E341'
}
foreach ($entry in $detexFiles.GetEnumerator()) {
    $path = Join-Path $detexDir $entry.Key
    if (Test-Path -LiteralPath $path) {
        if ((Get-FileHash -LiteralPath $path).Hash -ne $entry.Value) { throw "detex digest mismatch: $path" }
        continue
    }
    $partial = "$path.$([guid]::NewGuid().ToString('N')).tmp"
    try {
        Invoke-WebRequest -TimeoutSec 45 -Uri "https://raw.githubusercontent.com/hglm/detex/$detexRevision/$($entry.Key)" -OutFile $partial
        if ((Get-FileHash -LiteralPath $partial).Hash -ne $entry.Value) { throw "detex download digest mismatch: $path" }
        Move-Item -LiteralPath $partial -Destination $path
    } finally {
        if (Test-Path -LiteralPath $partial) { Remove-Item -LiteralPath $partial }
    }
}

# Arm's ASTC codec (Apache-2.0). Only the decoder is built.
$astcDir = Join-Path $root '.build/native-deps/astc-encoder-5.3.0'
if (!(Test-Path -LiteralPath (Join-Path $astcDir 'LICENSE.txt'))) {
    $archive = Join-Path $root '.build/native-deps/dl/astc-encoder-5.3.0.tar.gz'
    $hash = '6BD248F460B90576F90A5499C0F6B8D785B3AF3837BCAB82607D9A3B5BBA77E2'
    New-Item -ItemType Directory -Force (Split-Path $archive) | Out-Null
    if (!(Test-Path -LiteralPath $archive)) {
        Invoke-WebRequest -TimeoutSec 300 -Uri 'https://github.com/ARM-software/astc-encoder/archive/refs/tags/5.3.0.tar.gz' -OutFile $archive
    }
    if ((Get-FileHash -LiteralPath $archive).Hash -ne $hash) { throw "astc-encoder digest mismatch: $archive" }
    $unpacked = Join-Path ([IO.Path]::GetTempPath()) "astc-$([guid]::NewGuid().ToString('N'))"
    New-Item -ItemType Directory -Force $unpacked, $astcDir | Out-Null
    tar -xf $archive -C $unpacked 'astc-encoder-5.3.0/Source' 'astc-encoder-5.3.0/LICENSE.txt'
    if ($LASTEXITCODE -ne 0) { throw 'cannot unpack astc-encoder' }
    Get-ChildItem (Join-Path $unpacked 'astc-encoder-5.3.0/Source') -File | Where-Object { $_.Name -match '^astcenc[_.]' } | Copy-Item -Destination $astcDir
    Copy-Item (Join-Path $unpacked 'astc-encoder-5.3.0/LICENSE.txt') $astcDir
    Remove-Item -Recurse -Force -LiteralPath $unpacked
}

foreach ($dep in 'dynarmic-a41c380', 'boost_1_86_0\boost', 'miniz\miniz.c') {
    if (-not (Test-Path (Join-Path $root ".build\native-deps\$dep"))) {
        throw "missing dependency .build\native-deps\$dep (see native/README.md)"
    }
}

$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { throw 'Visual Studio with the C++ x64 toolset was not found' }
$vcvars = Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'
# Import the MSVC developer environment into this PowerShell process.
$env:PATH = "$(Split-Path $vswhere);$env:PATH"  # vcvars itself calls vswhere
cmd /c "`"$vcvars`" >nul 2>nul && set" | ForEach-Object {
    if ($_ -match '^([^=]+)=(.*)$') { Set-Item -Path "env:$($Matches[1])" -Value $Matches[2] }
}
$cmake = Join-Path $vs 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
$ninja = Join-Path $vs 'Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe'

$build = Join-Path $root ".build\native\$Config"
$runnerName = if ($StageRunner) { 'ipa-runner-staged' } else { 'ipa-runner' }
if ($Clean -and (Test-Path $build)) { Remove-Item -Recurse -Force $build }
$reports = Join-Path $root '.build\reports'
New-Item -ItemType Directory -Force $reports | Out-Null
$log = Join-Path $reports 'native-build.log'

# Native tools write warnings to stderr; judge them by exit code only.
$ErrorActionPreference = 'Continue'
# dynarmic declares cmake_minimum_required(3.12); CMake 4 needs the policy floor raised.
$buildCpu = Join-Path $PSScriptRoot 'build_cpu.py'
& $sdkPython $buildCpu $cmake -S (Join-Path $root 'native') -B $build -G Ninja `
    "-DCMAKE_BUILD_TYPE=$Config" "-DCMAKE_MAKE_PROGRAM=$ninja" `
    "-DIPA_RUNNER_OUTPUT_NAME=$runnerName" `
    '-DCMAKE_C_COMPILER=cl' '-DCMAKE_CXX_COMPILER=cl' `
    '-DCMAKE_POLICY_VERSION_MINIMUM=3.5' '-DCMAKE_POLICY_DEFAULT_CMP0167=OLD' '-Wno-dev' *>&1 | Tee-Object -FilePath $log
if ($LASTEXITCODE -ne 0) { throw "cmake configure failed (see $log)" }
& $sdkPython $buildCpu $cmake --build $build --parallel 8 --target ipa-runner metallib-tool dyld-cache-tool d3d12-surface-probe trust-cache-probe sparse-vm-probe jit-placement-probe memory-entry-probe surface-cache-probe *>&1 | Tee-Object -FilePath $log -Append
if ($LASTEXITCODE -ne 0) { throw "build failed (see $log)" }
Write-Host "built $build\$runnerName.exe"
