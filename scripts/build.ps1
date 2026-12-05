param([switch]$Samples)

$ErrorActionPreference = 'Stop'
$projectRoot = Split-Path -Parent $PSScriptRoot
$pythonExe = Join-Path $projectRoot '.venv\Scripts\python.exe'
$cacheRoot = Join-Path $projectRoot '.build\pycache'
$previousCache = $env:PYTHONPYCACHEPREFIX
$env:PYTHONPYCACHEPREFIX = $cacheRoot
Push-Location $projectRoot
try {
    if ($Samples) {
        & $pythonExe (Join-Path $PSScriptRoot 'build_atomic_thunks.py') --check
        if ($LASTEXITCODE -ne 0) { throw 'ARM64 atomic thunk check failed' }
        & $pythonExe (Join-Path $PSScriptRoot 'build_samples.py')
        if ($LASTEXITCODE -ne 0) { throw 'Theos sample build failed' }
        & $pythonExe (Join-Path $PSScriptRoot 'build_loader_sample.py')
        if ($LASTEXITCODE -ne 0) { throw 'Framework sample build failed' }
        & $pythonExe (Join-Path $PSScriptRoot 'build_swift_samples.py')
        if ($LASTEXITCODE -ne 0) { throw 'Swift sample build failed' }
    }
    & $pythonExe -m PyInstaller --noconfirm --clean --onedir --windowed --name IPAWorkbench --distpath .build\distribution --workpath .build\pyinstaller --specpath .build\spec --paths src --paths tests --add-data "$(Join-Path $projectRoot 'src/display_profiles.json');." --collect-all unicorn --hidden-import verify_runtime --hidden-import verify_gui --hidden-import verify_rendering --hidden-import verify_loader --hidden-import verify_swift --hidden-import verify_dispatch --hidden-import verify_objc --hidden-import verify_operations --hidden-import verify_posix --hidden-import verify_uikit --hidden-import verify_defaults --hidden-import verify_cxx --hidden-import verify_files --hidden-import verify_stdio --hidden-import verify_data --hidden-import verify_abi --hidden-import verify_sandbox --hidden-import verify_sandbox_files --hidden-import verify_locale --hidden-import verify_tls --hidden-import verify_vm --hidden-import verify_stdio_write --hidden-import verify_atomics --hidden-import verify_semaphores --hidden-import verify_diagnostics --hidden-import verify_signals --hidden-import verify_foundation_locale --hidden-import verify_charsets src\launcher.py
    if ($LASTEXITCODE -ne 0) { throw 'PyInstaller build failed' }
    # Keep shared runtime files on disk: a new app process must not unpack Qt/JIT.
    Copy-Item -LiteralPath '.build\distribution\IPAWorkbench\IPAWorkbench.exe' -Destination 'app\IPAWorkbench.exe' -Force
    Copy-Item -LiteralPath '.build\distribution\IPAWorkbench\_internal' -Destination 'app' -Recurse -Force
    $executable = Join-Path $projectRoot 'app\IPAWorkbench.exe'
    if (-not (Test-Path -LiteralPath $executable)) { throw 'Executable missing' }
    & $pythonExe (Join-Path $PSScriptRoot 'configure_exe.py') $executable
    if ($LASTEXITCODE -ne 0) { throw 'Unicorn executable configuration failed' }
    Write-Host 'Built app/IPAWorkbench.exe. Keep app/_internal and app/apps beside it.'
} finally {
    Pop-Location
    $env:PYTHONPYCACHEPREFIX = $previousCache
}
