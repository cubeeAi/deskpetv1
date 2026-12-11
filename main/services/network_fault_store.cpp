#include "services/network_fault_store.h"

extern "C" {
#include "nvs.h"
}

namespace {
constexpr char kNamespace[] = "network_diag";
constexpr char kKey[] = "last_failure";

// 校验固件生成的固定长度十六进制身份，拒绝损坏或未知版本的持久化数据。
bool valid_hash(const char (&hash)[65])
{
    for (unsigned i = 0; i < 64; ++i) {
        if (!((hash[i] >= '0' && hash[i] <= '9') || (hash[i] >= 'a' && hash[i] <= 'f'))) return false;
    }
    return hash[64] == '\0';
}
bool valid_record(const NetworkFaultRecord &r)
{
    return r.version == 1 && r.phase <= 2 && r.step <= 18 &&
        valid_hash(r.source_sha256) && valid_hash(r.config_sha256);
}
} // namespace

// 先读入有界临时对象；长度、版本或内容错误时不覆盖调用者的结果。
esp_err_t NetworkFaultStore::load(NetworkFaultRecord &record) const
{
    nvs_handle_t handle;
    esp_err_t e = nvs_open(kNamespace, NVS_READONLY, &handle);
    if (e != ESP_OK) return e;
    NetworkFaultRecord candidate{};
    size_t size = sizeof(candidate);
    e = nvs_get_blob(handle, kKey, &candidate, &size);
    nvs_close(handle);
    if (e != ESP_OK) return e;
    if (size != sizeof(candidate) || !valid_record(candidate)) return ESP_ERR_INVALID_SIZE;
    record = candidate;
    return ESP_OK;
}

// 预算在 I/O 前消耗，NVS 满或 commit 失败也不会触发高频写入。
esp_err_t NetworkFaultStore::save(const NetworkFaultRecord &record, uint64_t now_ms)
{
    if (!valid_record(record)) return ESP_ERR_INVALID_ARG;
    if (attempts_ >= 8 || (attempted_ &&
        (now_ms < last_attempt_ms_ || now_ms - last_attempt_ms_ < 600000))) return ESP_ERR_INVALID_STATE;
    attempted_ = true;
    last_attempt_ms_ = now_ms;
    ++attempts_;
    nvs_handle_t handle;
    esp_err_t e = nvs_open(kNamespace, NVS_READWRITE, &handle);
    if (e != ESP_OK) return e;
    e = nvs_set_blob(handle, kKey, &record, sizeof(record));
    if (e == ESP_OK) e = nvs_commit(handle);
    nvs_close(handle);
    return e;
}
