param(
    [string]$Port = 'COM5',
    [int]$Baud = 115200,
    [string]$LogPath,
    [double]$DurationSeconds = 0,
    [switch]$Reset,
    [switch]$Soak,
    [string]$LogDirectory,
    [int]$MaxLogMiB = 16,
    [int]$MaxLogFiles = 32,
    [double]$ReconnectDelaySeconds = 3,
    [ValidateSet('auto', 'always', 'never')][string]$Color = 'auto',
    [string]$Python
)

$ErrorActionPreference = 'Stop'
$projectRoot = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$candidates = @()
if ($Python) {
    $candidates += (Get-Command $Python -ErrorAction Stop).Source
} else {
    if ($env:IDF_PYTHON_ENV_PATH) {
        $candidates += Join-Path $env:IDF_PYTHON_ENV_PATH 'Scripts/python.exe'
    }
    $candidates += Join-Path $projectRoot 'tools/flashing/package/_shared_runtime/Scripts/python.exe'
    $idfEnvironments = Join-Path $env:USERPROFILE '.espressif/python_env'
    if (Test-Path -LiteralPath $idfEnvironments) {
        $environments = Get-ChildItem -LiteralPath $idfEnvironments -Directory | Sort-Object LastWriteTime -Descending
        foreach ($environment in $environments) { $candidates += Join-Path $environment.FullName 'Scripts/python.exe' }
    }
    $systemPython = Get-Command python -ErrorAction SilentlyContinue
    if ($systemPython) { $candidates += $systemPython.Source }
}

# 复用已安装或烧录包内的 Python，不安装依赖，也不修改全局环境。
$pythonPath = $null
foreach ($candidate in $candidates) {
    if (-not (Test-Path -LiteralPath $candidate -PathType Leaf)) { continue }
    & $candidate -c 'import serial' *> $null
    if ($LASTEXITCODE -eq 0) { $pythonPath = $candidate; break }
}
if (-not $pythonPath) { throw '未找到带 pyserial 的 Python，请先打开 ESP-IDF 终端，或使用 -Python 指定烧录包运行时。' }

$arguments = @(
    (Join-Path $PSScriptRoot 'serial_monitor.py'),
    '--port', $Port, '--baud', $Baud,
    '--duration', $DurationSeconds.ToString([System.Globalization.CultureInfo]::InvariantCulture),
    '--color', $Color
)
if ($LogPath) { $arguments += @('--log', $LogPath) }
if ($Reset) { $arguments += '--reset' }
if ($Soak) { $arguments += '--soak' }
if ($LogDirectory) { $arguments += @('--log-dir', $LogDirectory) }
$arguments += @('--max-log-mib', $MaxLogMiB, '--max-log-files', $MaxLogFiles,
    '--reconnect-delay', $ReconnectDelaySeconds.ToString([System.Globalization.CultureInfo]::InvariantCulture))
& $pythonPath @arguments
if ($LASTEXITCODE -ne 0) { throw "串口监视失败，退出码：$LASTEXITCODE" }
