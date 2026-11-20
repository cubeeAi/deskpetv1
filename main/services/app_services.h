#pragma once

#include <ctime>

#include "app/app_types.h"

extern "C" {
#include "esp_err.h"
}

void init_nvs();
void init_touch_gpio();
void init_wifi_stack();
void load_config();
esp_err_t save_config(const DeviceConfig &config);
void apply_timezone();
bool sync_time();
bool local_time_ready(struct tm *out_time);
// 超过首次等待期限仍保留 STA 后台恢复；只有配置或初始化失败才返回 Failed。
enum class StationConnectResult { Connected, Recovering, Failed };
StationConnectResult connect_station(const DeviceConfig &config);
void start_mqtt();
// 在主循环业务 worker 中串行处理命令、响应及连接变化，避免 MQTT 回调修改显示状态。
void poll_mqtt_work();
void start_config_portal(const char *reason);
// 读取并清除一次性开机配网标记，不删除 Wi-Fi、位置或出厂凭据。
ConfigModeRequest consume_config_mode_request();
// 保存触摸或远程服务的一次性配网请求并安排重启；OTA 忙返回 INVALID_STATE，存储失败不重启。
esp_err_t request_config_mode_on_restart(ConfigModeRequest source);
void update_weather();
void poll_weather_request_timeout();
void maybe_restart();
void publish_touch_event(const char *press_type, unsigned long duration_ms, int page_before, int page_after);
void publish_telemetry();
void publish_telemetry_if_connected();
void schedule_restart();
