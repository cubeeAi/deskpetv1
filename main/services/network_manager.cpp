#include "services/network_manager.h"
#include "services/network_recovery.h"
#include "app/app_types.h"
#include "services/ota/deskbuddy_ota.h"
#include "network_build_info.h"
#include <cstdio>

extern "C" {
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/task.h"
}

namespace {
constexpr char kNetworkTag[] = "deskbuddy_net";
constexpr EventBits_t kPaused = BIT0;
portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
struct Mailbox : deskbuddy_network::ConnectionState {
    esp_mqtt_client_handle_t client = nullptr;
    int wifi_reason = 0;
    uint32_t errors = 0;
    uint64_t error_at_ms = 0;
    uint64_t mqtt_connected_at_ms = 0;
    uint64_t mqtt_received_at_ms = 0;
    uint32_t mqtt_receive_events = 0;
    bool disconnect_submitted = false;
    uint64_t next_disconnect_at_ms = 0;
    uint32_t pause_request = 0;
    uint32_t pause_ack = 0;
    esp_mqtt_error_codes_t error{};
};
Mailbox s_mailbox;
TaskHandle_t s_worker = nullptr;
TaskHandle_t s_application = nullptr;
EventGroupHandle_t s_control = nullptr;

uint64_t now_ms() { return static_cast<uint64_t>(esp_timer_get_time() / 1000); }
Mailbox snapshot()
{
    portENTER_CRITICAL(&s_lock);
    const Mailbox result = s_mailbox;
    portEXIT_CRITICAL(&s_lock);
    return result;
}
void wake() { if (s_worker) xTaskNotifyGive(s_worker); }

const char *reason_name(int reason)
{
    switch (reason) {
    case 2: return "AUTH_EXPIRE";
    case 4: return "ASSOCIATION_TIMEOUT_OR_INACTIVITY";
    case 8: return "LOCAL_LEAVE";
    case 15: return "FOUR_WAY_HANDSHAKE_TIMEOUT";
    case 34: return "MISSING_ACKS";
    case 200: return "BEACON_TIMEOUT";
    case 201: return "NO_AP_FOUND";
    case 202: return "AUTH_FAIL";
    case 203: return "ASSOC_FAIL";
    case 204: return "HANDSHAKE_TIMEOUT";
    case 205: return "CONNECTION_FAIL";
    default: return "OTHER";
    }
}

void log_health(const Mailbox &state, const deskbuddy_network::Recovery &policy)
{
    static int rssi = 0;
    static int channel = 0;
    static uint64_t rssi_at = 0;
    const uint64_t now = now_ms();
    wifi_ap_record_t ap{};
    if (state.signals.ip_ready && esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        rssi = ap.rssi;
        channel = ap.primary;
        rssi_at = now;
    }
    wifi_ps_type_t ps = WIFI_PS_NONE;
    const esp_err_t ps_result = esp_wifi_get_ps(&ps);
    const int outbox = state.client ? esp_mqtt_client_get_outbox_size(state.client) : 0;
    const TaskHandle_t ota = xTaskGetHandle("deskbuddy_ota");
    const TaskHandle_t mqtt = state.client ? xTaskGetHandle("mqtt_task") : nullptr;
    const int ota_stack = ota ? static_cast<int>(uxTaskGetStackHighWaterMark(ota)) : -1;
    const int mqtt_stack = mqtt ? static_cast<int>(uxTaskGetStackHighWaterMark(mqtt)) : -1;
    ESP_LOGI(kNetworkTag,
        "health uptime_ms=%llu ip=%d mqtt=%d mqtt_transport=%d waiting=%d reason=%d(%s) "
        "wifi_failures=%lu mqtt_failures=%lu wifi_offline_ms=%llu mqtt_stage_offline_ms=%llu "
        "suback_mask=%u subscription_failed=%d mqtt_session_ms=%llu mqtt_rx_age_ms=%lld mqtt_rx_events=%lu "
        "rssi_valid=%d rssi=%d channel=%d rssi_age_ms=%llu ps=%d outbox_bytes=%d "
        "heap_free=%u heap_min=%u heap_largest=%u app_stack_free=%u net_stack_free=%u ota_stack_free=%d mqtt_stack_free=%d",
        static_cast<unsigned long long>(now), state.signals.ip_ready, state.signals.mqtt_ready, state.signals.mqtt_connected,
        state.signals.mqtt_waiting, state.wifi_reason, reason_name(state.wifi_reason),
        static_cast<unsigned long>(state.signals.wifi_failures),
        static_cast<unsigned long>(state.signals.mqtt_failures),
        static_cast<unsigned long long>(policy.wifi_offline_ms(now)),
        static_cast<unsigned long long>(policy.mqtt_offline_ms(now)),
        static_cast<unsigned>(state.subscription_ack_mask), state.signals.mqtt_subscriptions_failed,
        static_cast<unsigned long long>(state.signals.mqtt_connected ? now - state.mqtt_connected_at_ms : 0),
        state.mqtt_received_at_ms ? static_cast<long long>(now - state.mqtt_received_at_ms) : -1LL,
        static_cast<unsigned long>(state.mqtt_receive_events),
        rssi_at != 0, rssi, channel, static_cast<unsigned long long>(rssi_at ? now - rssi_at : 0),
        ps_result == ESP_OK ? static_cast<int>(ps) : -1, outbox,
        static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
        static_cast<unsigned>(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
        static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
        static_cast<unsigned>(uxTaskGetStackHighWaterMark(s_application)),
        static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)), ota_stack, mqtt_stack);
    if (state.errors) {
        const bool tcp = state.error.error_type == MQTT_ERROR_TYPE_TCP_TRANSPORT;
        ESP_LOGW(kNetworkTag,
            "mqtt_error count=%lu type=%d esp_tls=0x%x tls_stack=%d cert_flags=0x%x socket_errno=%d connack=%d age_ms=%llu transport_up=%d",
            static_cast<unsigned long>(state.errors), static_cast<int>(state.error.error_type),
            tcp ? state.error.esp_tls_last_esp_err : 0, tcp ? state.error.esp_tls_stack_err : 0,
            tcp ? state.error.esp_tls_cert_verify_flags : 0, tcp ? state.error.esp_transport_sock_errno : 0,
            state.error.error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED
                ? static_cast<int>(state.error.connect_return_code) : 0,
            static_cast<unsigned long long>(now - state.error_at_ms), state.signals.mqtt_connected);
    }
    if (g_sta_netif && state.signals.ip_ready) {
        esp_netif_ip_info_t ip{};
        esp_netif_dns_info_t dns{};
        const esp_err_t ip_result = esp_netif_get_ip_info(g_sta_netif, &ip);
        const esp_err_t dns_result = esp_netif_get_dns_info(g_sta_netif, ESP_NETIF_DNS_MAIN, &dns);
        if (ip_result == ESP_OK) {
            ESP_LOGI(kNetworkTag, "ip_info address=" IPSTR " gateway=" IPSTR " dns_status=%s",
                IP2STR(&ip.ip), IP2STR(&ip.gw), esp_err_to_name(dns_result));
        }
        if (dns_result == ESP_OK && dns.ip.type == ESP_IPADDR_TYPE_V4) {
            ESP_LOGI(kNetworkTag, "dns_main=" IPSTR, IP2STR(&dns.ip.u_addr.ip4));
        }
    }
}

void log_build()
{
    const esp_app_desc_t *app = esp_app_get_description();
    char elf[65]{};
    for (size_t i = 0; i < sizeof(app->app_elf_sha256); ++i) {
        snprintf(elf + i * 2, 3, "%02x", app->app_elf_sha256[i]);
    }
    ESP_LOGI(kNetworkTag, "build version=%s compiled=%s_%s idf=%s git=%s state=%s",
        app->version, app->date, app->time, app->idf_ver, DESKPET_GIT_REVISION, DESKPET_GIT_STATE);
    ESP_LOGI(kNetworkTag, "source_sha256=%s config_sha256=%s elf_sha256=%s",
        DESKPET_SOURCE_SHA256, DESKPET_CONFIG_SHA256, elf);
}

void worker(void *)
{
    deskbuddy_network::Recovery policy;
    uint64_t last_health = 0;
    bool logged = false;
    bool previous_ip = false;
    bool previous_mqtt = false;
    bool previous_transport = false;
    uint32_t reported_errors = 0;
    esp_mqtt_error_codes_t reported_error{};
    while (true) {
        const Mailbox state = snapshot();
        const uint64_t now = now_ms();
        if (!state.signals.enabled) {
            policy.poll(state.signals, now, 0);
            portENTER_CRITICAL(&s_lock);
            if (!s_mailbox.signals.enabled) s_mailbox.pause_ack = s_mailbox.pause_request;
            portEXIT_CRITICAL(&s_lock);
            xEventGroupSetBits(s_control, kPaused);
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(250));
            continue;
        }
        xEventGroupClearBits(s_control, kPaused);
        auto signals = state.signals;
        signals.ota_busy = deskbuddy_ota_busy();
        const auto decision = policy.poll(signals, now, esp_random());
        using deskbuddy_network::Action;
        if (decision.action == Action::DisconnectMqtt) {
            portENTER_CRITICAL(&s_lock);
            // Revalidate a deadline decision against a fast final SUBACK callback.
            if (s_mailbox.signals.mqtt_connected && !s_mailbox.signals.mqtt_ready &&
                s_mailbox.signals.mqtt_connections == state.signals.mqtt_connections) {
                s_mailbox.disconnect_requested = true;
                g_mqtt_connected.store(false);
            }
            portEXIT_CRITICAL(&s_lock);
        }
        if (state.client) {
            portENTER_CRITICAL(&s_lock);
            const bool needed = s_mailbox.disconnect_requested && s_mailbox.transport_connected &&
                !s_mailbox.disconnect_submitted && now >= s_mailbox.next_disconnect_at_ms;
            if (needed) s_mailbox.disconnect_submitted = true;
            portEXIT_CRITICAL(&s_lock);
            if (needed) {
                // Keep disconnect_requested as a fence until DISCONNECTED arrives.
                const esp_err_t disconnect_result = esp_mqtt_client_disconnect(state.client);
                ESP_LOGW(kNetworkTag, "mqtt_disconnect_requested cause=%s result=%s",
                    decision.action == Action::DisconnectMqtt ? "subscriptions_not_ready" : "stale_or_no_ip",
                    esp_err_to_name(disconnect_result));
                if (disconnect_result != ESP_OK) {
                    portENTER_CRITICAL(&s_lock);
                    s_mailbox.disconnect_submitted = false;
                    s_mailbox.next_disconnect_at_ms = now_ms() + 2000;
                    portEXIT_CRITICAL(&s_lock);
                    policy.failed(Action::DisconnectMqtt, now_ms(), 0);
                }
            }
        }
        esp_err_t result = ESP_OK;
        if (decision.action == Action::ConnectWifi) {
            result = esp_wifi_connect();
            ESP_LOGI(kNetworkTag, "wifi_connect_attempt result=%s", esp_err_to_name(result));
        } else if (decision.action == Action::ReconnectMqtt && state.client) {
            // Clear before the API: a fast failure callback must not be overwritten.
            portENTER_CRITICAL(&s_lock);
            s_mailbox.begin_reconnect();
            portEXIT_CRITICAL(&s_lock);
            result = esp_mqtt_client_reconnect(state.client);
            if (result != ESP_OK) {
                portENTER_CRITICAL(&s_lock);
                if (!s_mailbox.signals.mqtt_connected) s_mailbox.signals.mqtt_waiting = true;
                portEXIT_CRITICAL(&s_lock);
            }
            ESP_LOGI(kNetworkTag, "mqtt_reconnect_attempt result=%s", esp_err_to_name(result));
        } else if (decision.action == Action::RestartWifi) {
            ESP_LOGW(kNetworkTag, "recovery action=wifi_stop_start cause=no_ip_60s");
            portENTER_CRITICAL(&s_lock);
            ++s_mailbox.wifi_generation;
            s_mailbox.signals.ip_ready = false;
            s_mailbox.signals.wifi_started = false;
            s_mailbox.signals.mqtt_connected = false;
            s_mailbox.reset_mqtt_readiness();
            s_mailbox.disconnect_requested = s_mailbox.transport_connected;
            portEXIT_CRITICAL(&s_lock);
            g_wifi_connected.store(false);
            g_mqtt_connected.store(false);
            xEventGroupClearBits(g_wifi_event_group, kWifiConnectedBit);
            result = esp_wifi_stop();
            if (result == ESP_OK || result == ESP_ERR_WIFI_NOT_STARTED) result = esp_wifi_start();
            ESP_LOGW(kNetworkTag, "recovery wifi_stop_start result=%s", esp_err_to_name(result));
        }
        if (result != ESP_OK) policy.failed(decision.action, now_ms(), esp_random());
        const bool changed_error = state.errors &&
            (!reported_errors || state.error.error_type != reported_error.error_type ||
             state.error.esp_tls_last_esp_err != reported_error.esp_tls_last_esp_err ||
             state.error.esp_tls_stack_err != reported_error.esp_tls_stack_err ||
             state.error.esp_tls_cert_verify_flags != reported_error.esp_tls_cert_verify_flags ||
             state.error.esp_transport_sock_errno != reported_error.esp_transport_sock_errno ||
             state.error.connect_return_code != reported_error.connect_return_code);
        if (!logged || changed_error || now - last_health >= 30000 || state.signals.ip_ready != previous_ip ||
            state.signals.mqtt_ready != previous_mqtt || state.signals.mqtt_connected != previous_transport || decision.action == Action::RestartWifi) {
            log_health(state, policy);
            reported_errors = state.errors;
            reported_error = state.error;
            logged = true;
            last_health = now;
            previous_ip = state.signals.ip_ready;
            previous_mqtt = state.signals.mqtt_ready;
            previous_transport = state.signals.mqtt_connected;
        }
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(250));
    }
}
} // namespace

esp_err_t network_manager_init()
{
    if (s_worker) return ESP_ERR_INVALID_STATE;
    s_application = xTaskGetCurrentTaskHandle();
    s_control = xEventGroupCreate();
    if (!s_control) return ESP_ERR_NO_MEM;
    xEventGroupSetBits(s_control, kPaused);
    if (xTaskCreate(worker, "deskbuddy_net", 4096, nullptr, 4, &s_worker) != pdPASS) {
        vEventGroupDelete(s_control);
        s_control = nullptr;
        return ESP_ERR_NO_MEM;
    }
    log_build();
    return ESP_OK;
}

bool network_manager_pause()
{
    if (!s_control) return true;
    portENTER_CRITICAL(&s_lock);
    s_mailbox.signals.enabled = false;
    g_mqtt_connected.store(false);
    const uint32_t request = ++s_mailbox.pause_request;
    portEXIT_CRITICAL(&s_lock);
    wake();
    const uint64_t deadline = now_ms() + 5000;
    while (now_ms() < deadline) {
        if (snapshot().pause_ack == request) return true;
        xEventGroupWaitBits(s_control, kPaused, pdTRUE, pdTRUE, pdMS_TO_TICKS(100));
    }
    return false;
}

void network_manager_resume()
{
    xEventGroupClearBits(s_control, kPaused);
    portENTER_CRITICAL(&s_lock);
    s_mailbox.signals.enabled = true;
    g_mqtt_connected.store(s_mailbox.signals.mqtt_ready && s_mailbox.signals.ip_ready &&
        s_mailbox.signals.mqtt_connected && !s_mailbox.disconnect_requested);
    portEXIT_CRITICAL(&s_lock);
    wake();
}

void network_manager_attach_mqtt(esp_mqtt_client_handle_t client)
{
    portENTER_CRITICAL(&s_lock);
    s_mailbox.client = client;
    s_mailbox.attach_mqtt();
    portEXIT_CRITICAL(&s_lock);
    wake();
}

void network_manager_detach_mqtt()
{
    portENTER_CRITICAL(&s_lock);
    s_mailbox.client = nullptr;
    s_mailbox.signals.mqtt_enabled = false;
    s_mailbox.reset_mqtt_readiness();
    s_mailbox.disconnect_submitted = false;
    s_mailbox.next_disconnect_at_ms = 0;
    s_mailbox.signals.mqtt_connected = false;
    s_mailbox.signals.mqtt_waiting = false;
    s_mailbox.transport_connected = false;
    s_mailbox.disconnect_requested = false;
    portEXIT_CRITICAL(&s_lock);
}

void network_manager_wifi_started()
{
    portENTER_CRITICAL(&s_lock);
    s_mailbox.signals.wifi_started = true;
    portEXIT_CRITICAL(&s_lock);
    wake();
}

void network_manager_wifi_stopped()
{
    network_manager_lost_ip();
    portENTER_CRITICAL(&s_lock);
    s_mailbox.signals.wifi_started = false;
    portEXIT_CRITICAL(&s_lock);
}

void network_manager_wifi_disconnected(int reason)
{
    portENTER_CRITICAL(&s_lock);
    s_mailbox.wifi_reason = reason;
    ++s_mailbox.signals.wifi_failures;
    portEXIT_CRITICAL(&s_lock);
    network_manager_lost_ip();
}

void network_manager_lost_ip()
{
    portENTER_CRITICAL(&s_lock);
    s_mailbox.lost_ip();
    g_wifi_connected.store(false);
    g_mqtt_connected.store(false);
    portEXIT_CRITICAL(&s_lock);
    xEventGroupClearBits(g_wifi_event_group, kWifiConnectedBit);
    xEventGroupSetBits(g_wifi_event_group, kWifiDisconnectedBit);
    wake();
}

bool network_manager_got_ip()
{
    portENTER_CRITICAL(&s_lock);
    const bool accepted = s_mailbox.got_ip();
    if (accepted) g_wifi_connected.store(true);
    portEXIT_CRITICAL(&s_lock);
    if (!accepted) return false;
    xEventGroupSetBits(g_wifi_event_group, kWifiConnectedBit);
    xEventGroupClearBits(g_wifi_event_group, kWifiDisconnectedBit);
    wake();
    return true;
}

bool network_manager_mqtt_connected()
{
    portENTER_CRITICAL(&s_lock);
    const bool accepted = s_mailbox.mqtt_connected();
    if (accepted) {
        s_mailbox.mqtt_connected_at_ms = now_ms();
        s_mailbox.mqtt_received_at_ms = 0;
        s_mailbox.mqtt_receive_events = 0;
        s_mailbox.disconnect_submitted = false;
        s_mailbox.next_disconnect_at_ms = 0;
    }
    g_mqtt_connected.store(false); // CONNACK alone is not a usable command/response session.
    portEXIT_CRITICAL(&s_lock);
    wake();
    return accepted;
}

bool network_manager_mqtt_transport_connected()
{
    portENTER_CRITICAL(&s_lock);
    const bool valid = s_mailbox.signals.enabled && s_mailbox.signals.ip_ready &&
        s_mailbox.signals.mqtt_connected && !s_mailbox.disconnect_requested;
    portEXIT_CRITICAL(&s_lock);
    return valid;
}

void network_manager_mqtt_subscriptions_requested(int command_id, int response_id)
{
    portENTER_CRITICAL(&s_lock);
    s_mailbox.subscriptions_requested(command_id, response_id);
    g_mqtt_connected.store(false);
    portEXIT_CRITICAL(&s_lock);
    wake();
}

bool network_manager_mqtt_subscribed(int message_id, int granted_qos)
{
    portENTER_CRITICAL(&s_lock);
    const bool became_ready = s_mailbox.subscription_acknowledged(message_id, granted_qos);
    if (s_mailbox.signals.mqtt_connected) {
        s_mailbox.mqtt_received_at_ms = now_ms();
        ++s_mailbox.mqtt_receive_events;
    }
    g_mqtt_connected.store(s_mailbox.signals.mqtt_ready && s_mailbox.signals.enabled &&
        s_mailbox.signals.ip_ready && !s_mailbox.disconnect_requested);
    portEXIT_CRITICAL(&s_lock);
    wake();
    return became_ready;
}

void network_manager_mqtt_received()
{
    portENTER_CRITICAL(&s_lock);
    if (s_mailbox.signals.mqtt_connected) {
        s_mailbox.mqtt_received_at_ms = now_ms();
        ++s_mailbox.mqtt_receive_events;
    }
    portEXIT_CRITICAL(&s_lock);
}

void network_manager_mqtt_disconnected()
{
    portENTER_CRITICAL(&s_lock);
    s_mailbox.mqtt_disconnected();
    s_mailbox.disconnect_submitted = false;
    s_mailbox.next_disconnect_at_ms = 0;
    g_mqtt_connected.store(false);
    portEXIT_CRITICAL(&s_lock);
    wake();
}

void network_manager_mqtt_error(const esp_mqtt_error_codes_t *error)
{
    portENTER_CRITICAL(&s_lock);
    ++s_mailbox.errors;
    s_mailbox.error_at_ms = now_ms();
    s_mailbox.error = error ? *error : esp_mqtt_error_codes_t{};
    s_mailbox.signals.transport_failed = error && error->error_type == MQTT_ERROR_TYPE_TCP_TRANSPORT;
    portEXIT_CRITICAL(&s_lock);
    wake();
}
