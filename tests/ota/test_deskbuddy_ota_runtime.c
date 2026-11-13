#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "ota_test_platform.h"

/** @brief 为 Windows 主机提供固件使用的 UTC 转换接口。 */
static struct tm *test_gmtime_r(const time_t *now, struct tm *utc) { struct tm *value = gmtime(now); if (value) *utc = *value; return value ? utc : NULL; }
#define gmtime_r test_gmtime_r
#include "../../main/services/ota/deskbuddy_ota.c"

/** @brief 模拟有限 FreeRTOS 发布确认队列，不使用真实网络决定测试结果。 */
struct ota_test_queue { unsigned count; unsigned capacity; int items[32]; };
/** @brief HTTP 替身只跟踪已读取字节，返回可重复计算摘要的测试固件。 */
struct ota_test_http { unsigned offset; };
static ota_record_t stored_record;
static bool record_exists, commit_failure, connected = true, corrupt_body;
static unsigned commits, publish_count, write_count, activate_count, restart_count, valid_count, snapshot_count;
static int http_status = 200, active_slot, boot_slot;
static int64_t monotonic_ms, utc_seconds = 1790992801;
static esp_partition_t partitions[2] = {{"ota_0", 0x20000, 0x1f0000}, {"ota_1", 0x210000, 0x1f0000}};
static esp_ota_img_states_t image_states[2];
static unsigned char images[2][100000];
static unsigned written;
static char http_body = 'A';
static char messages[128][OTA_EVENT_BYTES];
static bool message_events[128];

/** @brief 从固定测试分区提取索引，保证擦写只影响非运行槽位。 */
static int slot_index(const esp_partition_t *partition) { assert(partition == &partitions[0] || partition == &partitions[1]); return partition == &partitions[1]; }
/** @brief 模拟独立 OTA 状态分区，不访问设备凭据。 */
esp_err_t nvs_open_from_partition(const char *partition, const char *name, int mode, nvs_handle_t *handle) {
    assert(strcmp(partition, "ota_state") == 0 && strcmp(name, "ota") == 0 && mode == NVS_READWRITE); *handle = 2; return ESP_OK;
}
/** @brief 初始化状态分区时不自动擦除。 */
esp_err_t nvs_flash_init_partition(const char *partition) { assert(strcmp(partition, "ota_state") == 0); return ESP_OK; }
/** @brief 加载真实固件结构的持久化快照。 */
esp_err_t nvs_get_blob(nvs_handle_t handle, const char *key, void *value, size_t *size) { assert(handle == 2 && strcmp(key, "execution") == 0 && *size == sizeof(stored_record)); if (!record_exists) return ESP_ERR_NVS_NOT_FOUND; memcpy(value, &stored_record, *size); return ESP_OK; }
/** @brief 保存上下文，允许注入 NVS 写入失败。 */
esp_err_t nvs_set_blob(nvs_handle_t handle, const char *key, const void *value, size_t size) { assert(handle == 2 && strcmp(key, "execution") == 0 && size == sizeof(stored_record)); if (commit_failure) return ESP_FAIL; memcpy(&stored_record, value, size); record_exists = true; return ESP_OK; }
/** @brief 模拟提交与故障，统计接单之前的持久化动作。 */
esp_err_t nvs_commit(nvs_handle_t handle) { (void)handle; if (commit_failure) return ESP_FAIL; ++commits; return ESP_OK; }
/** @brief 测试存储无需真实关闭资源。 */
void nvs_close(nvs_handle_t handle) { (void)handle; }
/** @brief 创建发布确认队列。 */
QueueHandle_t xQueueCreate(unsigned capacity, unsigned size) { assert(capacity == 32 && size == sizeof(int)); QueueHandle_t q = calloc(1, sizeof(*q)); q->capacity = capacity; return q; }
/** @brief 有限入队，满队列返回失败而不覆盖数据。 */
int xQueueSend(QueueHandle_t queue, const void *value, unsigned timeout) { (void)timeout; if (queue->count == queue->capacity) return 0; queue->items[queue->count++] = *(const int *)value; return pdTRUE; }
/** @brief 出队及推进确定性的单调时间。 */
int xQueueReceive(QueueHandle_t queue, void *value, unsigned timeout) { if (queue->count == 0) { monotonic_ms += timeout; return 0; } *(int *)value = queue->items[0]; --queue->count; memmove(queue->items, queue->items + 1, queue->count * sizeof(int)); return pdTRUE; }
/** @brief 创建非递归互斥锁替身。 */
SemaphoreHandle_t xSemaphoreCreateMutex(void) { return calloc(1, sizeof(int)); }
/** @brief 检查真实逻辑不重复获取同一把锁。 */
int xSemaphoreTake(SemaphoreHandle_t lock, unsigned timeout) { (void)timeout; assert(*lock == 0); *lock = 1; return pdTRUE; }
/** @brief 释放已持有的锁。 */
int xSemaphoreGive(SemaphoreHandle_t lock) { assert(*lock == 1); *lock = 0; return pdTRUE; }
/** @brief 检查 worker 配置，测试显式调用真实执行函数。 */
int xTaskCreate(void (*task)(void *), const char *name, uint32_t stack, void *arg, unsigned priority, TaskHandle_t *handle) { (void)task; (void)name; (void)arg; (void)handle; assert(stack >= 12288 && priority == 4); return pdPASS; }
/** @brief 推进模拟时间，不执行真实睡眠。 */
void vTaskDelay(unsigned ticks) { monotonic_ms += ticks; }
/** @brief 返回设备实际运行的槽位。 */
const esp_partition_t *esp_ota_get_running_partition(void) { return &partitions[active_slot]; }
/** @brief 返回非活动槽位，禁止下载覆盖当前应用。 */
const esp_partition_t *esp_ota_get_next_update_partition(const esp_partition_t *start) { (void)start; return &partitions[1 - active_slot]; }
/** @brief 按标签定位已保存目标槽位。 */
const esp_partition_t *esp_partition_find_first(int type, int subtype, const char *label) { (void)type; (void)subtype; for (int i = 0; i < 2; ++i) if (strcmp(partitions[i].label, label) == 0) return &partitions[i]; return NULL; }
/** @brief 读取分区原始字节供真实 mbedTLS 摘要计算。 */
esp_err_t esp_partition_read(const esp_partition_t *partition, size_t offset, void *buffer, size_t size) { assert(offset + size <= 100000); memcpy(buffer, images[slot_index(partition)] + offset, size); return ESP_OK; }
/** @brief 模拟 ESP-IDF 镜像长度验证，网络字节和 Flash 摘要仍使用真实计算。 */
esp_err_t esp_image_verify(int mode, const esp_partition_pos_t *position, esp_image_metadata_t *metadata) { (void)mode; (void)position; metadata->image_len = 100000; return ESP_OK; }
/** @brief 返回测试镜像的真实版本元数据。 */
esp_err_t esp_ota_get_partition_description(const esp_partition_t *partition, esp_app_desc_t *description) { memset(description, 0, sizeof(*description)); strcpy(description->version, slot_index(partition) == 0 ? "1.2.0" : "1.2.1"); strcpy(description->date, "Oct 03 2026"); strcpy(description->time, "12:00:00"); return ESP_OK; }
/** @brief 返回 bootloader 状态以检查启动确认和回滚。 */
esp_err_t esp_ota_get_state_partition(const esp_partition_t *partition, esp_ota_img_states_t *state) { *state = image_states[slot_index(partition)]; return ESP_OK; }
/** @brief 模拟新固件本地自检成功后的确认。 */
esp_err_t esp_ota_mark_app_valid_cancel_rollback(void) { image_states[active_slot] = ESP_OTA_IMG_VALID; ++valid_count; return ESP_OK; }
/** @brief 模拟无法回滚；正常真实回退由下一次启动用例覆盖。 */
esp_err_t esp_ota_mark_app_invalid_rollback_and_reboot(void) { return ESP_FAIL; }
/** @brief 擦除目标槽位，强制验证不擦写当前运行应用。 */
esp_err_t esp_ota_begin(const esp_partition_t *partition, size_t size, esp_ota_handle_t *handle) { int slot = slot_index(partition); assert(slot != active_slot && size == 100000); memset(images[slot], 0, 100000); written = 0; *handle = (unsigned)slot + 1; return ESP_OK; }
/** @brief 写入模拟目标槽位并统计实际擦写路径。 */
esp_err_t esp_ota_write(esp_ota_handle_t handle, const void *buffer, size_t size) { assert(handle - 1 != (unsigned)active_slot && written + size <= 100000); memcpy(images[handle - 1] + written, buffer, size); written += (unsigned)size; ++write_count; return ESP_OK; }
/** @brief 完整写入后验证 ESP-IDF 收尾入口被调用。 */
esp_err_t esp_ota_end(esp_ota_handle_t handle) { (void)handle; assert(written == 100000); return ESP_OK; }
/** @brief 写入失败时取消句柄，不修改启动选择。 */
esp_err_t esp_ota_abort(esp_ota_handle_t handle) { (void)handle; return ESP_OK; }
/** @brief 只有经过所有校验才能设置启动槽位。 */
esp_err_t esp_ota_set_boot_partition(const esp_partition_t *partition) { boot_slot = slot_index(partition); image_states[boot_slot] = ESP_OTA_IMG_NEW; ++activate_count; return ESP_OK; }
/** @brief 测试目标未启用 Secure Boot。 */
bool esp_secure_boot_enabled(void) { return false; }
/** @brief 模拟真实启动原因。 */
int esp_reset_reason(void) { return ESP_RST_POWERON; }
/** @brief 记录重启请求，测试接着模拟新固件或旧槽位的下一次启动。 */
void esp_restart(void) { ++restart_count; }
/** @brief HTTPS 证书包替身。 */
int esp_crt_bundle_attach(void *config) { (void)config; return 0; }
/** @brief 验证下载只使用证书校验和禁止重定向的 HTTPS 配置。 */
esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *config) { assert(strncmp(config->url, "https://", 8) == 0 && config->crt_bundle_attach && config->disable_auto_redirect); return calloc(1, sizeof(struct ota_test_http)); }
/** @brief 模拟连接成功。 */
esp_err_t esp_http_client_open(esp_http_client_handle_t client, int length) { assert(client && length == 0); return ESP_OK; }
/** @brief 返回与清单一致的原始包大小。 */
int64_t esp_http_client_fetch_headers(esp_http_client_handle_t client) { (void)client; return 100000; }
/** @brief 支持注入临时 URL 失效状态。 */
int esp_http_client_get_status_code(esp_http_client_handle_t client) { (void)client; return http_status; }
/** @brief 断言每次网络读取都有有限的剩余预算。 */
int esp_http_client_set_timeout_ms(esp_http_client_handle_t client, int timeout) { (void)client; assert(timeout > 0 && timeout <= 5000); return ESP_OK; }
/** @brief 返回测试固件字节，允许注入摘要损坏。 */
int esp_http_client_read(esp_http_client_handle_t client, char *buffer, int length) { unsigned count = 100000 - client->offset; if (count > (unsigned)length) count = (unsigned)length; memset(buffer, corrupt_body ? 'C' : http_body, count); client->offset += count; return (int)count; }
/** @brief 只有全部原始字节读取后才认为 HTTP 完成。 */
bool esp_http_client_is_complete_data_received(esp_http_client_handle_t client) { return client->offset == 100000; }
/** @brief 关闭模拟连接。 */
esp_err_t esp_http_client_close(esp_http_client_handle_t client) { (void)client; return ESP_OK; }
/** @brief 释放 HTTP 句柄。 */
esp_err_t esp_http_client_cleanup(esp_http_client_handle_t client) { free(client); return ESP_OK; }
/** @brief 返回可控的单调时间。 */
int64_t deskbuddy_now_ms(void) { return monotonic_ms; }
/** @brief 模拟 SNTP 已校准。 */
bool deskbuddy_utc_time_ready(void) { return true; }
/** @brief 返回真实协议单位的测试 UTC 秒。 */
int64_t deskbuddy_utc_epoch_seconds(void) { return utc_seconds; }
/** @brief 返回测试 UTC 毫秒，检查稳定信封不会自行换时间。 */
int64_t deskbuddy_utc_epoch_millis(void) { return utc_seconds * 1000; }
/** @brief 提供连接状态用于模拟断网补报。 */
bool deskbuddy_mqtt_is_connected(void) { return connected; }
/** @brief 捕获真正序列化的 OTA 信封，并立即模拟 Broker PUBACK。 */
int deskbuddy_mqtt_publish_ota(const char *envelope, bool event) { if (!connected) return -1; assert(publish_count < 128 && strlen(envelope) < OTA_EVENT_BYTES); strcpy(messages[publish_count], envelope); message_events[publish_count] = event; int id = (int)++publish_count; deskbuddy_ota_on_published(id); return id; }
/** @brief 记录关键版本快照发布，真实字段和 QoS 由 MQTT 回归覆盖。 */
int deskbuddy_mqtt_publish_ota_version(void) { ++snapshot_count; int id = (int)++publish_count; deskbuddy_ota_on_published(id); return id; }

/** @brief 设备身份由已有出厂配置管理，本组测试只提供稳定且有效的标识。 */
const char *deskbuddy_device_id(void) { return "test-device"; }

/** @brief 清除 RAM 模拟真实重启；持久化任务与设备身份保持原值。 */
static void reboot_ram(void)
{
    free(g_ota_lock); free(g_publish_acks); g_ota_lock = NULL; g_publish_acks = NULL;
    memset(&g_ota, 0, sizeof(g_ota)); g_ota_ready = false; g_ota_busy = false; g_storage_failed = false;
    g_version_pending = false; g_replay_terminal = false;
    memset(g_recovery_status, 0, sizeof(g_recovery_status)); g_recovery_error = NULL; g_recovery_message = NULL;
    assert(deskbuddy_ota_init());
}
/** @brief 重置每组测试，并保留已迁移的设备身份。 */
static void reset_case(void)
{
    record_exists = false; commit_failure = false; corrupt_body = false; connected = true; http_status = 200;
    publish_count = write_count = activate_count = restart_count = valid_count = snapshot_count = commits = 0;
    active_slot = boot_slot = 0; http_body = 'A'; monotonic_ms = 0; utc_seconds = 1790992801;
    image_states[0] = image_states[1] = ESP_OTA_IMG_VALID;
    memset(images[0], 'B', 100000); memset(images[1], 'A', 100000); memset(messages, 0, sizeof(messages));
    reboot_ram();
}
/** @brief 加载包含真实签名的测试命令。 */
static char *load_command(const char *directory, const char *name)
{
    char path[1024]; snprintf(path, sizeof(path), "%s/%s", directory, name);
    FILE *file = fopen(path, "rb"); assert(file); fseek(file, 0, SEEK_END); long size = ftell(file); rewind(file);
    char *command = calloc((size_t)size + 1, 1); assert(command); assert(fread(command, 1, (size_t)size, file) == (size_t)size); fclose(file); return command;
}
/** @brief 检查最近终态事件，避免把 ACCEPTED 或重启请求当成成功。 */
static void expect_terminal(const char *status)
{
    cJSON *event = deskbuddy_ota_json_parse(g_ota.terminal_event, strlen(g_ota.terminal_event)); assert(event);
    cJSON *params = cJSON_GetObjectItemCaseSensitive(event, "params");
    cJSON *module = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(params, "modules"), 0);
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(module, "status")->valuestring, status) == 0);
    int64_t package_id;
    assert(deskbuddy_ota_json_integer(module, "packageId", g_ota.package_id, g_ota.package_id, &package_id));
    assert(deskbuddy_ota_json_integer(params, "taskId", g_ota.task_id, g_ota.task_id, &package_id));
    assert(deskbuddy_ota_json_integer(params, "deviceTaskId", g_ota.device_task_id, g_ota.device_task_id, &package_id));
    cJSON_Delete(event);
}
/** @brief 验证接单、重复命令、真实安装和新固件启动确认的完整路径。 */
static void test_upgrade_and_recovery(const char *command)
{
    reset_case(); deskbuddy_ota_receive(command, strlen(command)); assert(g_ota_busy && commits > 0 && write_count == 0);
    char accepted[512]; strcpy(accepted, messages[0]);
    ++utc_seconds; deskbuddy_ota_receive(command, strlen(command)); assert(strcmp(accepted, messages[1]) == 0);
    execute_install(); assert(activate_count == 1 && restart_count == 1 && boot_slot == 1 && g_ota.phase == OTA_REBOOTING && g_ota.terminal_event[0] == '\0');
    uint32_t before_seq = g_ota.event_seq;
    active_slot = 1; image_states[1] = ESP_OTA_IMG_PENDING_VERIFY; reboot_ram();
    assert(strcmp(g_recovery_status, "SUCCESS") == 0 && valid_count == 1 && !deskbuddy_ota_version_report_ready());
    complete_recovery(g_recovery_status, g_recovery_error, g_recovery_message);
    assert(g_ota.event_seq > before_seq && g_ota.progress == 100); expect_terminal("SUCCESS");
    unsigned previous_writes = write_count; utc_seconds += 1000;
    deskbuddy_ota_receive(command, strlen(command)); assert(write_count == previous_writes && g_ota.phase == OTA_TERMINAL);
    puts("PASS: saved acceptance, deduplication, installation and boot confirmation");
}
/** @brief 验证 bootloader 回退后报告真实旧版本，序号和进度跨重启不倒退。 */
static void test_rollback(const char *command)
{
    reset_case(); deskbuddy_ota_receive(command, strlen(command)); execute_install();
    uint32_t before_seq = g_ota.event_seq; image_states[1] = ESP_OTA_IMG_ABORTED; reboot_ram();
    assert(strcmp(g_recovery_status, "ROLLED_BACK") == 0 && strcmp(g_running_version, "1.2.0") == 0);
    complete_recovery(g_recovery_status, g_recovery_error, g_recovery_message);
    assert(g_ota.event_seq == before_seq + 2 && g_ota.progress == 90); expect_terminal("ROLLED_BACK");
    puts("PASS: actual old-slot rollback and monotonic recovery reports");
}
/** @brief 摘要不符、URL 失效和上下文写入失败均不得激活目标固件。 */
static void test_failures(const char *command)
{
    reset_case(); corrupt_body = true; deskbuddy_ota_receive(command, strlen(command)); execute_install();
    assert(activate_count == 0 && restart_count == 0 && active_slot == 0); expect_terminal("FAILED"); assert(strstr(g_ota.terminal_event, "SHA256_MISMATCH"));
    reset_case(); http_status = 403; deskbuddy_ota_receive(command, strlen(command)); execute_install();
    assert(write_count == 0 && activate_count == 0); expect_terminal("FAILED"); assert(strstr(g_ota.terminal_event, "DOWNLOAD_URL_EXPIRED"));
    reset_case(); commit_failure = true; deskbuddy_ota_receive(command, strlen(command));
    assert(g_storage_failed && !record_exists && write_count == 0 && activate_count == 0);
    puts("PASS: corrupt download, expired URL and persistence failure keep old app");
}
/** @brief 模拟下载中掉电，并检查断网补报保持原始信封身份和内容。 */
static void test_interruption_and_outbox(const char *command)
{
    reset_case(); deskbuddy_ota_receive(command, strlen(command));
    xSemaphoreTake(g_ota_lock, portMAX_DELAY); g_ota.phase = OTA_DOWNLOADING; assert(queue_report("DOWNLOADING", 20, NULL, NULL)); xSemaphoreGive(g_ota_lock);
    char pending[OTA_EVENT_BYTES]; strcpy(pending, g_ota.events[0]);
    connected = false; assert(!drain_reports(monotonic_ms + 1000)); assert(strcmp(pending, g_ota.events[0]) == 0);
    connected = true; reboot_ram(); assert(strcmp(g_recovery_status, "FAILED") == 0);
    complete_recovery(g_recovery_status, g_recovery_error, g_recovery_message); expect_terminal("FAILED"); assert(g_ota.progress == 20);
    assert(drain_reports(monotonic_ms + 1000) && g_ota.event_count == 0 && strcmp(pending, messages[publish_count - 2]) == 0);
    puts("PASS: interrupted update recovery and stable offline event replay");
}
/** @brief 验证刷新 URL 和请求身份不产生新 worker，冲突计划及过期预算不允许开始擦写。 */
static void test_redelivery_and_budget(const char *command)
{
    reset_case(); deskbuddy_ota_receive(command, strlen(command));
    cJSON *root = deskbuddy_ota_json_parse(command, strlen(command)); assert(root);
    cJSON *payload = cJSON_GetObjectItemCaseSensitive(root, "payload");
    cJSON_DeleteItemFromObjectCaseSensitive(root, "reqId"); cJSON_AddStringToObject(root, "reqId", "new-\"request");
    cJSON_DeleteItemFromObjectCaseSensitive(payload, "reqId"); cJSON_AddStringToObject(payload, "reqId", "new-\"request");
    cJSON *module = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(payload, "modules"), 0);
    cJSON_DeleteItemFromObjectCaseSensitive(module, "downloadUrl"); cJSON_AddStringToObject(module, "downloadUrl", "https://example.invalid/refreshed.bin");
    char *refreshed = cJSON_PrintUnformatted(root); assert(refreshed);
    deskbuddy_ota_receive(refreshed, strlen(refreshed));
    assert(g_ota.phase == OTA_QUEUED && write_count == 0 && strcmp(g_ota.req_id, "new-\"request") == 0);
    cJSON *ack = cJSON_Parse(messages[publish_count - 1]); assert(ack && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(ack, "ok"))); cJSON_Delete(ack);
    uint32_t attempt = g_ota.attempt;
    cJSON_DeleteItemFromObjectCaseSensitive(module, "sha256"); cJSON_AddStringToObject(module, "sha256", "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc");
    char *conflict = cJSON_PrintUnformatted(root); deskbuddy_ota_receive(conflict, strlen(conflict));
    assert(g_ota.attempt == attempt && write_count == 0 && strcmp(g_ota.command, refreshed) == 0);
    cJSON_free(conflict); cJSON_free(refreshed); cJSON_Delete(root);
    utc_seconds += 601; execute_install(); assert(write_count == 0 && activate_count == 0); expect_terminal("FAILED");
    puts("PASS: URL/request rebinding, escaped ACK, conflict rejection and saved timeout budget");
}
/** @brief 新镜像字节损坏且无法回退时，不能把版本号相符当作启动成功。 */
static void test_boot_failure(const char *command)
{
    reset_case(); deskbuddy_ota_receive(command, strlen(command)); execute_install();
    active_slot = 1; image_states[1] = ESP_OTA_IMG_PENDING_VERIFY; images[1][0] = 'C'; reboot_ram();
    assert(strcmp(g_recovery_status, "ROLLBACK_FAILED") == 0 && valid_count == 0);
    complete_recovery(g_recovery_status, g_recovery_error, g_recovery_message); expect_terminal("ROLLBACK_FAILED");
    puts("PASS: actual startup digest failure never reports SUCCESS");
}

/** @brief 从高版本开始降级，重复接单不重复刷写，低版本启动后按真实摘要确认成功。 */
static void test_downgrade_and_recovery(const char *command)
{
    reset_case(); active_slot = boot_slot = 1; http_body = 'B'; reboot_ram();
    deskbuddy_ota_receive(command, strlen(command)); assert(g_ota_busy && write_count == 0 && g_ota.phase == OTA_QUEUED);
    assert(strcmp(g_ota.source_version, "1.2.1") == 0 && strcmp(g_ota.target_version, "1.2.0") == 0);
    deskbuddy_ota_receive(command, strlen(command)); assert(write_count == 0);
    execute_install(); assert(activate_count == 1 && restart_count == 1 && boot_slot == 0 && active_slot == 1);
    active_slot = 0; image_states[0] = ESP_OTA_IMG_PENDING_VERIFY; reboot_ram();
    assert(strcmp(g_recovery_status, "SUCCESS") == 0 && strcmp(g_running_version, "1.2.0") == 0 && valid_count == 1);
    assert(strcmp(g_running_sha, g_ota.target_sha) == 0 && stored_record.format == 1);
    assert(complete_recovery(g_recovery_status, g_recovery_error, g_recovery_message)); expect_terminal("SUCCESS");
    deskbuddy_ota_receive(command, strlen(command)); assert(activate_count == 1 && restart_count == 1);
    puts("PASS: signed downgrade, inactive-slot install, deduplication and lower-version boot confirmation");
}

/** @brief 降级启动失败仍回到来源高版本；下载损坏或掉电不得把低版本报告为成功。 */
static void test_downgrade_failures(const char *command)
{
    reset_case(); active_slot = boot_slot = 1; http_body = 'B'; reboot_ram();
    deskbuddy_ota_receive(command, strlen(command)); execute_install();
    image_states[0] = ESP_OTA_IMG_ABORTED; reboot_ram();
    assert(strcmp(g_recovery_status, "ROLLED_BACK") == 0 && strcmp(g_running_version, "1.2.1") == 0);
    assert(complete_recovery(g_recovery_status, g_recovery_error, g_recovery_message)); expect_terminal("ROLLED_BACK");
    reset_case(); active_slot = boot_slot = 1; http_body = 'B'; corrupt_body = true; reboot_ram();
    deskbuddy_ota_receive(command, strlen(command)); execute_install();
    assert(activate_count == 0 && restart_count == 0 && active_slot == 1); expect_terminal("FAILED");
    assert(strstr(g_ota.terminal_event, "SHA256_MISMATCH"));
    reset_case(); active_slot = boot_slot = 1; http_body = 'B'; reboot_ram();
    deskbuddy_ota_receive(command, strlen(command)); reboot_ram();
    assert(strcmp(g_recovery_status, "FAILED") == 0 && strcmp(g_running_version, "1.2.1") == 0 && write_count == 0);
    assert(complete_recovery(g_recovery_status, g_recovery_error, g_recovery_message)); expect_terminal("FAILED");
    puts("PASS: downgrade rollback to higher source, corrupt body and power interruption");
}

/** @brief 未签署降级许可时必须在任何擦写和任务持久化之前返回拒绝。 */
static void test_downgrade_rejection(const char *command)
{
    reset_case(); active_slot = boot_slot = 1; http_body = 'B'; reboot_ram();
    deskbuddy_ota_receive(command, strlen(command));
    assert(!g_ota_busy && !record_exists && write_count == 0 && activate_count == 0 && restart_count == 0);
    assert(publish_count == 1 && strstr(messages[0], "SAFETY_LIMIT"));
    puts("PASS: unauthorized downgrade rejected before flash and persistence");
}

/** @brief 连续两轮执行升降级，每个阶段使用新的任务身份，待终态和版本快照发送后再接单。 */
static void test_ab_cycles(const char *upgrade, const char *downgrade)
{
    reset_case();
    for (int step = 0; step < 4; ++step) {
        const char *template = step % 2 == 0 ? upgrade : downgrade;
        cJSON *root = deskbuddy_ota_json_parse(template, strlen(template)); assert(root);
        cJSON *payload = cJSON_GetObjectItemCaseSensitive(root, "payload");
        cJSON_DeleteItemFromObjectCaseSensitive(payload, "taskId");
        cJSON_DeleteItemFromObjectCaseSensitive(payload, "deviceTaskId");
        assert(deskbuddy_ota_json_add_integer(payload, "taskId", INT64_MAX - step));
        assert(deskbuddy_ota_json_add_integer(payload, "deviceTaskId", 9007199254740995LL + step));
        char *command = cJSON_PrintUnformatted(root); assert(command);
        http_body = step % 2 == 0 ? 'A' : 'B';
        deskbuddy_ota_receive(command, strlen(command)); assert(g_ota_busy && g_ota.phase == OTA_QUEUED);
        int source_slot = active_slot;
        execute_install(); assert(boot_slot == 1 - source_slot && restart_count == (unsigned)step + 1);
        active_slot = boot_slot; image_states[active_slot] = ESP_OTA_IMG_PENDING_VERIFY; reboot_ram();
        assert(strcmp(g_recovery_status, "SUCCESS") == 0);
        assert(strcmp(g_running_version, step % 2 == 0 ? "1.2.1" : "1.2.0") == 0);
        assert(complete_recovery(g_recovery_status, g_recovery_error, g_recovery_message)); expect_terminal("SUCCESS");
        assert(drain_reports(monotonic_ms + 5000));
        assert(wait_published(deskbuddy_mqtt_publish_ota_version(), monotonic_ms + 5000)); g_version_pending = false;
        assert(!g_ota_busy && !g_ota.event_count && strcmp(deskbuddy_device_id(), "test-device") == 0);
        cJSON_free(command); cJSON_Delete(root); ++utc_seconds;
    }
    assert(activate_count == 4 && valid_count == 4 && active_slot == 0);
    puts("PASS: two upgrade/downgrade cycles preserve identity, task recovery and actual versions");
}
/** @brief 运行实际 OTA、验签与摘要代码的集成回归，替身仅覆盖 SDK 和网络。 */
int main(int argc, char **argv)
{
    assert(argc == 2); char *command = load_command(argv[1], "valid.json");
    test_upgrade_and_recovery(command); test_rollback(command); test_failures(command); test_interruption_and_outbox(command);
    test_redelivery_and_budget(command); test_boot_failure(command);
    free(command);
    command = load_command(argv[1], "string-longs.json"); test_upgrade_and_recovery(command);
    free(command);
    char *downgrade = load_command(argv[1], "downgrade.json");
    test_downgrade_and_recovery(downgrade); test_downgrade_failures(downgrade);
    command = load_command(argv[1], "downgrade-license.json"); test_downgrade_rejection(command); free(command);
    command = load_command(argv[1], "upgrade-both-operations.json"); test_ab_cycles(command, downgrade);
    free(command); free(downgrade); puts("11 OTA runtime integration groups passed"); return 0;
}
