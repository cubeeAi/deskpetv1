#include "app/app_types.h"
#include "display/oled_display.h"
#include "services/app_services.h"
#include "services/ota/deskbuddy_ota.h"
#include "services/ota/deskbuddy_ota_platform.h"
#include "ui/ui_runtime.h"

extern "C" {
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
}

// 初始化设备并运行显示与 MQTT 业务 worker；所有云端状态变更与触摸操作在同一任务执行。
extern "C" void app_main(void)
{
    ESP_LOGI(kTag, "app_main start");
    init_nvs();
    init_touch_gpio();
    ESP_ERROR_CHECK(g_display.begin());
    ESP_LOGI(kTag, "oled initialized at address 0x%02X", kOledAddress);
    apply_display_brightness(g_ui.brightness_percent);
    init_wifi_stack();

    const ConfigModeRequest config_request = consume_config_mode_request();
    const bool force_config = config_request != ConfigModeRequest::None || should_force_config_mode();
    load_config();
    apply_timezone();

    g_eyes.left_eye.init(18.0F, 14.0F, 36.0F, 36.0F);
    g_eyes.right_eye.init(74.0F, 14.0F, 36.0F, 36.0F);
    ESP_LOGI(kTag, "eye state initialized");

    deskbuddy_version_init();
    if (!deskbuddy_ota_init()) ESP_LOGE(kTag, "OTA unavailable; storage and image preserved for maintenance");

    bool network_services_started = false;
    if (force_config || g_config.ssid.empty()) {
        ESP_LOGW(kTag, "starting in config mode: force=%s ssid_missing=%s",
            force_config ? "true" : "false",
            g_config.ssid.empty() ? "true" : "false");
        const char *reason = config_request == ConfigModeRequest::TouchHold ? "touch_hold" :
            config_request == ConfigModeRequest::RemoteCommand ? "remote_command" :
            force_config ? "boot_hold" : "missing_wifi_config";
        start_config_portal(reason);
    } else {
        play_boot_animation();
        draw_connecting_screen();

        const StationConnectResult station = connect_station(g_config);
        if (station == StationConnectResult::Connected) {
            // 先启动校时，避免冷启动的错误日期导致 TLS 证书有效期校验失败；超时后由 MQTT 安全重试。
            sync_time();
            start_mqtt();
            network_services_started = true;
            g_ui.last_page_switch = millis();
            ESP_LOGI(kTag, "normal runtime initialized");
        } else if (station == StationConnectResult::Recovering) {
            ESP_LOGW(kTag, "normal runtime offline; saved Wi-Fi recovery remains active");
        } else {
            ESP_LOGW(kTag, "wifi setup failed, falling back to config portal");
            start_config_portal("wifi_setup_failed");
        }
    }

    unsigned long last_weather_update = millis();
    unsigned long last_telemetry_publish = millis();
    if (g_ui.last_page_switch == 0) {
        g_ui.last_page_switch = millis();
    }
    ESP_LOGI(kTag, "entering main loop");

    while (true) {
        maybe_restart();

        if (g_ui.in_config_mode) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        if (!network_services_started && g_wifi_connected.load()) {
            sync_time();
            start_mqtt();
            network_services_started = true;
            ESP_LOGI(kTag, "network services initialized after background station recovery");
        }

        poll_mqtt_work();
        handle_touch();
        poll_random_mood();
        const unsigned long now = millis();
        poll_weather_request_timeout();

        if (g_wifi_connected.load() && now - last_weather_update > kWeatherRefreshMs) {
            update_weather();
            last_weather_update = now;
        }

        if (g_mqtt_connected.load() && now - last_telemetry_publish > kTelemetryIntervalMs) {
            publish_telemetry();
            last_telemetry_publish = now;
        }

        render_page();
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}
