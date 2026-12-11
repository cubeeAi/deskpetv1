#include "services/app_services.h"
#include "services/network_manager.h"
#include "services/network_wifi_driver.h"
#include "services/mqtt_protocol.h"
#include "services/thing_model.h"
#include "ui/ui_runtime.h"
#include "services/ota/deskbuddy_ota.h"
#include "services/ota/deskbuddy_ota_platform.h"
#include "services/ota/deskbuddy_ota_protocol.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <mutex>
#include <string>
#include <sys/time.h>
#include <vector>

#include "display/display_assets.h"
#include "display/oled_display.h"
#include "display/text_render.h"

extern "C" {
#include "esp_crt_bundle.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_sntp.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "lwip/sockets.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "cJSON.h"
extern const char _binary_wifi_setup_html_start[];
extern const char _binary_wifi_setup_html_end[];
}

// 配网试连独立于暂停中的网络 worker，由 HTTP 任务等待 STA 事件。
constexpr EventBits_t kConfigTrialIpBit = BIT2;
constexpr EventBits_t kConfigTrialFailedBit = BIT3;
constexpr EventBits_t kConfigTrialStaStoppedBit = BIT4;
static std::atomic_bool s_config_trial_active{false};

// 保存开发默认值及量产 NVS 连接配置，密钥只用于 MQTT CONNECT 鉴权。
struct FactoryMqttConfig {
    std::string host = kMqttBrokerHost;
    int port = kMqttBrokerPort;
    std::string device_id = kMqttDeviceId;
    std::string secret = kMqttSecret;
    bool loaded_from_factory_nvs = false;
};

struct TelemetrySnapshot {
    int rssi = 0;
    int brightness = 0;
    bool wifi_connected = false;
    bool config_portal_active = false;
    std::string current_page;
    std::string current_mood;
    std::string city;
    std::string weather_theme;
    std::string latitude;
    std::string longitude;
    std::string timezone;
    std::string weather_main;
    std::string weather_desc;
    float temperature = 0.0F;
    float feels_like = 0.0F;
    int humidity = 0;
    bool weather_ready = false;
    std::string weather_forecast_json;
};

FactoryMqttConfig g_factory_mqtt = {};
TelemetrySnapshot g_last_telemetry_snapshot = {};
bool g_has_last_telemetry_snapshot = false;
mqtt_protocol::MessageAssembler g_mqtt_receiver;
mqtt_protocol::CommandInbox g_command_inbox;
std::mutex g_response_mutex;
std::deque<std::string> g_pending_responses;
std::mutex g_ota_request_mutex;
std::deque<std::string> g_ota_requests;
std::atomic_uint g_mqtt_connection_revision{0};

bool parse_double_string(const std::string &value, double *out);

// 判断量产连接参数是否完整且设备身份可安全用作单层 Topic，缺少真实密钥时禁用连接。
bool mqtt_config_ready(const DeviceConfig &config)
{
    (void)config;
    return !mqtt_protocol::tls_broker_uri(g_factory_mqtt.host, g_factory_mqtt.port).empty() &&
           !mqtt_protocol::topic_base(g_factory_mqtt.device_id).empty() &&
           !g_factory_mqtt.secret.empty() &&
           g_factory_mqtt.secret != "REPLACE_WITH_DEVICE_SECRET";
}

std::string read_nvs_string(nvs_handle_t handle, const char *key)
{
    size_t required = 0;
    esp_err_t err = nvs_get_str(handle, key, nullptr, &required);
    if (err != ESP_OK || required == 0) {
        return {};
    }

    std::string value(required, '\0');
    err = nvs_get_str(handle, key, value.data(), &required);
    if (err != ESP_OK) {
        return {};
    }

    if (!value.empty() && value.back() == '\0') {
        value.pop_back();
    }
    return value;
}

uint32_t read_nvs_u32(nvs_handle_t handle, const char *key, uint32_t fallback)
{
    uint32_t value = fallback;
    const esp_err_t err = nvs_get_u32(handle, key, &value);
    if (err != ESP_OK) {
        return fallback;
    }
    return value;
}

void load_factory_mqtt_config()
{
    g_factory_mqtt = {};

    nvs_handle_t handle = 0;
    const esp_err_t err = nvs_open_from_partition(kFactoryNvsPartition, kFactoryConfigNamespace, NVS_READONLY, &handle);
    if (err != ESP_OK) {
        ESP_LOGW(
            kTag,
            "factory mqtt config not found in partition '%s' namespace '%s': %s; using firmware defaults",
            kFactoryNvsPartition,
            kFactoryConfigNamespace,
            esp_err_to_name(err));
        return;
    }

    const std::string host = read_nvs_string(handle, "mqtt_host");
    const std::string device_id = read_nvs_string(handle, "mqtt_device_id");
    const std::string secret = read_nvs_string(handle, "mqtt_secret");
    const std::string product = read_nvs_string(handle, "product_key");
    const uint32_t port = read_nvs_u32(handle, "mqtt_port", static_cast<uint32_t>(kMqttBrokerPort));
    nvs_close(handle);

    if (!product.empty() && product != DESKBUDDY_PRODUCT_KEY && product != kLegacyFactoryProductKey) {
        g_factory_mqtt.device_id.clear(); g_factory_mqtt.secret.clear();
        ESP_LOGE(kTag, "factory product mismatch; MQTT and OTA disabled"); return;
    }

    if (!host.empty()) {
        g_factory_mqtt.host = host;
    }
    if (!device_id.empty()) {
        g_factory_mqtt.device_id = device_id;
    }
    if (!secret.empty()) {
        g_factory_mqtt.secret = secret;
    }
    g_factory_mqtt.port = static_cast<int>(port);
    g_factory_mqtt.loaded_from_factory_nvs = true;

    ESP_LOGI(
        kTag,
        "factory mqtt config loaded: host='%s' port=%d device_id='%s' secret=%s source=%s",
        g_factory_mqtt.host.c_str(),
        g_factory_mqtt.port,
        g_factory_mqtt.device_id.c_str(),
        g_factory_mqtt.secret.empty() ? "missing" : "present",
        g_factory_mqtt.loaded_from_factory_nvs ? "factory_nvs" : "firmware_default");
}

// 配网使用独立的单条 NVS 记录，一次更新 SSID 和密码，避免掉电时两者来自不同提交。
constexpr char kWifiCredentialsKey[] = "wifi_v1";
struct SavedWifiCredentials {
    char ssid[33];
    char pass[65];
};

// 优先读取新版记录；旧固件保存的两个字符串仍可用于正常启动。
static void load_wifi_credentials(nvs_handle_t handle)
{
    SavedWifiCredentials saved{};
    size_t size = sizeof(saved);
    const esp_err_t err = nvs_get_blob(handle, kWifiCredentialsKey, &saved, &size);
    if (err == ESP_OK && size == sizeof(saved) &&
        std::memchr(saved.ssid, 0, sizeof(saved.ssid)) && std::memchr(saved.pass, 0, sizeof(saved.pass)) &&
        set_wifi_credentials(&g_config, saved.ssid, saved.pass, nullptr)) {
        return;
    }
    if (err != ESP_ERR_NVS_NOT_FOUND) ESP_LOGW(kTag, "Wi-Fi record unavailable or invalid: %s", esp_err_to_name(err));
    g_config.ssid = read_nvs_string(handle, "ssid");
    g_config.pass = read_nvs_string(handle, "pass");
}

// 只在试连成功后保存已经过校验的凭据；位置、天气设置和出厂身份不参与写入。
static esp_err_t save_wifi_credentials(const DeviceConfig &config)
{
    SavedWifiCredentials saved{};
    config.ssid.copy(saved.ssid, sizeof(saved.ssid) - 1);
    config.pass.copy(saved.pass, sizeof(saved.pass) - 1);
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(kConfigNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;
    err = nvs_set_blob(handle, kWifiCredentialsKey, &saved, sizeof(saved));
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    return err;
}

void load_config()
{
    nvs_handle_t handle = 0;
    const esp_err_t err = nvs_open(kConfigNamespace, NVS_READONLY, &handle);
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "no saved config in nvs namespace '%s': %s", kConfigNamespace, esp_err_to_name(err));
        g_config = {};
        load_factory_mqtt_config();
        return;
    }

    load_wifi_credentials(handle);
    g_config.city = read_nvs_string(handle, "city");
    g_config.latitude = read_nvs_string(handle, "lat");
    g_config.longitude = read_nvs_string(handle, "lon");
    g_config.tz = read_nvs_string(handle, "tz");
    const std::string saved_location = read_nvs_string(handle, "location_v1");
    if (!saved_location.empty() && saved_location != "null") {
        auto object = mqtt_protocol::parse_object(saved_location);
        thing_model::Location location;
        if (object && thing_model::read_location(object.get(), &location)) {
            g_config.city = location.city; g_config.latitude = std::to_string(location.latitude);
            g_config.longitude = std::to_string(location.longitude); g_config.tz = location.timezone;
        } else {
            ESP_LOGE(kTag, "saved location invalid; using Beijing defaults until reconfigured");
            g_config.city.clear(); g_config.latitude.clear(); g_config.longitude.clear(); g_config.tz.clear();
        }
    }
    if (saved_location == "null") { g_config.city.clear(); g_config.latitude.clear(); g_config.longitude.clear(); g_config.tz.clear(); }
    apply_config_defaults(&g_config);
    g_config.weather_theme = read_nvs_string(handle, "weather_theme");
    nvs_close(handle);

    int weather_theme = WEATHER_THEME_CLASSIC;
    if (!parse_weather_theme(g_config.weather_theme, &weather_theme)) {
        g_config.weather_theme = weather_theme_to_string(WEATHER_THEME_CLASSIC);
    }

    load_factory_mqtt_config();

    ESP_LOGI(
        kTag,
        "config loaded: ssid='%s', city='%s', lat='%s', lon='%s', tz='%s', theme='%s', mqtt_host='%s', mqtt_port=%d, device_id='%s', secret=%s source=%s",
        g_config.ssid.c_str(),
        g_config.city.c_str(),
        g_config.latitude.c_str(),
        g_config.longitude.c_str(),
        g_config.tz.c_str(),
        g_config.weather_theme.c_str(),
        g_factory_mqtt.host.c_str(),
        g_factory_mqtt.port,
        g_factory_mqtt.device_id.c_str(),
        g_factory_mqtt.secret == "REPLACE_WITH_DEVICE_SECRET" ? "placeholder" : "present",
        g_factory_mqtt.loaded_from_factory_nvs ? "factory_nvs" : "firmware_default");
}

// 保存位置和天气设置，联网凭据由配网的独立记录管理。
esp_err_t save_config(const DeviceConfig &config)
{
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(kConfigNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }

    double latitude = 0, longitude = 0;
    cJSON *object = cJSON_CreateObject();
    if (!object) err = ESP_ERR_NO_MEM;
    else if (parse_double_string(config.latitude, &latitude) && parse_double_string(config.longitude, &longitude) &&
             std::isfinite(latitude) && std::isfinite(longitude) && latitude >= -90 && latitude <= 90 &&
             longitude >= -180 && longitude <= 180 && thing_model::posix_timezone(config.tz)) {
        cJSON_AddStringToObject(object, "city", config.city.c_str());
        cJSON_AddNumberToObject(object, "latitude", latitude); cJSON_AddNumberToObject(object, "longitude", longitude);
        cJSON_AddStringToObject(object, "timezone", config.tz.c_str());
        char *json = cJSON_PrintUnformatted(object);
        err = json ? nvs_set_str(handle, "location_v1", json) : ESP_ERR_NO_MEM; cJSON_free(json);
    } else if (config.latitude.empty() && config.longitude.empty()) {
        err = nvs_set_str(handle, "location_v1", "null");
    } else err = ESP_ERR_INVALID_ARG;
    cJSON_Delete(object);
    if (err == ESP_OK) err = nvs_set_str(handle, "weather_theme", config.weather_theme.c_str());
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    if (err == ESP_OK) {
        ESP_LOGI(kTag, "config saved successfully for ssid='%s'", config.ssid.c_str());
    } else {
        ESP_LOGE(kTag, "config save failed: %s", esp_err_to_name(err));
    }
    return err;
}

void reset_forecast()
{
    for (auto &entry : g_weather.forecast) {
        entry = {};
    }
}

bool weather_location_configured()
{
    return !g_config.latitude.empty() && !g_config.longitude.empty() && !g_config.tz.empty();
}

void clear_pending_weather_request()
{
    g_mqtt.weather_req_pending = false;
    g_mqtt.weather_req_id.clear();
    g_mqtt.weather_req_sent_at = 0;
}

// 安排普通重启；OTA 接单前后保持互斥，防止中断目标槽位激活。
void schedule_restart()
{
    if (deskbuddy_ota_busy()) return;
    ESP_LOGI(kTag, "restart scheduled in %lu ms", kRestartDelayMs);
    g_restart_requested_at.store(millis());
    g_restart_requested.store(true);
}

void maybe_restart()
{
    if (deskbuddy_ota_busy() || !g_restart_requested.load()) {
        return;
    }
    if (millis() - g_restart_requested_at.load() < kRestartDelayMs) {
        return;
    }
    esp_restart();
}

// 消费一次性配网请求，仅清理请求键；正常重启继续使用原来的 Wi-Fi、位置和出厂身份。
ConfigModeRequest consume_config_mode_request()
{
    nvs_handle_t handle = 0;
    esp_err_t error = nvs_open(kConfigNamespace, NVS_READONLY, &handle);
    if (error != ESP_OK) return ConfigModeRequest::None;
    uint8_t requested = 0;
    error = nvs_get_u8(handle, "config_once", &requested);
    nvs_close(handle);
    if (error != ESP_OK || (requested != static_cast<uint8_t>(ConfigModeRequest::TouchHold) &&
                           requested != static_cast<uint8_t>(ConfigModeRequest::RemoteCommand))) {
        return ConfigModeRequest::None;
    }

    error = nvs_open(kConfigNamespace, NVS_READWRITE, &handle);
    if (error == ESP_OK) {
        error = nvs_erase_key(handle, "config_once");
        if (error == ESP_OK) error = nvs_commit(handle);
        nvs_close(handle);
    }
    if (error != ESP_OK) ESP_LOGW(kTag, "one-shot config flag could not be cleared: %s", esp_err_to_name(error));
    ESP_LOGI(kTag, "one-shot config request consumed; saved Wi-Fi and factory identity preserved");
    return static_cast<ConfigModeRequest>(requested);
}

// 先持久化进入原因，再延迟重启，给 MQTT 最终回执留出发送时间；升级执行中拒绝切换网络。
esp_err_t request_config_mode_on_restart(ConfigModeRequest source)
{
    if (source != ConfigModeRequest::TouchHold && source != ConfigModeRequest::RemoteCommand) return ESP_ERR_INVALID_ARG;
    if (g_ui.in_config_mode) {
        ESP_LOGI(kTag, "CONFIG_PORTAL_READY: DeskBuddy-Setup http://192.168.4.1");
        return ESP_OK;
    }
    if (deskbuddy_ota_busy() || g_restart_requested.load()) {
        ESP_LOGW(kTag, "CONFIG_PORTAL_REJECTED: OTA or restart in progress");
        return ESP_ERR_INVALID_STATE;
    }
    nvs_handle_t handle = 0;
    esp_err_t error = nvs_open(kConfigNamespace, NVS_READWRITE, &handle);
    if (error == ESP_OK) {
        error = nvs_set_u8(handle, "config_once", static_cast<uint8_t>(source));
        if (error == ESP_OK) error = nvs_commit(handle);
        nvs_close(handle);
    }
    if (error != ESP_OK) {
        ESP_LOGE(kTag, "CONFIG_PORTAL_REJECTED: NVS error %s", esp_err_to_name(error));
        return error;
    }
    ESP_LOGW(kTag, "CONFIG_PORTAL_REQUESTED: source=%s; saved Wi-Fi, location and factory identity preserved",
        source == ConfigModeRequest::TouchHold ? "touch_hold" : "remote_command");
    g_ui.config_restart_pending = true;
    schedule_restart();
    return ESP_OK;
}

void init_nvs()
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(kTag, "nvs requires erase, reinitializing");
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
    esp_err_t factory_err = nvs_flash_init_partition(kFactoryNvsPartition);
    if (factory_err != ESP_OK) {
        ESP_LOGW(kTag, "factory nvs init skipped: partition='%s' err=%s", kFactoryNvsPartition, esp_err_to_name(factory_err));
    }
    ESP_LOGI(kTag, "nvs initialized");
}

void init_touch_gpio()
{
    gpio_config_t config = {};
    config.pin_bit_mask = 1ULL << kTouchPin;
    config.mode = GPIO_MODE_INPUT;
    config.pull_down_en = GPIO_PULLDOWN_ENABLE;
    config.pull_up_en = GPIO_PULLUP_DISABLE;
    config.intr_type = GPIO_INTR_DISABLE;
    ESP_ERROR_CHECK(gpio_config(&config));
    ESP_LOGI(kTag, "touch gpio initialized on GPIO%d", static_cast<int>(kTouchPin));
}

void init_wifi_stack()
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    g_sta_netif = esp_netif_create_default_wifi_sta();
    g_ap_netif = esp_netif_create_default_wifi_ap();

    wifi_init_config_t init_config = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_config));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));

    g_wifi_event_group = xEventGroupCreate();
    if (!g_wifi_event_group) ESP_ERROR_CHECK(ESP_ERR_NO_MEM);

    ESP_ERROR_CHECK(network_manager_init());
    auto wifi_handler = [](void *, esp_event_base_t event_base, int32_t event_id, void *event_data) {
        if (event_base == WIFI_EVENT) {
            if (event_id == WIFI_EVENT_STA_START) network_manager_wifi_started();
            else if (event_id == WIFI_EVENT_STA_STOP) {
                network_manager_wifi_stopped();
                xEventGroupSetBits(g_wifi_event_group, kConfigTrialStaStoppedBit);
            }
            else if (event_id == WIFI_EVENT_STA_CONNECTED) network_manager_wifi_associated();
            else if (event_id == WIFI_EVENT_STA_DISCONNECTED) {
                const auto *event = static_cast<const wifi_event_sta_disconnected_t *>(event_data);
                const int reason = event ? static_cast<int>(event->reason) : 0;
                g_mqtt.last_wifi_disconnect_reason.store(reason);
                ++g_mqtt.wifi_retry_count;
                ESP_LOGW(kTag, "wifi disconnected: reason=%d", reason);
                network_manager_wifi_disconnected(reason);
                if (s_config_trial_active.load()) {
                    xEventGroupClearBits(g_wifi_event_group, kConfigTrialIpBit);
                    xEventGroupSetBits(g_wifi_event_group, kConfigTrialFailedBit);
                }
            }
        } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
            const auto *event = static_cast<const ip_event_got_ip_t *>(event_data);
            if (s_config_trial_active.load() && event && event->esp_netif == g_sta_netif && event->ip_info.ip.addr) {
                xEventGroupSetBits(g_wifi_event_group, kConfigTrialIpBit);
            }
            if (network_manager_got_ip()) {
                if (event) ESP_LOGI(kTag, "got ip: " IPSTR, IP2STR(&event->ip_info.ip));
                g_mqtt.wifi_retry_count.store(0);
            }
        } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_LOST_IP) {
            ESP_LOGW(kTag, "station lost IP");
            network_manager_lost_ip();
        }
    };

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_handler, nullptr, &g_wifi_any_id));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, ESP_EVENT_ANY_ID, wifi_handler, nullptr, &g_ip_got_ip));
    ESP_LOGI(kTag, "wifi stack initialized");
}

void stop_wifi_safely()
{
    const esp_err_t err = esp_wifi_stop();
    if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_STARTED) {
        ESP_ERROR_CHECK(err);
    }
}

void reset_mqtt_topics()
{
    g_mqtt.topic_cmd.clear();
    g_mqtt.topic_resp.clear();
    g_mqtt.topic_ack.clear();
    g_mqtt.topic_telemetry.clear();
    g_mqtt.topic_event.clear();
    g_mqtt.topic_req.clear();
}

// 使用已校验的设备身份构造新网关 ACL 允许的六个 Topic。
void build_mqtt_topics()
{
    reset_mqtt_topics();
    if (g_factory_mqtt.device_id.empty()) {
        return;
    }

    const std::string base = mqtt_protocol::topic_base(g_factory_mqtt.device_id);
    g_mqtt.topic_cmd = base + "/cmd";
    g_mqtt.topic_resp = base + "/resp";
    g_mqtt.topic_ack = base + "/cmd/ack";
    g_mqtt.topic_telemetry = base + "/telemetry";
    g_mqtt.topic_event = base + "/event";
    g_mqtt.topic_req = base + "/req";
}

// 将报文交给 ESP-MQTT outbox；不等待网络发送或 PUBACK，回调与业务 worker 均可调用。
bool mqtt_enqueue_payload(const std::string &topic, const std::string &json, int qos)
{
    if (!network_manager_mqtt_transport_connected() || g_mqtt.client == nullptr || json.empty() || topic.empty()) {
        return false;
    }
    ESP_LOGI(kTag, "mqtt enqueue topic=%s qos=%d bytes=%u", topic.c_str(), qos, static_cast<unsigned>(json.size()));
    const int msg_id = esp_mqtt_client_enqueue(g_mqtt.client, topic.c_str(), json.c_str(), json.size(), qos, 0, true);
    ESP_LOGI(kTag, "mqtt publish result: topic=%s msg_id=%d", topic.c_str(), msg_id);
    return msg_id >= 0;
}

// 序列化 JSON 并入 MQTT outbox；调用者保留 root 的所有权，失败时返回 false。
bool mqtt_publish_json(const std::string &topic, cJSON *root, int qos)
{
    if (root == nullptr) {
        return false;
    }
    char *json = cJSON_PrintUnformatted(root);
    if (json == nullptr) {
        return false;
    }
    const bool sent = mqtt_enqueue_payload(topic, json, qos);
    cJSON_free(json);
    return sent;
}

// 为 OTA worker 提供已验证的身份；不使用占位凭据确认新镜像健康。
extern "C" const char *deskbuddy_device_id()
{
    return mqtt_config_ready(g_config) ? g_factory_mqtt.device_id.c_str() : "";
}

// 仅查询原子连接标记，避免 OTA 线程读取 UI 运行状态。
extern "C" bool deskbuddy_mqtt_is_connected() { return g_mqtt_connected.load(); }

// 发布稳定 OTA 信封，返回 transport 消息 ID 供持久化发件箱匹配 PUBACK。
extern "C" int deskbuddy_mqtt_publish_ota(const char *envelope, bool event)
{
    if (!envelope || !g_mqtt_connected.load() || !g_mqtt.client) return -1;
    const std::string &topic = event ? g_mqtt.topic_event : g_mqtt.topic_ack;
    return esp_mqtt_client_enqueue(g_mqtt.client, topic.c_str(), envelope, 0, 1, 0, true);
}

// 关键版本快照独立构造，仅在 OTA 已按顺序补报进度后由 worker 发布。
extern "C" int deskbuddy_mqtt_publish_ota_version()
{
    cJSON *root = cJSON_CreateObject();
    if (!root) return -1;
    cJSON_AddNumberToObject(root, "schemaVersion", 1);
    cJSON_AddNumberToObject(root, "ts", static_cast<double>(deskbuddy_utc_epoch_seconds()));
    cJSON_AddStringToObject(root, "firmwareVersion", kFirmwareVersion);
    if (!deskbuddy_version_append(root)) { cJSON_Delete(root); return -1; }
    char *json = cJSON_PrintUnformatted(root); cJSON_Delete(root);
    const int id = json && g_mqtt_connected.load() && g_mqtt.client
        ? esp_mqtt_client_enqueue(g_mqtt.client, g_mqtt.topic_telemetry.c_str(), json, 0, 1, 0, true) : -1;
    cJSON_free(json); return id;
}

int current_rssi()
{
    wifi_ap_record_t ap_info = {};
    if (g_wifi_connected.load() && esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
        return ap_info.rssi;
    }
    return 0;
}

// 构造业务回执，墙钟秒/毫秒与单调时钟分别上报；重投缓存保留本次原始时间字段。
std::string build_cmd_ack(const std::string &req_id, bool ok, const char *code, const char *message)
{
    cJSON *root = cJSON_CreateObject();
    if (root == nullptr) {
        return {};
    }
    cJSON_AddNumberToObject(root, "schemaVersion", 1);
    cJSON_AddStringToObject(root, "reqId", req_id.c_str());
    cJSON_AddBoolToObject(root, "ok", ok);
    cJSON_AddStringToObject(root, "code", code);
    cJSON_AddStringToObject(root, "message", message);
    timeval now = {};
    gettimeofday(&now, nullptr);
    cJSON_AddNumberToObject(root, "ts", static_cast<double>(now.tv_sec));
    cJSON_AddNumberToObject(root, "timestamp", static_cast<double>(now.tv_sec) * 1000 + now.tv_usec / 1000);
    cJSON_AddNumberToObject(root, "seq", static_cast<double>(esp_timer_get_time() / 1000));
    char *json = cJSON_PrintUnformatted(root);
    const std::string result = json != nullptr ? json : "";
    cJSON_free(json);
    cJSON_Delete(root);
    return result;
}

// 发布未接单请求的拒绝回执，不改动同一 reqId 已存在的执行结果。
void publish_cmd_ack(const std::string &req_id, bool ok, const char *code, const char *message)
{
    mqtt_enqueue_payload(g_mqtt.topic_ack, build_cmd_ack(req_id, ok, code, message), 1);
}

// 先保存最终结果再尝试上报；断线或上报失败后平台重投可取得既有结果。
void complete_mqtt_command(const std::string &req_id, bool ok, const char *code, const char *message)
{
    const std::string ack = build_cmd_ack(req_id, ok, code, message);
    if (ack.empty()) {
        ESP_LOGE(kTag, "cannot serialize final command ack: reqId=%s", req_id.c_str());
        return;
    }
    g_command_inbox.complete(req_id, ack);
    mqtt_enqueue_payload(g_mqtt.topic_ack, ack, 1);
}

uint64_t current_timestamp_ms()
{
    timeval now = {};
    if (gettimeofday(&now, nullptr) == 0) {
        const uint64_t epoch_ms =
            static_cast<uint64_t>(now.tv_sec) * 1000ULL +
            static_cast<uint64_t>(now.tv_usec / 1000ULL);
        if (epoch_ms >= 1700000000000ULL) {
            return epoch_ms;
        }
    }

    return static_cast<uint64_t>(std::time(nullptr)) * 1000ULL;
}

// 发布物模型事件并接管 params 所有权；稳定 messageId 随 outbox 中同一报文重发。
void publish_event_object(const char *event_id, const char *event_type, cJSON *params)
{
    cJSON *root = cJSON_CreateObject();
    if (root == nullptr) {
        if (params != nullptr) {
            cJSON_Delete(params);
        }
        return;
    }

    cJSON_AddStringToObject(root, "eventId", event_id);
    static const uint64_t boot_id = (static_cast<uint64_t>(esp_random()) << 32) | esp_random();
    static std::atomic_uint event_sequence{0};
    char message_id[64] = {};
    std::snprintf(message_id, sizeof(message_id), "event-%016llx-%u",
                  static_cast<unsigned long long>(boot_id), ++event_sequence);
    cJSON_AddStringToObject(root, "messageId", message_id);
    cJSON_AddStringToObject(root, "eventType", event_type);
    cJSON_AddNumberToObject(root, "timestamp", static_cast<double>(current_timestamp_ms()));
    if (params != nullptr) {
        cJSON_AddItemToObject(root, "params", params);
    }
    ESP_LOGI(kTag, "event snapshot: eventId=%s eventType=%s", event_id, event_type);
    mqtt_publish_json(g_mqtt.topic_event, root, 1);
    cJSON_Delete(root);
}

void publish_touch_event(const char *press_type, unsigned long duration_ms, int page_before, int page_after)
{
    ESP_LOGI(
        kTag,
        "touch event: pressType=%s durationMs=%lu pageBefore=%s pageAfter=%s",
        press_type,
        duration_ms,
        page_to_string(page_before == PAGE_PIXEL_TEST ? PAGE_EMO : page_before),
        page_to_string(page_after == PAGE_PIXEL_TEST ? PAGE_EMO : page_after));
    cJSON *params = cJSON_CreateObject();
    if (params == nullptr) {
        return;
    }
    cJSON_AddStringToObject(params, "pressType", press_type);
    cJSON_AddNumberToObject(params, "durationMs", static_cast<double>(duration_ms));
    cJSON_AddStringToObject(params, "pageBefore", page_to_string(page_before == PAGE_PIXEL_TEST ? PAGE_EMO : page_before));
    cJSON_AddStringToObject(params, "pageAfter", page_to_string(page_after == PAGE_PIXEL_TEST ? PAGE_EMO : page_after));
    publish_event_object("touch", "info", params);
}

void publish_config_portal_entered_event(const char *reason)
{
    cJSON *params = cJSON_CreateObject();
    if (params == nullptr) {
        return;
    }
    cJSON_AddStringToObject(params, "reason", reason);
    publish_event_object("configPortalEntered", "info", params);
}

void publish_wifi_connect_failed_event(const std::string &ssid, int reason, int retry_count)
{
    cJSON *params = cJSON_CreateObject();
    if (params == nullptr) {
        return;
    }
    cJSON_AddStringToObject(params, "ssid", ssid.c_str());
    cJSON_AddNumberToObject(params, "reason", reason);
    cJSON_AddNumberToObject(params, "retryCount", retry_count);
    publish_event_object("wifiConnectFailed", "alert", params);
}

void publish_weather_refresh_failed_event(const char *stage, int status_code)
{
    cJSON *params = cJSON_CreateObject();
    if (params == nullptr) {
        return;
    }
    cJSON_AddStringToObject(params, "stage", stage);
    cJSON_AddNumberToObject(params, "statusCode", status_code);
    publish_event_object("weatherRefreshFailed", "alert", params);
}

cJSON *build_weather_forecast_telemetry_object()
{
    cJSON *root = cJSON_CreateObject();
    cJSON *days = cJSON_CreateArray();
    if (root == nullptr || days == nullptr) {
        if (days != nullptr) {
            cJSON_Delete(days);
        }
        if (root != nullptr) {
            cJSON_Delete(root);
        }
        return nullptr;
    }

    cJSON_AddItemToObject(root, "days", days);
    for (const auto &forecast : g_weather.forecast) {
        if (!forecast.valid) {
            continue;
        }

        cJSON *entry = cJSON_CreateObject();
        if (entry == nullptr) {
            continue;
        }
        cJSON_AddStringToObject(entry, "date", forecast.date.c_str());
        cJSON_AddStringToObject(entry, "weatherMain", forecast.weather_main.c_str());
        cJSON_AddStringToObject(entry, "weatherDesc", forecast.weather_desc.c_str());
        cJSON_AddNumberToObject(entry, "tempMin", forecast.temp_min);
        cJSON_AddNumberToObject(entry, "tempMax", forecast.temp_max);
        cJSON_AddNumberToObject(entry, "humidity", forecast.humidity);
        cJSON_AddItemToArray(days, entry);
    }
    return root;
}

std::string build_weather_forecast_telemetry_json()
{
    cJSON *weather_forecast = build_weather_forecast_telemetry_object();
    if (weather_forecast == nullptr) {
        return {};
    }

    char *json = cJSON_PrintUnformatted(weather_forecast);
    std::string result;
    if (json != nullptr) {
        result = json;
        cJSON_free(json);
    }
    cJSON_Delete(weather_forecast);
    return result;
}

TelemetrySnapshot capture_telemetry_snapshot()
{
    TelemetrySnapshot snapshot = {};
    snapshot.rssi = current_rssi();
    snapshot.brightness = g_ui.brightness_percent;
    snapshot.wifi_connected = g_wifi_connected.load();
    snapshot.config_portal_active = g_ui.in_config_mode;
    snapshot.current_page = page_to_string(g_ui.current_page == PAGE_PIXEL_TEST ? PAGE_EMO : g_ui.current_page);
    snapshot.current_mood = mood_to_string(g_eyes.mood.selected());
    snapshot.city = g_config.city;
    snapshot.weather_theme = g_config.weather_theme;
    snapshot.latitude = g_config.latitude;
    snapshot.longitude = g_config.longitude;
    snapshot.timezone = g_config.tz;
    snapshot.weather_main = g_weather.weather_main;
    snapshot.weather_desc = g_weather.weather_desc;
    snapshot.temperature = g_weather.temperature;
    snapshot.feels_like = g_weather.feels_like;
    snapshot.humidity = g_weather.humidity;
    snapshot.weather_ready = g_weather.has_current;
    snapshot.weather_forecast_json = build_weather_forecast_telemetry_json();
    return snapshot;
}

bool telemetry_float_changed(float before, float after)
{
    return std::fabs(before - after) > 0.01F;
}

void add_optional_number_from_string(cJSON *root, const char *name, const std::string &value, bool include_empty)
{
    if (!value.empty()) {
        cJSON_AddNumberToObject(root, name, std::strtod(value.c_str(), nullptr));
    } else if (include_empty) {
        cJSON_AddNullToObject(root, name);
    }
}

void add_weather_forecast_json(cJSON *root, const std::string &weather_forecast_json)
{
    if (weather_forecast_json.empty()) {
        return;
    }

    cJSON *weather_forecast = cJSON_ParseWithLength(weather_forecast_json.c_str(), weather_forecast_json.size());
    if (weather_forecast != nullptr) {
        cJSON_AddItemToObject(root, "weatherForecast", weather_forecast);
    }
}

// 添加网关公共字段；完整版本对象须在 OTA 恢复报告完成后生成。
void add_telemetry_metadata(cJSON *root)
{
    cJSON_AddStringToObject(root, "firmwareVersion", kFirmwareVersion);
    cJSON_AddNumberToObject(root, "schemaVersion", 1);
    cJSON_AddNumberToObject(root, "ts", static_cast<double>(std::time(nullptr)));
}

// 按新版物模型整组上报位置；未配置时省略，零经纬度是合法值。
bool add_location(cJSON *root, const TelemetrySnapshot &snapshot)
{
    double latitude = 0, longitude = 0;
    if (!parse_double_string(snapshot.latitude, &latitude) || !parse_double_string(snapshot.longitude, &longitude) ||
        !std::isfinite(latitude) || !std::isfinite(longitude) || latitude < -90 || latitude > 90 ||
        longitude < -180 || longitude > 180 || !thing_model::posix_timezone(snapshot.timezone)) return false;
    cJSON *location = cJSON_AddObjectToObject(root, "location");
    return location && cJSON_AddStringToObject(location, "city", snapshot.city.c_str()) &&
        cJSON_AddNumberToObject(location, "latitude", latitude) && cJSON_AddNumberToObject(location, "longitude", longitude) &&
        cJSON_AddStringToObject(location, "timezone", snapshot.timezone.c_str());
}

int add_full_telemetry_properties(cJSON *root, const TelemetrySnapshot &snapshot)
{
    cJSON_AddNumberToObject(root, "rssi", snapshot.rssi);
    cJSON_AddNumberToObject(root, "brightness", snapshot.brightness);
    cJSON_AddBoolToObject(root, "wifiConnected", snapshot.wifi_connected);
    cJSON_AddBoolToObject(root, "configPortalActive", snapshot.config_portal_active);
    cJSON_AddStringToObject(root, "currentPage", snapshot.current_page.c_str());
    cJSON_AddStringToObject(root, "currentMood", snapshot.current_mood.c_str());
    cJSON_AddStringToObject(root, "weatherTheme", snapshot.weather_theme.c_str());
    add_location(root, snapshot);
    cJSON_AddBoolToObject(root, "weatherReady", snapshot.weather_ready);
    if (!snapshot.weather_main.empty() && snapshot.weather_main != "LOADING") {
        cJSON_AddStringToObject(root, "weatherMain", snapshot.weather_main.c_str());
        cJSON_AddStringToObject(root, "weatherDesc", snapshot.weather_desc.c_str());
        cJSON_AddNumberToObject(root, "temperature", snapshot.temperature);
        cJSON_AddNumberToObject(root, "feelsLike", snapshot.feels_like);
        cJSON_AddNumberToObject(root, "humidity", snapshot.humidity);
        add_weather_forecast_json(root, snapshot.weather_forecast_json);
    }
    return 16;
}

int add_changed_telemetry_properties(cJSON *root, const TelemetrySnapshot &current, const TelemetrySnapshot &previous)
{
    int changed_count = 0;

    if (current.rssi != previous.rssi) {
        cJSON_AddNumberToObject(root, "rssi", current.rssi);
        ++changed_count;
    }
    if (current.brightness != previous.brightness) {
        cJSON_AddNumberToObject(root, "brightness", current.brightness);
        ++changed_count;
    }
    if (current.wifi_connected != previous.wifi_connected) {
        cJSON_AddBoolToObject(root, "wifiConnected", current.wifi_connected);
        ++changed_count;
    }
    if (current.config_portal_active != previous.config_portal_active) {
        cJSON_AddBoolToObject(root, "configPortalActive", current.config_portal_active);
        ++changed_count;
    }
    if (current.current_page != previous.current_page) {
        cJSON_AddStringToObject(root, "currentPage", current.current_page.c_str());
        ++changed_count;
    }
    if (current.current_mood != previous.current_mood) {
        cJSON_AddStringToObject(root, "currentMood", current.current_mood.c_str());
        ++changed_count;
    }
    if (current.city != previous.city || current.latitude != previous.latitude ||
        current.longitude != previous.longitude || current.timezone != previous.timezone) {
        if (add_location(root, current)) ++changed_count;
    }
    if (current.weather_theme != previous.weather_theme) {
        cJSON_AddStringToObject(root, "weatherTheme", current.weather_theme.c_str());
        ++changed_count;
    }
    if (current.weather_main != "LOADING") {
    if (current.weather_main != previous.weather_main) {
        cJSON_AddStringToObject(root, "weatherMain", current.weather_main.c_str());
        ++changed_count;
    }
    if (current.weather_desc != previous.weather_desc) {
        cJSON_AddStringToObject(root, "weatherDesc", current.weather_desc.c_str());
        ++changed_count;
    }
    if (telemetry_float_changed(previous.temperature, current.temperature)) {
        cJSON_AddNumberToObject(root, "temperature", current.temperature);
        ++changed_count;
    }
    if (telemetry_float_changed(previous.feels_like, current.feels_like)) {
        cJSON_AddNumberToObject(root, "feelsLike", current.feels_like);
        ++changed_count;
    }
    if (current.humidity != previous.humidity) {
        cJSON_AddNumberToObject(root, "humidity", current.humidity);
        ++changed_count;
    }
    }
    if (current.weather_ready != previous.weather_ready) {
        cJSON_AddBoolToObject(root, "weatherReady", current.weather_ready);
        ++changed_count;
    }
    if (current.weather_main != "LOADING" && current.weather_forecast_json != previous.weather_forecast_json) {
        add_weather_forecast_json(root, current.weather_forecast_json);
        ++changed_count;
    }

    return changed_count;
}

void log_telemetry_snapshot(const TelemetrySnapshot &snapshot, const char *mode, int property_count)
{
    ESP_LOGI(
        kTag,
        "telemetry %s: changedProperties=%d wifi=%s mqtt=%s page=%s mood=%s brightness=%d city='%s' theme='%s' lat='%s' lon='%s' temp=%.1f humidity=%d ready=%s",
        mode,
        property_count,
        snapshot.wifi_connected ? "true" : "false",
        g_mqtt_connected.load() ? "true" : "false",
        snapshot.current_page.c_str(),
        snapshot.current_mood.c_str(),
        snapshot.brightness,
        snapshot.city.c_str(),
        snapshot.weather_theme.c_str(),
        snapshot.latitude.c_str(),
        snapshot.longitude.c_str(),
        static_cast<double>(snapshot.temperature),
        snapshot.humidity,
        snapshot.weather_ready ? "true" : "false");
}

void publish_telemetry_snapshot(bool full)
{
    const TelemetrySnapshot current = capture_telemetry_snapshot();
    cJSON *root = cJSON_CreateObject();
    if (root == nullptr) {
        return;
    }

    add_telemetry_metadata(root);
    if (deskbuddy_ota_version_report_ready()) deskbuddy_version_append(root);
    const bool force_full = full || !g_has_last_telemetry_snapshot;
    const int property_count = force_full
        ? add_full_telemetry_properties(root, current)
        : add_changed_telemetry_properties(root, current, g_last_telemetry_snapshot);

    if (property_count <= 0) {
        cJSON_Delete(root);
        ESP_LOGI(kTag, "telemetry delta skipped: no property changes");
        return;
    }

    log_telemetry_snapshot(current, force_full ? "full" : "delta", property_count);
    if (mqtt_publish_json(g_mqtt.topic_telemetry, root, 0)) {
        g_last_telemetry_snapshot = current;
        g_has_last_telemetry_snapshot = true;
    }
    cJSON_Delete(root);
}

void publish_telemetry()
{
    publish_telemetry_snapshot(true);
}

void publish_telemetry_if_connected()
{
    if (g_mqtt_connected.load()) {
        publish_telemetry_snapshot(false);
    }
}

void stop_mqtt()
{
    if (g_mqtt.client == nullptr) {
        return;
    }

    ESP_LOGI(kTag, "stopping mqtt client");
    g_mqtt_connected.store(false);
    clear_pending_weather_request();
    network_manager_detach_mqtt(); // Network worker is already paused by the caller.
    const esp_err_t stop_result = esp_mqtt_client_stop(g_mqtt.client);
    if (stop_result != ESP_OK) {
        ESP_LOGE(kTag, "mqtt stop failed; preserving client: %s", esp_err_to_name(stop_result));
        return;
    }
    const esp_err_t destroy_result = esp_mqtt_client_destroy(g_mqtt.client);
    if (destroy_result != ESP_OK) {
        ESP_LOGE(kTag, "mqtt destroy failed: %s", esp_err_to_name(destroy_result));
        return;
    }
    g_mqtt.client = nullptr;
}

std::string json_string(cJSON *obj, const char *name);
double json_number(cJSON *obj, const char *name, double fallback);
void apply_timezone();
bool sync_time();
void update_weather();
void handle_mqtt_response(const std::string &payload);

bool resolve_weather_coordinates(double *lat, double *lon)
{
    if (lat == nullptr || lon == nullptr) {
        return false;
    }

    if (!parse_double_string(g_config.latitude, lat) || !parse_double_string(g_config.longitude, lon)) {
        g_weather.status_line = "SET LAT/LON";
        ESP_LOGW(kTag, "weather skipped: latitude/longitude is missing or invalid");
        publish_weather_refresh_failed_event("parse", -30);
        return false;
    }

    if (*lat < -90.0 || *lat > 90.0 || *lon < -180.0 || *lon > 180.0) {
        g_weather.status_line = "BAD LAT/LON";
        ESP_LOGW(kTag, "weather skipped: latitude/longitude out of range lat=%.6f lon=%.6f", *lat, *lon);
        publish_weather_refresh_failed_event("parse", -31);
        return false;
    }

    return true;
}

// MQTT DATA 回调只校验并接单，预留容量后立即上报 ACCEPTED；重复请求重放既有回执。
void handle_mqtt_command(const std::string &payload)
{
    if (!deskbuddy_ota_json_is_bounded(payload.data(), payload.size())) {
        ESP_LOGW(kTag, "command rejected: invalid JSON bounds"); return;
    }
    auto root = mqtt_protocol::parse_object(payload);
    const std::string req_id = json_string(root.get(), "reqId");
    const std::string type = json_string(root.get(), "type");
    cJSON *payload_obj = cJSON_GetObjectItemCaseSensitive(root.get(), "payload");
    if (!root || !mqtt_protocol::valid_envelope(root.get()) ||
        (payload_obj != nullptr && !cJSON_IsObject(payload_obj) && !cJSON_IsNull(payload_obj))) {
        publish_cmd_ack(req_id, false, "BAD_PAYLOAD", "invalid command envelope");
        return;
    }
    if (type == "ota.switch") {
        const std::lock_guard<std::mutex> lock(g_ota_request_mutex);
        if (g_ota_requests.size() >= 2) publish_cmd_ack(req_id, false, "BUSY", "OTA admission queue full");
        else g_ota_requests.push_back(payload);
        return;
    }
    if (deskbuddy_ota_busy()) { publish_cmd_ack(req_id, false, "BUSY", "OTA task in progress"); return; }
    if (!mqtt_protocol::supported_command(json_string(root.get(), "type"))) {
        publish_cmd_ack(req_id, false, "UNSUPPORTED_TYPE", "unsupported command for deskbuddy-v1");
        return;
    }
    const std::string accepted = build_cmd_ack(req_id, true, "ACCEPTED", "command queued");
    if (accepted.empty()) {
        publish_cmd_ack(req_id, false, "INTERNAL_ERROR", "cannot serialize command ack");
        return;
    }
    const auto admission = g_command_inbox.reserve(req_id, payload, accepted);
    if (admission.state == mqtt_protocol::AdmissionState::Busy) {
        publish_cmd_ack(req_id, false, "BUSY", "command queue full");
        return;
    }
    mqtt_enqueue_payload(g_mqtt.topic_ack, admission.ack, 1);
    if (admission.state == mqtt_protocol::AdmissionState::Accepted) {
        g_command_inbox.activate(req_id);
    }
}

// 在主循环业务 worker 执行已接单命令；所有成功或失败路径保存同一 reqId 的最终回执。
// 单个 NVS 值原子保存位置；写入失败时运行配置和旧天气请求都保持原状。
esp_err_t save_location(const thing_model::Location &location)
{
    cJSON *object = cJSON_CreateObject();
    if (!object) return ESP_ERR_NO_MEM;
    const bool complete = cJSON_AddStringToObject(object, "city", location.city.c_str()) &&
        cJSON_AddNumberToObject(object, "latitude", location.latitude) &&
        cJSON_AddNumberToObject(object, "longitude", location.longitude) &&
        cJSON_AddStringToObject(object, "timezone", location.timezone.c_str());
    char *json = complete ? cJSON_PrintUnformatted(object) : nullptr; cJSON_Delete(object);
    if (!json) return ESP_ERR_NO_MEM;
    nvs_handle_t handle = 0;
    esp_err_t error = nvs_open(kConfigNamespace, NVS_READWRITE, &handle);
    if (error == ESP_OK) {
        error = nvs_set_str(handle, "location_v1", json);
        if (error == ESP_OK) error = nvs_commit(handle);
        nvs_close(handle);
    }
    cJSON_free(json); return error;
}

// 主循环执行属性写入和设备服务；配网保存一次性请求，整组位置先提交再作废旧天气。
void execute_mqtt_command(const std::string &req_id, const std::string &payload)
{
    if (deskbuddy_ota_busy()) { complete_mqtt_command(req_id, false, "BUSY", "OTA task in progress"); return; }
    if (g_restart_requested.load()) { complete_mqtt_command(req_id, false, "BUSY", "restart already scheduled"); return; }
    auto command = mqtt_protocol::parse_object(payload);
    if (!command) { complete_mqtt_command(req_id, false, "INTERNAL_ERROR", "cannot parse queued command"); return; }
    cJSON *root = command.get();
    const std::string type = json_string(root, "type");
    cJSON *body = cJSON_GetObjectItemCaseSensitive(root, "payload");
    if (type == "enterConfigMode") {
        if (!mqtt_protocol::empty_service_payload(body)) {
            complete_mqtt_command(req_id, false, "BAD_PAYLOAD", "enterConfigMode takes no parameters"); return;
        }
        const esp_err_t error = request_config_mode_on_restart(ConfigModeRequest::RemoteCommand);
        if (error == ESP_OK) complete_mqtt_command(req_id, true, "DONE", "Wi-Fi setup scheduled; device will restart and go offline");
        else complete_mqtt_command(req_id, false, error == ESP_ERR_INVALID_STATE ? "BUSY" : "INTERNAL_ERROR", "cannot schedule Wi-Fi setup");
        return;
    }
    if (type == "reboot") {
        schedule_restart(); complete_mqtt_command(req_id, true, "DONE", "reboot scheduled"); return;
    }
    const std::string identifier = json_string(body, "identifier");
    cJSON *value = cJSON_GetObjectItemCaseSensitive(body, "value");
    if (identifier == "brightness") {
        int brightness = 0;
        if (!mqtt_protocol::read_percent(value, &brightness)) { complete_mqtt_command(req_id, false, "BAD_PAYLOAD", "brightness must be an integer from 0 to 100"); return; }
        apply_display_brightness(brightness);
    } else if (identifier == "currentMood") {
        int mood = MOOD_NORMAL;
        if (!thing_model::read_mood(value, &mood)) { complete_mqtt_command(req_id, false, "BAD_PAYLOAD", "invalid currentMood"); return; }
        set_current_mood(mood);
    } else if (identifier == "currentPage") {
        int page = PAGE_EMO;
        if (!cJSON_IsString(value) || !parse_page(value->valuestring, &page)) { complete_mqtt_command(req_id, false, "BAD_PAYLOAD", "invalid currentPage"); return; }
        g_ui.current_page = page; g_ui.last_page_switch = millis();
    } else if (identifier == "weatherTheme") {
        int theme = WEATHER_THEME_CLASSIC;
        if (!cJSON_IsString(value) || !parse_weather_theme(value->valuestring, &theme)) { complete_mqtt_command(req_id, false, "BAD_PAYLOAD", "invalid weatherTheme"); return; }
        DeviceConfig next = g_config; next.weather_theme = weather_theme_to_string(theme);
        if (save_config(next) != ESP_OK) { complete_mqtt_command(req_id, false, "INTERNAL_ERROR", "save config failed"); return; }
        g_config = next;
        if (g_ui.weather_theme_picker_active) g_ui.weather_theme_preview = g_ui.weather_theme_original = theme;
    } else if (identifier == "location") {
        thing_model::Location location;
        if (!thing_model::read_location(value, &location)) { complete_mqtt_command(req_id, false, "BAD_PAYLOAD", "location requires complete numeric coordinates and a supported IANA timezone"); return; }
        DeviceConfig next = g_config;
        next.city = location.city; next.latitude = std::to_string(location.latitude);
        next.longitude = std::to_string(location.longitude); next.tz = location.timezone;
        if (save_location(location) != ESP_OK) { complete_mqtt_command(req_id, false, "INTERNAL_ERROR", "save config failed"); return; }
        g_config = next; apply_timezone(); clear_pending_weather_request();
        // 清除旧位置缓存，防止 weatherReady=false 时 UI 仍显示另一位置的温度。
        g_weather = {}; update_weather();
    } else {
        complete_mqtt_command(req_id, false, "BAD_PAYLOAD", "unknown or read-only property"); return;
    }
    // 完成回执先于普通遥测入队，避免状态上报占住命令结果；实际状态继续由遥测确认。
    complete_mqtt_command(req_id, true, "DONE", "property applied");
    publish_telemetry_if_connected();
}

// 暂存完整响应，限制队列容量；解析和天气状态更新由主循环完成。
void queue_mqtt_response(const std::string &payload)
{
    const std::lock_guard<std::mutex> lock(g_response_mutex);
    if (g_pending_responses.size() >= 3) {
        ESP_LOGW(kTag, "mqtt response queue full; awaiting request timeout");
        return;
    }
    g_pending_responses.push_back(payload);
}

// 主循环作为独立于 MQTT 任务的业务 worker，串行更新配置、天气和显示对象。
void poll_mqtt_work()
{
    static unsigned last_revision = 0;
    const unsigned revision = g_mqtt_connection_revision.load();
    if (revision != last_revision) {
        last_revision = revision;
        clear_pending_weather_request();
        if (g_mqtt_connected.load()) {
            deskbuddy_ota_on_connected();
            publish_telemetry();
            if (g_wifi_connected.load() && weather_location_configured()) {
                update_weather();
            }
        }
    }

    // Keep accepted commands queued across a failed handshake; never execute them
    // while the command/response subscription pair is still incomplete.
    if (!g_mqtt_connected.load()) return;

    std::string response;
    {
        const std::lock_guard<std::mutex> lock(g_response_mutex);
        if (!g_pending_responses.empty()) {
            response = std::move(g_pending_responses.front());
            g_pending_responses.pop_front();
        }
    }
    if (!response.empty()) {
        handle_mqtt_response(response);
    }
    std::string ota_command;
    {
        const std::lock_guard<std::mutex> lock(g_ota_request_mutex);
        if (!g_ota_requests.empty()) { ota_command = std::move(g_ota_requests.front()); g_ota_requests.pop_front(); }
    }
    if (!ota_command.empty()) {
        if (g_restart_requested.load()) {
            auto pending = mqtt_protocol::parse_object(ota_command);
            publish_cmd_ack(json_string(pending.get(), "reqId"), false, "BUSY", "reboot already scheduled");
        } else deskbuddy_ota_receive(ota_command.data(), ota_command.size());
    }
    std::string req_id;
    const std::string command = g_command_inbox.take(&req_id);
    if (!command.empty()) {
        execute_mqtt_command(req_id, command);
    }
}

// MQTT 任务只维护连接标记、拼接消息和接单；所有业务状态变更交给主循环 worker。
void mqtt_event_handler(void *, esp_event_base_t, int32_t event_id, void *event_data)
{
    auto *event = static_cast<esp_mqtt_event_handle_t>(event_data);
    if (event == nullptr) {
        return;
    }
    switch (static_cast<esp_mqtt_event_id_t>(event_id)) {
    case MQTT_EVENT_CONNECTED:
        if (!network_manager_mqtt_connected()) {
            g_mqtt_connected.store(false);
            ESP_LOGW(kTag, "mqtt connection ignored: stale or no station IP");
            break;
        }
        ESP_LOGI(kTag, "mqtt connected");
        {
            const int cmd_id = esp_mqtt_client_subscribe(g_mqtt.client, g_mqtt.topic_cmd.c_str(), 1);
            const int resp_id = esp_mqtt_client_subscribe(g_mqtt.client, g_mqtt.topic_resp.c_str(), 1);
            network_manager_mqtt_subscriptions_requested(cmd_id, resp_id);
            ESP_LOGI(kTag, "mqtt subscriptions requested: cmd_id=%d resp_id=%d", cmd_id, resp_id);
            if (cmd_id <= 0 || resp_id <= 0) ESP_LOGW(kTag, "mqtt subscription request failed");
        }
        break;
    case MQTT_EVENT_DISCONNECTED:
        network_manager_mqtt_disconnected();
        g_mqtt_connected.store(false);
        g_mqtt_receiver.reset();
        ++g_mqtt_connection_revision;
        ESP_LOGW(kTag, "mqtt disconnected");
        break;
    case MQTT_EVENT_SUBSCRIBED: {
        // Each request contains one QoS1 topic: accept one granted QoS0/1 byte only.
        const int grant = event->data && event->data_len == 1
            ? static_cast<unsigned char>(event->data[0]) : -1;
        ESP_LOGI(kTag, "mqtt SUBACK received: msg_id=%d granted_qos=%d", event->msg_id, grant);
        if (network_manager_mqtt_subscribed(event->msg_id, grant)) {
            ++g_mqtt_connection_revision;
            ESP_LOGI(kTag, "mqtt session ready: command and response subscriptions granted");
        }
        break;
    }
    case MQTT_EVENT_PUBLISHED:
        network_manager_mqtt_received();
        deskbuddy_ota_on_published(event->msg_id);
        ESP_LOGI(kTag, "mqtt transport PUBACK: msg_id=%d", event->msg_id);
        break;
    case MQTT_EVENT_DATA: {
        network_manager_mqtt_received();
        // Do not discard QoS1/retained commands delivered before the second SUBACK.
        // Admission is bounded; execution waits for complete session readiness.
        if (!network_manager_mqtt_transport_connected()) { g_mqtt_receiver.reset(); break; }
        if (event->topic_len < 0 || event->data_len < 0 || event->current_data_offset < 0 || event->total_data_len < 0) {
            g_mqtt_receiver.reset();
            ESP_LOGW(kTag, "mqtt data rejected: invalid fragment lengths");
            break;
        }
        const auto state = g_mqtt_receiver.append(event->topic, event->topic_len, event->data,
                                                  event->data_len, event->current_data_offset, event->total_data_len);
        if (state == mqtt_protocol::ReceiveState::Rejected) {
            ESP_LOGW(kTag, "mqtt data rejected: discontinuous or oversized payload (limit=%u)",
                     static_cast<unsigned>(mqtt_protocol::kMaxMessageBytes));
        } else if (state == mqtt_protocol::ReceiveState::Complete) {
            if (g_mqtt_receiver.topic() == g_mqtt.topic_cmd) {
                handle_mqtt_command(g_mqtt_receiver.message());
            } else if (g_mqtt_receiver.topic() == g_mqtt.topic_resp) {
                queue_mqtt_response(g_mqtt_receiver.message());
            }
            g_mqtt_receiver.reset();
        }
        break;
    }
    case MQTT_EVENT_ERROR:
        network_manager_mqtt_error(event->error_handle);
        break;
    default:
        break;
    }
}

// 使用 NVS 一机一码通过 TLS 连接网关并校验证书链及主机名，失败时不降级明文。
void start_mqtt()
{
    if (!mqtt_config_ready(g_config)) {
        ESP_LOGW(kTag, "mqtt disabled: invalid TLS endpoint or missing device identity/secret");
        return;
    }
    if (g_mqtt.client != nullptr) {
        ESP_LOGI(kTag, "mqtt client already started");
        return;
    }

    build_mqtt_topics();
    g_mqtt.broker_uri = mqtt_protocol::tls_broker_uri(g_factory_mqtt.host, g_factory_mqtt.port);

    esp_mqtt_client_config_t mqtt_cfg = {};
    mqtt_cfg.broker.address.uri = g_mqtt.broker_uri.c_str();
    mqtt_cfg.broker.verification.crt_bundle_attach = esp_crt_bundle_attach;
    mqtt_cfg.broker.verification.skip_cert_common_name_check = false;
    mqtt_cfg.credentials.client_id = g_factory_mqtt.device_id.c_str();
    mqtt_cfg.credentials.username = g_factory_mqtt.device_id.c_str();
    mqtt_cfg.credentials.authentication.password = g_factory_mqtt.secret.c_str();
    mqtt_cfg.network.disable_auto_reconnect = true;
    mqtt_cfg.session.keepalive = 120; // Preserve the baseline; do not hide missing PINGRESP by extending it.

    g_mqtt.client = esp_mqtt_client_init(&mqtt_cfg);
    if (g_mqtt.client == nullptr) {
        ESP_LOGE(kTag, "failed to init mqtt client");
        return;
    }

    ESP_ERROR_CHECK(esp_mqtt_client_register_event(g_mqtt.client, MQTT_EVENT_ANY, mqtt_event_handler, nullptr));
    network_manager_attach_mqtt(g_mqtt.client);
    ESP_ERROR_CHECK(esp_mqtt_client_start(g_mqtt.client));
    ESP_LOGI(
        kTag,
        "mqtt starting: broker=%s deviceId=%s source=%s",
        g_mqtt.broker_uri.c_str(),
        g_factory_mqtt.device_id.c_str(),
        g_factory_mqtt.loaded_from_factory_nvs ? "factory_nvs" : "firmware_default");
}

void log_visible_wifi_networks()
{
    if (!network_manager_pause()) {
        ESP_LOGE(kTag, "diagnostic scan cancelled: network worker did not pause");
        return;
    }
    ESP_LOGI(kTag, "starting wifi scan for diagnostics");

    const esp_err_t disconnect_err = esp_wifi_disconnect();
    if (disconnect_err != ESP_OK && disconnect_err != ESP_ERR_WIFI_NOT_CONNECT) {
        ESP_LOGW(kTag, "wifi disconnect before scan failed: %s", esp_err_to_name(disconnect_err));
    }

    wifi_scan_config_t scan_config = {};
    scan_config.show_hidden = true;

    const esp_err_t scan_err = esp_wifi_scan_start(&scan_config, true);
    if (scan_err != ESP_OK) {
        ESP_LOGW(kTag, "wifi scan start failed: %s", esp_err_to_name(scan_err));
        return;
    }

    uint16_t ap_count = 0;
    if (esp_wifi_scan_get_ap_num(&ap_count) != ESP_OK) {
        ESP_LOGW(kTag, "wifi scan get ap count failed");
        return;
    }

    if (ap_count == 0) {
        ESP_LOGW(kTag, "wifi scan found no access points");
        return;
    }

    std::vector<wifi_ap_record_t> records(ap_count);
    uint16_t fetched = ap_count;
    const esp_err_t records_err = esp_wifi_scan_get_ap_records(&fetched, records.data());
    if (records_err != ESP_OK) {
        ESP_LOGW(kTag, "wifi scan get records failed: %s", esp_err_to_name(records_err));
        return;
    }

    ESP_LOGI(kTag, "wifi scan found %u access points", static_cast<unsigned>(fetched));
    for (uint16_t i = 0; i < fetched; ++i) {
        const auto &record = records[i];
        size_t ssid_len = 0;
        while (ssid_len < sizeof(record.ssid) && record.ssid[ssid_len] != 0) {
            ++ssid_len;
        }

        const std::string ssid_text(reinterpret_cast<const char *>(record.ssid), ssid_len);
        const std::string ssid_hex = bytes_to_hex(record.ssid, ssid_len);
        ESP_LOGI(
            kTag,
            "scan[%u]: ssid='%s' bytes=%u hex=[%s] rssi=%d auth=%d",
            static_cast<unsigned>(i),
            ssid_text.c_str(),
            static_cast<unsigned>(ssid_len),
            ssid_hex.c_str(),
            static_cast<int>(record.rssi),
            static_cast<int>(record.authmode));
    }
}

// 正常联网与配网试连使用相同的 STA 参数；满长 SSID 和十六进制 PSK 无需结尾零。
static bool make_station_config(const DeviceConfig &config, wifi_config_t &wifi_config)
{
    if (!copy_wifi_ssid_bytes(wifi_config.sta.ssid, sizeof(wifi_config.sta.ssid), config.ssid) ||
        config.pass.size() > sizeof(wifi_config.sta.password)) {
        return false;
    }
    std::memcpy(wifi_config.sta.password, config.pass.data(), config.pass.size());
    wifi_config.sta.pmf_cfg.capable = true;
    return true;
}

StationConnectResult connect_station(const DeviceConfig &config)
{
    ESP_LOGI(
        kTag,
        "connecting to sta ssid='%s' (bytes=%u)",
        config.ssid.c_str(),
        static_cast<unsigned>(config.ssid.size()));
    if (!network_manager_pause()) {
        ESP_LOGE(kTag, "station setup cancelled: network worker did not pause");
        return StationConnectResult::Failed;
    }
    g_ui.in_config_mode = false;
    g_wifi_connected.store(false);
    if (g_wifi_event_group != nullptr) {
        xEventGroupClearBits(g_wifi_event_group, kWifiConnectedBit | kWifiDisconnectedBit);
    }

    stop_wifi_safely();
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));

    wifi_config_t wifi_config = {};
    if (!make_station_config(config, wifi_config)) {
        ESP_LOGE(kTag, "cannot connect: Wi-Fi credentials exceed ESP32 limits");
        return StationConnectResult::Failed;
    }

    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());
    // 对照选项仅覆盖 STA 发射功率；设置失败保留联网能力并明确记录。
    const esp_err_t power_result = apply_station_tx_power();
    if (power_result != ESP_OK) ESP_LOGE(kTag, "station TX power option failed: %s", esp_err_to_name(power_result));
    network_manager_resume();

    EventBits_t bits = xEventGroupWaitBits(
        g_wifi_event_group,
        kWifiConnectedBit,
        pdFALSE,
        pdFALSE,
        pdMS_TO_TICKS(kWifiConnectTimeoutMs));

    if ((bits & kWifiConnectedBit) != 0) {
        ESP_LOGI(kTag, "connected to wifi ssid=%s", config.ssid.c_str());
        return StationConnectResult::Connected;
    }

    log_visible_wifi_networks();
    publish_wifi_connect_failed_event(config.ssid, g_mqtt.last_wifi_disconnect_reason, g_mqtt.wifi_retry_count);
    ESP_LOGW(kTag, "wifi initial wait timed out; continuing background station recovery");
    // 扫描会暂停恢复任务；有保存配置时必须交还控制，不能自动进入配网模式。
    network_manager_resume();
    return StationConnectResult::Recovering;
}

// 按 128×64 单色面板显示两步配网引导；保持完整名称与口令，避免底部中文溢出屏幕。
void draw_config_screen()
{
    ESP_LOGI(kTag, "drawing config screen");
    g_display.clear_display();
    for (int radius : {4, 8, 12}) {
        for (int dx = -radius; dx <= radius; ++dx) {
            if (std::abs(dx) * 4 > radius * 3) continue;
            const int dy = static_cast<int>(std::round(std::sqrt(radius * radius - dx * dx)));
            g_display.draw_pixel(static_cast<int16_t>(31 + dx), static_cast<int16_t>(13 - dy), 1);
        }
    }
    g_display.fill_circle(31, 14, 1, 1);
    draw_tiny_text(48, 0, "1 连热点", 1, 1);
    draw_tiny_text(static_cast<int16_t>((kScreenWidth - tiny_text_width(kConfigApSsid)) / 2), 16, kConfigApSsid, 1, 1);
    const std::string password = std::string("密码:") + kConfigApPass;
    draw_tiny_text(static_cast<int16_t>((kScreenWidth - tiny_text_width(password)) / 2), 24, password, 1, 1);
    g_display.fill_round_rect(20, 37, 88, 12, 3, 1);
    const std::string address = "192.168.4.1";
    draw_tiny_text(static_cast<int16_t>((kScreenWidth - tiny_text_width(address)) / 2), 39, address, 0, 1);
    const std::string hint = "2 浏览器访问地址";
    draw_tiny_text(static_cast<int16_t>((kScreenWidth - tiny_text_width(hint)) / 2), 51, hint, 1, 1);
    g_display.display();
}

// 返回固件内置的离线配网页，不注入密码或设备身份，也不依赖外部字体和脚本。
esp_err_t handle_config_root(httpd_req_t *req)
{
    ESP_LOGI(kTag, "http GET /");
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, _binary_wifi_setup_html_start,
        static_cast<ssize_t>(_binary_wifi_setup_html_end - _binary_wifi_setup_html_start));
}

// 返回本地配网错误说明，状态码使手机页面保留表单并支持修改后重试。
static esp_err_t config_error(httpd_req_t *req, const char *status, const char *message)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    return httpd_resp_sendstr(req, message);
}

// 在 AP+STA 模式扫描 2.4 GHz 网络，保留手机热点连接；结果按信号排序并去重。
esp_err_t handle_config_scan(httpd_req_t *req)
{
    if (!g_ui.in_config_mode) return config_error(req, "403 Forbidden", "请先进入配网模式。");
    wifi_scan_config_t scan = {};
    scan.scan_time.active.min = 60;
    scan.scan_time.active.max = 120;
    if (esp_wifi_scan_start(&scan, true) != ESP_OK) {
        esp_wifi_clear_ap_list();
        return config_error(req, "503 Service Unavailable", "扫描暂不可用，请重试或手动输入网络名称。");
    }
    uint16_t count = 32;
    std::vector<wifi_ap_record_t> records(count);
    if (esp_wifi_scan_get_ap_records(&count, records.data()) != ESP_OK) {
        esp_wifi_clear_ap_list();
        return config_error(req, "503 Service Unavailable", "无法读取扫描结果，请重试。");
    }
    records.resize(count);
    std::sort(records.begin(), records.end(), [](const auto &left, const auto &right) { return left.rssi > right.rssi; });
    mqtt_protocol::Json result(cJSON_CreateArray(), cJSON_Delete);
    if (!result) return config_error(req, "500 Internal Server Error", "设备内存不足，请稍后重试。");
    std::vector<std::string> seen;
    for (const auto &record : records) {
        size_t size = 0;
        while (size < sizeof(record.ssid) && record.ssid[size] != 0) ++size;
        const std::string ssid(reinterpret_cast<const char *>(record.ssid), size);
        if (ssid.empty() || ssid == kConfigApSsid || std::find(seen.begin(), seen.end(), ssid) != seen.end()) continue;
        mqtt_protocol::Json network(cJSON_CreateObject(), cJSON_Delete);
        if (!network || !cJSON_AddStringToObject(network.get(), "ssid", ssid.c_str()) ||
            !cJSON_AddNumberToObject(network.get(), "rssi", record.rssi) ||
            !cJSON_AddNumberToObject(network.get(), "signalLevel", wifi_signal_level(record.rssi)) ||
            !cJSON_AddBoolToObject(network.get(), "secured", record.authmode != WIFI_AUTH_OPEN) ||
            !cJSON_AddItemToArray(result.get(), network.get())) {
            return config_error(req, "500 Internal Server Error", "设备内存不足，请稍后重试。");
        }
        network.release();
        seen.push_back(ssid);
    }
    char *json = cJSON_PrintUnformatted(result.get());
    if (!json) return config_error(req, "500 Internal Server Error", "无法生成扫描结果。");
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t sent = httpd_resp_sendstr(req, json);
    cJSON_free(json);
    return sent;
}

// HTTP 服务串行处理扫描和试连；热点继续运行，STA 凭据只进入 SDK 的 RAM 配置。
static esp_err_t try_config_wifi(const DeviceConfig &candidate)
{
    wifi_config_t station{};
    if (!make_station_config(candidate, station)) return ESP_ERR_INVALID_ARG;
    esp_err_t result = esp_wifi_set_mode(WIFI_MODE_APSTA);
    if (result == ESP_OK) result = esp_wifi_set_config(WIFI_IF_STA, &station);
    if (result != ESP_OK) return result;

    constexpr EventBits_t trial_bits = kConfigTrialIpBit | kConfigTrialFailedBit;
    xEventGroupClearBits(g_wifi_event_group, trial_bits);
    s_config_trial_active.store(true);
    result = esp_wifi_connect();
    if (result == ESP_OK) {
        const EventBits_t bits = xEventGroupWaitBits(g_wifi_event_group, trial_bits, pdFALSE, pdFALSE,
            pdMS_TO_TICKS(kWifiConnectTimeoutMs));
        if ((bits & trial_bits) != kConfigTrialIpBit) result = ESP_ERR_WIFI_NOT_CONNECT;
    }
    s_config_trial_active.store(false);

    // 结束本次 STA 和 DHCP，保留 AP。等旧 STA 的停止事件处理后再恢复扫描能力，
    // 防止一次超时试连的迟到事件被下一次提交当作结果。
    xEventGroupClearBits(g_wifi_event_group, kConfigTrialStaStoppedBit);
    esp_err_t cleanup = esp_wifi_set_mode(WIFI_MODE_AP);
    if (cleanup == ESP_OK) {
        const EventBits_t bits = xEventGroupWaitBits(g_wifi_event_group, kConfigTrialStaStoppedBit,
            pdFALSE, pdFALSE, pdMS_TO_TICKS(1500));
        cleanup = esp_wifi_set_mode(WIFI_MODE_APSTA);
        if (cleanup == ESP_OK && !(bits & kConfigTrialStaStoppedBit)) cleanup = ESP_ERR_TIMEOUT;
    }
    if (cleanup != ESP_OK) {
        ESP_LOGE(kTag, "Wi-Fi setup trial cleanup failed: %s", esp_err_to_name(cleanup));
        return cleanup;
    }
    return result;
}

// 只在试连获取 IP 后写入凭据；任何失败都返回配网页可重试的状态。
esp_err_t handle_config_save(httpd_req_t *req)
{
    if (!g_ui.in_config_mode) return config_error(req, "403 Forbidden", "请先进入配网模式。");
    if (deskbuddy_ota_busy() || g_restart_requested.load()) {
        return config_error(req, "409 Conflict", "设备正忙或即将重启，请稍后再试。");
    }

    ESP_LOGI(kTag, "http POST /save content_len=%d", req->content_len);
    if (req->content_len <= 0 || req->content_len > 1024) {
        return config_error(req, "400 Bad Request", "配网内容为空或过长。");
    }
    std::string body;
    body.resize(static_cast<size_t>(req->content_len));

    int total_received = 0;
    int timeouts = 0;
    while (total_received < req->content_len) {
        const int received = httpd_req_recv(req, body.data() + total_received, req->content_len - total_received);
        if (received <= 0) {
            if (received == HTTPD_SOCK_ERR_TIMEOUT) {
                if (++timeouts < 3) continue;
                return config_error(req, "408 Request Timeout", "接收超时，请重新提交。");
            }
            return ESP_FAIL;
        }
        total_received += received;
    }

    const auto pairs = parse_form_urlencoded(body);
    int ssid_fields = 0, password_fields = 0;
    for (const auto &pair : pairs) {
        if (pair.first == "ssid") ++ssid_fields;
        else if (pair.first == "pass") ++password_fields;
        else return config_error(req, "400 Bad Request", "配网页只接受 Wi-Fi 名称和密码。");
    }
    if (ssid_fields != 1 || password_fields != 1) return config_error(req, "400 Bad Request", "Wi-Fi 字段缺失或重复。");
    DeviceConfig candidate;
    std::string error;
    if (!set_wifi_credentials(&candidate, get_form_value(pairs, "ssid"), get_form_value(pairs, "pass"), &error))
        return config_error(req, "400 Bad Request", error.c_str());

    const esp_err_t trial = try_config_wifi(candidate);
    if (trial == ESP_ERR_WIFI_NOT_CONNECT)
        return config_error(req, "422 Unprocessable Content", "未能连接 Wi-Fi，请检查密码、信号和路由器设置后重试。");
    if (trial != ESP_OK) {
        ESP_LOGW(kTag, "Wi-Fi setup trial failed: %s", esp_err_to_name(trial));
        return config_error(req, "503 Service Unavailable", "暂时无法试连 Wi-Fi，请稍后重试。");
    }

    const esp_err_t save_err = save_wifi_credentials(candidate);
    if (save_err != ESP_OK) {
        ESP_LOGE(kTag, "Wi-Fi setup save failed: %s", esp_err_to_name(save_err));
        return config_error(req, "500 Internal Server Error", "Wi-Fi 连接成功，但保存失败，请稍后重试。");
    }
    ESP_LOGI(kTag, "Wi-Fi setup verified and saved; restarting");
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    const esp_err_t send_err = httpd_resp_sendstr(
        req,
        "<!doctype html><html lang='zh-CN'><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<body style='font:16px/1.5 system-ui;padding:24px'><h1>Wi-Fi 已连接并保存</h1><p>设备即将重启，你可以关闭此页面。</p></body></html>");
    schedule_restart();
    return send_err;
}

// HTTP 监听器接受 IPv4 和映射到 IPv6 的 IPv4 地址，配网页只服务热点地址。
static esp_err_t allow_config_ap_session(httpd_handle_t, int socket_fd)
{
    sockaddr_storage local{};
    socklen_t size = sizeof(local);
    esp_netif_ip_info_t ap{};
    if (!g_ap_netif || esp_netif_get_ip_info(g_ap_netif, &ap) != ESP_OK ||
        getsockname(socket_fd, reinterpret_cast<sockaddr *>(&local), &size) != 0) {
        return ESP_FAIL;
    }
    if (local.ss_family == AF_INET) {
        const auto &address = reinterpret_cast<const sockaddr_in &>(local);
        return address.sin_addr.s_addr == ap.ip.addr ? ESP_OK : ESP_FAIL;
    }
#if CONFIG_LWIP_IPV6
    if (local.ss_family == AF_INET6) {
        const auto &address = reinterpret_cast<const sockaddr_in6 &>(local).sin6_addr;
        if (IN6_IS_ADDR_V4MAPPED(&address) &&
            std::memcmp(address.s6_addr + 12, &ap.ip.addr, sizeof(ap.ip.addr)) == 0) {
            return ESP_OK;
        }
    }
#endif
    return ESP_FAIL;
}

// 注册离线配网、附近网络扫描与凭据保存入口；服务器仅随配网模式启动。
void start_http_server()
{
    if (g_http_server != nullptr) {
        ESP_LOGI(kTag, "http server already started");
        return;
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.max_uri_handlers = 8;
    config.open_fn = allow_config_ap_session;
    ESP_ERROR_CHECK(httpd_start(&g_http_server, &config));

    httpd_uri_t root = {};
    root.uri = "/";
    root.method = HTTP_GET;
    root.handler = handle_config_root;
    ESP_ERROR_CHECK(httpd_register_uri_handler(g_http_server, &root));

    httpd_uri_t scan = {};
    scan.uri = "/scan";
    scan.method = HTTP_GET;
    scan.handler = handle_config_scan;
    ESP_ERROR_CHECK(httpd_register_uri_handler(g_http_server, &scan));

    httpd_uri_t save = {};
    save.uri = "/save";
    save.method = HTTP_POST;
    save.handler = handle_config_save;
    ESP_ERROR_CHECK(httpd_register_uri_handler(g_http_server, &save));
    ESP_LOGI(kTag, "http config server started");
}

// 启动手机连接的热点和用于扫描的 STA，显示小屏引导，不自动连接旧网络。
void start_config_portal(const char *reason)
{
    if (!network_manager_pause()) {
        ESP_LOGE(kTag, "config portal cancelled: network worker did not pause");
        return;
    }
    ESP_LOGW(kTag, "entering config portal mode");
    publish_config_portal_entered_event(reason);
    g_ui.in_config_mode = true;
    g_wifi_connected.store(false);
    stop_mqtt();
    stop_wifi_safely();

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    wifi_config_t ap_config = {};
    copy_to_buffer(reinterpret_cast<char *>(ap_config.ap.ssid), sizeof(ap_config.ap.ssid), kConfigApSsid);
    copy_to_buffer(reinterpret_cast<char *>(ap_config.ap.password), sizeof(ap_config.ap.password), kConfigApPass);
    ap_config.ap.ssid_len = sizeof(kConfigApSsid) - 1;
    ap_config.ap.channel = 1;
    ap_config.ap.max_connection = 4;
    ap_config.ap.authmode = WIFI_AUTH_WPA_WPA2_PSK;
    ap_config.ap.pmf_cfg.required = false;
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    esp_netif_ip_info_t ip_info = {};
    if (g_ap_netif != nullptr && esp_netif_get_ip_info(g_ap_netif, &ip_info) == ESP_OK) {
        ESP_LOGI(kTag, "config ap started: ssid='%s' ip=" IPSTR, kConfigApSsid, IP2STR(&ip_info.ip));
    } else {
        ESP_LOGI(kTag, "config ap started: ssid='%s'", kConfigApSsid);
    }

    start_http_server();
    draw_config_screen();
    ESP_LOGI(kTag, "CONFIG_PORTAL_READY: DeskBuddy-Setup http://192.168.4.1");
}

std::string json_string(cJSON *obj, const char *name)
{
    cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, name);
    if (!cJSON_IsString(item) || item->valuestring == nullptr) {
        return {};
    }
    return item->valuestring;
}

double json_number(cJSON *obj, const char *name, double fallback = 0.0)
{
    cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, name);
    if (!cJSON_IsNumber(item)) {
        return fallback;
    }
    return item->valuedouble;
}

bool local_time_ready(struct tm *out_time)
{
    std::time_t now = 0;
    std::time(&now);
    if (now < 1700000000) {
        return false;
    }
    localtime_r(&now, out_time);
    return true;
}

// 应用显式时区或北京时间默认规则，供本地时钟和终端下发的位置配置共同使用。
void apply_timezone()
{
    const std::string tz = resolve_posix_timezone(g_config.tz);
    setenv("TZ", tz.c_str(), 1);
    tzset();
    ESP_LOGI(kTag, "timezone applied: source='%s' posix='%s'", g_config.tz.c_str(), tz.c_str());
}

bool sync_time()
{
    ESP_LOGI(kTag, "starting SNTP sync using %s", kNtpServer);
    esp_sntp_stop();
    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, const_cast<char *>(kNtpServer));
    esp_sntp_init();

    for (int attempt = 0; attempt < 20; ++attempt) {
        struct tm time_info = {};
        if (local_time_ready(&time_info)) {
            ESP_LOGI(kTag, "time sync completed on attempt %d", attempt + 1);
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    ESP_LOGW(kTag, "time sync timed out");
    return false;
}

// 天气可更新固定表情，但不能覆盖用户选择的随心模式。
void update_mood_based_on_weather()
{
    if (g_eyes.mood.selected() == MOOD_RANDOM) return;
    int mood = MOOD_NORMAL;
    if (g_weather.weather_main == "Clear") {
        mood = MOOD_HAPPY;
    } else if (g_weather.weather_main == "Rain" || g_weather.weather_main == "Drizzle") {
        mood = MOOD_SAD;
    } else if (g_weather.weather_main == "Thunderstorm") {
        mood = MOOD_SURPRISED;
    } else if (g_weather.temperature > 25.0F) {
        mood = MOOD_EXCITED;
    } else if (g_weather.temperature < 5.0F) {
        mood = MOOD_SLEEPY;
    }
    set_current_mood(mood);
}

std::string build_weather_req_id()
{
    char buffer[80] = {};
    std::snprintf(
        buffer,
        sizeof(buffer),
        "weather-%llu-%08lx",
        static_cast<unsigned long long>(current_timestamp_ms()),
        static_cast<unsigned long>(esp_random()));
    return buffer;
}

int weather_response_status_code(const std::string &code)
{
    if (code == "DONE") {
        return 200;
    }
    if (code == "BAD_PAYLOAD") {
        return 400;
    }
    if (code == "UNSUPPORTED_TYPE") {
        return 422;
    }
    if (code == "TIMEOUT") {
        return 408;
    }
    if (code == "RATE_LIMITED") {
        return 429;
    }
    if (code == "UPSTREAM_ERROR") {
        return 502;
    }
    if (code == "INTERNAL_ERROR") {
        return 500;
    }
    return -60;
}

bool parse_forecast_label(const std::string &date, std::string *label)
{
    if (label == nullptr) {
        return false;
    }

    int year = 0;
    int month = 0;
    int day = 0;
    if (std::sscanf(date.c_str(), "%d-%d-%d", &year, &month, &day) != 3) {
        return false;
    }

    struct tm forecast_tm = {};
    forecast_tm.tm_year = year - 1900;
    forecast_tm.tm_mon = month - 1;
    forecast_tm.tm_mday = day;
    forecast_tm.tm_isdst = -1;
    if (mktime(&forecast_tm) == static_cast<std::time_t>(-1)) {
        return false;
    }

    static const std::array<const char *, 7> kZhWeekdays = {"周日", "周一", "周二", "周三", "周四", "周五", "周六"};
    const int weekday = (forecast_tm.tm_wday >= 0 && forecast_tm.tm_wday < 7) ? forecast_tm.tm_wday : 0;
    *label = kZhWeekdays[weekday];
    return true;
}

void mark_weather_refresh_failed(const char *stage, int status_code, const char *status_line)
{
    clear_pending_weather_request();
    g_weather.stale = g_weather.has_current || g_weather.has_forecast;
    if (status_line != nullptr) {
        g_weather.status_line = status_line;
    }
    publish_weather_refresh_failed_event(stage, status_code);
    publish_telemetry_if_connected();
}

bool parse_weather_response_payload(cJSON *payload_obj, WeatherData *next_weather)
{
    if (!thing_model::valid_weather(payload_obj) || next_weather == nullptr) {
        ESP_LOGW(
            kTag,
            "weather payload parse failed: payloadIsObject=%s nextWeather=%s",
            cJSON_IsObject(payload_obj) ? "true" : "false",
            next_weather != nullptr ? "true" : "false");
        return false;
    }

    cJSON *city_item = cJSON_GetObjectItemCaseSensitive(payload_obj, "city");
    cJSON *timezone_item = cJSON_GetObjectItemCaseSensitive(payload_obj, "timezone");
    cJSON *weather_main_item = cJSON_GetObjectItemCaseSensitive(payload_obj, "weatherMain");
    cJSON *weather_desc_item = cJSON_GetObjectItemCaseSensitive(payload_obj, "weatherDesc");
    cJSON *temperature_item = cJSON_GetObjectItemCaseSensitive(payload_obj, "temperature");
    cJSON *feels_like_item = cJSON_GetObjectItemCaseSensitive(payload_obj, "feelsLike");
    cJSON *humidity_item = cJSON_GetObjectItemCaseSensitive(payload_obj, "humidity");
    cJSON *forecast_obj = cJSON_GetObjectItemCaseSensitive(payload_obj, "weatherForecast");
    cJSON *days = forecast_obj != nullptr ? cJSON_GetObjectItemCaseSensitive(forecast_obj, "days") : nullptr;

    if (!cJSON_IsString(city_item) ||
        !cJSON_IsString(timezone_item) ||
        !cJSON_IsString(weather_main_item) ||
        !cJSON_IsString(weather_desc_item) ||
        !cJSON_IsNumber(temperature_item) ||
        !cJSON_IsNumber(feels_like_item) ||
        !cJSON_IsNumber(humidity_item) ||
        !cJSON_IsArray(days)) {
        ESP_LOGW(
            kTag,
            "weather payload fields invalid: city=%s timezone=%s weatherMain=%s weatherDesc=%s temperature=%s feelsLike=%s humidity=%s days=%s",
            cJSON_IsString(city_item) ? "ok" : "bad",
            cJSON_IsString(timezone_item) ? "ok" : "bad",
            cJSON_IsString(weather_main_item) ? "ok" : "bad",
            cJSON_IsString(weather_desc_item) ? "ok" : "bad",
            cJSON_IsNumber(temperature_item) ? "ok" : "bad",
            cJSON_IsNumber(feels_like_item) ? "ok" : "bad",
            cJSON_IsNumber(humidity_item) ? "ok" : "bad",
            cJSON_IsArray(days) ? "ok" : "bad");
        return false;
    }

    std::array<ForecastDay, 3> next_forecast = {};
    const int day_count = cJSON_GetArraySize(days);
    const int consume_count = std::min(day_count, static_cast<int>(next_forecast.size()));

    for (int i = 0; i < consume_count; ++i) {
        cJSON *entry = cJSON_GetArrayItem(days, i);
        if (!cJSON_IsObject(entry)) {
            ESP_LOGW(kTag, "weather forecast entry invalid: index=%d isObject=%s", i, cJSON_IsObject(entry) ? "true" : "false");
            return false;
        }

        cJSON *date_item = cJSON_GetObjectItemCaseSensitive(entry, "date");
        cJSON *entry_main_item = cJSON_GetObjectItemCaseSensitive(entry, "weatherMain");
        cJSON *entry_desc_item = cJSON_GetObjectItemCaseSensitive(entry, "weatherDesc");
        cJSON *temp_min_item = cJSON_GetObjectItemCaseSensitive(entry, "tempMin");
        cJSON *temp_max_item = cJSON_GetObjectItemCaseSensitive(entry, "tempMax");
        cJSON *entry_humidity_item = cJSON_GetObjectItemCaseSensitive(entry, "humidity");

        if (!cJSON_IsString(date_item) ||
            !cJSON_IsString(entry_main_item) ||
            !cJSON_IsString(entry_desc_item) ||
            !cJSON_IsNumber(temp_min_item) ||
            !cJSON_IsNumber(temp_max_item) ||
            !cJSON_IsNumber(entry_humidity_item)) {
            ESP_LOGW(
                kTag,
                "weather forecast fields invalid: index=%d date=%s weatherMain=%s weatherDesc=%s tempMin=%s tempMax=%s humidity=%s",
                i,
                cJSON_IsString(date_item) ? "ok" : "bad",
                cJSON_IsString(entry_main_item) ? "ok" : "bad",
                cJSON_IsString(entry_desc_item) ? "ok" : "bad",
                cJSON_IsNumber(temp_min_item) ? "ok" : "bad",
                cJSON_IsNumber(temp_max_item) ? "ok" : "bad",
                cJSON_IsNumber(entry_humidity_item) ? "ok" : "bad");
            return false;
        }

        ForecastDay forecast = {};
        forecast.date = date_item->valuestring;
        forecast.weather_main = entry_main_item->valuestring;
        forecast.weather_desc = to_display_text(entry_desc_item->valuestring);
        forecast.temp_min = static_cast<float>(temp_min_item->valuedouble);
        forecast.temp_max = static_cast<float>(temp_max_item->valuedouble);
        forecast.humidity = static_cast<int>(std::lround(entry_humidity_item->valuedouble));
        if (!parse_forecast_label(forecast.date, &forecast.day_name)) {
            ESP_LOGW(kTag, "weather forecast date invalid: index=%d date='%s'", i, forecast.date.c_str());
            return false;
        }
        forecast.valid = true;
        next_forecast[static_cast<size_t>(i)] = forecast;
        ESP_LOGI(
            kTag,
            "weather forecast parsed: index=%d date='%s' day='%s' main='%s' min=%.1f max=%.1f humidity=%d",
            i,
            forecast.date.c_str(),
            forecast.day_name.c_str(),
            forecast.weather_main.c_str(),
            static_cast<double>(forecast.temp_min),
            static_cast<double>(forecast.temp_max),
            forecast.humidity);
    }

    next_weather->temperature = static_cast<float>(temperature_item->valuedouble);
    next_weather->feels_like = static_cast<float>(feels_like_item->valuedouble);
    next_weather->humidity = static_cast<int>(std::lround(humidity_item->valuedouble));
    next_weather->weather_main = weather_main_item->valuestring;
    next_weather->weather_desc = to_display_text(weather_desc_item->valuestring);
    next_weather->forecast = next_forecast;
    next_weather->has_current = true;
    next_weather->has_forecast = consume_count > 0;
    next_weather->stale = false;
    next_weather->status_line = "OK";
    return true;
}

// 在业务 worker 中按 reqId 匹配天气响应；平台 ts 可为字符串，设备无需转换它参与匹配。
void handle_mqtt_response(const std::string &payload)
{
    ESP_LOGI(kTag, "weather resp received: bytes=%u", static_cast<unsigned>(payload.size()));
    auto response = mqtt_protocol::parse_object(payload);
    cJSON *root = response.get();
    if (root == nullptr) {
        ESP_LOGW(kTag, "mqtt resp ignored: invalid json");
        return;
    }

    cJSON *schema_item = cJSON_GetObjectItemCaseSensitive(root, "schemaVersion");
    const bool schema_valid = cJSON_IsNumber(schema_item) && schema_item->valuedouble == 1;
    const int schema_version = schema_valid ? 1 : -1;
    const std::string type = json_string(root, "type");
    const std::string req_id = json_string(root, "reqId");
    if (schema_version != 1 || !mqtt_protocol::valid_envelope(root) || type != "getWeather" || req_id.empty()) {
        ESP_LOGI(kTag, "mqtt resp ignored: schema=%d type='%s' reqId='%s'", schema_version, type.c_str(), req_id.c_str());
        return;
    }

    if (!g_mqtt.weather_req_pending || req_id != g_mqtt.weather_req_id) {
        ESP_LOGI(kTag, "mqtt resp ignored: pending=%s expectedReqId='%s' actualReqId='%s'",
            g_mqtt.weather_req_pending ? "true" : "false",
            g_mqtt.weather_req_id.c_str(),
            req_id.c_str());
        return;
    }

    cJSON *ok_item = cJSON_GetObjectItemCaseSensitive(root, "ok");
    cJSON *code_item = cJSON_GetObjectItemCaseSensitive(root, "code");
    cJSON *payload_obj = cJSON_GetObjectItemCaseSensitive(root, "payload");
    if (!cJSON_IsBool(ok_item) || !cJSON_IsString(code_item)) {
        ESP_LOGW(
            kTag,
            "weather resp missing top-level fields: ok=%s code=%s payloadIsObject=%s",
            cJSON_IsBool(ok_item) ? "ok" : "bad",
            cJSON_IsString(code_item) ? "ok" : "bad",
            cJSON_IsObject(payload_obj) ? "true" : "false");
        mark_weather_refresh_failed("parse", -50, "RESP PARSE");
        return;
    }

    const bool ok = cJSON_IsTrue(ok_item);
    const std::string code = code_item->valuestring != nullptr ? code_item->valuestring : "";
    ESP_LOGI(
        kTag,
        "weather resp matched: reqId=%s ok=%s code=%s pendingForMs=%lu",
        req_id.c_str(),
        ok ? "true" : "false",
        code.c_str(),
        millis() - g_mqtt.weather_req_sent_at);
    if (!ok) {
        mark_weather_refresh_failed("response", weather_response_status_code(code), "RESP FAIL");
        return;
    }

    WeatherData next_weather = g_weather;
    if (!parse_weather_response_payload(payload_obj, &next_weather)) {
        mark_weather_refresh_failed("parse", -51, "RESP PARSE");
        return;
    }

    g_weather = next_weather;
    clear_pending_weather_request();
    update_mood_based_on_weather();
    publish_telemetry_if_connected();
    ESP_LOGI(
        kTag,
        "weather updated from mqtt: temp=%.1f feels=%.1f humidity=%d main='%s' forecast=%s",
        static_cast<double>(g_weather.temperature),
        static_cast<double>(g_weather.feels_like),
        g_weather.humidity,
        g_weather.weather_main.c_str(),
        g_weather.has_forecast ? "true" : "false");
}

void poll_weather_request_timeout()
{
    if (!g_mqtt.weather_req_pending) {
        return;
    }

    const unsigned long now = millis();
    if (now - g_mqtt.weather_req_sent_at < kWeatherRequestTimeoutMs) {
        return;
    }

    ESP_LOGW(
        kTag,
        "weather request timed out: reqId=%s waitedMs=%lu timeoutMs=%lu",
        g_mqtt.weather_req_id.c_str(),
        now - g_mqtt.weather_req_sent_at,
        kWeatherRequestTimeoutMs);
    mark_weather_refresh_failed("timeout", -41, "TIMEOUT");
}

void update_weather()
{
    if (!g_wifi_connected.load()) {
        g_weather.status_line = "NO WIFI";
        ESP_LOGW(
            kTag,
            "weather skipped: wifi disconnected city='%s' lat='%s' lon='%s' tz='%s'",
            g_config.city.c_str(),
            g_config.latitude.c_str(),
            g_config.longitude.c_str(),
            g_config.tz.c_str());
        return;
    }
    if (!g_mqtt_connected.load()) {
        g_weather.status_line = "NO MQTT";
        ESP_LOGW(
            kTag,
            "weather skipped: mqtt disconnected city='%s' lat='%s' lon='%s' tz='%s'",
            g_config.city.c_str(),
            g_config.latitude.c_str(),
            g_config.longitude.c_str(),
            g_config.tz.c_str());
        return;
    }
    if (!weather_location_configured()) {
        g_weather.status_line = "SET WEATHER";
        ESP_LOGW(
            kTag,
            "weather skipped: latitude/longitude/timezone is incomplete city='%s' lat='%s' lon='%s' tz='%s'",
            g_config.city.c_str(),
            g_config.latitude.c_str(),
            g_config.longitude.c_str(),
            g_config.tz.c_str());
        publish_weather_refresh_failed_event("parse", -32);
        return;
    }
    if (g_mqtt.weather_req_pending) {
        ESP_LOGI(
            kTag,
            "weather request already pending: reqId=%s elapsedMs=%lu",
            g_mqtt.weather_req_id.c_str(),
            millis() - g_mqtt.weather_req_sent_at);
        return;
    }

    double lat = 0.0;
    double lon = 0.0;
    if (!resolve_weather_coordinates(&lat, &lon)) {
        ESP_LOGW(
            kTag,
            "weather resolve coordinates failed: city='%s' lat='%s' lon='%s' tz='%s'",
            g_config.city.c_str(),
            g_config.latitude.c_str(),
            g_config.longitude.c_str(),
            g_config.tz.c_str());
        return;
    }

    cJSON *root = cJSON_CreateObject();
    cJSON *payload_obj = cJSON_CreateObject();
    if (root == nullptr || payload_obj == nullptr) {
        if (payload_obj != nullptr) {
            cJSON_Delete(payload_obj);
        }
        if (root != nullptr) {
            cJSON_Delete(root);
        }
        mark_weather_refresh_failed("request", -42, "REQ FAIL");
        return;
    }

    const std::string req_id = build_weather_req_id();
    cJSON_AddNumberToObject(root, "schemaVersion", 1);
    cJSON_AddStringToObject(root, "reqId", req_id.c_str());
    cJSON_AddStringToObject(root, "type", "getWeather");
    cJSON_AddNumberToObject(root, "ts", static_cast<double>(std::time(nullptr)));
    cJSON_AddStringToObject(payload_obj, "city", g_config.city.c_str());
    cJSON_AddNumberToObject(payload_obj, "latitude", lat);
    cJSON_AddNumberToObject(payload_obj, "longitude", lon);
    cJSON_AddStringToObject(payload_obj, "timezone", g_config.tz.c_str());
    cJSON_AddItemToObject(root, "payload", payload_obj);

    char *request_json = cJSON_PrintUnformatted(root);
    if (request_json != nullptr) {
        ESP_LOGI(kTag, "weather req raw payload: %s", request_json);
        cJSON_free(request_json);
    }

    if (!mqtt_publish_json(g_mqtt.topic_req, root, 1)) {
        cJSON_Delete(root);
        mark_weather_refresh_failed("request", -40, "REQ FAIL");
        return;
    }

    cJSON_Delete(root);
    g_mqtt.weather_req_pending = true;
    g_mqtt.weather_req_id = req_id;
    g_mqtt.weather_req_sent_at = millis();
    g_weather.status_line = "WAIT RESP";
    ESP_LOGI(
        kTag,
        "weather request sent: reqId=%s city='%s' lat=%.6f lon=%.6f tz='%s'",
        req_id.c_str(),
        g_config.city.c_str(),
        lat,
        lon,
        g_config.tz.c_str());
}
