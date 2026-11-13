# DeskBuddy 文档

首次构建、接线、烧录和配网从项目 [README](../README.md) 开始。这里按设备接入、产品能力和固件维护提供参考资料。

| 文档 | 用途 | 实现依据 |
| --- | --- | --- |
| [MQTT 通讯](MQTT通讯文档.md) | 身份、Topic、下行信封、两阶段回执、遥测与天气请求 | [接入实现](../main/services/app_services.cpp)、[协议模块](../main/services/mqtt_protocol.cpp) |
| [产品物模型](deskbuddy-v1的物模型文档.md) | 属性、枚举、位置配置、服务与事件 | [物模型校验](../main/services/thing_model.cpp)、[产品身份](../main/services/ota/deskbuddy_identity.h) |
| [物模型 JSON](deskbuddy-v1-thing-model.json) | 平台导入定义：16 个属性、3 个服务、4 个事件 | 与产品物模型及固件能力同步维护 |
| [OTA 接入与迁移](OTA接入与迁移.md) | 签名、兼容范围、双槽恢复、发布和 USB 迁移 | [OTA 实现](../main/services/ota/deskbuddy_ota.c)、[验签](../main/services/ota/deskbuddy_ota_verify.c)、[分区表](../partitions_ota.csv) |
| [第三方资源](第三方资源.md) | 依赖许可与点阵字库来源核对 | [项目许可证](../LICENSE)、[字库生成器](../tools/generate_cjk_font.ps1) |

## 工具说明

- [Factory NVS](../tools/factory_nvs/README.md)：从设备身份表生成一机一码 CSV/BIN。
- [USB 烧录包](../tools/flashing/README.md)：生成单设备或批量烧录包，核对公共固件与私有身份。
- [串口日志与挂测](../tools/monitor/README.md)：连续采集、断线重连和日志轮换。

## 阅读边界

`CBDBTHKJHOJH` 是平台产品标识，`CB-DPT-001` 是硬件型号，`deskbuddy-v1` 是项目和文件短名；三者用途不同。固件版本以 [身份头](../main/services/ota/deskbuddy_identity.h) 和实际运行镜像为准。

文档中的协议能力描述当前代码行为。离线测试、固件构建、设备实际安装和长期稳定运行分别验证，不互相替代。发布前按实际设备完成联网、控制、断线恢复和 OTA 验收。
