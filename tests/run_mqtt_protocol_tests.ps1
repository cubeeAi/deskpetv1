param(
    [string]$IdfPath = $env:IDF_PATH,
    [string]$Compiler = 'g++'
)

$ErrorActionPreference = 'Stop'
$projectRoot = Split-Path -Parent $PSScriptRoot
if ([string]::IsNullOrWhiteSpace($IdfPath)) {
    throw '请先进入 ESP-IDF 环境，或使用 -IdfPath 指定 ESP-IDF 根目录。'
}
$cjsonDirectory = Join-Path $IdfPath 'components/json/cJSON'
if (-not (Test-Path -LiteralPath (Join-Path $cjsonDirectory 'cJSON.c'))) {
    throw "ESP-IDF 中缺少 cJSON 源码：$cjsonDirectory"
}
$compilerPath = (Get-Command $Compiler -ErrorAction Stop).Source
$outputDirectory = Join-Path $projectRoot 'build/mqtt_protocol_tests'
New-Item -ItemType Directory -Path $outputDirectory -Force | Out-Null
$executable = Join-Path $outputDirectory 'mqtt_protocol_test.exe'
$otaProtocolObject = Join-Path $outputDirectory 'ota_protocol.o'

# 使用工程依赖的同一份 cJSON，直接编译生产协议模块；无需设备、网络或额外测试库。
$arguments = @(
    '-std=c++17', '-Wall', '-Wextra', '-Werror', '-pthread',
    '-I', (Join-Path $projectRoot 'main'), '-I', $cjsonDirectory,
    (Join-Path $PSScriptRoot 'unit/mqtt_protocol_test.cpp'),
    (Join-Path $projectRoot 'main/services/mqtt_protocol.cpp'),
    (Join-Path $projectRoot 'main/services/thing_model.cpp'), $otaProtocolObject,
    (Join-Path $cjsonDirectory 'cJSON.c'), '-o', $executable
)
$originalPath = $env:Path
try {
    # MinGW 的编译子进程和测试程序需要从编译器目录加载运行时 DLL，只调整当前进程。
    $env:Path = (Split-Path -Parent $compilerPath) + ';' + $originalPath
    & $compilerPath '-x' 'c' '-std=c11' '-I' $cjsonDirectory '-c' (Join-Path $projectRoot 'main/services/ota/deskbuddy_ota_protocol.c') '-o' $otaProtocolObject
    if ($LASTEXITCODE -ne 0) { throw '有界 JSON 协议模块编译失败。' }
    & $compilerPath @arguments
    if ($LASTEXITCODE -ne 0) {
        throw 'MQTT 协议测试编译失败。'
    }
    & $executable
    if ($LASTEXITCODE -ne 0) {
        throw 'MQTT 协议回归测试失败。'
    }
    # 配网直接复用生产配置逻辑，验证位置保留、开放网络密码以及北京时间默认值。
    $configurationExecutable = Join-Path $outputDirectory 'device_config_test.exe'
    $configurationArguments = @(
        '-std=c++17', '-Wall', '-Wextra', '-Werror',
        '-I', (Join-Path $projectRoot 'main'), '-I', $cjsonDirectory,
        (Join-Path $PSScriptRoot 'unit/device_config_test.cpp'),
        (Join-Path $projectRoot 'main/services/device_config.cpp'),
        (Join-Path $projectRoot 'main/services/thing_model.cpp'),
        (Join-Path $cjsonDirectory 'cJSON.c'), '-o', $configurationExecutable
    )
    & $compilerPath @configurationArguments
    if ($LASTEXITCODE -ne 0) { throw '配网配置测试编译失败。' }
    & $configurationExecutable
    if ($LASTEXITCODE -ne 0) { throw '配网配置回归测试失败。' }
    # 随心使用真实状态机，覆盖不重复表情、完整计时间隔、计数回绕和退出模式。
    $moodExecutable = Join-Path $outputDirectory 'mood_controller_test.exe'
    & $compilerPath '-std=c++17' '-Wall' '-Wextra' '-Werror' '-I' (Join-Path $projectRoot 'main') (Join-Path $PSScriptRoot 'unit/mood_controller_test.cpp') (Join-Path $projectRoot 'main/services/mood_controller.cpp') '-o' $moodExecutable
    if ($LASTEXITCODE -ne 0) { throw '情绪控制测试编译失败。' }
    & $moodExecutable
    if ($LASTEXITCODE -ne 0) { throw '情绪控制回归测试失败。' }
    # 十秒配网手势与页面长按互斥，覆盖持续按住、松手补判和系统计时回绕。
    $touchExecutable = Join-Path $outputDirectory 'touch_gesture_test.exe'
    & $compilerPath '-std=c++17' '-Wall' '-Wextra' '-Werror' '-I' (Join-Path $projectRoot 'main') (Join-Path $PSScriptRoot 'unit/touch_gesture_test.cpp') (Join-Path $projectRoot 'main/ui/touch_gesture.cpp') '-o' $touchExecutable
    if ($LASTEXITCODE -ne 0) { throw '触摸手势测试编译失败。' }
    & $touchExecutable
    if ($LASTEXITCODE -ne 0) { throw '触摸手势回归测试失败。' }
} finally {
    $env:Path = $originalPath
}
