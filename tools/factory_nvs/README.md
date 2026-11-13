# Cubee Factory NVS 工具说明

这一组工具用于把 Excel 里的“一机一码”设备信息转换成 ESP32 可烧录的 `factory_nvs.bin`。

## 依赖

- Windows
- Python 3.11+
- `openpyxl`
- 已安装 ESP-IDF，或至少能访问 `nvs_partition_gen.py`

## 输入来源

当前默认适配的 Excel 表头：

- `授权码`
- `设备SN`
- `设备密钥`
- `产品标识`

其中：

- `设备SN` -> `mqtt_device_id`
- `设备密钥` -> `mqtt_secret`
- `产品标识` -> `product_key`

## 生成内容

脚本会输出两类文件：

- `output/csv/<device_id>.csv`
- `output/bin/<device_id>.bin`

CSV 用于审阅，BIN 用于烧录到 `factory_nvs` 分区。

正式 MQTT 参数为 `mqtt.cubee.chat:8883`，固件使用 TLS 并校验证书链与主机名。主机字段不带协议前缀；生成工具默认端口为 8883。

## 典型用法

```powershell
python tools\factory_nvs\generate_factory_nvs_from_excel.py `
  --excel "C:\path\to\licenses-deskbuddy-v1.xlsx" `
  --mqtt-host "mqtt.cubee.chat" `
  --mqtt-port 8883 `
  --product-key "CBDBTHKJHOJH" `
  --output-dir "tools\factory_nvs\output"
```

如果 `IDF_PATH` 没有配置，可以显式传入：

```powershell
python tools\factory_nvs\generate_factory_nvs_from_excel.py `
  --excel "C:\path\to\licenses-deskbuddy-v1.xlsx" `
  --mqtt-host "mqtt.cubee.chat" `
  --idf-path "C:\Espressif\frameworks\esp-idf-v5.5.3"
```

## 输出的 NVS 键

每台设备的 `factory_nvs.bin` 中会包含这些键：

- `mqtt_host`
- `mqtt_port`
- `mqtt_device_id`
- `mqtt_secret`
- `product_key`

固件启动时会优先从 `factory_nvs/factory_cfg` 读取这些键；缺少时使用编译期默认值。默认 secret 是占位符，没有真实设备密钥时禁用 MQTT。其他产品的 `product_key` 会禁用该出厂身份，不能用更改型号的方式绕过产品校验。

## 分区要求

当前项目约定：

- 分区名：`factory_nvs`
- namespace：`factory_cfg`
- 分区大小：`0x2000`

如果你修改了分区大小，生成脚本里的 `--size` 也要同步调整。

生成器会将有效 NVS 数据按 `--size` 补齐为擦除态 `0xFF`。只读 NVS 生成结果可能只包含已用页，补齐后 USB 烧录覆盖整个专用分区，避免上次烧录的剩余页影响设备身份。生成大小必须按 `0x1000` 对齐，数据为空、未按页对齐或超出指定大小时生成失败。当前打包工具核对公共固件地址与应用大小，出厂 BIN 应使用本生成器输出，并与分区表中的 `0x2000` 大小对应。

## 一机一码与 OTA

Excel 的设备密钥是本机 MQTT 登录凭据，与 OTA 的 ECDSA 签名密钥不同。出厂时按设备 SN 生成唯一 `factory_nvs.bin`，烧录到 `0xD000` 的 `factory_nvs/factory_cfg`；该分区在固件运行时只读，SN 和 secret 不编译进通用应用。

当前硬件型号为 `CB-DPT-001`；NVS 的 `product_key` 使用平台产品标识 `CBDBTHKJHOJH`，旧值 `deskbuddy-v1` 仍作为产品迁移别名接受。硬件型号与产品标识是不同字段，改型号不要求重新生成设备身份。

本地完整烧录包包含对应设备的 `factory_nvs.bin`，只用于该设备，USB 烧录会写入包内凭据。不得用同一设备包烧录其他设备。CSV 与 BIN 均含敏感信息，保存在 Git 忽略的输出目录，不加入公用 OTA 包。

公用 OTA 产物是目标版本的原始应用 `.bin`，镜像内置公开验签公钥；不包含 Excel、出厂 NVS、设备 secret 或签名私钥。设备升级只写非活动应用槽，保留原出厂身份及设备密钥。后续发布仍须遵守 [OTA 兼容规则](../../doc/OTA接入与迁移.md#后续版本可升级性)，不能通过应用 OTA 更改出厂分区位置。
