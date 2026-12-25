# Windows PowerShell 5.1 or PowerShell 7. All environment changes are task-local.
param([Parameter(Mandatory=$true)][string]$Action)
$ErrorActionPreference = 'Stop'
$runner = Join-Path $PSScriptRoot 'idf_task.py'
$version = 'v6.0.3'
$profiles = @()
if ($env:ESP_TASK_PROFILE) {
    $profiles = @($env:ESP_TASK_PROFILE)
} else {
    $roots = @('I:\Espressif\v6.0.3\tools', 'C:\Espressif\tools',
               'F:\EspressifTools\tools', "$HOME\.espressif\tools")
    foreach ($dir in $roots) {
        $json = Join-Path $dir 'eim_idf.json'
        if (Test-Path -LiteralPath $json -PathType Leaf) {
            try {
                $eim = Get-Content -LiteralPath $json -Raw -Encoding UTF8 | ConvertFrom-Json
                foreach ($entry in $eim.idfInstalled) {
                    if ($entry.name -eq $version -and $entry.activationScript -and
                        (Test-Path -LiteralPath $entry.path -PathType Container)) {
                        $profiles += $entry.activationScript
                    }
                }
            } catch { Write-Warning "Cannot read $json" }
        }
        $profiles += Join-Path $dir "Microsoft.$version.PowerShell_profile.ps1"
    }
}
$activate = $profiles | Where-Object { Test-Path -LiteralPath $_ -PathType Leaf } |
    Select-Object -First 1
if ($activate) {
    Write-Host "EIM: $activate"
    . $activate
} elseif ($env:ESP_TASK_PROFILE -or !$env:IDF_PATH -or !$env:IDF_PYTHON_ENV_PATH) {
    throw 'EIM profile not found. Set ESP_TASK_PROFILE to the full EIM PowerShell profile path.'
}
$pythonExe = Join-Path $env:IDF_PYTHON_ENV_PATH 'Scripts\python.exe'
if (!(Test-Path -LiteralPath $pythonExe -PathType Leaf)) { throw "Missing $pythonExe" }
# Some EIM installations keep the extra CMake archive folder.
foreach ($rel in @('bin', 'cmake-4.0.3-windows-x86_64\bin')) {
    $binDir = Join-Path $env:IDF_TOOLS_PATH "cmake\4.0.3\$rel"
    if (Test-Path -LiteralPath "$binDir\cmake.exe" -PathType Leaf) {
        $env:Path = "$binDir;$env:Path"
        break
    }
}
& $pythonExe $runner $Action
exit $LASTEXITCODE
