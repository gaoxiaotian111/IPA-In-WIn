# Build and deploy the C++ application library inside this workspace.
param([string]$QtRoot, [string]$InitialDevice, [string]$InitialDisplay)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
if (!$QtRoot) { $QtRoot = Join-Path $root '.build/native-deps/qt' }
if (!(Test-Path "$QtRoot/lib/cmake/Qt6/Qt6Config.cmake")) {
    $archive = Join-Path $root '.build/native-deps/dl/qtbase-6.8.3-msvc.7z'
    $digest = 'ab0bd2551618f7128ef30c6d74fe45b6a76e2296'
    $url = 'https://download.qt.io/online/qtsdkrepository/windows_x86/desktop/qt6_683/qt6_683/qt.qt6.683.win64_msvc2022_64/6.8.3-0-202503201308qtbase-Windows-Windows_11_23H2-MSVC2022-Windows-Windows_11_23H2-X86_64.7z'
    New-Item -ItemType Directory -Force (Split-Path $archive -Parent) | Out-Null
    if (!(Test-Path $archive)) { Invoke-WebRequest $url -OutFile $archive }
    if ((Get-FileHash $archive -Algorithm SHA1).Hash -ne $digest) { throw "Qt SDK 校验失败：$archive" }
    $seven = "$env:ProgramFiles/7-Zip/7z.exe"
    if (!(Test-Path $seven)) {throw '需要 7-Zip 解压 Qt SDK，或传入 -QtRoot 指定 Qt 6 MSVC SDK'}
    New-Item -ItemType Directory -Force $QtRoot | Out-Null
    & $seven x -y "-o$QtRoot" $archive | Out-Null
    if ($LASTEXITCODE -ne 0) {throw 'Qt SDK 解压失败'}
}
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (!$vs) {throw '未找到 MSVC x64 工具集'}
$vcvars = Join-Path $vs 'VC/Auxiliary/Build/vcvars64.bat'
cmd /c "`"$vcvars`" >nul 2>nul && set" | ForEach-Object {
    if ($_ -match '^([^=]+)=(.*)$') {Set-Item -Path "env:$($Matches[1])" -Value $Matches[2]}
}
$cmake = "$vs/Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/cmake.exe"
$ninja = "$vs/Common7/IDE/CommonExtensions/Microsoft/CMake/Ninja/ninja.exe"
$py = "$root/.venv/Scripts/python.exe"
$cpu = "$PSScriptRoot/build_cpu.py"
$build = "$root/.build/studio"
& $py $cpu $cmake -S "$root/src/studio" -B $build -G Ninja "-DCMAKE_MAKE_PROGRAM=$ninja" "-DCMAKE_PREFIX_PATH=$QtRoot" '-DCMAKE_CXX_COMPILER=cl' '-DCMAKE_C_COMPILER=cl' '-DCMAKE_BUILD_TYPE=Release'
if ($LASTEXITCODE -ne 0) {throw 'GUI 配置失败'}
& $py $cpu $cmake --build $build --parallel 6
if ($LASTEXITCODE -ne 0) {throw 'GUI 编译失败'}
$out = "$root/app/IPAStudio"
New-Item -ItemType Directory -Force $out, "$out/platforms" | Out-Null
# Windows can keep the old executable mapped while the application is open.
# Stage the new image before changing its name; existing users can exit normally.
$published = Join-Path $out 'IPAStudio.exe'
$pending = Join-Path $out ("IPAStudio-" + [guid]::NewGuid() + ".tmp")
Copy-Item -LiteralPath "$build/IPAStudio.exe" -Destination $pending
if (Test-Path -LiteralPath $published) {
    $previous = Join-Path $build ("previous-" + [guid]::NewGuid() + ".exe")
    [IO.File]::Move($published, $previous)
    try { [IO.File]::Move($pending, $published) }
    catch { [IO.File]::Move($previous, $published); throw }
    try { [IO.File]::Delete($previous) } catch [IO.IOException] { } catch [UnauthorizedAccessException] { }
} else { [IO.File]::Move($pending, $published) }
function Copy-StudioRuntime([string]$Source, [string]$Target) {
    if ((Test-Path -LiteralPath $Target) -and
        ((Get-FileHash -LiteralPath $Source).Hash -eq (Get-FileHash -LiteralPath $Target).Hash)) { return }
    Copy-Item -LiteralPath $Source -Destination $Target -Force
}
foreach($dll in 'Qt6Core.dll','Qt6Gui.dll','Qt6Widgets.dll','Qt6Concurrent.dll') {
    Copy-StudioRuntime "$QtRoot/bin/$dll" "$out/$dll"
}
foreach($dll in 'qwindows.dll','qoffscreen.dll') {
    Copy-StudioRuntime "$QtRoot/plugins/platforms/$dll" "$out/platforms/$dll"
}
if ($InitialDevice -and !(Test-Path "$root/app/studio.json")) {
    $device = (Resolve-Path -LiteralPath $InitialDevice).Path
    [IO.File]::WriteAllText("$root/app/studio.json",(@{deviceState=$device;network=$true} | ConvertTo-Json))
}
if ($InitialDisplay -and !(Test-Path "$out/settings.json") -and !(Test-Path "$root/app/settings.json")) {
    Copy-Item -LiteralPath $InitialDisplay -Destination "$out/settings.json"
}
"已生成 $out/IPAStudio.exe"
