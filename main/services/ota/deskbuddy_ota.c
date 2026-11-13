#include "deskbuddy_ota.h"

#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_efuse.h"
#include "esp_http_client.h"
#include "esp_image_format.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_secure_boot.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/sha256.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "deskbuddy_ota_platform.h"
#include "deskbuddy_identity.h"

#include "deskbuddy_ota_key.h"
#include "deskbuddy_ota_protocol.h"
#include "deskbuddy_ota_verify.h"


#define OTA_EVENT_BYTES 2048
#define OTA_ACK_BYTES 1024
#define OTA_OUTBOX_SIZE 4
#define OTA_RECORD_FORMAT 1

/** @brief 设备本地执行阶段；终态记录保留到下一项合法任务接受，避免重投再次刷写。 */
typedef enum { OTA_QUEUED, OTA_DOWNLOADING, OTA_VERIFYING, OTA_INSTALLING, OTA_REBOOTING, OTA_TERMINAL } ota_phase_t;

/** @brief 单次任务的持久化记录；操作方向保存在原始命令中，事件发送前原子提交。 */
typedef struct {
    uint32_t format;
    bool used;
    ota_phase_t phase;
    int64_t task_id;
    int64_t device_task_id;
    int64_t package_id;
    uint32_t attempt;
    uint32_t event_seq;
    uint32_t progress;
    uint32_t file_size;
    int64_t expires_at;
    char req_id[128];
    char source_version[101];
    char source_sha[65];
    char target_version[101];
    char target_sha[65];
    char source_slot[20];
    char target_slot[20];
    char command[DESKBUDDY_OTA_COMMAND_BYTES + 1];
    char accepted_ack[OTA_ACK_BYTES];
    char terminal_event[OTA_EVENT_BYTES];
    char events[OTA_OUTBOX_SIZE][OTA_EVENT_BYTES];
    uint32_t event_count;
} ota_record_t;

static const char *TAG = "deskbuddy_ota";
static ota_record_t g_ota;
static nvs_handle_t g_ota_nvs;
static SemaphoreHandle_t g_ota_lock;
static QueueHandle_t g_publish_acks;
static atomic_bool g_ota_ready;
static atomic_bool g_ota_busy;
static atomic_bool g_version_pending;
static atomic_bool g_replay_terminal;
static atomic_bool g_storage_failed;
static char g_running_sha[65];
static char g_running_version[101];
static char g_running_slot[20];
static char g_build_id[101];
static char g_boot_reason[32];

/** @brief 保存整个上下文；失败后禁止继续激活，保留旧镜像和诊断现场。调用方须持锁。 */
static bool save_record(void)
{
    if (nvs_set_blob(g_ota_nvs, "execution", &g_ota, sizeof(g_ota)) != ESP_OK || nvs_commit(g_ota_nvs) != ESP_OK) {
        g_storage_failed = true;
        ESP_LOGE(TAG, "OTA context commit failed; activation disabled"); return false;
    }
    return true;
}

/** @brief 计算指定镜像原始包的完整 SHA-256，包括镜像末尾摘要；不使用 ELF 或分区摘要 API。 */
static bool hash_image(const esp_partition_t *partition, uint32_t file_size, char output[65])
{
    if (partition == NULL || file_size == 0 || file_size > partition->size) return false;
    unsigned char *buffer = malloc(4096), digest[32];
    if (buffer == NULL) return false;
    mbedtls_sha256_context sha; mbedtls_sha256_init(&sha);
    bool valid = mbedtls_sha256_starts(&sha, 0) == 0;
    for (uint32_t offset = 0; valid && offset < file_size;) {
        uint32_t bytes = file_size - offset; if (bytes > 4096) bytes = 4096;
        valid = esp_partition_read(partition, offset, buffer, bytes) == ESP_OK && mbedtls_sha256_update(&sha, buffer, bytes) == 0;
        offset += bytes;
    }
    valid = valid && mbedtls_sha256_finish(&sha, digest) == 0;
    mbedtls_sha256_free(&sha); free(buffer);
    if (valid) for (size_t i = 0; i < 32; ++i) snprintf(output + i * 2, 3, "%02x", digest[i]);
    return valid;
}

/** @brief 验证镜像并读取其完整长度，仅接受 ESP-IDF 标准 app 产物。 */
static uint32_t image_length(const esp_partition_t *partition)
{
    if (partition == NULL) return 0;
    esp_image_metadata_t metadata = {0};
    esp_partition_pos_t position = {.offset = partition->address, .size = partition->size};
    return esp_image_verify(ESP_IMAGE_VERIFY, &position, &metadata) == ESP_OK ? metadata.image_len : 0;
}

/** @brief 获取同步 UTC 字符串，时间不可用时不生成业务事件。 */
static bool report_time(char output[21])
{
    if (!deskbuddy_utc_time_ready()) return false;
    time_t now = (time_t)deskbuddy_utc_epoch_seconds(); struct tm utc;
    return gmtime_r(&now, &utc) != NULL && strftime(output, 21, "%Y-%m-%dT%H:%M:%SZ", &utc) != 0;
}

/** @brief 将任务身份、阶段和错误生成稳定信封；原始 64 位整数不经浮点序列化。调用方须持锁。 */
static bool queue_report(const char *status, uint32_t progress, const char *error, const char *message)
{
    if (g_ota.event_count == OTA_OUTBOX_SIZE || g_ota.event_seq == UINT32_MAX || progress < g_ota.progress) return false;
    char reported_at[21]; if (!report_time(reported_at)) return false;
    unsigned char device_digest[32];
    const char *device_id = deskbuddy_device_id();
    if (mbedtls_sha256((const unsigned char *)device_id, strlen(device_id), device_digest, 0) != 0) return false;
    char report_id[100];
    snprintf(report_id, sizeof(report_id), "ota-%02x%02x%02x%02x-%" PRId64 "-%u-%u", device_digest[0], device_digest[1], device_digest[2], device_digest[3],
             g_ota.device_task_id, (unsigned)g_ota.attempt, (unsigned)(g_ota.event_seq + 1));
    cJSON *root = cJSON_CreateObject();
    cJSON *params = cJSON_AddObjectToObject(root, "params");
    cJSON *modules = cJSON_AddArrayToObject(params, "modules");
    cJSON *module = cJSON_CreateObject();
    bool valid = root && params && modules && module;
    if (valid && !cJSON_AddItemToArray(modules, module)) { cJSON_Delete(module); valid = false; }
    if (valid) valid =
        cJSON_AddStringToObject(root, "eventId", "otaProgress") && cJSON_AddStringToObject(root, "messageId", report_id) &&
        cJSON_AddStringToObject(root, "eventType", error ? "error" : "info") &&
        cJSON_AddNumberToObject(root, "timestamp", (double)deskbuddy_utc_epoch_millis()) &&
        cJSON_AddNumberToObject(params, "schemaVersion", 1) && cJSON_AddStringToObject(params, "reportId", report_id) &&
        cJSON_AddNumberToObject(params, "eventSeq", g_ota.event_seq + 1) && cJSON_AddStringToObject(params, "reqId", g_ota.req_id) &&
        cJSON_AddStringToObject(params, "productKey", DESKBUDDY_PRODUCT_KEY) && cJSON_AddStringToObject(params, "deviceId", device_id) &&
        deskbuddy_ota_json_add_integer(params, "taskId", g_ota.task_id) && deskbuddy_ota_json_add_integer(params, "deviceTaskId", g_ota.device_task_id) &&
        cJSON_AddNumberToObject(params, "attempt", g_ota.attempt) && cJSON_AddStringToObject(params, "reportedAt", reported_at) &&
        cJSON_AddStringToObject(module, "moduleCode", DESKBUDDY_MODULE_CODE) && cJSON_AddStringToObject(module, "artifactType", "FIRMWARE") &&
        deskbuddy_ota_json_add_integer(module, "packageId", g_ota.package_id) && cJSON_AddStringToObject(module, "status", status) &&
        cJSON_AddNumberToObject(module, "progress", progress) && cJSON_AddStringToObject(module, "installedVersion", g_running_version) &&
        (error ? cJSON_AddStringToObject(module, "errorCode", error) : cJSON_AddNullToObject(module, "errorCode")) &&
        (message ? cJSON_AddStringToObject(module, "errorMessage", message) : cJSON_AddNullToObject(module, "errorMessage"));
    char *serialized = valid ? cJSON_PrintUnformatted(root) : NULL;
    valid = serialized && strlen(serialized) < OTA_EVENT_BYTES;
    if (valid) {
        memcpy(g_ota.events[g_ota.event_count], serialized, strlen(serialized) + 1);
        ++g_ota.event_count; ++g_ota.event_seq; g_ota.progress = progress;
        if (strcmp(status, "SUCCESS") == 0 || strcmp(status, "FAILED") == 0 || strcmp(status, "ROLLED_BACK") == 0 || strcmp(status, "ROLLBACK_FAILED") == 0)
            memcpy(g_ota.terminal_event, serialized, strlen(serialized) + 1);
        valid = save_record();
    }
    if (module && !modules) cJSON_Delete(module);
    cJSON_free(serialized); cJSON_Delete(root); return valid;
}

/** @brief 等待指定发布的 Broker PUBACK，断线或超时返回 false，不把 PUBACK 当成业务提交。 */
static bool wait_published(int message_id, int64_t until_ms)
{
    if (message_id < 0) return false;
    while (deskbuddy_now_ms() < until_ms && deskbuddy_mqtt_is_connected()) {
        int published;
        if (xQueueReceive(g_publish_acks, &published, pdMS_TO_TICKS(100)) == pdTRUE && published == message_id) return true;
    }
    return false;
}

/** @brief 串行重发完整待发信封，Broker 确认后才从持久化队列删除，掉电重发保留内容和身份。 */
static bool drain_reports(int64_t until_ms)
{
    char *event = malloc(OTA_EVENT_BYTES); if (event == NULL) return false;
    bool drained = false;
    while (!g_storage_failed && deskbuddy_now_ms() < until_ms) {
        xSemaphoreTake(g_ota_lock, portMAX_DELAY);
        bool pending = g_ota.event_count != 0;
        if (pending) memcpy(event, g_ota.events[0], OTA_EVENT_BYTES);
        xSemaphoreGive(g_ota_lock);
        if (!pending) { drained = true; break; }
        int id = deskbuddy_mqtt_publish_ota(event, true);
        if (!wait_published(id, until_ms)) break;
        xSemaphoreTake(g_ota_lock, portMAX_DELAY);
        if (g_ota.event_count != 0 && strcmp(event, g_ota.events[0]) == 0) {
            --g_ota.event_count;
            memmove(g_ota.events[0], g_ota.events[1], g_ota.event_count * OTA_EVENT_BYTES);
            save_record();
        }
        xSemaphoreGive(g_ota_lock);
    }
    free(event); return drained;
}

/** @brief 保存阶段后按预算发送，进度只能递增；发送失败由任务错误路径保留并补报。 */
static bool enter_phase(ota_phase_t phase, const char *status, uint32_t progress, int64_t until_ms)
{
    xSemaphoreTake(g_ota_lock, portMAX_DELAY);
    g_ota.phase = phase;
    bool saved = queue_report(status, progress, NULL, NULL);
    xSemaphoreGive(g_ota_lock);
    return saved && drain_reports(until_ms);
}

/** @brief 标记失败并持久化报告；不发送失败 ACK，避免提前结束平台的回滚状态。 */
static void fail_execution(const char *code, const char *message)
{
    xSemaphoreTake(g_ota_lock, portMAX_DELAY);
    g_ota.phase = OTA_TERMINAL;
    bool saved = queue_report("FAILED", g_ota.progress, code, message);
    if (!saved) g_storage_failed = true;
    xSemaphoreGive(g_ota_lock);
    g_version_pending = true; g_ota_busy = !saved;
}

/** @brief 判断任务预算与 UTC 截止，重试不能延长平台授权时间。 */
static bool time_allowed(const deskbuddy_ota_plan_t *plan, int64_t until_ms)
{
    return !g_storage_failed && deskbuddy_now_ms() < until_ms &&
        (plan->deadline == 0 || deskbuddy_utc_epoch_seconds() < plan->deadline);
}

/** @brief 下载到非活动槽位并流式计算完整包摘要；失败取消写入，任何重定向都不自动跟随。 */
static bool download_image(const deskbuddy_ota_plan_t *plan, const esp_partition_t *target, int64_t until_ms,
                           const char **error, const char **message)
{
    *error = "DOWNLOAD_FAILED"; *message = "固件下载失败";
    unsigned char *buffer = malloc(4096); if (buffer == NULL) { *message = "OTA 下载内存不足"; return false; }
    esp_http_client_config_t config = {.url = plan->download_url, .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 5000, .disable_auto_redirect = true, .buffer_size = 4096};
    esp_http_client_handle_t http = esp_http_client_init(&config);
    esp_ota_handle_t handle = 0; bool opened = false, writing = false, valid = false;
    mbedtls_sha256_context sha; mbedtls_sha256_init(&sha);
    if (http == NULL || esp_http_client_open(http, 0) != ESP_OK) goto cleanup;
    opened = true;
    int64_t content_size = esp_http_client_fetch_headers(http);
    int status = esp_http_client_get_status_code(http);
    if (status != 200) {
        if (status == 401 || status == 403) { *error = "DOWNLOAD_URL_EXPIRED"; *message = "下载凭证无效或已过期"; }
        goto cleanup;
    }
    if (content_size >= 0 && content_size != plan->file_size) { *error = "SIZE_MISMATCH"; *message = "HTTP 文件大小与清单不一致"; goto cleanup; }
    if (!time_allowed(plan, until_ms)) { *error = "DOWNLOAD_TIMEOUT"; *message = "OTA 下载预算已耗尽"; goto cleanup; }
    if (esp_ota_begin(target, plan->file_size, &handle) != ESP_OK) { *error = "INSTALL_FAILED"; *message = "目标槽位擦除失败"; goto cleanup; }
    writing = true;
    if (mbedtls_sha256_starts(&sha, 0) != 0) goto cleanup;
    uint32_t received = 0, reported_progress = 0;
    while (time_allowed(plan, until_ms)) {
        int64_t remaining = until_ms - deskbuddy_now_ms();
        esp_http_client_set_timeout_ms(http, (int)(remaining < 5000 ? remaining : 5000));
        int bytes = esp_http_client_read(http, (char *)buffer, 4096);
        if (bytes < 0) goto cleanup;
        if (bytes == 0) {
            if (!esp_http_client_is_complete_data_received(http)) goto cleanup;
            break;
        }
        if ((uint32_t)bytes > plan->file_size - received) { *error = "SIZE_MISMATCH"; *message = "下载字节数超出签名清单"; goto cleanup; }
        if (esp_ota_write(handle, buffer, (size_t)bytes) != ESP_OK) { *error = "INSTALL_FAILED"; *message = "非活动槽位写入失败"; goto cleanup; }
        if (mbedtls_sha256_update(&sha, buffer, (size_t)bytes) != 0) goto cleanup;
        received += (uint32_t)bytes;
        uint32_t progress = (uint32_t)((uint64_t)received * 60 / plan->file_size);
        if (progress >= reported_progress + 20) {
            if (!enter_phase(OTA_DOWNLOADING, "DOWNLOADING", progress, until_ms)) goto cleanup;
            reported_progress = progress;
        }
    }
    if (!time_allowed(plan, until_ms)) { *error = "DOWNLOAD_TIMEOUT"; *message = "OTA 下载超过执行预算或截止时间"; goto cleanup; }
    if (received != plan->file_size) { *error = "SIZE_MISMATCH"; *message = "下载未得到完整固件"; goto cleanup; }
    if (!enter_phase(OTA_VERIFYING, "VERIFYING", 70, until_ms)) goto cleanup;
    unsigned char digest[32]; char actual_sha[65];
    if (mbedtls_sha256_finish(&sha, digest) != 0) goto cleanup;
    for (size_t i = 0; i < 32; ++i) snprintf(actual_sha + i * 2, 3, "%02x", digest[i]);
    if (strcmp(actual_sha, plan->sha256) != 0) { *error = "SHA256_MISMATCH"; *message = "固件完整包 SHA-256 校验失败"; goto cleanup; }
    esp_err_t end_result = esp_ota_end(handle); writing = false;
    if (end_result != ESP_OK) { *error = "INSTALL_FAILED"; *message = "ESP-IDF 镜像验证失败"; goto cleanup; }
    esp_app_desc_t description;
    if (esp_ota_get_partition_description(target, &description) != ESP_OK || strcmp(description.version, plan->target_version) != 0 ||
        image_length(target) != plan->file_size) { *error = "IMAGE_METADATA_MISMATCH"; *message = "实际镜像版本或长度与签名清单不一致"; goto cleanup; }
#ifdef CONFIG_BOOTLOADER_APP_ANTI_ROLLBACK
    if (!esp_efuse_check_secure_version(description.secure_version)) { *error = "ANTI_ROLLBACK_REJECTED"; *message = "目标安全版本低于 eFuse 限制"; goto cleanup; }
#endif
    valid = true;
cleanup:
    if (writing) esp_ota_abort(handle);
    if (opened) esp_http_client_close(http);
    if (http) esp_http_client_cleanup(http);
    mbedtls_sha256_free(&sha); free(buffer); return valid;
}

/** @brief 消费已保存任务；ACK 和阶段先获得 Broker 发布确认，再下载、设置启动槽位及重启。 */
static void execute_install(void)
{
    deskbuddy_ota_plan_t *plan = calloc(1, sizeof(*plan));
    char *command = malloc(DESKBUDDY_OTA_COMMAND_BYTES + 1); char ack[OTA_ACK_BYTES];
    if (plan == NULL || command == NULL) { free(plan); free(command); fail_execution("OUT_OF_MEMORY", "OTA worker 内存不足"); return; }
    xSemaphoreTake(g_ota_lock, portMAX_DELAY);
    memcpy(command, g_ota.command, DESKBUDDY_OTA_COMMAND_BYTES + 1); memcpy(ack, g_ota.accepted_ack, sizeof(ack));
    xSemaphoreGive(g_ota_lock);
    const char *error, *message;
    if (!deskbuddy_ota_verify_command(command, strlen(command), DESKBUDDY_OTA_PUBLIC_KEY_PEM,
                                       g_running_version, g_running_sha, deskbuddy_utc_epoch_seconds(), plan, &error, &message)) {
        fail_execution(error, message); goto cleanup;
    }
    int64_t remaining_seconds = g_ota.expires_at - deskbuddy_utc_epoch_seconds();
    if (remaining_seconds <= 0) { fail_execution("EXECUTION_TIMEOUT", "任务接受后的执行预算已耗尽"); goto cleanup; }
    if (remaining_seconds > plan->timeout_seconds) remaining_seconds = plan->timeout_seconds;
    int64_t until_ms = deskbuddy_now_ms() + remaining_seconds * 1000;
    if (plan->deadline != 0) {
        int64_t deadline_ms = deskbuddy_now_ms() + (plan->deadline - deskbuddy_utc_epoch_seconds()) * 1000;
        if (deadline_ms < until_ms) until_ms = deadline_ms;
    }
    if (!wait_published(deskbuddy_mqtt_publish_ota(ack, false), until_ms)) { fail_execution("ACK_DELIVERY_FAILED", "接受回执未能送达 Broker"); goto cleanup; }
    const esp_partition_t *target = esp_ota_get_next_update_partition(NULL);
    if (target == NULL || plan->file_size > target->size) { fail_execution("INSUFFICIENT_SPACE", "没有足够的非活动升级槽位"); goto cleanup; }
    error = "PROGRESS_DELIVERY_FAILED"; message = "下载阶段未能持久化或送达 Broker";
    if (!enter_phase(OTA_DOWNLOADING, "DOWNLOADING", 0, until_ms) || !download_image(plan, target, until_ms, &error, &message)) {
        if (!g_storage_failed) fail_execution(error, message);
        goto cleanup;
    }
    if (!time_allowed(plan, until_ms) || !enter_phase(OTA_INSTALLING, "INSTALLING", 80, until_ms) ||
        !enter_phase(OTA_REBOOTING, "REBOOTING", 90, until_ms) || !time_allowed(plan, until_ms)) {
        fail_execution("INSTALL_TIMEOUT", "激活前执行预算已耗尽或进度无法送达"); goto cleanup;
    }
    if (g_storage_failed || esp_ota_set_boot_partition(target) != ESP_OK) { fail_execution("INSTALL_FAILED", "无法激活已验证的目标槽位"); goto cleanup; }
    ESP_LOGI(TAG, "OTA verified; rebooting into %s", target->label);
    free(command); free(plan); esp_restart(); return;
cleanup:
    free(command); free(plan);
}

/** @brief 独立 worker 维护持久化发件箱及完整版本报告，MQTT 回调不等待下载或 PUBACK。 */
static void ota_worker(void *arg)
{
    (void)arg;
    while (true) {
        if (g_ota_ready && !g_storage_failed && deskbuddy_utc_time_ready() && deskbuddy_mqtt_is_connected()) {
            xSemaphoreTake(g_ota_lock, portMAX_DELAY);
            bool queued = g_ota.used && g_ota.phase == OTA_QUEUED;
            bool terminal = g_ota.used && g_ota.phase == OTA_TERMINAL;
            xSemaphoreGive(g_ota_lock);
            if (queued) execute_install();
            else {
                bool drained = drain_reports(deskbuddy_now_ms() + 5000);
                if (drained && terminal && g_replay_terminal) {
                    char *event = malloc(OTA_EVENT_BYTES);
                    if (event) {
                        xSemaphoreTake(g_ota_lock, portMAX_DELAY); memcpy(event, g_ota.terminal_event, OTA_EVENT_BYTES); xSemaphoreGive(g_ota_lock);
                        if (event[0] && wait_published(deskbuddy_mqtt_publish_ota(event, true), deskbuddy_now_ms() + 5000)) g_replay_terminal = false;
                        free(event);
                    }
                }
                if (drained && !g_replay_terminal && g_version_pending &&
                    wait_published(deskbuddy_mqtt_publish_ota_version(), deskbuddy_now_ms() + 5000)) g_version_pending = false;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(200));
    }
}

/** @brief 在同步 UTC 后生成恢复终态；恢复判断已在本地自检完成，报告序号继续旧任务。 */
static bool complete_recovery(const char *status, const char *error, const char *message)
{
    xSemaphoreTake(g_ota_lock, portMAX_DELAY);
    ota_phase_t previous_phase = g_ota.phase;
    bool saved = strcmp(status, "ROLLED_BACK") != 0 || queue_report("ROLLBACKING", g_ota.progress, error, message);
    if (saved) {
        g_ota.phase = OTA_TERMINAL;
        saved = queue_report(status, strcmp(status, "SUCCESS") == 0 ? 100 : g_ota.progress, error, message);
    }
    if (!saved) g_ota.phase = previous_phase;
    xSemaphoreGive(g_ota_lock);
    g_ota_busy = !saved; g_version_pending = true; return saved;
}

static char g_recovery_status[24];
static const char *g_recovery_error;
static const char *g_recovery_message;

/** @brief 恢复报告生成前等待真实 UTC；本地镜像健康确认不依赖云端可达性。 */
static void recovery_worker(void *arg)
{
    (void)arg;
    // 先补发已有阶段再生成恢复事件，反复掉电也不会把持久化发件箱堆满或抢先发送版本。
    while (true) {
        if (!g_storage_failed && deskbuddy_utc_time_ready() && deskbuddy_mqtt_is_connected() &&
            drain_reports(deskbuddy_now_ms() + 5000) && complete_recovery(g_recovery_status, g_recovery_error, g_recovery_message)) break;
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    ota_worker(NULL);
}

/** @brief 验证持久化记录的边界与 NUL 终止，格式未知或损坏时禁止升级而不擦除恢复现场。 */
static bool valid_record(void)
{
    return g_ota.format == OTA_RECORD_FORMAT && g_ota.event_count <= OTA_OUTBOX_SIZE && (uint32_t)g_ota.phase <= OTA_TERMINAL &&
        memchr(g_ota.command, '\0', sizeof(g_ota.command)) && memchr(g_ota.req_id, '\0', sizeof(g_ota.req_id)) &&
        memchr(g_ota.source_version, '\0', sizeof(g_ota.source_version)) && memchr(g_ota.target_version, '\0', sizeof(g_ota.target_version)) &&
        memchr(g_ota.source_sha, '\0', sizeof(g_ota.source_sha)) && memchr(g_ota.target_sha, '\0', sizeof(g_ota.target_sha)) &&
        memchr(g_ota.source_slot, '\0', sizeof(g_ota.source_slot)) && memchr(g_ota.target_slot, '\0', sizeof(g_ota.target_slot)) &&
        memchr(g_ota.accepted_ack, '\0', sizeof(g_ota.accepted_ack)) && memchr(g_ota.terminal_event, '\0', sizeof(g_ota.terminal_event));
}

/** @brief 初始化实际镜像信息并恢复跨重启任务，健康检查失败时由 ESP-IDF 回退旧槽位。 */
bool deskbuddy_ota_init(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_app_desc_t description;
    if (running == NULL || esp_ota_get_partition_description(running, &description) != ESP_OK ||
        !hash_image(running, image_length(running), g_running_sha)) return false;
    snprintf(g_running_version, sizeof(g_running_version), "%s", description.version);
    snprintf(g_running_slot, sizeof(g_running_slot), "%s", running->label);
    snprintf(g_build_id, sizeof(g_build_id), "%s %s", description.date, description.time);
    snprintf(g_boot_reason, sizeof(g_boot_reason), "%s", esp_reset_reason() == ESP_RST_POWERON ? "POWER_ON" : "RESET");
    g_ota_lock = xSemaphoreCreateMutex(); g_publish_acks = xQueueCreate(32, sizeof(int));
    if (g_ota_lock == NULL || g_publish_acks == NULL || nvs_flash_init_partition("ota_state") != ESP_OK ||
        nvs_open_from_partition("ota_state", "ota", NVS_READWRITE, &g_ota_nvs) != ESP_OK) return false;
    size_t bytes = sizeof(g_ota); esp_err_t read = nvs_get_blob(g_ota_nvs, "execution", &g_ota, &bytes);
    if (read == ESP_ERR_NVS_NOT_FOUND) { memset(&g_ota, 0, sizeof(g_ota)); g_ota.format = OTA_RECORD_FORMAT; }
    else if (read != ESP_OK || bytes != sizeof(g_ota) || !valid_record()) { g_storage_failed = true; ESP_LOGE(TAG, "OTA context invalid; preserve storage for maintenance"); return false; }
    for (uint32_t i = 0; i < g_ota.event_count; ++i)
        if (memchr(g_ota.events[i], '\0', OTA_EVENT_BYTES) == NULL) return false;
    void (*worker)(void *) = ota_worker;
    if (g_ota.used && g_ota.phase != OTA_TERMINAL) {
        g_ota_busy = true; g_version_pending = true;
        bool target_running = strcmp(g_running_slot, g_ota.target_slot) == 0;
        bool target_healthy = target_running && strcmp(g_running_version, g_ota.target_version) == 0 && strcmp(g_running_sha, g_ota.target_sha) == 0 && deskbuddy_device_id()[0] != '\0';
        esp_ota_img_states_t image_state;
        if (target_running && !target_healthy) {
            ESP_LOGE(TAG, "target boot self-check failed; requesting rollback");
            esp_err_t rollback = esp_ota_mark_app_invalid_rollback_and_reboot();
            (void)rollback;
            snprintf(g_recovery_status, sizeof(g_recovery_status), "ROLLBACK_FAILED");
            g_recovery_error = "ROLLBACK_FAILED"; g_recovery_message = "新镜像自检失败且无法启动旧槽位";
        } else if (target_healthy && esp_ota_get_state_partition(running, &image_state) == ESP_OK &&
                   (image_state != ESP_OTA_IMG_PENDING_VERIFY || esp_ota_mark_app_valid_cancel_rollback() == ESP_OK)) {
            snprintf(g_recovery_status, sizeof(g_recovery_status), "SUCCESS"); snprintf(g_boot_reason, sizeof(g_boot_reason), "OTA_REBOOT");
        } else {
            const esp_partition_t *target = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_ANY, g_ota.target_slot);
            bool rolled_back = target && esp_ota_get_state_partition(target, &image_state) == ESP_OK &&
                (image_state == ESP_OTA_IMG_ABORTED || image_state == ESP_OTA_IMG_INVALID) &&
                strcmp(g_running_slot, g_ota.source_slot) == 0 && strcmp(g_running_version, g_ota.source_version) == 0 && strcmp(g_running_sha, g_ota.source_sha) == 0;
            snprintf(g_recovery_status, sizeof(g_recovery_status), "%s", rolled_back ? "ROLLED_BACK" : "FAILED");
            g_recovery_error = rolled_back ? "BOOT_VERIFY_FAILED" : "INTERRUPTED";
            g_recovery_message = rolled_back ? "新版本未通过启动确认，实际运行旧槽位" : "任务被断电或重启中断，保留实际运行版本";
            if (rolled_back) snprintf(g_boot_reason, sizeof(g_boot_reason), "OTA_ROLLBACK");
        }
        worker = recovery_worker;
    } else {
        esp_ota_img_states_t state;
        if (esp_ota_get_state_partition(running, &state) == ESP_OK && state == ESP_OTA_IMG_PENDING_VERIFY &&
            esp_ota_mark_app_valid_cancel_rollback() != ESP_OK) return false;
        g_version_pending = g_ota.used;
    }
    if (xTaskCreate(worker, "deskbuddy_ota", 12288, NULL, 4, NULL) != pdPASS) return false;
    g_ota_ready = true;
    ESP_LOGI(TAG, "OTA initialized: version=%s slot=%s trust_key=%s", g_running_version, g_running_slot, DESKBUDDY_OTA_PUBLIC_KEY_PEM[0] ? "configured" : "missing");
    return true;
}

/** @brief 删除可刷新投递字段后比较任务合同，新的 reqId 或下载 URL 不得改变安装计划。 */
static bool same_execution(const char *left, const char *right)
{
    cJSON *a = deskbuddy_ota_json_parse(left, strlen(left)), *b = deskbuddy_ota_json_parse(right, strlen(right));
    cJSON *roots[] = {a, b};
    for (size_t i = 0; i < 2; ++i) {
        cJSON_DeleteItemFromObjectCaseSensitive(roots[i], "reqId"); cJSON_DeleteItemFromObjectCaseSensitive(roots[i], "ts");
        cJSON *payload = cJSON_GetObjectItemCaseSensitive(roots[i], "payload");
        cJSON_DeleteItemFromObjectCaseSensitive(payload, "reqId");
        cJSON *module = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(payload, "modules"), 0);
        cJSON_DeleteItemFromObjectCaseSensitive(module, "downloadUrl");
    }
    bool equal = a && b && cJSON_Compare(a, b, true); cJSON_Delete(a); cJSON_Delete(b); return equal;
}

/** @brief 生成接受或拒绝回执；拒绝不改变已接收任务的阶段和恢复记录。 */
static void send_ack(const char *req_id, bool ok, const char *code, const char *message)
{
    cJSON *root = cJSON_CreateObject(); if (root == NULL) return;
    cJSON_AddNumberToObject(root, "schemaVersion", 1); cJSON_AddStringToObject(root, "reqId", req_id);
    cJSON_AddBoolToObject(root, "ok", ok); cJSON_AddStringToObject(root, "code", code); cJSON_AddStringToObject(root, "message", message);
    cJSON_AddNumberToObject(root, "ts", (double)deskbuddy_utc_epoch_seconds());
    cJSON_AddNumberToObject(root, "timestamp", (double)deskbuddy_utc_epoch_millis());
    cJSON_AddNumberToObject(root, "seq", (double)deskbuddy_now_ms());
    char *text = cJSON_PrintUnformatted(root);
    if (text != NULL) deskbuddy_mqtt_publish_ota(text, false);
    cJSON_free(text); cJSON_Delete(root);
}

/** @brief 使用 JSON 编码保存稳定接单回执，任意合法 reqId 不会造成引号注入。调用方须持锁。 */
static bool save_accepted_ack(const char *req_id)
{
    cJSON *ack = cJSON_CreateObject();
    bool valid = ack && cJSON_AddNumberToObject(ack, "schemaVersion", 1) && cJSON_AddStringToObject(ack, "reqId", req_id) &&
        cJSON_AddBoolToObject(ack, "ok", true) && cJSON_AddStringToObject(ack, "code", "ACCEPTED") &&
        cJSON_AddStringToObject(ack, "message", "OTA 任务已保存") && cJSON_AddNumberToObject(ack, "ts", (double)deskbuddy_utc_epoch_seconds()) &&
        cJSON_AddNumberToObject(ack, "timestamp", (double)deskbuddy_utc_epoch_millis()) &&
        cJSON_AddNumberToObject(ack, "seq", (double)deskbuddy_now_ms());
    char *text = valid ? cJSON_PrintUnformatted(ack) : NULL;
    valid = text && strlen(text) < sizeof(g_ota.accepted_ack);
    if (valid) memcpy(g_ota.accepted_ack, text, strlen(text) + 1);
    cJSON_free(text); cJSON_Delete(ack); return valid;
}

/** @brief 预检、持久化并接单；同执行身份重投只更新投递绑定，绝不启动第二个刷写 worker。 */
void deskbuddy_ota_receive(const char *command, size_t length)
{
    cJSON *root = deskbuddy_ota_json_parse(command, length);
    const cJSON *req = cJSON_GetObjectItemCaseSensitive(root, "reqId");
    char req_id[128] = "";
    if (cJSON_IsString(req) && strlen(req->valuestring) < sizeof(req_id)) snprintf(req_id, sizeof(req_id), "%s", req->valuestring);
    const cJSON *payload = cJSON_GetObjectItemCaseSensitive(root, "payload");
    const cJSON *inner_req = cJSON_GetObjectItemCaseSensitive(payload, "reqId");
    int64_t created_at;
    bool envelope_valid = req_id[0] && cJSON_IsString(inner_req) && strcmp(req_id, inner_req->valuestring) == 0 &&
        deskbuddy_ota_json_integer(root, "ts", 1, INT64_MAX, &created_at);
    cJSON_Delete(root);
    if (!envelope_valid) { send_ack(req_id, false, "BAD_PAYLOAD", "OTA 请求身份或创建时间非法"); return; }
    if (!g_ota_ready || g_storage_failed) { send_ack(req_id, false, "SAFETY_LIMIT", "OTA 存储或运行镜像尚未就绪"); return; }
    deskbuddy_ota_plan_t *plan = calloc(1, sizeof(*plan));
    char *old_command = malloc(DESKBUDDY_OTA_COMMAND_BYTES + 1);
    if (!plan || !old_command) { free(plan); free(old_command); send_ack(req_id, false, "SAFETY_LIMIT", "OTA 预检内存不足"); return; }
    char source_version[101], source_sha[65];
    xSemaphoreTake(g_ota_lock, portMAX_DELAY);
    memcpy(old_command, g_ota.command, DESKBUDDY_OTA_COMMAND_BYTES + 1);
    bool identical = g_ota.used && same_execution(command, old_command);
    snprintf(source_version, sizeof(source_version), "%s", identical ? g_ota.source_version : g_running_version);
    snprintf(source_sha, sizeof(source_sha), "%s", identical ? g_ota.source_sha : g_running_sha);
    xSemaphoreGive(g_ota_lock);
    const char *code, *message;
    // 已持久化的相同执行合同直接重放接受结果；截止时间已过也不能用失败 ACK 终结原任务。
    if (!identical && !deskbuddy_ota_verify_command(command, length, DESKBUDDY_OTA_PUBLIC_KEY_PEM, source_version, source_sha,
                                       deskbuddy_utc_epoch_seconds(), plan, &code, &message)) {
        send_ack(req_id, false, code, message); goto cleanup;
    }
    if (identical) snprintf(plan->req_id, sizeof(plan->req_id), "%s", req_id);
    xSemaphoreTake(g_ota_lock, portMAX_DELAY);
    if (!identical && (g_ota_busy || g_ota.event_count || g_version_pending)) {
        xSemaphoreGive(g_ota_lock); send_ack(req_id, false, "BUSY", "已有 OTA 任务或终态报告尚未安全完成"); goto cleanup;
    }
    if (!identical && g_ota.used && plan->device_task_id == g_ota.device_task_id && plan->attempt <= g_ota.attempt) {
        xSemaphoreGive(g_ota_lock); send_ack(req_id, false, "BAD_PAYLOAD", "旧尝试或同执行身份的安装计划发生冲突"); goto cleanup;
    }
    const esp_partition_t *target = esp_ota_get_next_update_partition(NULL);
    if (!identical && (!target || plan->file_size > target->size || strcmp(plan->target_version, g_running_version) == 0)) {
        xSemaphoreGive(g_ota_lock); send_ack(req_id, false, "SAFETY_LIMIT", "目标槽位空间不足或目标版本与实际版本相同"); goto cleanup;
    }
    if (!identical) {
        memset(&g_ota, 0, sizeof(g_ota)); g_ota.format = OTA_RECORD_FORMAT; g_ota.used = true; g_ota.phase = OTA_QUEUED;
        g_ota.task_id = plan->task_id; g_ota.device_task_id = plan->device_task_id; g_ota.package_id = plan->package_id;
        g_ota.attempt = plan->attempt; g_ota.file_size = plan->file_size;
        g_ota.expires_at = deskbuddy_utc_epoch_seconds() + plan->timeout_seconds;
        snprintf(g_ota.source_version, sizeof(g_ota.source_version), "%s", g_running_version); snprintf(g_ota.source_sha, sizeof(g_ota.source_sha), "%s", g_running_sha);
        snprintf(g_ota.source_slot, sizeof(g_ota.source_slot), "%s", g_running_slot); snprintf(g_ota.target_slot, sizeof(g_ota.target_slot), "%s", target->label);
        snprintf(g_ota.target_version, sizeof(g_ota.target_version), "%s", plan->target_version); snprintf(g_ota.target_sha, sizeof(g_ota.target_sha), "%s", plan->sha256);
        g_ota_busy = true;
    }
    bool new_request = strcmp(g_ota.req_id, plan->req_id) != 0;
    snprintf(g_ota.req_id, sizeof(g_ota.req_id), "%s", plan->req_id);
    memcpy(g_ota.command, command, length); g_ota.command[length] = '\0';
    bool saved = (!new_request || save_accepted_ack(plan->req_id)) && save_record();
    if (!saved) g_storage_failed = true;
    bool replay_terminal = identical && g_ota.phase == OTA_TERMINAL;
    char ack[OTA_ACK_BYTES]; memcpy(ack, g_ota.accepted_ack, sizeof(ack));
    xSemaphoreGive(g_ota_lock);
    if (saved) {
        if (replay_terminal) { g_replay_terminal = true; g_version_pending = true; }
        deskbuddy_mqtt_publish_ota(ack, false);
    }
    else send_ack(req_id, false, "SAFETY_LIMIT", "OTA 持久化失败，禁止安装");
cleanup:
    free(plan); free(old_command);
}

/** @brief 发布回调只向有限队列投递消息 ID，不持执行锁或等待 worker。 */
void deskbuddy_ota_on_published(int message_id)
{
    if (g_publish_acks != NULL && xQueueSend(g_publish_acks, &message_id, 0) != pdTRUE) {
        int oldest;
        xQueueReceive(g_publish_acks, &oldest, 0);
        xQueueSend(g_publish_acks, &message_id, 0);
    }
}

/** @brief 重连后稳定重发最近终态并再次报告实际版本，普通遥测暂缓抢先确认。 */
void deskbuddy_ota_on_connected(void)
{
    if (!g_ota_ready) return;
    xSemaphoreTake(g_ota_lock, portMAX_DELAY);
    g_replay_terminal = g_ota.used && g_ota.phase == OTA_TERMINAL && g_ota.terminal_event[0] != '\0';
    g_version_pending = true;
    xSemaphoreGive(g_ota_lock);
}

/** @brief 未结束任务期间禁止普通动作和重启；存储故障也保持互斥，等待维护。 */
bool deskbuddy_ota_busy(void) { return g_ota_busy; }
/** @brief 终态和重连版本发件完成后放行周期快照，启动恢复阶段保留真实报告顺序。 */
bool deskbuddy_ota_version_report_ready(void) { return g_ota_ready && !g_version_pending && !g_ota_busy; }

/** @brief 添加运行镜像事实，初始 USB 镜像与 OTA 镜像使用同样的原始包摘要计算方法。 */
bool deskbuddy_ota_append_version(cJSON *boot, cJSON *module)
{
    if (g_running_sha[0] == '\0') return false;
    return cJSON_AddStringToObject(module, "version", g_running_version) && cJSON_AddStringToObject(module, "sha256", g_running_sha) && cJSON_AddStringToObject(module, "buildId", g_build_id) &&
        cJSON_AddStringToObject(boot, "appSlot", g_running_slot) && cJSON_AddStringToObject(boot, "bootReason", g_boot_reason) &&
        cJSON_AddBoolToObject(boot, "secureBoot", esp_secure_boot_enabled());
}
