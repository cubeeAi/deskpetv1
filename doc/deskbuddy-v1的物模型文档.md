# DeskBuddy V1 固件物模型

产品标识为 `CBDBTHKJHOJH`，硬件型号为 `CB-DPT-001`，硬件是 ESP32-C3 / 128×64 OLED / 触摸输入。`deskbuddy-v1` 用作项目和文件短名；实际身份常量见 [deskbuddy_identity.h](../main/services/ota/deskbuddy_identity.h)。平台导入定义为 [deskbuddy-v1-thing-model.json](deskbuddy-v1-thing-model.json)，包含 16 个属性、3 个服务、5 个事件，5 个属性可写。

## 属性

| 标识 | 类型 / 访问 | 固件行为 |
| --- | --- | --- |
| rssi | int / R | Wi-Fi 信号强度，读取失败时为 0 |
| wifiConnected | bool / R | 发布时的连接快照，在线状态由平台维护 |
| configPortalActive | bool / R | 配置门户是否运行 |
| brightness | int / RW | 0～100，映射 OLED 对比度，不持久化 |
| currentPage | enum / RW | emo / clock / weather / worldClock / forecast |
| currentMood | enum / RW | normal / happy / sad / angry / sleepy / excited / love / surprised / suspicious / random（随心） |
| weatherTheme | enum / RW | classic / compact / centered / dashboard / magazine，保存 NVS 后应用 |
| location | object / RW | city / latitude / longitude / timezone，完整替换并整组保存 |
| weatherMain | string / R | 最近接受的天气主状态，最长 64 字符 |
| weatherDesc | string / R | 最近接受的天气描述，最长 256 字符 |
| temperature / feelsLike | float / R | 当前温度 / 体感，°C |
| humidity | int / R | 0～100 |
| weatherForecast | object / R | days 数组，0～3 项，不含当天 |
| weatherReady | bool / R | 当前 location 是否已取得可显示的天气 |
| versionInfo | object / R | 实际硬件、启动 UUID、应用槽位、SemVer 与原始镜像 SHA-256 |

所有控制通过 `writeProperty` 的 `payload.identifier/value`。未知、只读属性或错误类型返回 `BAD_PAYLOAD`。旧 setBrightness / setPage / setEmotion / setWeatherConfig / setWeatherTheme 命令返回 `UNSUPPORTED_TYPE`，调用方须迁移到属性写入。

```json
{"schemaVersion":1,"type":"writeProperty","reqId":"page-1","ts":"1791072000","payload":{"identifier":"currentPage","value":"forecast"}}
```

情绪下发、遥测使用相同的十个枚举，不接受 idle / confused 别名。`random` 显示名称为“随心”，立即随机显示另一种表情，之后每次随机等待 5～10 秒，再从其余八种表情中选一个；相邻两次不重复。运行期间 `currentMood` 始终上报 `random`，天气刷新不覆盖此模式。写入固定情绪即退出随心；触摸长按的循环也包含随心。固定表情仍可被后续天气变化更新，情绪选择不持久化，重启后恢复默认表情。坏点检测是本地调试页面，云端页面与触摸事件将其映射到 emo，不增加模型外枚举。

## 完整位置配置

```json
{"schemaVersion":1,"type":"writeProperty","reqId":"location-1","ts":"1791072000","payload":{"identifier":"location","value":{"city":"深圳","latitude":22.5431,"longitude":114.0579,"timezone":"Asia/Shanghai"}}}
```

经纬度必须同时为 JSON 数字，范围分别为 −90～90、−180～180；0 是合法位置。timezone 必须为已实现的非空 IANA 时区，最长 64 字符。city 可空或省略，省略即保存空名称，不继承旧名称。拒绝局部对象、未知子字段和 `location.latitude` 等独立写入。

当前支持 Asia/Shanghai、Asia/Chongqing、Asia/Harbin、Asia/Urumqi、PRC、Asia/Tokyo、Asia/Seoul、Asia/Singapore、Asia/Hong_Kong、Asia/Taipei、Asia/Kolkata、Asia/Calcutta、Europe/London、America/New_York、America/Los_Angeles、UTC、Etc/UTC。未知时区拒绝，避免 libc 静默按 UTC 显示。支持规则集中在 `main/services/thing_model.cpp`。

位置使用 `deskbuddy/location_v1` 单个 NVS JSON 值保存；旧 city/lat/lon/tz 配置仍可读。缺少完整位置时默认北京（纬度 39.90469，经度 116.40717），时区为空时默认 Asia/Shanghai。手机配网页仅更新 Wi-Fi，不覆盖已保存的位置和时区。校验或保存失败不应用新配置。成功后清空旧天气缓存、置 weatherReady=false、作废旧请求并查询新位置；DONE 仅证明位置已保存，不证明天气返回。遥测上报完整 location。

## 服务与天气

| 服务 | direction | Topic / 行为 |
| --- | --- | --- |
| reboot | CLOUD_TO_DEVICE | cmd → cmd/ack，安排延迟重启；须以新 bootId 验证重新启动 |
| enterConfigMode | CLOUD_TO_DEVICE | cmd → cmd/ack，无参数，保存一次性配网请求并安排重启；保留 Wi-Fi、位置与出厂身份 |
| getWeather | DEVICE_TO_CLOUD | req → resp，设备向云端查询天气，不接受该类型下行命令 |

三个服务均为 `async`。`direction` 表示实际调用方向，`getWeather` 不能作为设备下行控制动作。

`enterConfigMode` 的定义包含在 [完整物模型 JSON](deskbuddy-v1-thing-model.json) 的 `services` 中。调用载荷允许省略或空对象；其他类型及未知参数返回 BAD_PAYLOAD。ACCEPTED 表示接单，DONE 表示一次性请求已保存并安排约 1.5 秒后的重启，不证明配网页已打开或重新联网。OTA 执行中或已有重启请求时返回 BUSY，保存失败返回 INTERNAL_ERROR，不重启。设备进入配网后暂时离线，离线设备不能接收远程调用。

```json
{"schemaVersion":1,"type":"enterConfigMode","reqId":"config-1","ts":"1791072000","payload":{}}
```

本地入口为任意页面持续按住触摸键 10 秒；到第 5 秒才显示配网倒计时与进度，此前保持原页面。页面长按（3 秒至不足 10 秒）在松手后执行，持续按住十秒仅进入配网。一次按压只触发一次配网，松手不再切换页面。手机连接 DeskBuddy-Setup 热点（密码 12345678），打开 http://192.168.4.1，仅填写 Wi-Fi；重新配网不更换一机一码。

getWeather 请求 payload 仍平铺 city、latitude、longitude、timezone。响应通过同一 reqId 绑定当前请求，响应 city/timezone 不覆盖已保存 location。成功载荷包含 city、timezone、weatherMain、weatherDesc、temperature、feelsLike、humidity、weatherForecast.days。单日字段为 date、weatherMain、weatherDesc、tempMin、tempMax、humidity；空数组合法。数值非法、数据不完整或超过三天时拒绝整份响应，保留已接受的天气。

请求 15 秒超时；失败时已有天气标为 stale，仍可显示，weatherReady 表示缓存可用，不保证实时性。位置变化后缓存被清空，不能显示旧位置天气。断线清除在途身份，重连重新查询。

## 版本与 OTA

版本从 ESP-IDF 实际运行镜像读取。versionInfo 包含 schemaVersion=1、hardware、boot、完整 modules 数组和 UTC reportedAt；本产品仅一个 MAIN/FIRMWARE 模块。sha256 包含原始 app.bin 尾部摘要，与平台上传文件一致；bootId 每次启动更新，MQTT 重连保持不变。

`firmwareVersion` 是固件填充的网关公共元数据，不是本表的普通业务属性；完整版本使用 `versionInfo`，没有顶层 `version`。校时前不生成 `versionInfo`。普通遥测使用 QoS 0，OTA 报告门禁就绪后可附带完整版本；OTA worker 的独立版本快照使用 QoS 1，按传输顺序先补报进度再发送版本。该顺序不保证平台跨 Topic 的业务处理顺序。能力、信任公钥、分区和首次 USB 迁移见 [OTA 接入与迁移](OTA接入与迁移.md)。

## 事件与 MQTT

| 事件 | eventType | params |
| --- | --- | --- |
| touch | info | pressType=short/double/long、durationMs、pageBefore、pageAfter |
| configPortalEntered | info | reason=boot_hold/wifi_connect_failed/missing_wifi_config/touch_hold/remote_command |
| wifiConnectFailed | alert | ssid、ESP 原因码 reason、retryCount；不含密码 |
| weatherRefreshFailed | alert | stage=request/response/parse/timeout、数值 statusCode |
| networkRecovered | info | reason、offlineMs、wifiReason、mqttErrorType、socketErrno、tlsError、connackCode，见 [重连诊断](MQTT通讯文档.md#重连诊断) |

事件携带 messageId 和毫秒 timestamp。普通事件的 MQTT outbox 只在本次进程存活期间保留，未连上 MQTT 时产生的事件不保证补报。OTA 的 otaProgress 属于平台 OTA 协议，其任务和发件箱另行持久化。

Topic、ACK 双阶段、幂等容量和测试入口见 [MQTT 固件对接](MQTT通讯文档.md)。本地构建与离线回归不替代实机、平台导入和网关联调。
