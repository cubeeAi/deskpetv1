# DeskBuddy OTA 接入与首次迁移

## 主控模块编码与旧设备迁移

主控模块统一为 `MAIN/FIRMWARE`。身份头中的模块常量供版本报告、进度、命令预检、清单验签及包元数据共用；模块值区分大小写，不改写已签署清单。每次改合同后重新构建，并以工具生成的真实摘要和元数据发布。

已经安装的小写 `main` 固件不能直接接收 `MAIN` 包。对仍有效且未重置的身份，首次切换通过USB更新并保留身份、Wi-Fi和配置；本次2026-10-04测试环境旧身份已重置，应按下文“本次身份重置”执行整片擦除和新包安装。确认平台完整报告同时包含 `MAIN`、实际版本、实际包摘要和正确硬件型号后，再创建升级任务。旧任务的模块身份已经冻结，不能改名继续执行。

平台当前投影随新完整报告替换，历史上报保持原文。新发布包、签名清单、依赖、命令、阶段进度和最终版本必须使用相同大写编码。离线回归不代表已更新实物设备；USB 安装、真实升级与失败回滚需再验证。


本固件按 Cubee 的 `OTA固件对接指南.md` 实现 OTA v1，复用 `esp32-light-red` 的可靠接单、真实验签和启动恢复逻辑。产品为 `CBDBTHKJHOJH`，签名清单 hardwareModel 必须为 `CB-DPT-001`；官网目录的产品标识为 `deskbuddy`，固件文件短名可使用 `deskbuddy-v1`。产品、硬件及 SemVer 集中维护在 `main/services/ota/deskbuddy_identity.h`，当前版本为 1.1.2。

## 安装合同

- 云端通过 `cubee/{deviceId}/cmd` 下发 `ota.switch`，使用原协议的 payload、modules 与 policy，任务身份和大小兼容十进制字符串，保持 64 位精度。
- 支持一个 MAIN/FIRMWARE 模块、MANUAL、UPGRADE 或 DOWNGRADE；目标版本必须按 SemVer 严格高于或低于实际来源版本。支持 `> / >= / < / <= / =` 条件交集，不支持范围通配符、`^ / ~ / ||`。
- 要求 allowRollback=true、rebootAfterInstall=true、timeoutSeconds=30～3600；不支持 REINSTALL、资源或模型包、多模块依赖、断点续传、自动重试及自动跟随 HTTP 重定向。
- 单条命令最大 8192 字节，reqId 最多 127 字节，目标 SemVer 最多 31 字节，下载 URL 最大 2048 字节，原始签名清单最大 4096 字节。原始应用包最多 0x1F0000 字节。

设备在擦写前校验产品、硬件、来源版本及摘要、目标方向、包身份、大小、安装处理器、compatibleFrom、许可及截止时间。生产清单须 productionAllowed=true、factoryOnly=false、credentialSensitive=false，allowedOperations 授权实际方向，dependencies 为空。

HTTPS 下载使用 ESP-IDF 证书包验证服务器。清单采用预置信任的 SPKI P-256 公钥与 SHA256withECDSA，验证 base64 解码后的原始字节，不重新序列化 JSON；signingKeyId 为 SPKI DER 的 SHA-256。完整原始 app.bin 的大小和 SHA-256、ESP-IDF 镜像描述版本均匹配后才设置新启动槽位。

MQTT 正式入口为 `mqtts://mqtt.cubee.chat:8883`，同样使用 ESP-IDF CA 证书集合并保留主机名校验。旧出厂 NVS 的已知明文入口在连接时映射到该正式入口，不改写 SN、密钥或只读分区；其他 1883 入口禁用。官网参数必须填写主机 `mqtt.cubee.chat`、端口 `8883`，且使用已经启用 TLS 的新构建，不能只改后台端口。

## 命令回执调度

`1.1.2` 继续使用 ESP-MQTT 异步发件箱，普通属性执行完成后先保存并入队 `DONE`，再入队变化遥测；`ACCEPTED` 与 `DONE` 保持 QoS 1，普通遥测保持 QoS 0。OTA 进度及版本报告仍沿用独立流程。

`sdkconfig.defaults` 开启 `CONFIG_MQTT_USE_CUSTOM_CONFIG`，并将 `CONFIG_MQTT_POLL_READ_TIMEOUT_MS` 设为 `50`。现有 `sdkconfig` 也须同步；构建后检查生成配置的实际值。该值限制单轮网络读等待，避免前序 QoS 0 报文发送后继续空等一秒，不是端到端时延保证。缩短等待会增加空闲轮询次数，实际控制延迟和功耗须在升级后验收。

## 信任公钥与产物

2026-10-04 的大写基线产物位于 `build-main-contract/`，实际版本 `1.1.0`，元数据明确为 `MAIN/FIRMWARE`。原 `build/`、`tools/flashing/package-ota/` 或此前另存的 `1.1.1` 文件均需重新构建并检查，不能只修改 JSON 模块字段或复用旧签名。平台和官网的旧发布记录已清理；实物设备尚需 USB 更新。

默认公开信任锚点是 [trusted_public_key.pem](../main/services/ota/trusted_public_key.pem)，与本项目下载的 `ota-public.pem` 一致，signingKeyId 为 `9c1d94d8c92e983e34ca9150abfae80aa643559a52aaa7dda2738b86085001c8`。平台须登记同一公钥，设备烧录的来源版本与 OTA 目标版本均须内置该公钥。更换本地文件不会更新已烧录设备；仍使用参考项目旧公钥的设备须先通过 USB 安装新公钥基线，再使用新密钥签名的升级包。

私钥 `ota-private.pem` 由发布者在本机保管，仅用于签名平台冻结的原始清单；清单绑定固件 SHA-256、大小、产品、硬件、版本及来源兼容范围。平台与设备使用公钥验签，并核对下载文件与清单一致。平台只保存公钥；管理台可选择本机 PKCS8 私钥签名，私钥不上传平台、不编入固件、不加入发布包或 Git。固件版本包在上传、平台校验后才取得真实签名清单，不能用直接签署 app.bin 代替清单签名。

如平台换钥，可在 ESP-IDF 终端构建时指定公开 PEM：

```powershell
idf.py -D DESKBUDDY_OTA_PUBLIC_KEY_FILE=C:/keys/cubee-public.pem reconfigure build
```

缺失公钥的镜像允许 USB 构建，但拒绝 OTA；CMake 拒绝私钥文件，运行时要求 P-256 SPKI。更换信任锚点必须保证已安装设备能验证迁移包。

平台只上传目标版本的原始应用 `.bin`，不能上传 ELF、zip、合并 Flash 镜像、bootloader、分区表或出厂凭据。默认构建的应用为 `build/deskpetv1.bin`；单独保存的版本产物位于 `tools/flashing/package-ota/deskbuddy-v1-<版本>/`，须按包内元数据核对实际版本。生成实际上传元数据：

```powershell
python tools/flashing/describe_ota_package.py
```

输出 `build/ota-package.json`，包含产品、硬件、MAIN/FIRMWARE、实际版本、fileSize、sha256、signingKeyId 和 installHandler。工具需要 ESP-IDF Python 环境已有的 cryptography；它不创建平台 packageId、签名或下载凭证。采用自定义公钥构建时，生成元数据也必须传 `--public-key` 指向同一 PEM。

每次发布前修改统一版本头并重建。禁止将设备 secret 编译进应用；出厂凭据继续来自独立 factory_nvs，OTA 不读取私钥，也不覆盖设备身份和本地配置。旧出厂 NVS 中的 product_key=deskbuddy-v1 作为该硬件的迁移别名继续接受；新量产导出使用 CBDBTHKJHOJH。其他产品码拒绝，OTA 清单本身始终严格绑定 CBDBTHKJHOJH。

当前 `1.1.2` 包用于同一产品、硬件、公钥和双槽布局的 `1.1.0`、`1.1.1` 来源。上传新构建的原始应用 `.bin`，模块填写大写 `MAIN`，硬件型号填写 `CB-DPT-001`，安装处理器为 `firmware`，来源兼容范围为 `>=1.1.0 <1.1.2`，允许操作为 `UPGRADE`。平台完成文件校验后，选择同一公钥并使用本机对应私钥签署平台冻结清单，再发布并创建 MANUAL 升级任务。当前工作区及默认 `build/` 为 `1.1.2`；实际升级、启动确认和升级后的控制延迟须在设备安装后验收。历史目录中的同名文件不得代替当前构建，上传前按新生成的元数据核对实际镜像版本与摘要。

### 从旧硬件型号迁移

旧镜像使用 `deskbuddy-v1` 作为硬件型号，新镜像统一使用 `CB-DPT-001`。设备上报的 `versionInfo.hardware.model`、官网底包布局、后台 OTA 元数据和签名清单须使用同一个型号。原设备运行旧镜像时会拒绝 `CB-DPT-001` 清单；首次切换须通过 USB 安装新型号基线，不能仅改后台字段或只重建目标版本。

USB 更换基线前先核对分区布局、保存配置备份并停止未终结 OTA 任务。已使用双槽布局的设备可按 `build/flasher_args.json` 重刷公共构建，不写入或擦除 `factory_nvs`；旧单分区设备继续使用下文的首次迁移流程。重刷后确认平台收到 `CB-DPT-001`、实际版本与新应用摘要，再安排升级。

旧出厂 NVS 的 `product_key=deskbuddy-v1` 仍作为产品迁移别名接受，与硬件型号校验分开；设备 SN、MQTT secret 和 Wi-Fi 配置无需更换。重新构建后应用摘要会变化，OTA 目标必须重新上传、校验并签署平台冻结的新清单，不能复用旧包签名。官网同产品、型号、版本的底包不可覆盖，已发布记录须按后台版本规则处理。

## 后续版本可升级性

`1.1.0` 是本硬件的 OTA 兼容基线。后续普通版本发布优先支持从该基线直接升级，不要求先安装所有中间版本。当前下载的是完整应用，设备只检查目标高于实际来源、签名清单范围包含来源，并校验签名、硬件、摘要及安装条件，没有相邻版本限制。

| 目标版本示例 | 来源兼容范围 | 允许的稳定来源示例 |
| --- | --- | --- |
| `1.1.2` | `>=1.1.0 <1.1.2` | `1.1.0`、`1.1.1` |
| `1.2.0` | `>=1.1.0 <1.2.0` | `1.1.0`、`1.1.1`、后续已发布的 `1.1.x` |

生产发布按 `>=1.1.0 <目标版本` 填写已验证兼容的来源范围，授权 UPGRADE；`>=1.1.0 <=1.1.1` 是本次两个重建版本的双向测试范围。范围由包上传元数据与签名清单约束，不写死到固件。平台为每台设备冻结实际 fromVersion/fromSha256，不能为所有旧设备固定填写某一个来源。修改已冻结的范围需要重新准备上传会话和签名清单，不能只修改任务报文。

每个新版本发布前须保持并验证以下兼容条件：

- 使用 `1.1.0` 已信任的公钥签名；当前固件只内置一把公钥，登记新公钥不会更新旧设备。换钥需要单独的信任迁移方案，不能直接改用新私钥签署面向旧设备的包。
- 保持 OTA v1 命令、清单、进度及版本报告合同，以及产品、硬件、MAIN/FIRMWARE、firmware 安装处理器约定。
- 保持本硬件双槽分区及启动回滚合同。应用 OTA 不更新 bootloader 或分区表；应用须不超过 `0x1F0000` 字节。当前构建余量为 90448 字节，新功能须继续通过容量检查。
- 新版本须读懂基线版本的配置、出厂身份及 ota_state 任务记录；配置迁移同时兼容启动回滚后的旧固件，不清除 Wi-Fi、身份或校准数据。
- 对 `1.1.0 → 目标版本` 和已发布中间版本到目标的路径完成验签、下载、启动确认、版本摘要上报及失败回滚验证，再声明该范围兼容。若引入无法直接兼容的变化，先提供经过验证的迁移路径并标明范围。

## 本次身份重置

2026-10-04已备份清除旧设备身份、授权码、领取和库存，重置两个产品的SN计数并各生成10台新库存。旧完整包、旧factory NVS和旧身份表失效；不能只改模块或继续沿用旧secret。本次先领取官网1.1.0新包，通过USB整片擦除再完整烧录，重新配网和绑定，核对MAIN、CB-DPT-001和真实摘要，再测试1.1.0 ↔ 1.1.1。此次重置完成后，下节身份保留规则适用于新身份的日常OTA。

## 一机一码凭据保留

设备的 MQTT secret 与 ECDSA 签名私钥分别属于设备登录和固件发布。量产从授权表按 SN 生成唯一 `factory_nvs.bin`，由本地完整烧录包写入 `0xD000`、大小 `0x2000` 的只读 factory_nvs 分区；应用从 factory_cfg 读取 mqtt_device_id、mqtt_secret 等配置，不把表格凭据编译进应用。

公用 OTA 包仅包含原始应用及公开验签公钥，不携带设备 secret、授权表、出厂 NVS 或签名私钥。升级流程使用非活动应用槽，独立 ota_state 保存任务，均不擦写 factory_nvs。因此带一机一码凭据的 `1.1.0` 可继续安装兼容升级包，设备 SN 与 secret 保持原值。

本地完整烧录包包含对应 SN 的出厂凭据，不能作为公用 OTA 文件，也不能重复烧录到其他设备。USB 完整烧录会写入包内 factory_nvs；普通应用 OTA 保留既有身份。

## 接单、进度及启动恢复

任务验签和本地预检在主循环执行，完整任务及 ACCEPTED 先保存到 ota_state，再发送接受回执。独立 OTA worker 完成下载、Flash 写入和事件补报；MQTT 回调不执行上述耗时操作。OTA 期间普通控制和配置重启返回 BUSY 或 HTTP 409。

同一执行合同重投不重新擦写，可更新 reqId 和下载 URL，保留原执行预算及报告序号；冲突合同、未完成的旧任务或未送达的终态与版本快照会阻止新任务。OTA 不使用普通命令 RAM 幂等缓存，也不以普通 DONE 代替安装结果。

otaProgress 的 reportId、messageId、eventSeq、任务身份和信封内容先持久化，再以 QoS 1 发布。阶段为 DOWNLOADING、VERIFYING、INSTALLING、REBOOTING，最终为 SUCCESS、FAILED、ROLLED_BACK 或 ROLLBACK_FAILED。Broker PUBACK 后移除待补报项；断线重发稳定信封，重连重放最近终态，然后报告实际版本。

新镜像启动后验证实际槽位、原始包摘要、版本及设备身份；OLED 等本地初始化失败会在启动确认前停止。确认健康后取消 ESP-IDF 自动回滚，校时后补报 SUCCESS，再上报 versionInfo。新镜像未确认且重启时由 bootloader 回退，旧固件根据实际旧槽位上报 ROLLED_BACK。下载中断或校验失败不激活目标，保留运行镜像；OTA 状态损坏不自动擦除，禁用升级并保留维护现场。

versionInfo 使用每次启动生成的 UUID、实际运行槽位、镜像 SemVer、完整原始包摘要、真实 Secure Boot 状态及 UTC reportedAt。未校时不伪造版本时间；本地启动健康确认不等待网络。QoS 1/PUBACK 只证明 Broker 接收，跨 Topic 的 Core 业务消费及最终 OTA 确认仍需平台联调。

## 双槽分区

使用 [partitions_ota.csv](../partitions_ota.csv)，Flash 必须为 4 MB。

| 分区 | 地址 | 大小 | 用途 |
| --- | --- | --- | --- |
| nvs | 0x9000 | 0x4000 | 既有 Wi-Fi 与显示配置 |
| factory_nvs | 0xD000 | 0x2000 | 只读出厂身份，位置不变 |
| phy_init | 0xF000 | 0x1000 | PHY |
| otadata | 0x10000 | 0x2000 | bootloader 槽位选择 |
| ota_state | 0x12000 | 0xE000 | 任务与稳定报告发件箱 |
| ota_0 | 0x20000 | 0x1F0000 | 应用 A |
| ota_1 | 0x210000 | 0x1F0000 | 应用 B |

`sdkconfig.defaults` 启用双槽、启动回滚与 TLS 验签，并将执行预检的主任务栈设为 8 KB，OTA worker 栈为 12 KB。已有 sdkconfig 不会自动覆盖全部默认值；升级现有开发环境时确认 `CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions_ota.csv"` 和 `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y` 后重新构建。当前应用剩余空间有限，每次构建均须通过槽位容量检查。

## 旧单分区设备首次 USB 迁移

旧应用位于 0x10000，应用 OTA 无法迁移分区表或 bootloader。首次迁移需 USB，先保存设备配置备份，并停止平台上未终结的 OTA 任务。

在 ESP-IDF 终端运行，替换实际 COM 口：

```powershell
python -m esptool --chip esp32c3 --port COM7 read_flash 0x9000 0x6000 build/device-nvs-backup.bin
idf.py build
python -m esptool --chip esp32c3 --port COM7 erase_region 0x10000 0x10000
idf.py -p COM7 flash monitor
```

备份含设备敏感配置，妥善保存，不加入发布包。显式擦除仅覆盖新 otadata/ota_state 区域及旧应用头，保留 0x9000 默认 NVS 与 0xD000 出厂 NVS。随后完整烧录包含新 bootloader、分区表、ota_data_initial.bin 和 0x20000 应用。

量产烧录包同步使用新地址，并检查构建 flasher_args.json。旧设备用 `一键烧录.bat COM7 migrate-factory`；该包会重新写入它携带的 factory_nvs.bin，必须核对设备 SN。新设备或已迁移设备可正常使用一键脚本。普通 USB 重刷不清除 ota_state，不可用于正在执行或等待终结的 OTA 任务。

上述保留配置迁移适用于本产品的旧布局。如果设备原先安装其他产品固件，须先核对实际分区与配置命名空间；不能仅按相同分区名称宣称配置兼容。用户选择全新重刷时，先执行 `esptool --chip esp32c3 --port 实际串口 erase_flash`，成功后烧录当前产品的完整包及该设备专用出厂身份，启动后重新配网。这是 USB 安装流程，不是应用 OTA。

## 验证

```powershell
.\tests\run_mqtt_protocol_tests.ps1 -IdfPath 'C:\Espressif\frameworks\esp-idf-v5.5.3' -Compiler 'C:\msys64\ucrt64\bin\g++.exe'
.\tests\run_ota_tests.ps1 -IdfPath 'C:\Espressif\frameworks\esp-idf-v5.5.3' -Compiler 'C:\msys64\ucrt64\bin\gcc.exe' -Python 'C:\Users\LiChennan\.espressif\python_env\idf5.5_py3.11_env\Scripts\python.exe'
idf.py build
```

离线用例直接编译生产代码，验签使用真实 mbedTLS；测试私钥在临时进程中生成，不进入正式镜像。SDK 和网络替身覆盖升级、降级、重复接单、URL 重绑定、下载损坏、超时、NVS 失败、断电恢复、真实摘要自检、启动回滚及连续 A/B 切换。

实机验收仍需验证：五个属性与位置整组生效、非法输入保留旧配置、旧响应失效、实际版本与上传包一致、签名升级和降级、新镜像确认、断电回滚、断网补报、Core 最终任务状态、设备凭据及 Wi-Fi 配置保持。本文记录本地实现，不表示线上设备已升级。
