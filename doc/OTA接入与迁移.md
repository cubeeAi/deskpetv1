# DeskBuddy OTA 接入与迁移

本文说明应用 OTA 的接单、验签、安装和恢复，以及旧布局设备首次通过 USB 迁移的步骤。设备接入见 [MQTT 通讯](MQTT通讯文档.md)，一机一码生成和 USB 包分别由 [Factory NVS](../tools/factory_nvs/README.md) 与 [烧录包工具](../tools/flashing/README.md) 维护。

## 身份与能力

| 项目 | 固件约定 |
| --- | --- |
| 产品标识 | `CBDBTHKJHOJH` |
| 硬件型号 | `CB-DPT-001` |
| 主控模块 / 资产类型 | `MAIN` / `FIRMWARE`，区分大小写 |
| 安装处理器 | `firmware` |
| 芯片与 Flash | ESP32-C3，4 MB |
| 版本 | [deskbuddy_identity.h](../main/services/ota/deskbuddy_identity.h) 定义的 SemVer，写入 ESP-IDF 镜像描述 |

设备支持单模块、`MANUAL` 触发的 `UPGRADE` 与 `DOWNGRADE`。升级目标必须高于实际来源，降级目标必须低于实际来源；同版本 `REINSTALL`、多模块依赖、资源包、模型包、断点续传、下载自动重试和自动 HTTP 重定向均不支持。

应用 OTA 只写非活动应用槽，不更新 bootloader、分区表、出厂身份或 Wi-Fi 配置。分区布局、硬件型号或信任公钥不兼容时，应先完成经过核对的 USB 迁移。

## 命令与签名校验

平台通过 `cubee/{deviceId}/cmd` 下发 `ota.switch`。外层与 payload 的 `reqId` 必须一致；`taskId`、`deviceTaskId`、`packageId` 按 64 位整数处理，允许十进制字符串表示，不能经过浮点转换丢失精度。完整示例的字段结构见 [离线夹具生成器](../tests/ota/generate_ota_fixtures.py)，测试签名和 URL 不能用于真实设备。

固件在擦写前核对来源版本及摘要、目标方向、产品、硬件、模块、包身份、安装处理器、文件大小、SHA-256、兼容范围和时间预算。签名清单须包含 `productionAllowed=true`、`factoryOnly=false`、`credentialSensitive=false`，`allowedOperations` 授权本次方向，`dependencies` 为空。

| 边界 | 上限或要求 |
| --- | --- |
| 完整 MQTT 命令 | 8192 字节，包含外层信封和签名字段 |
| `reqId` | OTA 最多 127 字节；普通命令上限见 MQTT 文档 |
| 目标 SemVer | 31 字节 |
| `downloadUrl` | 2048 字节，HTTPS |
| `signingPayload` | Base64 文本最多 4096 字节，保留清单原始字节验签 |
| `signature` | Base64 文本最多 128 字节 |
| 原始应用 | 最多 `0x1F0000` 字节 |
| 策略 | `allowRollback=true`、`rebootAfterInstall=true`、`timeoutSeconds=30～3600` |

`compatibleFrom` 支持 `>`、`>=`、`<`、`<=`、`=` 的空格或逗号分隔条件交集，不支持通配符、`^`、`~`、`||`。策略截止时间及接受任务后的执行预算共同限制执行；同任务重投不重新计算一份完整预算。

清单使用 SPKI P-256 公钥和 `SHA256withECDSA` 验签，`signingKeyId` 为该公钥 SPKI DER 的 SHA-256。验签针对 Base64 解码后的原始清单字节，不能重新序列化 JSON 后替代原文，也不能直接签署 `app.bin` 代替平台冻结的清单。

HTTPS 下载使用 ESP-IDF CA 证书集合校验证书链与主机名。下载完成后核对整个原始应用的大小、SHA-256、镜像描述版本和实际镜像长度，全部通过才设置新启动槽。

## 发布流程

1. 修改 [统一版本头](../main/services/ota/deskbuddy_identity.h)，在 ESP-IDF 环境重新构建。
2. 运行元数据工具，核对实际二进制与源码版本、硬件、模块、公钥及槽位容量：

   ```powershell
   idf.py build
   python tools/flashing/describe_ota_package.py
   ```

   默认输出 `build/deskpetv1.bin` 与 `build/ota-package.json`。工具需要 `cryptography`，只生成镜像元数据，不生成平台 `packageId`、下载凭证或任务签名。
3. 向平台上传原始应用 `.bin`。ELF、ZIP、合并 Flash 镜像、bootloader、分区表和出厂 NVS 均不能作为应用 OTA 文件。
4. 填写已验证的 `compatibleFrom`、操作方向和安装处理器，完成平台文件校验；使用本机私钥签署平台冻结的原始清单，再发布固件包。
5. 为设备创建 `MANUAL` 任务。每台设备的来源版本与摘要来自其真实版本报告，不为所有设备固定填写同一来源。
6. 分别检查接单、阶段进度、新镜像启动、实际版本与摘要，以及平台最终任务状态。`ACCEPTED` 或 Broker PUBACK 均不能代替最终安装验收。

每次更改镜像或签名清单都应重新生成对应元数据和签名。不要根据历史目录名判断实际版本，不复用摘要、硬件或模块信息不匹配的旧包。

## 公钥与一机一码

默认公开信任锚点为 [trusted_public_key.pem](../main/services/ota/trusted_public_key.pem)，平台须登记与设备内置值一致的公钥。需要自定义公钥时，在构建和元数据生成时指定同一文件：

```powershell
idf.py -D DESKBUDDY_OTA_PUBLIC_KEY_FILE=C:/keys/cubee-public.pem reconfigure build
python tools/flashing/describe_ota_package.py --public-key C:/keys/cubee-public.pem
```

构建配置拒绝包含私钥的 PEM；缺少公钥可构建 USB 镜像，但该镜像不能通过有效的 OTA 签名校验。固件只内置一把信任公钥，平台登记或本机替换文件不会改变已烧录设备。换钥必须保证旧设备能够验证信任迁移所用的包。

MQTT 设备 `secret` 用于登录，OTA 私钥用于发布签名，两者独立。设备身份位于 `factory_nvs/factory_cfg`，地址 `0xD000`、大小 `0x2000`，应用 OTA 保留它；本地完整 USB 包会重新写入包内的出厂身份，必须与目标设备 SN 对应。

通用应用、公开 OTA 包和 Git 中不得包含设备 secret、出厂 Excel、私有 NVS 或签名私钥。根目录许可证不改变设备凭据和发布私钥的保管范围。

## 接单、进度与恢复

预检和验签由主循环执行，完整任务与 `ACCEPTED` 先保存到 `ota_state`，再发送接受回执。独立 OTA worker 负责下载、Flash 写入、进度补报和重启；MQTT 回调负责拼包和有界交接。OTA 期间普通命令返回 `BUSY`，配网配置写入返回 HTTP 409。

同一执行合同重投不重复刷写，可更新投递 `reqId` 和下载 URL，并保留原执行预算及报告序号。冲突合同、未结束任务或尚未补报完的终态与版本会阻止新任务。OTA 不使用普通命令的 RAM 去重缓存，也不以普通 `DONE` 表示安装成功。

`otaProgress` 的 `reportId`、`messageId`、`eventSeq`、任务身份和信封内容先持久化，再以 QoS 1 发布。阶段为 `DOWNLOADING`、`VERIFYING`、`INSTALLING`、`REBOOTING`；终态为 `SUCCESS`、`FAILED`、`ROLLED_BACK` 或 `ROLLBACK_FAILED`。Broker PUBACK 后移除对应待补报项；断线重发同一信封，重连重放最近终态，然后发送实际版本。

新镜像启动时核对实际槽位、原始包摘要、版本与设备身份。通过本地启动健康确认后取消 ESP-IDF 自动回滚；新镜像未确认且再次重启时由 bootloader 回退，来源固件按实际槽位报告 `ROLLED_BACK`。下载或校验失败不会激活目标，OTA 状态损坏时保留存储现场并禁用升级，不自动擦除修复。

`versionInfo` 包含本次启动 UUID、实际槽位、镜像版本、完整原始包摘要、真实 Secure Boot 状态和 UTC `reportedAt`。未校时不生成版本时间；本地启动健康确认不等待网络。OTA 恢复报告按传输顺序补报进度和版本，PUBACK 仅证明 Broker 接收，平台跨 Topic 消费及最终任务确认仍需端到端验证。普通遥测的版本携带规则见 [MQTT 遥测](MQTT通讯文档.md#4-遥测与事件)。

## 后续版本可升级性

官方产品以 `1.1.0` 为兼容基线，应用下载为完整镜像，不要求逐个安装中间版本；具体可升级范围由发布包已签署的 `compatibleFrom` 决定。

例如，目标 `1.1.2` 可对经过验证的 `1.1.0`、`1.1.1` 来源声明 `>=1.1.0 <1.1.2`。该范围不代表任意同版本设备都兼容：还须核对产品、硬件、模块大小写、公钥和分区布局。

发布新的兼容范围前应验证：

- 来源设备信任该包的签名公钥，产品、`CB-DPT-001`、`MAIN/FIRMWARE` 及 `firmware` 安装处理器一致。
- bootloader 与双槽布局兼容，应用大小不超过 `0x1F0000`；每次构建使用实际容量检查结果，不沿用旧版本余量。
- 新版本能够读取来源版本的配置、出厂身份和 `ota_state`；回滚到来源固件后仍可恢复配置，不清除 Wi-Fi、身份或校准数据。
- 基线和已发布中间版本到目标的路径均验证验签、下载、启动确认、真实版本与摘要上报、失败回滚和断网补报。

已安装的小写 `main` 模块或旧硬件型号 `deskbuddy-v1` 不能直接当作当前身份使用。先通过 USB 安装兼容基线，再核对真实 `versionInfo`；不能只修改平台任务、JSON 元数据或已签署清单。出厂 NVS 的 `product_key=deskbuddy-v1` 是兼容别名，与硬件型号和模块编码分别处理，不能据此假定 OTA 清单也接受旧值。

## 双槽分区

完整定义以 [partitions_ota.csv](../partitions_ota.csv) 为准。

| 分区 | 地址 | 大小 | 用途 |
| --- | --- | --- | --- |
| nvs | `0x9000` | `0x4000` | Wi-Fi 与本地配置 |
| factory_nvs | `0xD000` | `0x2000` | 只读出厂身份 |
| phy_init | `0xF000` | `0x1000` | PHY |
| otadata | `0x10000` | `0x2000` | bootloader 槽位选择 |
| ota_state | `0x12000` | `0xE000` | 任务与稳定报告发件箱 |
| ota_0 | `0x20000` | `0x1F0000` | 应用 A |
| ota_1 | `0x210000` | `0x1F0000` | 应用 B |

[sdkconfig.defaults](../sdkconfig.defaults) 启用双槽、启动回滚和 TLS，将主任务栈设为 8 KiB；已有 `sdkconfig` 不会自动覆盖全部默认值。构建前核对 `CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions_ota.csv"` 和 `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`。

## 旧单分区设备首次 USB 迁移

本节只适用于旧应用位于 `0x10000`、普通 NVS 位于 `0x9000`、出厂 NVS 位于 `0xD000` 的本产品布局。先读取并核对原分区表、保存设备配置备份，并停止平台未终结 OTA 任务。其他产品或未知布局不能照用这些地址。

确认布局后，在 ESP-IDF 终端依次执行，替换实际串口：

```powershell
idf.py build
python -m esptool --chip esp32c3 --port COM5 read_flash 0x9000 0x6000 build/device-nvs-backup.bin
python -m esptool --chip esp32c3 --port COM5 erase_region 0x10000 0x10000
idf.py -p COM5 flash
```

前一步成功后再执行下一步。备份含私有配置，应存放在受控目录。定向擦除覆盖新 `otadata/ota_state` 区域与旧应用头，保留 `0x9000` 普通 NVS 和 `0xD000` 出厂身份；随后按新构建烧录 bootloader、分区表、`ota_data_initial.bin` 和 `0x20000` 应用。

使用单设备 USB 包时，显式迁移入口为 `一键烧录.bat COM5 migrate-factory`；该包会写入它携带的 `factory_nvs.bin`，先核对 SN。普通 USB 重刷不会清除 `ota_state`，不能用它覆盖正在执行或尚未终结的 OTA 任务。已使用双槽布局的设备重刷公共构建时，按生成的 `flasher_args.json` 操作并保留身份。

安装后重新读取实际硬件型号、`MAIN` 模块、版本、摘要及设备身份，确认符合本次构建再创建 OTA 任务。整片擦除不是保留身份迁移的步骤。

## 验证

在已配置 `IDF_PATH` 和主机 GCC/G++ 的环境执行：

```powershell
.\tests\run_mqtt_protocol_tests.ps1
.\tests\run_ota_tests.ps1
idf.py build
```

编译器可通过 `-Compiler` 指定；OTA 测试使用的 Python 需安装 `cryptography`。测试直接编译生产协议、验签与恢复代码，使用真实 mbedTLS 和 SDK/网络替身，覆盖升级、降级、重复接单、URL 重绑定、损坏下载、超时、持久化失败、断电恢复、摘要自检、回滚及连续槽位切换。测试私钥仅用于临时夹具。

实机与平台验收另外检查属性控制、配置保留、版本与上传包一致、签名升级和降级、新镜像确认、断电回滚、断网补报及 Core 最终状态。离线测试或本地构建不能证明设备已安装新固件，也不能证明长期联网稳定。
