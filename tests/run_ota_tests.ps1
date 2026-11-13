param(
    [string]$IdfPath = $env:IDF_PATH,
    [string]$Compiler = 'gcc',
    [string]$Python = 'python'
)
$ErrorActionPreference = 'Stop'
if ([string]::IsNullOrWhiteSpace($IdfPath)) { throw '请进入 ESP-IDF 环境或传入 -IdfPath。' }
# Python 运行环境需具备 ESP-IDF 已提供的 cryptography，测试密钥只在临时进程中生成。
& $Python (Join-Path $PSScriptRoot 'run_ota_tests.py') --idf-path $IdfPath --compiler $Compiler
if ($LASTEXITCODE -ne 0) { throw 'OTA 离线回归失败。' }
