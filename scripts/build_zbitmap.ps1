# Build the optional APFS decoder used by import_cryptex_frameworks.py.
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$out = Join-Path $root '.build/tools/libzbitmap'
$revision = '2fcb0809f5879697c6f97df8058e9f7b1df96e0d'
New-Item -ItemType Directory -Force $out | Out-Null
foreach ($file in 'libzbitmap.c', 'libzbitmap.h', 'LICENSE') {
    $target = Join-Path $out $file
    Invoke-WebRequest -UseBasicParsing -Uri "https://raw.githubusercontent.com/eafer/libzbitmap/$revision/$file" -OutFile $target
}
$vswhere = Join-Path ([Environment]::GetFolderPath('ProgramFilesX86')) 'Microsoft Visual Studio/Installer/vswhere.exe'
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (!$vs) { throw 'Install the Visual Studio C++ x64 tools first' }
$vcvars = Join-Path $vs 'VC/Auxiliary/Build/vcvars64.bat'
$command = '"' + $vcvars + '" >nul 2>nul && set'
cmd /c $command | ForEach-Object {
    if ($_ -match '^([^=]+)=(.*)$') { Set-Item -Path "env:$($Matches[1])" -Value $Matches[2] }
}
$python = Join-Path $root '.venv/Scripts/python.exe'
if (!(Test-Path -LiteralPath $python)) { $python = 'python' }
Push-Location $out
try {
    & $python (Join-Path $root 'scripts/build_cpu.py') cl.exe /nologo /LD /O2 libzbitmap.c /Fe:zbitmap.dll /link /EXPORT:zbm_decompress
    if ($LASTEXITCODE -ne 0) { throw 'libzbitmap build failed' }
} finally { Pop-Location }
Write-Host "Built $out/zbitmap.dll"
