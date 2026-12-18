#pragma once

#include "network_diagnostics.h"

extern "C" {
#include "esp_err.h"
#include "mqtt_client.h"
}

esp_err_t network_manager_init();
// Pause acknowledges completion of any worker API before callers change mode/client.
bool network_manager_pause();
void network_manager_resume();
void network_manager_attach_mqtt(esp_mqtt_client_handle_t client);
void network_manager_detach_mqtt(); // Caller must first pause the worker.
void network_manager_wifi_started();
// STA_CONNECTED 只代表关联完成；获取 IP 和业务就绪继续独立推进。
void network_manager_wifi_associated();
void network_manager_wifi_stopped();
void network_manager_wifi_disconnected(int reason);
bool network_manager_got_ip();
void network_manager_lost_ip();
bool network_manager_mqtt_connected();
// Transport gate permits receiving/acknowledging commands while subscriptions finish.
bool network_manager_mqtt_transport_connected();
void network_manager_mqtt_subscriptions_requested(int command_id, int response_id);
// Returns true only on the first transition to both current subscriptions granted.
bool network_manager_mqtt_subscribed(int message_id, int granted_qos);
void network_manager_mqtt_received();
void network_manager_mqtt_disconnected();
void network_manager_mqtt_error(const esp_mqtt_error_codes_t *error);

// 只由业务主循环消费，入队成功后再确认，SDK 重投沿用原消息 ID。
bool network_manager_peek_report(net_report_t *report);
void network_manager_report_sent(uint32_t sequence);
