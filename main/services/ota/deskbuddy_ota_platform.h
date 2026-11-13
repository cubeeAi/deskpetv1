#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif
// 返回已通过出厂配置校验的设备身份；无有效身份时返回空字符串。
const char *deskbuddy_device_id(void);
// 返回单调毫秒，仅用于执行预算和本地超时，不写入外部 UTC 字段。
int64_t deskbuddy_now_ms(void);
// 判断系统 UTC 是否已校准到可用于签名截止时间和版本报告的范围。
bool deskbuddy_utc_time_ready(void);
// 返回 UTC Unix 秒。
int64_t deskbuddy_utc_epoch_seconds(void);
// 返回 UTC Unix 毫秒，用于事件与回执。
int64_t deskbuddy_utc_epoch_millis(void);
// 返回 MQTT 当前连接标记；不等待网络。
bool deskbuddy_mqtt_is_connected(void);
// 将稳定 OTA 信封以 QoS 1 入队，event 区分事件与 ACK，返回消息 ID 或负值。
int deskbuddy_mqtt_publish_ota(const char *envelope, bool event);
// 发布只含实际 versionInfo 的关键 QoS 1 快照，返回消息 ID 或负值。
int deskbuddy_mqtt_publish_ota_version(void);
// 初始化一次启动 UUID；MQTT 重连不改变此标识。
void deskbuddy_version_init(void);
// 添加严格 versionInfo；UTC 或实际镜像信息未就绪时返回 false。
bool deskbuddy_version_append(cJSON *telemetry);
#ifdef __cplusplus
}
#endif
