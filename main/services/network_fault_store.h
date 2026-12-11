#pragma once

#include <cstdint>
extern "C" {
#include "esp_err.h"
}

// 单条版本化故障摘要，不包含 SSID、口令、鉴权报文或业务内容。
// source/config 摘要用于区分无线参数对照镜像；时间为本次启动的单调时钟。
struct NetworkFaultRecord {
    uint32_t version = 1;
    uint32_t phase = 0;
    uint32_t step = 0;
    int32_t result = 0;
    int32_t wifi_reason = 0;
    int32_t tx_power_qdbm = -1;
    uint32_t wifi_failures = 0;
    uint32_t wifi_restarts = 0;
    uint32_t wifi_rebuilds = 0;
    uint32_t reserved = 0; // 显式占位，持久化不包含未初始化的结构体填充字节。
    uint64_t uptime_ms = 0;
    uint64_t offline_ms = 0;
    char source_sha256[65]{};
    char config_sha256[65]{};
    uint8_t reserved_tail[6]{};
};
static_assert(sizeof(NetworkFaultRecord) <= 256, "fault record must remain bounded");

// 由网络 worker 独占；只在深度恢复后写单条摘要，10 分钟至多一次、每次启动至多 8 次。
// 失败的写入也消耗预算，不擦除分区或其他命名空间，不自动清理旧配置腾空间。
class NetworkFaultStore {
public:
    esp_err_t load(NetworkFaultRecord &record) const;
    esp_err_t save(const NetworkFaultRecord &record, uint64_t now_ms);
private:
    bool attempted_ = false;
    uint64_t last_attempt_ms_ = 0;
    unsigned attempts_ = 0;
};
