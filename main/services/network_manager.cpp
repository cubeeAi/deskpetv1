#include "services/network_manager.h"
#include "services/network_recovery.h"
#include "services/network_wifi_driver.h"
#include "services/network_fault_store.h"
#include <cstring>
#include "app/app_types.h"
#include "services/ota/deskbuddy_ota.h"
#include "network_build_info.h"
#include <cstdio>

extern "C" {
#include "esp_app_desc.h"
#include "esp_event.h"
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
constexpr EventBits_t kFence = BIT1;
constexpr EventBits_t kWifiLifecycle = BIT2;
ESP_EVENT_DEFINE_BASE(kNetworkFenceEvent);
esp_event_handler_instance_t s_fence_handler;
portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
// 与连接状态共用同一把锁。诊断队列不随高频 Mailbox 快照复制。
net_diag_t s_diag{};
struct Mailbox : deskbuddy_network::ConnectionState {
    esp_mqtt_client_handle_t client = nullptr;
    int wifi_reason = 0;
    uint64_t wifi_attempt_at_ms = 0;
    uint64_t wifi_associated_at_ms = 0;
    uint64_t ip_acquired_at_ms = 0;
    uint64_t dhcp_started_at_ms = 0;
    uint32_t fence_request = 0;
    uint32_t fence_ack = 0;
    uint32_t wifi_start_events = 0;
    uint32_t wifi_stop_events = 0;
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

// 默认事件队列按顺序执行本地栅栏；回调只确认序号，不调用 SDK 或执行 I/O。
void fence_handler(void *, esp_event_base_t, int32_t, void *data)
{
    if (!data) return;
    uint32_t ticket;
    std::memcpy(&ticket, data, sizeof(ticket));
    portENTER_CRITICAL(&s_lock);
    s_mailbox.fence_ack = ticket;
    portEXIT_CRITICAL(&s_lock);
    xEventGroupSetBits(s_control, kFence);
}

// worker 独占生命周期等待；SDK 事件没有代次字段，先等预期事件再排空队列。
// 每阶段最多等待 1.5 秒，SDK 同步 API 自身的内部阻塞无法在这里强制取消。
bool fence_default_events(WifiDriverStep phase, bool expect_event)
{
    static uint32_t stop_baseline = 0;
    static uint32_t start_baseline = 0;
    const uint64_t deadline = now_ms() + 1500;
    if (expect_event) {
        while (true) {
            const Mailbox state = snapshot();
            const bool arrived = phase == WifiDriverStep::FenceStopped
                ? state.wifi_stop_events != stop_baseline : state.wifi_start_events != start_baseline;
            if (arrived) break;
            if (now_ms() >= deadline) return false;
            xEventGroupWaitBits(s_control, kWifiLifecycle, pdTRUE, pdTRUE, pdMS_TO_TICKS(50));
        }
    }
    portENTER_CRITICAL(&s_lock);
    const uint32_t ticket = ++s_mailbox.fence_request;
    portEXIT_CRITICAL(&s_lock);
    if (now_ms() >= deadline ||
        esp_event_post(kNetworkFenceEvent, 0, &ticket, sizeof(ticket), pdMS_TO_TICKS(50)) != ESP_OK) return false;
    while (now_ms() < deadline) {
        const Mailbox state = snapshot();
        if (state.fence_ack == ticket) {
            // STOP 后才建立 START 基线，迟到的旧 START 不能充当本轮启动确认。
            if (phase == WifiDriverStep::FenceBefore) stop_baseline = state.wifi_stop_events;
            if (phase == WifiDriverStep::FenceStopped) start_baseline = state.wifi_start_events;
            return true;
        }
        xEventGroupWaitBits(s_control, kFence, pdTRUE, pdTRUE, pdMS_TO_TICKS(50));
    }
    return false;
}

// 在真正执行恢复前重新检查 IP、DHCP 进展、OTA 和暂停请求，防止使用过期决定。
bool claim_wifi_recovery(bool rebuild)
{
    if (deskbuddy_ota_busy()) return false;
    const uint64_t now = now_ms();
    portENTER_CRITICAL(&s_lock);
    const bool dhcp_progress = s_mailbox.signals.wifi_associated &&
        now - s_mailbox.wifi_associated_at_ms < 60000;
    const bool claimed = !dhcp_progress && s_mailbox.begin_wifi_recovery(rebuild);
    if (claimed) {
        g_wifi_connected.store(false);
        g_mqtt_connected.store(false);
    }
    portEXIT_CRITICAL(&s_lock);
    if (claimed) xEventGroupClearBits(g_wifi_event_group, kWifiConnectedBit);
    return claimed;
}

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

// 采样仅由 worker 执行；关联前不伪造信号，旧 RSSI 始终带有年龄和有效标记。
void log_health(const Mailbox &state, const deskbuddy_network::Recovery &policy)
{
    static int rssi = 0;
    static int channel = 0;
    static uint64_t rssi_at = 0;
    const uint64_t now = now_ms();
    wifi_ap_record_t ap{};
    const bool ap_valid = state.signals.wifi_associated && esp_wifi_sta_get_ap_info(&ap) == ESP_OK;
    if (ap_valid) {
        rssi = ap.rssi;
        channel = ap.primary;
        rssi_at = now;
    }
    wifi_ps_type_t ps = WIFI_PS_NONE;
    const esp_err_t ps_result = esp_wifi_get_ps(&ps);
    int8_t tx_power = 0;
    const esp_err_t tx_result = esp_wifi_get_max_tx_power(&tx_power);
    const char *phase = state.wifi_recovering ? "driver_recovery" : state.signals.ip_ready ? "ip_ready" :
        state.signals.wifi_associated ? "dhcp" : "joining";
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
        "wifi_phase=%s wifi_associated=%d wifi_restarts=%lu wifi_rebuilds=%lu tx_power_qdbm=%d "
        "join_to_assoc_ms=%llu dhcp_ms=%llu "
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
        ap_valid, rssi, channel, static_cast<unsigned long long>(rssi_at ? now - rssi_at : 0),
        ps_result == ESP_OK ? static_cast<int>(ps) : -1, outbox,
        phase, state.signals.wifi_associated,
        static_cast<unsigned long>(state.signals.wifi_restart_attempts),
        static_cast<unsigned long>(state.signals.wifi_rebuild_attempts),
        tx_result == ESP_OK ? static_cast<int>(tx_power) : -1,
        static_cast<unsigned long long>(state.wifi_attempt_at_ms && state.wifi_associated_at_ms >= state.wifi_attempt_at_ms
            ? state.wifi_associated_at_ms - state.wifi_attempt_at_ms : 0),
        static_cast<unsigned long long>(state.signals.wifi_associated && state.dhcp_started_at_ms
            ? (state.signals.ip_ready ? state.ip_acquired_at_ms : now) - state.dhcp_started_at_ms : 0),
        static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
        static_cast<unsigned>(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
        static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
        static_cast<unsigned>(uxTaskGetStackHighWaterMark(s_application)),
        static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)), ota_stack, mqtt_stack);
    if (ap_valid) {
        ESP_LOGI(kNetworkTag, "wifi_radio bssid=%02x:%02x:%02x:%02x:%02x:%02x channel=%u authmode=%d",
            ap.bssid[0], ap.bssid[1], ap.bssid[2], ap.bssid[3], ap.bssid[4], ap.bssid[5],
            static_cast<unsigned>(ap.primary), static_cast<int>(ap.authmode));
    }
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

// 单一恢复执行者拥有所有 SDK 恢复动作和摘要 I/O，与主任务通过暂停确认交接。
void worker(void *)
{
    deskbuddy_network::Recovery policy;
    NetworkFaultStore fault_store;
    NetworkFaultRecord previous{};
    const esp_err_t previous_result = fault_store.load(previous);
    ESP_LOGI(kNetworkTag, "fault_previous status=%s", esp_err_to_name(previous_result));
    if (previous_result == ESP_OK) {
        ESP_LOGW(kNetworkTag, "fault_previous phase=%lu step=%lu result=0x%x reason=%ld offline_ms=%llu "
            "wifi_restarts=%lu wifi_rebuilds=%lu source=%s config=%s",
            static_cast<unsigned long>(previous.phase), static_cast<unsigned long>(previous.step),
            static_cast<unsigned>(previous.result), static_cast<long>(previous.wifi_reason),
            static_cast<unsigned long long>(previous.offline_ms),
            static_cast<unsigned long>(previous.wifi_restarts), static_cast<unsigned long>(previous.wifi_rebuilds),
            previous.source_sha256, previous.config_sha256);
    }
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
            portENTER_CRITICAL(&s_lock);
            const bool needed = s_mailbox.signals.enabled && s_mailbox.signals.wifi_started &&
                !s_mailbox.signals.ip_ready && !s_mailbox.signals.wifi_associated && !s_mailbox.wifi_recovering;
            if (needed) s_mailbox.wifi_attempt_at_ms = now_ms();
            portEXIT_CRITICAL(&s_lock);
            if (needed) {
                result = esp_wifi_connect();
                ESP_LOGI(kNetworkTag, "wifi_connect_attempt result=%s", esp_err_to_name(result));
            }
        } else if (decision.action == Action::ReconnectMqtt && state.client) {
            // 回调可在 poll 和本次调用之间更新 IP。先领取本代的重连，再离开临界区调用 SDK。
            portENTER_CRITICAL(&s_lock);
            const bool needed = s_mailbox.client == state.client && s_mailbox.begin_reconnect(state.wifi_generation);
            portEXIT_CRITICAL(&s_lock);
            if (needed) {
                result = esp_mqtt_client_reconnect(state.client);
                if (result != ESP_OK) {
                    portENTER_CRITICAL(&s_lock);
                    if (!s_mailbox.transport_connected) s_mailbox.signals.mqtt_waiting = true;
                    portEXIT_CRITICAL(&s_lock);
                }
                ESP_LOGI(kNetworkTag, "mqtt_reconnect_attempt result=%s", esp_err_to_name(result));
            } else {
                // 释放已失效的在途标记，避免网络快速恢复后仍等满 30 秒。
                policy.failed(Action::ReconnectMqtt, now, esp_random());
            }
        } else if (decision.action == Action::RestartWifi || decision.action == Action::RebuildWifi) {
            const bool rebuild = decision.action == Action::RebuildWifi;
            const WifiDriverResult report = recover_station_driver(rebuild, fence_default_events, claim_wifi_recovery);
            result = report.error;
            const bool claimed = static_cast<unsigned>(report.step) >= static_cast<unsigned>(WifiDriverStep::Stop);
            if (claimed) {
                portENTER_CRITICAL(&s_lock);
                s_mailbox.finish_wifi_recovery(report.started);
                portEXIT_CRITICAL(&s_lock);
            }
            ESP_LOGW(kNetworkTag, "recovery action=%s step=%s result=%s started=%d claimed=%d",
                rebuild ? "wifi_driver_rebuild" : "wifi_stop_start", wifi_driver_step_name(report.step),
                esp_err_to_name(result), report.started, claimed);
            if (rebuild && report.step != WifiDriverStep::Claim) {
                // 单次写入包含失败前的阶段和动作结果；不在 health 或事件回调里写 Flash。
                NetworkFaultRecord record{};
                const Mailbox after = snapshot();
                record.phase = state.signals.wifi_associated ? 2 : 1;
                record.step = static_cast<uint32_t>(report.step);
                record.result = result;
                record.wifi_reason = after.wifi_reason;
                record.wifi_failures = after.signals.wifi_failures;
                record.wifi_restarts = after.signals.wifi_restart_attempts;
                record.wifi_rebuilds = after.signals.wifi_rebuild_attempts;
                record.uptime_ms = now_ms();
                record.offline_ms = policy.wifi_offline_ms(record.uptime_ms);
                int8_t power = 0;
                if (esp_wifi_get_max_tx_power(&power) == ESP_OK) record.tx_power_qdbm = power;
                snprintf(record.source_sha256, sizeof(record.source_sha256), "%s", DESKPET_SOURCE_SHA256);
                snprintf(record.config_sha256, sizeof(record.config_sha256), "%s", DESKPET_CONFIG_SHA256);
                const esp_err_t saved = fault_store.save(record, record.uptime_ms);
                ESP_LOGI(kNetworkTag, "fault_saved status=%s", esp_err_to_name(saved));
            }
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
            state.signals.mqtt_ready != previous_mqtt || state.signals.mqtt_connected != previous_transport || decision.action == Action::RestartWifi || decision.action == Action::RebuildWifi) {
            log_health(snapshot(), policy);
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

// 创建一次网络 worker 和事件栅栏回调；失败清理本次分配，不重复初始化全局网络栈。
esp_err_t network_manager_init()
{
    if (s_worker) return ESP_ERR_INVALID_STATE;
    s_application = xTaskGetCurrentTaskHandle();
    s_control = xEventGroupCreate();
    if (!s_control) return ESP_ERR_NO_MEM;
    xEventGroupSetBits(s_control, kPaused);
    const esp_err_t registered = esp_event_handler_instance_register(
        kNetworkFenceEvent, 0, fence_handler, nullptr, &s_fence_handler);
    if (registered != ESP_OK) {
        vEventGroupDelete(s_control);
        s_control = nullptr;
        return registered;
    }
    if (xTaskCreate(worker, "deskbuddy_net", 6144, nullptr, 4, &s_worker) != pdPASS) {
        esp_event_handler_instance_unregister(kNetworkFenceEvent, 0, s_fence_handler);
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
    // 主动切换配网不会启动一次离线计时。
    s_diag.armed = false;
    s_diag.current = {};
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
    s_diag.armed = s_mailbox.signals.mqtt_ready && s_mailbox.signals.ip_ready;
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
    ++s_mailbox.wifi_start_events;
    if (!s_mailbox.wifi_recovering) s_mailbox.signals.wifi_started = true;
    portEXIT_CRITICAL(&s_lock);
    xEventGroupSetBits(s_control, kWifiLifecycle);
    wake();
}

// 已关联事件提供可核实的进展，时间戳由 worker 在 health 中计算耗时。
void network_manager_wifi_associated()
{
    portENTER_CRITICAL(&s_lock);
    if (s_mailbox.associated()) {
        s_mailbox.wifi_associated_at_ms = now_ms();
        s_mailbox.dhcp_started_at_ms = s_mailbox.wifi_associated_at_ms;
    }
    portEXIT_CRITICAL(&s_lock);
    wake();
}

void network_manager_wifi_stopped()
{
    portENTER_CRITICAL(&s_lock);
    ++s_mailbox.wifi_stop_events;
    if (!s_mailbox.wifi_recovering) net_diag_lost(&s_diag, now_ms(), NET_LOSS_STOP, 0);
    if (!s_mailbox.wifi_recovering) {
        s_mailbox.signals.wifi_started = false;
        s_mailbox.signals.wifi_associated = false;
    }
    portEXIT_CRITICAL(&s_lock);
    xEventGroupSetBits(s_control, kWifiLifecycle);
    network_manager_lost_ip();
}

void network_manager_wifi_disconnected(int reason)
{
    portENTER_CRITICAL(&s_lock);
    if (!s_mailbox.wifi_recovering) {
        net_diag_lost(&s_diag, now_ms(), NET_LOSS_WIFI, reason);
        s_mailbox.wifi_reason = reason;
        ++s_mailbox.signals.wifi_failures;
        s_mailbox.signals.wifi_associated = false;
    }
    portEXIT_CRITICAL(&s_lock);
    network_manager_lost_ip();
}

void network_manager_lost_ip()
{
    portENTER_CRITICAL(&s_lock);
    if (!s_mailbox.wifi_recovering) {
        // 即使先收到断开事件再丢 IP，也只记录一次，起点不变。
        if (s_mailbox.signals.ip_ready) net_diag_lost(&s_diag, now_ms(), NET_LOSS_IP, 0);
        // 仍关联时丢失 IP 是新的 DHCP 阶段，不把此前在线时长算成 DHCP 耗时。
        if (s_mailbox.signals.ip_ready && s_mailbox.signals.wifi_associated)
            s_mailbox.dhcp_started_at_ms = now_ms();
        s_mailbox.lost_ip();
    }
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
    const bool already_had_ip = s_mailbox.signals.ip_ready;
    const bool accepted = s_mailbox.got_ip();
    if (accepted) {
        g_wifi_connected.store(true);
        // 重复 GOT_IP 不延长本次 DHCP 耗时。
        if (!already_had_ip) s_mailbox.ip_acquired_at_ms = now_ms();
    }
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
    // 当前代的两条订阅均成功才结束计时，拒绝旧连接迟到的 SUBACK。
    const bool stored = !became_ready || !g_mqtt_connected.load() || net_diag_ready(&s_diag, now_ms());
    portEXIT_CRITICAL(&s_lock);
    if (!stored) ESP_LOGW(kNetworkTag, "networkRecovered queue full");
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
    net_diag_lost(&s_diag, now_ms(), NET_LOSS_MQTT, 0);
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
    // SDK 按错误类型复用字段，不把无效的 CONNACK 值解释为套接字错误。
    if (error && error->error_type == MQTT_ERROR_TYPE_TCP_TRANSPORT) {
        net_diag_error(&s_diag, s_mailbox.error_at_ms, error->error_type,
                       error->esp_transport_sock_errno, error->esp_tls_last_esp_err, 0);
    } else if (error && error->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED) {
        net_diag_error(&s_diag, s_mailbox.error_at_ms, error->error_type, 0, 0, error->connect_return_code);
    }
    s_mailbox.signals.transport_failed = error && error->error_type == MQTT_ERROR_TYPE_TCP_TRANSPORT;
    portEXIT_CRITICAL(&s_lock);
    wake();
}

// 锁内只复制固定大小的记录，序列化和 MQTT 入队都在锁外进行。
bool network_manager_peek_report(net_report_t *report)
{
    portENTER_CRITICAL(&s_lock);
    const bool ready = g_mqtt_connected.load() && net_diag_peek(&s_diag, now_ms(), report);
    portEXIT_CRITICAL(&s_lock);
    return ready;
}

// 确认的是 outbox 接管；传输 PUBACK 由 ESP-MQTT 处理。
void network_manager_report_sent(uint32_t sequence)
{
    portENTER_CRITICAL(&s_lock);
    net_diag_sent(&s_diag, sequence);
    portEXIT_CRITICAL(&s_lock);
}
