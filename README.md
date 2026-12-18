# DeskBuddy

基于 **ESP32-C3 + 128×64 OLED** 的桌面小伙伴。支持表情动画、时钟、天气和触摸交互，通过 Wi-Fi 与 Cubee 平台连接。

固件使用原生 ESP-IDF 构建，面向 4 MB Flash 的 ESP32-C3 mini，当前构建环境为 ESP-IDF **v5.5.3**。

<p align="center">
  <img src="doc/images/deskbuddy.png" width="520" alt="DeskBuddy 实物：白色外壳与 OLED 表情屏幕">
</p>

[硬件接线](#硬件接线) · [快速开始](#快速开始) · [连接平台](#连接-cubee-平台) · [日志与挂测](#日志与挂测) · [开发与测试](#开发与测试) · [文档](#文档)

> 当前处于稳定性验证阶段，持续联网、断线恢复和命令响应仍需实机挂测。离线回归通过不代表已完成长期运行验收。

## 功能

| 方向 | 已实现能力 |
| --- | --- |
| 显示 | 表情动画、固定情绪与随心随机表情、亮度控制、屏幕测试 |
| 时钟与天气 | 本地时钟、世界时钟、实时天气、三日预报、天气主题 |
| 交互 | 单击、双击、页面长按、长按进入配网 |
| 配网 | 手机热点门户、附近 Wi-Fi 扫描、配置持久化 |
| 平台接入 | MQTT over TLS、属性控制、服务调用、遥测、事件、两阶段命令回执 |
| 固件升级 | 签名 OTA、双槽安装、启动确认、失败回滚、状态恢复 |

表情与触摸交互在本地运行。时间同步需要联网，天气、远程控制和平台 OTA 需要有效设备身份及兼容的服务端。

## 硬件接线

准备 ESP32-C3 mini（4 MB Flash）、128×64 I²C OLED、USB 数据线；触摸模块可选，首次配网不依赖触摸模块。

| 信号 | ESP32-C3 引脚或参数 |
| --- | --- |
| OLED SDA | GPIO8 |
| OLED SCL | GPIO9 |
| OLED I²C 地址 | `0x3C` |
| 触摸输入 | GPIO7，高电平有效 |

信号定义集中在 [app_types.h](main/app/app_types.h)。当前显示列偏移为 `0x02`，按 1.3 寸 SH1106 屏配置；更换屏幕控制器时需核对驱动和偏移。

## 快速开始

### 1. 准备开发环境

安装 [ESP-IDF v5.5.3](https://docs.espressif.com/projects/esp-idf/en/v5.5.3/esp32c3/get-started/index.html)，打开已加载环境变量的 ESP-IDF 终端，进入本仓库根目录。下面使用 Windows PowerShell；`COM5` 请替换为实际串口号。

### 2. 构建与 USB 烧录

首次构建执行：

```powershell
idf.py set-target esp32c3
idf.py build
idf.py -p COM5 flash
```

默认配置来自 [sdkconfig.defaults](sdkconfig.defaults)，使用 [partitions_ota.csv](partitions_ota.csv) 的双槽布局，应用输出为 `build/deskpetv1.bin`。保留同次构建的 ELF，以便解析异常地址。

已有设备重刷前先核对分区布局。旧单分区设备需要按 [OTA 接入与首次迁移](doc/OTA接入与迁移.md) 处理，不能直接覆盖应用；已配发设备的 `factory_nvs` 包含身份，普通重刷应保留它。`idf.py flash` 不会替你生成或配置平台凭据。

### 3. 首次配网

1. 手机连接设备热点 **DeskBuddy-Setup**，密码为 **12345678**。
2. 打开 **http://192.168.4.1**，选择 2.4 GHz Wi-Fi 并输入密码。
3. 点「连接并保存」。设备试连并获得 IP 地址后保存 Wi-Fi，再重启进入主界面。试连失败会保留配网热点和原有设置，可修改输入后直接重试。如果手机在试连时断开，重新连接 DeskBuddy-Setup 即可继续配网。

设备缺少 Wi-Fi 配置时会进入配网模式。已有配置的设备掉线时会在后台重连；持续触摸 **10 秒**可手动重新进入配网，从第 5 秒开始显示倒计时。配网页仅配置 Wi-Fi，设备身份、位置、时区和 OTA 信任公钥都保留。

1.1.4 启动等待 15 秒后进入离线界面，后台保留正在进行的关联和 DHCP，不再为诊断扫描主动断开。常供电下关闭 STA 省电以减少休眠期间错过下行的机会，功耗可能上升。MQTT 保活周期为 60 秒。串口健康日志中可用 IP、双订阅位和失败计数区分恢复阶段。已保存的故障摘要只记录设备运行时长，不能用它推断具体掉线日期。

### 4. 日常操作

| 操作 | 行为 |
| --- | --- |
| 单击 | 切换主页面；扩展页返回对应主页面 |
| 双击 | 切换亮度档位 |
| 按住 3 秒至不足 10 秒后松开 | 按页面切换情绪、世界时钟、天气主题、预报或屏幕测试 |
| 持续按住满 10 秒 | 重启进入配网，松手不会再触发页面长按 |

未设置位置及时区时，默认使用北京和 `Asia/Shanghai`。位置、时区与天气主题可通过平台下发完整配置。随心表情会每隔随机 5～10 秒切换一次，相邻表情不重复。

## 连接 Cubee 平台

正式接入地址为 **mqtt.cubee.chat:8883**，使用 TLS 并校验证书链与主机名。设备以 `deviceId` 作为 Client ID 和用户名，以设备独立 `secret` 作为密码；联网后先启动校时，再连接 MQTT。

平台能力依赖一机一码配置。出厂身份优先从只读 `factory_nvs/factory_cfg` 读取，生成与烧录方式见 [Factory NVS 工具说明](tools/factory_nvs/README.md)。源码中的开发兜底值位于 [app_types.h](main/app/app_types.h)；`REPLACE_WITH_DEVICE_SECRET` 是占位符，没有有效凭据时 MQTT 会禁用。

设备通过 `cubee/{deviceId}/...` 主题交换命令、回执、遥测、事件和请求响应。当前可控制亮度、页面、情绪、天气主题与完整位置，支持 `reboot`、`enterConfigMode` 服务；天气使用 `getWeather` 请求响应。命令先回 `ACCEPTED`，执行后回 `DONE` 或失败码，重复 `reqId` 重放已有回执。

完整字段、主题、错误码和遥测规则以 [MQTT 通讯文档](doc/MQTT通讯文档.md) 和 [DeskBuddy 物模型](doc/deskbuddy-v1的物模型文档.md) 为准；供平台导入的 JSON 见 [物模型定义](doc/deskbuddy-v1-thing-model.json)。

设备 secret、出厂 Excel、NVS CSV/BIN 和每台设备专用烧录包均包含私有信息，应留在 Git 忽略的本地目录中。通用应用与 OTA 包不得携带这些凭据。

1.1.5 起，断线恢复后可在设备事件中查询 `networkRecovered` 的断线信号、离线毫秒数与 SDK 错误码。详见 [重连诊断](doc/MQTT通讯文档.md#重连诊断)。

## OTA 升级

产品标识、硬件型号和固件版本统一维护在 [deskbuddy_identity.h](main/services/ota/deskbuddy_identity.h)，主控模块为 `MAIN/FIRMWARE`。设备校验签名清单、兼容范围、镜像大小与摘要，写入非活动槽位，并在启动后确认或回滚。

默认信任公钥位于 [trusted_public_key.pem](main/services/ota/trusted_public_key.pem)。独立部署时使用自己的签名密钥，并在构建时指定对应公钥；私钥仅由发布者在本机保管，不进入源码、设备或发布包。

安装合同、分区迁移、换钥约束和发布步骤见 [OTA 接入与迁移](doc/OTA接入与迁移.md)。需要离线分发 USB 包时，使用 [烧录包工具](tools/flashing/README.md)。

## 日志与挂测

串口波特率为 **115200**。在项目根目录执行：

```powershell
# 实时查看并保存日志，Ctrl+C 停止
.\tools\monitor\monitor.ps1 -Port COM5

# 连续挂测三天，串口断开后自动尝试重连
.\tools\monitor\monitor.ps1 -Port COM5 -Soak -DurationSeconds 259200
```

采集脚本默认不主动重启设备，只有显式传入 `-Reset` 才复位。先关闭其他串口监视器，保持电脑供电和唤醒；设备变更 COM 号后需使用新端口重新启动采集。

挂测模式为每行添加带时区的电脑接收时间，在 `build/logs/` 下创建独立会话目录，按日期或约 16 MiB 分卷，默认保留本次会话最近 32 份，约 512 MiB。`# COLLECTOR` 标记电脑端的连接、重试和停止；Wi-Fi、MQTT 和复位原因来自设备日志。更多参数见 [串口采集说明](tools/monitor/README.md)。

报告异常时请附上设备型号、固件版本、网络环境、操作时间和脱敏日志。复现命令超时应保留操作前后的完整片段，并与平台的 `reqId` 和上下线记录对齐。

## 开发与测试

```text
main/
  app/          启动入口与共享状态
  display/      OLED 驱动与绘制
  ui/           页面、表情与触摸交互
  services/     配网、MQTT、天气、物模型与 OTA
  assets/       内嵌配网页与字体资源
doc/            协议、物模型和迁移说明
tests/          MQTT、配置、交互和 OTA 回归
tools/          出厂 NVS、USB 打包和串口采集工具
```

在项目根目录运行已有测试：

```powershell
# 日志采集器：模拟串口，不连接真实设备
python -m unittest discover -s tools/monitor -p 'test_*.py'

# 主机端 MQTT、配置、情绪和触摸回归
.\tests\run_mqtt_protocol_tests.ps1

# OTA 协议、验签和恢复回归
.\tests\run_ota_tests.ps1
```

后两项需要 `IDF_PATH` 和主机端 GCC/G++，可通过 `-IdfPath`、`-Compiler` 指定；OTA 测试的 Python 环境还需 `cryptography`。串口采集需要 `pyserial`，出厂 Excel 工具另需 `openpyxl`，各工具会复用现有运行环境。

提交修改前运行受影响的测试。硬件、联网或 OTA 行为有变化时，应补充实机验证并说明测试范围；提交问题或贡献时请保留复现步骤，移除凭据和个人配置。

## 文档

完整目录见 [文档导航](doc/README.md)。

| 文档 | 内容 |
| --- | --- |
| [MQTT 通讯](doc/MQTT通讯文档.md) | 设备接入、请求响应、回执与测试 |
| [DeskBuddy 物模型](doc/deskbuddy-v1的物模型文档.md) | 属性、服务、事件与示例 |
| [OTA 接入与迁移](doc/OTA接入与迁移.md) | 安装合同、兼容规则、USB 迁移与验证 |
| [Factory NVS](tools/factory_nvs/README.md) | 设备身份生成与只读出厂分区 |
| [USB 烧录包](tools/flashing/README.md) | 单机、批量和轻量运行时打包 |
| [串口日志](tools/monitor/README.md) | 实时采集、连续挂测与日志轮换 |
| [第三方资源](doc/第三方资源.md) | 依赖许可证与字库来源核对 |

## 许可证

本项目代码采用 [Apache License 2.0](LICENSE)。第三方依赖和资源遵循各自的许可；现有点阵字库的来源授权仍待核实，详见 [第三方资源](doc/第三方资源.md)。
