#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace deskbuddy_network {

// SDK callbacks publish a bounded snapshot; only the worker evaluates this policy.
struct Signals {
    bool enabled = false;
    bool wifi_started = false;
    bool ip_ready = false;
    bool mqtt_enabled = false;
    bool mqtt_connected = false; // Accepted MQTT transport; business needs subscriptions too.
    bool mqtt_ready = false;
    bool mqtt_subscriptions_failed = false;
    uint32_t mqtt_connections = 0;
    bool mqtt_waiting = false;
    bool transport_failed = false;
    bool ota_busy = false;
    uint32_t wifi_failures = 0;
    uint32_t mqtt_failures = 0;
};

// Latest callback state, updated under the adapter's critical section.
// No event queue can overflow; counters retain failures even when snapshots coalesce.
struct ConnectionState {
    Signals signals;
    bool transport_connected = false;
    bool disconnect_requested = false;
    uint32_t wifi_generation = 0;
    uint32_t mqtt_generation = 0;
    std::array<int, 2> subscription_ids{{-1, -1}};
    uint8_t subscription_ack_mask = 0;

    void lost_ip();
    bool got_ip();
    void attach_mqtt();
    bool mqtt_connected();
    void mqtt_disconnected();
    void begin_reconnect();
    void reset_mqtt_readiness();
    void subscriptions_requested(int command_id, int response_id);
    bool subscription_acknowledged(int message_id, int granted_qos);
};

enum class Action { None, ConnectWifi, ReconnectMqtt, DisconnectMqtt, RestartWifi };
enum class Cause { None, WifiRetry, MqttRetry, NoIp, MqttSessionNotReady };

struct Decision {
    Action action = Action::None;
    Cause cause = Cause::None;
};

class Recovery {
public:
    Decision poll(const Signals &signals, uint64_t now_ms, uint32_t random);
    // An API may fail without posting an event. Such failure must also back off.
    void failed(Action action, uint64_t now_ms, uint32_t random);
    uint64_t wifi_offline_ms(uint64_t now_ms) const;
    uint64_t mqtt_offline_ms(uint64_t now_ms) const;

private:
    static uint64_t delay(uint32_t failures, uint32_t random);
    bool can_restart(uint64_t now_ms) const;
    void record_restart(uint64_t now_ms);
    bool active_ = false;
    bool had_ip_ = false;
    bool mqtt_tracking_ = false;
    bool mqtt_was_connected_ = false;
    bool stable_ = false;
    bool wifi_inflight_ = false;
    bool mqtt_inflight_ = false;
    uint32_t wifi_events_ = 0;
    uint32_t mqtt_events_ = 0;
    uint32_t wifi_retries_ = 0;
    uint32_t mqtt_retries_ = 0;
    uint64_t wifi_since_ = 0;
    uint64_t mqtt_since_ = 0;
    uint64_t stable_since_ = 0;
    uint64_t next_wifi_ = 0;
    uint64_t next_mqtt_ = 0;
    uint64_t wifi_attempt_ = 0;
    uint64_t mqtt_attempt_ = 0;
    bool session_active_ = false;
    bool session_disconnect_pending_ = false;
    uint32_t session_id_ = 0;
    uint64_t session_since_ = 0;
    uint64_t next_session_disconnect_ = 0;
    std::array<uint64_t, 3> restarts_{};
    size_t restart_count_ = 0;
    size_t restart_cursor_ = 0;
};

} // namespace deskbuddy_network
