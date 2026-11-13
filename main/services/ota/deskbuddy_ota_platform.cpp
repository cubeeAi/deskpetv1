#include "deskbuddy_ota_platform.h"
#include "deskbuddy_ota.h"
#include "deskbuddy_identity.h"

#include <cstdio>
#include <ctime>
#include <sys/time.h>
extern "C" {
#include "esp_random.h"
#include "esp_timer.h"
}

namespace {
char g_boot_id[37] = {};
}

int64_t deskbuddy_now_ms() { return esp_timer_get_time() / 1000; }
int64_t deskbuddy_utc_epoch_seconds() { return std::time(nullptr); }
bool deskbuddy_utc_time_ready() { return deskbuddy_utc_epoch_seconds() >= 1700000000; }
int64_t deskbuddy_utc_epoch_millis()
{
    timeval now = {};
    gettimeofday(&now, nullptr);
    return static_cast<int64_t>(now.tv_sec) * 1000 + now.tv_usec / 1000;
}

void deskbuddy_version_init()
{
    if (g_boot_id[0]) return;
    uint8_t bytes[16]; esp_fill_random(bytes, sizeof(bytes));
    bytes[6] = (bytes[6] & 0x0f) | 0x40; bytes[8] = (bytes[8] & 0x3f) | 0x80;
    std::snprintf(g_boot_id, sizeof(g_boot_id),
        "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
        bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5], bytes[6], bytes[7],
        bytes[8], bytes[9], bytes[10], bytes[11], bytes[12], bytes[13], bytes[14], bytes[15]);
}

bool deskbuddy_version_append(cJSON *telemetry)
{
    if (!telemetry || !g_boot_id[0] || !deskbuddy_utc_time_ready()) return false;
    const time_t now = static_cast<time_t>(deskbuddy_utc_epoch_seconds());
    tm utc = {}; char reported_at[21] = {};
    if (!gmtime_r(&now, &utc) || !std::strftime(reported_at, sizeof(reported_at), "%Y-%m-%dT%H:%M:%SZ", &utc)) return false;
    cJSON *version = cJSON_CreateObject();
    cJSON *hardware = cJSON_AddObjectToObject(version, "hardware");
    cJSON *boot = cJSON_AddObjectToObject(version, "boot");
    cJSON *modules = cJSON_AddArrayToObject(version, "modules");
    cJSON *module = cJSON_CreateObject();
    if (!version || !hardware || !boot || !modules || !module) { cJSON_Delete(module); cJSON_Delete(version); return false; }
    cJSON_AddItemToArray(modules, module);
    const bool complete = cJSON_AddNumberToObject(version, "schemaVersion", 1) &&
        cJSON_AddStringToObject(hardware, "model", DESKBUDDY_HARDWARE_MODEL) &&
        cJSON_AddStringToObject(hardware, "chipModel", DESKBUDDY_CHIP_MODEL) &&
        cJSON_AddStringToObject(boot, "bootId", g_boot_id) &&
        cJSON_AddStringToObject(module, "moduleCode", DESKBUDDY_MODULE_CODE) &&
        cJSON_AddStringToObject(module, "artifactType", "FIRMWARE") &&
        deskbuddy_ota_append_version(boot, module) &&
        cJSON_AddStringToObject(version, "reportedAt", reported_at);
    if (!complete || !cJSON_AddItemToObject(telemetry, "versionInfo", version)) { cJSON_Delete(version); return false; }
    return true;
}
