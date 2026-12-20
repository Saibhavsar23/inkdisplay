# Compile, and upload if you give a port:   .\flash.ps1          (compile only)
#                                            .\flash.ps1 COM3     (compile + upload)
param([string]$Port)

# Use arduino-cli from PATH, else the copy that ships inside Arduino IDE 2
$cli = (Get-Command arduino-cli -ErrorAction SilentlyContinue).Source
if (-not $cli) {
    $cli = "$env:LOCALAPPDATA\Programs\Arduino IDE\resources\app\lib\backend\resources\arduino-cli.exe"
}
if (-not (Test-Path $cli)) { throw "arduino-cli not found" }

$sketch = Join-Path $PSScriptRoot "firmware\grad_display"

if ($Port) {
    & $cli compile --upload --port $Port $sketch
} else {
    & $cli compile $sketch
}
exit $LASTEXITCODE
