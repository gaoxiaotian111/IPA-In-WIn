param([switch]$Packaged, [switch]$Benchmark)

$ErrorActionPreference = 'Stop'
$projectRoot = Split-Path -Parent $PSScriptRoot
$pythonExe = Join-Path $projectRoot '.venv\Scripts\python.exe'
$previousPath = $env:PYTHONPATH
$previousCache = $env:PYTHONPYCACHEPREFIX
$env:PYTHONPATH = Join-Path $projectRoot 'src'
$env:PYTHONPYCACHEPREFIX = Join-Path $projectRoot '.build\pycache'
Push-Location $projectRoot
try {
    & $pythonExe tests\verify_runtime.py
    if ($LASTEXITCODE -ne 0) { throw 'Runtime checks failed' }
    & $pythonExe tests\verify_gui.py
    if ($LASTEXITCODE -ne 0) { throw 'GUI checks failed' }
    & $pythonExe tests\verify_rendering.py
    if ($LASTEXITCODE -ne 0) { throw 'Rendering/settings checks failed' }
    & $pythonExe tests\verify_loader.py
    if ($LASTEXITCODE -ne 0) { throw 'Dynamic loader checks failed' }
    & $pythonExe tests\verify_swift.py
    if ($LASTEXITCODE -ne 0) { throw 'Swift checks failed' }
    & $pythonExe tests\verify_dispatch.py
    if ($LASTEXITCODE -ne 0) { throw 'Dispatch checks failed' }
    & $pythonExe tests\verify_objc.py
    if ($LASTEXITCODE -ne 0) { throw 'Objective-C checks failed' }
    & $pythonExe tests\verify_operations.py
    if ($LASTEXITCODE -ne 0) { throw 'Operation queue checks failed' }
    & $pythonExe tests\verify_posix.py
    if ($LASTEXITCODE -ne 0) { throw 'POSIX checks failed' }
    & $pythonExe tests\verify_uikit.py
    if ($LASTEXITCODE -ne 0) { throw 'UIKit checks failed' }
    & $pythonExe tests\verify_defaults.py
    if ($LASTEXITCODE -ne 0) { throw 'Preference checks failed' }
    & $pythonExe tests\verify_cxx.py
    if ($LASTEXITCODE -ne 0) { throw 'C++ ABI checks failed' }
    & $pythonExe tests\verify_files.py
    if ($LASTEXITCODE -ne 0) { throw 'Filesystem checks failed' }
    & $pythonExe tests\verify_stdio.py
    if ($LASTEXITCODE -ne 0) { throw 'Darwin stdio checks failed' }
    & $pythonExe tests\verify_data.py
    if ($LASTEXITCODE -ne 0) { throw 'Foundation data checks failed' }
    foreach ($checkName in @('abi', 'sandbox', 'sandbox_files', 'locale', 'tls', 'vm', 'stdio_write', 'atomics', 'semaphores', 'diagnostics', 'signals', 'foundation_locale', 'charsets')) {
        & $pythonExe ("tests\verify_" + $checkName + '.py')
        if ($LASTEXITCODE -ne 0) { throw "$checkName checks failed" }
    }
    if ($Benchmark) {
        & $pythonExe tests\benchmark_runtime.py
        if ($LASTEXITCODE -ne 0) { throw 'Performance checks failed' }
        & $pythonExe tests\benchmark_atomics.py
        if ($LASTEXITCODE -ne 0) { throw 'Atomic performance checks failed' }
    }
    if ($Packaged) {
        $executable = Join-Path $projectRoot 'app\IPAWorkbench.exe'
        foreach ($check in @(@('--self-test', 'packaged.json'), @('--self-test-gui', 'packaged-gui.json'), @('--self-test-rendering', 'packaged-rendering.json'), @('--self-test-loader', 'packaged-loader.json'), @('--self-test-swift', 'packaged-swift.json'), @('--self-test-dispatch', 'packaged-dispatch.json'), @('--self-test-objc', 'packaged-objc.json'), @('--self-test-operations', 'packaged-operations.json'), @('--self-test-posix', 'packaged-posix.json'), @('--self-test-uikit', 'packaged-uikit.json'), @('--self-test-defaults', 'packaged-defaults.json'), @('--self-test-cxx', 'packaged-cxx.json'), @('--self-test-files', 'packaged-files.json'), @('--self-test-stdio', 'packaged-stdio.json'), @('--self-test-data', 'packaged-data.json'), @('--self-test-abi', 'packaged-abi.json'), @('--self-test-sandbox', 'packaged-sandbox.json'), @('--self-test-sandbox-files', 'packaged-sandbox-files.json'), @('--self-test-locale', 'packaged-locale.json'), @('--self-test-tls', 'packaged-tls.json'), @('--self-test-vm', 'packaged-vm.json'), @('--self-test-stdio-write', 'packaged-stdio-write.json'), @('--self-test-atomics', 'packaged-atomics.json'), @('--self-test-semaphores', 'packaged-semaphores.json'), @('--self-test-diagnostics', 'packaged-diagnostics.json'), @('--self-test-signals', 'packaged-signals.json'), @('--self-test-foundation-locale', 'packaged-foundation-locale.json'), @('--self-test-charsets', 'packaged-charsets.json'))) {
            $reportPath = Join-Path $projectRoot ('.build\reports\' + $check[1])
            $started = [DateTime]::UtcNow
            $process = Start-Process -FilePath $executable -WorkingDirectory $projectRoot -ArgumentList @($check[0], '--output', ('"' + $reportPath + '"')) -PassThru -WindowStyle Hidden
            if (-not $process.WaitForExit(60000)) {
                Stop-Process -Id $process.Id
                throw "Packaged check timed out: $($check[0])"
            }
            if ($process.ExitCode -ne 0) { throw "Packaged checks failed: $($process.ExitCode)" }
            $reportFile = Get-Item -LiteralPath $reportPath
            if ($reportFile.LastWriteTimeUtc -lt $started.AddSeconds(-2)) { throw 'Packaged report was not refreshed' }
            $report = Get-Content -LiteralPath $reportPath -Raw -Encoding utf8 | ConvertFrom-Json
            if (-not $report.passed -or @($report.checks | Where-Object { -not $_.passed }).Count) { throw 'Packaged report contains a failure' }
            Write-Host "PASS: packaged executable; saved .build/reports/$($check[1])"
        }
    }
} finally {
    Pop-Location
    $env:PYTHONPATH = $previousPath
    $env:PYTHONPYCACHEPREFIX = $previousCache
}
