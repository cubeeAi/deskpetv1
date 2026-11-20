#include "services/network_recovery.h"

#include <cassert>
#include <cstdint>
#include <iostream>

using namespace deskbuddy_network;
Signals station()
{
    Signals s;
    s.enabled = true;
    s.wifi_started = true;
    return s;
}

int main()
{
    // A lost callback must not cause overlapping connect operations; API errors retry.
    {
        Recovery r;
        auto s = station();
        assert(r.poll(s, 0, 0).action == Action::ConnectWifi);
        assert(r.poll(s, 19999, 0).action == Action::None);
        assert(r.poll(s, 20000, 0).action == Action::None);
        assert(r.poll(s, 20999, 0).action == Action::None);
        assert(r.poll(s, 21000, 0).action == Action::ConnectWifi);
        r.failed(Action::ConnectWifi, 21000, 0);
        assert(r.poll(s, 22999, 0).action == Action::None);
        assert(r.poll(s, 23000, 0).action == Action::ConnectWifi);
    }
    // Backoff grows and includes bounded jitter, rather than callback-rate retries.
    {
        Recovery r;
        auto s = station();
        r.poll(s, 0, 0);
        uint64_t now = 0;
        for (unsigned i = 0; i < 10; ++i) {
            ++s.wifi_failures;
            assert(r.poll(s, now, UINT32_MAX).action == Action::None);
            const auto before = r.poll(s, now + 999, 0);
            assert(before.action == Action::None);
            // Suppress interface escalation in this backoff-only scenario.
            s.ota_busy = true;
            auto action = r.poll(s, now + 30000, 0);
            assert(action.action == Action::ConnectWifi);
            now += 30000;
        }
    }
    // Exactly 3 recoveries per rolling 10 minutes, at least 120 seconds apart.
    {
        Recovery r;
        auto s = station();
        r.poll(s, 0, 0);
        assert(r.poll(s, 59999, 0).action != Action::RestartWifi);
        assert(r.poll(s, 60000, 0).action == Action::RestartWifi);
        assert(r.poll(s, 179999, 0).action != Action::RestartWifi);
        assert(r.poll(s, 180000, 0).action == Action::RestartWifi);
        assert(r.poll(s, 300000, 0).action == Action::RestartWifi);
        assert(r.poll(s, 420000, 0).action != Action::RestartWifi);
        assert(r.poll(s, 659999, 0).action != Action::RestartWifi);
        assert(r.poll(s, 660000, 0).action == Action::RestartWifi);
    }
    // OTA inhibits interface cycling; pause/configuration inhibits every action.
    {
        Recovery r;
        auto s = station();
        s.ota_busy = true;
        r.poll(s, 0, 0);
        assert(r.poll(s, 60000, 0).action != Action::RestartWifi);
        s.ota_busy = false;
        assert(r.poll(s, 60001, 0).action == Action::RestartWifi);
        s.enabled = false;
        assert(r.poll(s, 1000000, 0).action == Action::None);
    }
    // MQTT retry cannot run with no IP, and only runs when SDK is waiting.
    {
        Recovery r;
        auto s = station();
        s.mqtt_enabled = true;
        s.mqtt_waiting = true;
        assert(r.poll(s, 0, 0).action == Action::ConnectWifi);
        s.ip_ready = true;
        s.mqtt_waiting = false;
        assert(r.poll(s, 1, 0).action == Action::None);
        s.mqtt_waiting = true;
        assert(r.poll(s, 2, 0).action == Action::ReconnectMqtt);
        ++s.mqtt_failures;
        assert(r.poll(s, 3, 0).action == Action::None);
        assert(r.poll(s, 1002, 0).action == Action::None);
        assert(r.poll(s, 1003, 0).action == Action::ReconnectMqtt);
    }
    // An IP-ready station is preserved even through prolonged MQTT/TLS/server failures.
    {
        Recovery r;
        auto s = station();
        s.ip_ready = true;
        s.mqtt_enabled = true;
        r.poll(s, 0, 0);
        for (uint64_t now = 180000; now <= 86400000; now += 30000) {
            s.transport_failed = (now / 30000) % 2;
            assert(r.poll(s, now, 0).action != Action::RestartWifi);
        }
    }
    // Restored IP ends Wi-Fi cycling; the MQTT business-offline clock stays independent.
    {
        Recovery r;
        auto s = station();
        s.mqtt_enabled = true; s.transport_failed = true; s.ota_busy = true;
        r.poll(s, 0, 0); r.poll(s, 300000, 0);
        s.ip_ready = true; s.ota_busy = false;
        assert(r.poll(s, 300001, 0).action == Action::None);
        assert(r.poll(s, 480001, 0).action == Action::None);
        assert(r.mqtt_offline_ms(480001) == 180000);
    }
    // A short connection does not reset accumulated retry backoff.
    {
        Recovery r;
        auto s = station();
        s.ota_busy = true;
        r.poll(s, 0, 0);
        ++s.wifi_failures; r.poll(s, 1, 0);
        ++s.wifi_failures; r.poll(s, 2, 0);
        s.ip_ready = true; s.mqtt_enabled = true; s.mqtt_connected = true; s.mqtt_ready = true;
        r.poll(s, 3, 0);
        s.ip_ready = false; s.mqtt_connected = false; ++s.wifi_failures;
        r.poll(s, 1003, 0);
        assert(r.poll(s, 5002, 0).action == Action::None);
        assert(r.poll(s, 5003, 0).action == Action::ConnectWifi);
    }
    // Uses a 64-bit monotonic clock across the legacy 32-bit millis boundary.
    {
        Recovery r;
        auto s = station();
        const uint64_t start = UINT32_MAX - uint64_t{1000};
        r.poll(s, start, 0);
        assert(r.poll(s, start + 60000, 0).action == Action::RestartWifi);
    }
    // Old connection callbacks cannot make the new IP generation ready.
    {
        ConnectionState state;
        state.signals = station();
        assert(state.got_ip());
        state.attach_mqtt();
        assert(state.mqtt_connected());
        state.lost_ip();
        assert(!state.signals.mqtt_connected && state.disconnect_requested);
        assert(state.got_ip());
        state.signals.transport_failed = true;
        assert(!state.mqtt_connected());
        assert(state.signals.transport_failed);
        state.mqtt_disconnected();
        assert(!state.disconnect_requested && state.signals.mqtt_waiting);
        state.begin_reconnect();
        assert(state.mqtt_connected());
    }
    // A delayed got-IP callback while paused/stopped never enables business.
    {
        ConnectionState state;
        state.signals.enabled = true;
        assert(!state.got_ip());
        state.signals.wifi_started = true;
        state.signals.enabled = false;
        assert(!state.got_ip());
        state.attach_mqtt();
        assert(!state.mqtt_connected());
    }
    // Multiple failures between worker snapshots are retained; duplicate lost-IP is idempotent.
    {
        ConnectionState state;
        state.signals = station();
        state.got_ip();
        state.attach_mqtt();
        state.lost_ip();
        const auto generation = state.wifi_generation;
        state.lost_ip();
        assert(state.wifi_generation == generation);
        for (unsigned n = 0; n < 100; ++n) state.mqtt_disconnected();
        assert(state.signals.mqtt_failures == 100);
    }
    // Failed interface restart still consumes its rate budget; no hot-looping APIs.
    {
        Recovery r;
        auto s = station();
        r.poll(s, 0, 0);
        assert(r.poll(s, 60000, 0).action == Action::RestartWifi);
        s.wifi_started = false;
        r.failed(Action::RestartWifi, 60000, 0);
        for (uint64_t now = 60250; now < 180000; now += 250)
            assert(r.poll(s, now, 0).action == Action::None);
        assert(r.poll(s, 180000, 0).action == Action::RestartWifi);
    }
    // Stable online resets retry backoff; recovery timestamps retain their rolling budget.
    {
        Recovery r;
        auto s = station();
        s.ota_busy = true;
        r.poll(s, 0, 0);
        for (unsigned n = 1; n <= 4; ++n) { ++s.wifi_failures; r.poll(s, n, 0); }
        s.ip_ready = true; s.mqtt_enabled = true; s.mqtt_connected = true; s.mqtt_ready = true;
        r.poll(s, 10, 0);
        r.poll(s, 120010, 0);
        s.ip_ready = false; s.mqtt_connected = false; ++s.wifi_failures;
        r.poll(s, 120011, 0);
        assert(r.poll(s, 121010, 0).action == Action::None);
        assert(r.poll(s, 121011, 0).action == Action::ConnectWifi);
    }

    // Transport connection alone never grants readiness; both current QoS1 SUBACKs are required.
    {
        ConnectionState state; state.signals = station(); state.got_ip(); state.attach_mqtt();
        assert(state.mqtt_connected() && !state.signals.mqtt_ready);
        state.subscriptions_requested(21, 22);
        assert(!state.subscription_acknowledged(999, 0));
        assert(!state.subscription_acknowledged(22, 1));
        assert(!state.subscription_acknowledged(22, 1));
        assert(state.subscription_acknowledged(21, 0));
        assert(state.signals.mqtt_ready);
        assert(!state.subscription_acknowledged(21, 0)); // Exactly one ready transition.
        state.lost_ip();
        assert(!state.signals.mqtt_ready && state.subscription_ack_mask == 0);
    }
    // Rejected, malformed or over-granted subscriptions never enable business.
    {
        for (int grant : {-1, 2, 0x80}) {
            ConnectionState state; state.signals = station(); state.got_ip(); state.attach_mqtt();
            state.mqtt_connected(); state.subscriptions_requested(31, 32);
            assert(!state.subscription_acknowledged(31, grant));
            assert(state.signals.mqtt_subscriptions_failed && !state.signals.mqtt_ready);
            assert(!state.subscription_acknowledged(32, 1));
        }
    }
    // Enqueue failure, zero packet id and colliding ids fail the entire session.
    {
        for (auto ids : {std::array<int, 2>{{-1, 12}}, {{0, 12}}, {{12, 12}}}) {
            ConnectionState state; state.signals = station(); state.got_ip(); state.attach_mqtt();
            state.mqtt_connected(); state.subscriptions_requested(ids[0], ids[1]);
            assert(state.signals.mqtt_subscriptions_failed && !state.signals.mqtt_ready);
        }
    }
    // No SUBACK within 30 seconds requests one MQTT disconnect, preserving station IP.
    {
        Recovery r; auto s = station();
        s.ip_ready = true; s.mqtt_enabled = true; s.mqtt_connected = true;
        s.mqtt_connections = 1;
        assert(r.poll(s, 0, 0).action == Action::None);
        assert(r.poll(s, 29999, 0).action == Action::None);
        assert(r.poll(s, 30000, 0).action == Action::DisconnectMqtt);
        assert(r.poll(s, 60000, 0).action == Action::None);
        r.failed(Action::DisconnectMqtt, 60000, 0);
        assert(r.poll(s, 61999, 0).action == Action::None);
        assert(r.poll(s, 62000, 0).action == Action::DisconnectMqtt);
    }
    // A fast reconnect between snapshots gets its own subscription deadline.
    {
        Recovery r; auto s = station();
        s.ip_ready = true; s.mqtt_enabled = true; s.mqtt_connected = true; s.mqtt_connections = 1;
        r.poll(s, 0, 0);
        ++s.mqtt_connections; // Worker may not have seen the short disconnected state.
        assert(r.poll(s, 29000, 0).action == Action::None);
        assert(r.poll(s, 30000, 0).action == Action::None);
        assert(r.poll(s, 59000, 0).action == Action::DisconnectMqtt);
    }
    // A rejected session is discarded promptly; no-IP recovery still has its own budget.
    {
        Recovery r; auto s = station();
        s.ip_ready = true; s.mqtt_enabled = true; s.mqtt_connected = true;
        s.mqtt_subscriptions_failed = true;
        assert(r.poll(s, 0, 0).action == Action::DisconnectMqtt);
        assert(r.poll(s, 180000, 0).action == Action::None);
        s.ip_ready = false; s.mqtt_connected = false;
        r.poll(s, 180001, 0);
        assert(r.poll(s, 240001, 0).action == Action::RestartWifi);
    }
    // Paused mode and a retired session cannot be made ready by delayed SUBACKs.
    {
        ConnectionState state; state.signals = station(); state.got_ip(); state.attach_mqtt();
        state.mqtt_connected(); state.subscriptions_requested(41, 42);
        state.signals.enabled = false;
        assert(!state.subscription_acknowledged(41, 1));
        state.signals.enabled = true; state.mqtt_disconnected(); state.begin_reconnect();
        state.mqtt_connected(); state.subscriptions_requested(51, 52);
        assert(!state.subscription_acknowledged(41, 1));
        assert(!state.subscription_acknowledged(42, 1));
        assert(!state.subscription_acknowledged(51, 1));
        assert(state.subscription_acknowledged(52, 1));
    }
    // A transport that never becomes ready cannot reset accumulated retry backoff.
    {
        Recovery r; auto s = station();
        s.ip_ready = true; s.mqtt_enabled = true; s.mqtt_waiting = true;
        r.poll(s, 0, 0);
        for (unsigned n = 1; n <= 4; ++n) { ++s.mqtt_failures; r.poll(s, n, 0); }
        s.mqtt_connected = true; s.mqtt_waiting = false; s.mqtt_connections = 1;
        assert(r.poll(s, 10, 0).action == Action::None);
        assert(r.poll(s, 120010, 0).action == Action::DisconnectMqtt);
        s.mqtt_connected = false; s.mqtt_waiting = true; ++s.mqtt_failures;
        r.poll(s, 120011, 0);
        assert(r.poll(s, 121011, 0).action == Action::None);
        assert(r.poll(s, 135011, 0).action == Action::ReconnectMqtt);
    }
    std::cout << "22 network recovery test groups passed\n";
}
