# DeskBuddy MQTT 固件对接

本文说明当前 DeskBuddy 固件的 MQTT 连接、消息和回执行为。产品标识为 `CBDBTHKJHOJH`，硬件型号为 `CB-DPT-001`；属性、服务与事件见 [产品物模型](deskbuddy-v1的物模型文档.md)，文档入口见 [文档导航](README.md)。

## 1. 连接与身份

| 参数 | 固件约定 |
| --- | --- |
| Broker | `factory_nvs/factory_cfg.mqtt_host`，正式值为 `mqtt.cubee.chat` |
| 端口 | `mqtt_port`，默认 8883 |
| ClientId | `mqtt_device_id` |
| Username | 与 ClientId 相同的 `deviceId` |
| Password | `mqtt_secret`，即注册时分配的设备 secret |
| 传输 | `mqtts://`，通过 ESP-IDF CA 证书集合校验证书链及主机名 |

一机一码参数优先从只读出厂 NVS 读取，参见 [Factory NVS 工具](../tools/factory_nvs/README.md)。没有真实 secret 时禁用 MQTT；真实密钥不得写进源码或日志。设备身份最多 128 字节，不得包含 `/`、`+`、`#`、空白或控制字符，端口必须在 1～65535 内。

主机字段只填写域名或 IPv4，不填写协议、端口、用户信息或路径。旧库存 NVS 的 `43.153.134.2:1883`、`mqtt.cubee.chat:1883` 在内存中映射到 `mqtts://mqtt.cubee.chat:8883`，不改写只读分区及设备身份。其他 1883 入口拒绝连接；自定义端口也始终使用 TLS。证书链、域名或有效期校验失败时不跳过校验、不退回明文。冷启动先进行 SNTP 校时；校时超时后 MQTT 保持安全重试，错误日期可能暂时阻止连接。

设备 MQTT 报文不携带 `deliveryLease`、内部 token 或租户签名；平台内部路由与鉴权不属于设备信封。

## 2. Topic 与 QoS

| 方向 | Topic | QoS |
| --- | --- | --- |
| 订阅 | `cubee/{deviceId}/cmd` | 1 |
| 订阅 | `cubee/{deviceId}/resp` | 1 |
| 发布 | `cubee/{deviceId}/telemetry` | 普通遥测为 0，OTA 独立版本快照为 1 |
| 发布 | `cubee/{deviceId}/cmd/ack` | 1 |
| 发布 | `cubee/{deviceId}/event` | 1 |
| 发布 | `cubee/{deviceId}/req` | 1 |

固件使用上述属于自身身份的六个 Topic。所有上报均为非 retained 消息。

1.1.4 收到 CONNACK 后发起两条订阅，收到本次命令和响应订阅的有效 SUBACK 后才启动连接后业务。订阅失败或 30 秒未就绪时重建 MQTT 会话。Keep Alive 为 60 秒，发件箱配置上限为 16 KiB。网络任务按退避策略在有效 IP 下重连，并在调用 SDK 前再次核对连接代次。

## 3. 下行命令与业务回执

平台下行的 `ts` 是十进制字符串，单位为 Unix 秒；固件同时接受旧版非负整数时间戳。`schemaVersion` 必须是整数 1，`reqId` 和 `type` 必须是非空字符串，长度上限分别为 128 和 64 字节。未知附加字段会被忽略。

以下 JSON 用于说明格式。实际投递应生成对应请求身份和当前时间，不能将示例时间或 `reqId` 当作设备运行数据。

```json
{
  "schemaVersion": 1,
  "type": "writeProperty",
  "reqId": "rule-action-123",
  "ts": "1730000000",
  "payload": {
    "identifier": "brightness",
    "value": 70
  }
}
```

本产品普通下行支持 `writeProperty`、`reboot` 和 `enterConfigMode`；`ota.switch` 使用独立持久化接单路径，见 [OTA 接入与迁移](OTA接入与迁移.md)。getWeather 是设备调用云端的服务，不作为下行控制。

`enterConfigMode` 为无参数下行服务，允许省略 payload 或传空对象，未知参数及错误类型返回 BAD_PAYLOAD：

```json
{"schemaVersion":1,"type":"enterConfigMode","reqId":"config-1","ts":"1791072000","payload":{}}
```

设备先保存一次性配网请求，再安排约 1.5 秒后重启，开启 DeskBuddy-Setup 热点和 http://192.168.4.1 配网页。DONE 仅证明已保存请求并安排重启；已有 Wi-Fi、位置、时区与出厂身份保留。OTA 执行中或已有重启请求时返回 BUSY；持久化失败返回 INTERNAL_ERROR，不重启。任意页面的触摸长按 10 秒使用相同入口，进入原因分别为 remote_command 和 touch_hold。进入配网后设备暂时离线，离线设备不能接收远程调用。

`writeProperty` 仅允许物模型中可写的属性：

| identifier | value | 生效方式 |
| --- | --- | --- |
| `brightness` | 0～100 的 JSON 整数 | 更新 OLED 对比度及亮度遥测；不持久化 |
| `currentPage` | `emo` / `clock` / `weather` / `worldClock` / `forecast` | 更新当前显示页 |
| `currentMood` | 九种固定情绪或 `random`（随心） | 更新固定表情或开启随机模式；随心每次随机等待 5～10 秒，切换到不同表情，遥测保持 `random` |
| `location` | 完整位置对象 | 单值 NVS 保存、清空旧天气、请求新位置天气 |
| `weatherTheme` | `classic` / `compact` / `centered` / `dashboard` / `magazine` | 更新显示主题并保存到 NVS |

未知或只读属性、错误类型、小数亮度和越界值返回 `BAD_PAYLOAD`。旧 setBrightness / setWeatherTheme / setPage / setEmotion / setWeatherConfig 入口已移除；完整位置合同见产品物模型文档。

### 接单与完成

MQTT DATA 回调只负责组装消息、公共字段校验、入队及接单回执。主循环作为独立于 MQTT 任务的业务 worker，串行执行命令和响应处理，与触摸和渲染共用同一任务；回调不进行 NVS 写入、时间同步或显示操作。

命令进入本地队列后立即发布：

```json
{
  "schemaVersion": 1,
  "reqId": "rule-action-123",
  "ok": true,
  "code": "ACCEPTED",
  "message": "command queued",
  "ts": 1730000001,
  "timestamp": 1730000001000,
  "seq": 12345
}
```

执行结束后，以同一 `reqId` 发布 `DONE` 或失败码。`ACCEPTED` 只表示接单；平台应以最终回执判断成功。`reboot` 的 `DONE` 表示已安排重启，设备随后按既有延时重启。

当前普通接单路径没有将 ACCEPTED 成功入队作为执行的前置条件：尝试发送后即激活新命令。设备可能执行未成功送达接单回执的操作，平台超时不能单独证明设备没有执行。协议层的发送确认与设备实际状态应分别核对。

`ts` 是设备墙钟秒数，`timestamp` 是墙钟毫秒数，`seq` 是本次启动的单调时钟毫秒数。未同步墙钟时如实上报原始值，由 Core 按接收时间处理异常墙钟；重放回执保留原始时间字段。

| code | 含义 |
| --- | --- |
| `ACCEPTED` | 命令已进入队列 |
| `DONE` | 业务操作完成 |
| `BAD_PAYLOAD` | 字段、属性或参数不合法 |
| `BUSY` | 队列已满、OTA 执行中或已有重启请求，可稍后重试 |
| `INTERNAL_ERROR` | 解析、持久化等内部操作失败 |
| `UNSUPPORTED_TYPE` | 产品未实现该命令，接单前拒绝 |

MQTT 协议层 PUBACK 与 `cmd/ack` 独立。PUBACK 不代表命令执行完成，上行 QoS 1 的 PUBACK 也不代表服务端业务消费完成。

### 幂等与容量

- 最多同时接单 4 条命令，按收到的顺序串行执行。
- 缓存最近 12 条已接单命令的回执；执行中的记录不会被替换。
- 相同 `reqId` 在排队或执行时重放原 `ACCEPTED`，完成后重放原最终结果，不重复执行，也不回 `DUPLICATE` 失败。
- 接单前队列已满的 `BUSY` 不占缓存，同一请求可重试；已经 ACCEPTED 后因 OTA 或重启互斥返回的 BUSY 会缓存最终结果，稍后应使用新 reqId 发起操作。
- 缓存跨 MQTT 重连保留，位于 RAM；设备重启或终态记录被替换后不保证去重。涉及跨重启不可重复的动作，需要另行实现持久化幂等。
- 普通命令以 `reqId` 为去重键，不比较重复请求的载荷；调用方不能复用同一 `reqId` 表示不同操作。4 条在途命令和 12 条回执缓存也不代表 MQTT outbox 的传输容量。

### 重连诊断

从 1.1.5 起，设备在首次联网成功后记录同一次启动中的掉线。恢复时向 `cubee/{deviceId}/event` 发送一条 QoS 1 的 `networkRecovered` 信息事件。命令和响应订阅均确认后才结束计时。首次联网不报，连续重试保留最早的失效时间。可在设备事件列表按 `networkRecovered` 查询。

- `reason` 是首次观察到的失效信号，可取 `WIFI_DISCONNECTED`、`WIFI_STOPPED`、`IP_LOST` 或 `MQTT_DISCONNECTED`。先后出现的错误可能来自不同层，不能单凭原因码判断根因。
- `offlineMs` 使用设备单调时钟计算，从首次失效回调到会话恢复，不含上报排队时间。`timestamp` 使用发送时的 Unix 毫秒时间。
- `wifiReason` 是本轮首个有效的 Wi-Fi 断开码。`mqttErrorType`、`socketErrno`、`tlsError` 和 `connackCode` 分别记录 MQTT 错误类型、套接字错误、ESP-TLS 错误和连接拒绝码。0 表示没有取得相应错误信息。
- 故障只保存在内存中，断电或重启不会跨启动补报。设备最多暂存两条等待入队的事件，满时记录串口告警并丢弃新记录。入队失败至少间隔 2 秒重试，沿用 `messageId`，成功入队后由 MQTT outbox 处理重投。

## 4. 遥测与事件

每次连接后以及每 40 秒上报全量遥测，业务状态变化后上报增量。顶层公共字段为 `schemaVersion`、秒级 `ts` 和固件填充的 `firmwareVersion`；位置使用完整 `location` 对象，完整版本快照使用 `versionInfo`。普通遥测不包含顶层 `version`、`city`、`latitude`、`longitude` 或 `timezone`。

普通全量和增量遥测使用 QoS 0，在 OTA 报告门禁允许且已校时的情况下也可携带 `versionInfo`。OTA worker 的独立版本快照使用 QoS 1，并在进度补报后发送。不能将所有 `versionInfo` 都视为 QoS 1 消息，也不能用普通遥测入队成功代替 OTA 最终业务确认。

```json
{
  "schemaVersion": 1,
  "ts": 1730000000,
  "firmwareVersion": "1.1.2",
  "rssi": -55,
  "brightness": 70,
  "weatherTheme": "classic",
  "wifiConnected": true,
  "currentPage": "emo",
  "currentMood": "happy"
}
```

这是字段节选，完整字段和 `versionInfo`、`location` 结构见物模型文档；校时或 OTA 报告门禁未就绪时省略版本对象。固件不报告未实现的电池、音量或运动状态。

事件使用物模型 `eventId`、`eventType`、毫秒级 `timestamp` 和 `params`。每个事件生成一个由启动随机身份和递增序号组成的 `messageId`，同一 outbox 报文的重投沿用它，供服务端去重。

```json
{
  "eventId": "touch",
  "messageId": "event-0123456789abcdef-1",
  "eventType": "info",
  "timestamp": 1730000000000,
  "params": {
    "pressType": "short",
    "durationMs": 100,
    "pageBefore": "emo",
    "pageAfter": "clock"
  }
}
```

## 5. 天气 req/resp

设备在 `cubee/{deviceId}/req` 发布 `getWeather`，携带唯一 `reqId`、数字秒级 `ts` 和位置参数：

```json
{
  "schemaVersion": 1,
  "reqId": "weather-request-1",
  "type": "getWeather",
  "ts": 1730000000,
  "payload": {
    "city": "Shanghai",
    "latitude": 31.2304,
    "longitude": 121.4737,
    "timezone": "Asia/Shanghai"
  }
}
```

平台通过 `resp` 返回相同 `reqId`、`type`，以及 `ok`、`code`、字符串秒级 `ts`。成功 `payload` 包含当前天气和 `weatherForecast.days`；格式见产品物模型文档。

设备只接受与当前在途请求匹配的响应，同时只保持一个天气请求，15 秒超时后保留已有天气并标为过期。断线清除在途身份，重连发布新请求，旧响应无法覆盖新请求。天气配置命令保存位置后立即用于新请求；配置命令完成不代表天气服务已经返回。

MQTT 分片按 `current_data_offset` 连续组装，续片允许不携带 Topic。严格 JSON 拒绝重复键、嵌入 NUL 和超过 16 层的结构。单条下行上限为 8 KiB，响应队列上限为 3 条；超限或不连续报文丢弃并记录日志，未完成请求由既有超时机制结束。

## 6. 能力边界与验证

运动、播报和 LiveKit 语音会话未在本产品实现，接单前返回 `UNSUPPORTED_TYPE`。OTA 进行中普通命令返回 BUSY；OTA 的 ACCEPTED 仅在任务可靠保存后返回，结果通过 otaProgress 与实际 versionInfo 确认，不返回普通 DONE。

协议回归测试直接编译生产模块和 ESP-IDF 自带的 cJSON。需要本机 C++17 主机编译器，例如 MinGW g++：

```powershell
.\tests\run_mqtt_protocol_tests.ps1 -IdfPath 'C:\Espressif\frameworks\esp-idf-v5.5.3' -Compiler 'C:\msys64\ucrt64\bin\g++.exe'
```

在正常 ESP-IDF 终端中运行 `idf.py build` 验证固件构建。烧录后核对六个 Topic、五个属性写入与实际遥测、接单及最终回执、同一 `reqId` 重投和天气响应；离线协议测试不替代实机、网络故障恢复与平台联调。连续采集方法见 [串口日志与挂测](../tools/monitor/README.md#连续挂测)。
