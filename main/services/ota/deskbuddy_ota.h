#ifndef DESKBUDDY_OTA_H
#define DESKBUDDY_OTA_H
#include <stdbool.h>
#include <stddef.h>
#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief 硬件与 NVS 初始化后恢复实际镜像和持久化任务，启动独立 worker；返回初始化是否成功。 */
bool deskbuddy_ota_init(void);
/** @brief 接收完整 ota.switch；仅预检、持久化和 ACK，不在 MQTT 回调下载或刷写。 */
void deskbuddy_ota_receive(const char *command, size_t length);
/** @brief 通知 worker QoS1 发布已获 Broker PUBACK；该信号不代表平台业务处理完成。 */
void deskbuddy_ota_on_published(int message_id);
/** @brief MQTT 重连后安排重发持久化事件和实际版本快照，不生成虚构启动身份。 */
void deskbuddy_ota_on_connected(void);
/** @brief 是否存在未安全结束的 OTA，供普通命令及配网重启互斥检查。 */
bool deskbuddy_ota_busy(void);
/** @brief 完成进度的 Broker 发布确认后允许普通遥测包含版本，仍需平台验证跨 Topic 消费顺序。 */
bool deskbuddy_ota_version_report_ready(void);
/** @brief 将实际运行镜像摘要、槽位、构建和启动原因添加到 versionInfo，返回字段添加是否完整。 */
bool deskbuddy_ota_append_version(cJSON *boot, cJSON *module);
#ifdef __cplusplus
}
#endif

#endif
