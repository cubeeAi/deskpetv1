#ifndef DESKBUDDY_OTA_VERIFY_H
#define DESKBUDDY_OTA_VERIFY_H
#include "deskbuddy_ota_protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 校验单模块手动升级或降级命令、可信 P-256 签名和对应安装许可；不操作 Flash。
 * @param public_key_pem 构建时预置的 SPKI 公钥，空值表示尚未配置，禁止升级。
 * @param current_version 当前实际镜像版本；current_sha256 是完整运行包的摘要。
 * @param now_seconds 当前已同步 UTC 秒；用于检查截止时间。
 * @param plan 成功时写入可执行计划；code/message 返回静态中文拒绝说明。
 * @return true 表示全部预检通过；任何不支持或不安全条件均返回 false。
 */
bool deskbuddy_ota_verify_command(const char *command, size_t length, const char *public_key_pem,
                                   const char *current_version, const char *current_sha256, int64_t now_seconds,
                                   deskbuddy_ota_plan_t *plan, const char **code, const char **message);
#ifdef __cplusplus
}
#endif

#endif
