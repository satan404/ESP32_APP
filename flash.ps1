param(
    [string]$Port = "COM3",
    [switch]$Monitor
)

$EimExe = "C:\Users\satan404\AppData\Local\Microsoft\WinGet\Packages\Espressif.EIM-CLI_Microsoft.Winget.Source_8wekyb3d8bbwe\eim.exe"
$ProjDir = $PSScriptRoot

if (-not (Test-Path $EimExe)) {
    Write-Error "Cannot find eim.exe at: $EimExe"
    exit 1
}

$action = if ($Monitor) { "flash monitor" } else { "flash" }
$cmd = "idf.py -C `"$ProjDir`" -p $Port $action"

Write-Host "=== Solari Station One-Click Reflash ($Port) ===" -ForegroundColor Yellow
Write-Host "Project: $ProjDir"
Write-Host "Command: $cmd"
& $EimExe run $cmd v5.4.2
exit $LASTEXITCODE
