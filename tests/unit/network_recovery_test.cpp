#include "services/network_recovery.h"
#include "services/network_diagnostics.h"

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

// 按真实事件顺序推进关联和 DHCP；暂停、停止和恢复门控仍可拒绝事件。
bool acquire_ip(ConnectionState &state)
{
    state.associated();
    return state.got_ip();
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
        assert(acquire_ip(state));
        state.attach_mqtt();
        assert(state.mqtt_connected());
        state.lost_ip();
        assert(!state.signals.mqtt_connected && state.disconnect_requested);
        assert(acquire_ip(state));
        state.signals.transport_failed = true;
        assert(!state.mqtt_connected());
        assert(state.signals.transport_failed);
        state.mqtt_disconnected();
        assert(!state.disconnect_requested && state.signals.mqtt_waiting);
        assert(state.begin_reconnect(state.wifi_generation));
        assert(state.mqtt_connected());
    }
    // A delayed got-IP callback while paused/stopped never enables business.
    {
        ConnectionState state;
        state.signals.enabled = true;
        assert(!acquire_ip(state));
        state.signals.wifi_started = true;
        state.signals.enabled = false;
        assert(!acquire_ip(state));
        state.attach_mqtt();
        assert(!state.mqtt_connected());
    }
    // Multiple failures between worker snapshots are retained; duplicate lost-IP is idempotent.
    {
        ConnectionState state;
        state.signals = station();
        acquire_ip(state);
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
        ConnectionState state; state.signals = station(); acquire_ip(state); state.attach_mqtt();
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
            ConnectionState state; state.signals = station(); acquire_ip(state); state.attach_mqtt();
            state.mqtt_connected(); state.subscriptions_requested(31, 32);
            assert(!state.subscription_acknowledged(31, grant));
            assert(state.signals.mqtt_subscriptions_failed && !state.signals.mqtt_ready);
            assert(!state.subscription_acknowledged(32, 1));
        }
    }
    // Enqueue failure, zero packet id and colliding ids fail the entire session.
    {
        for (auto ids : {std::array<int, 2>{{-1, 12}}, {{0, 12}}, {{12, 12}}}) {
            ConnectionState state; state.signals = station(); acquire_ip(state); state.attach_mqtt();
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
        ConnectionState state; state.signals = station(); acquire_ip(state); state.attach_mqtt();
        state.mqtt_connected(); state.subscriptions_requested(41, 42);
        state.signals.enabled = false;
        assert(!state.subscription_acknowledged(41, 1));
        state.signals.enabled = true; state.mqtt_disconnected(); assert(state.begin_reconnect(state.wifi_generation));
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
    // 至少一次普通恢复且连续无 IP 达三分钟才升级，同轮优先级和预算均有边界。
    {
        Recovery r; auto s = station();
        r.poll(s, 0, 0);
        assert(r.poll(s, 60000, 0).action == Action::RestartWifi);
        ++s.wifi_restart_attempts;
        assert(r.poll(s, 179999, 0).action != Action::RebuildWifi);
        assert(r.poll(s, 180000, 0).action == Action::RebuildWifi);
        assert(r.poll(s, 180001, 0).action != Action::RebuildWifi);
        for (uint64_t now = 180250; now < 780000; now += 250)
            assert(r.poll(s, now, 0).action != Action::RebuildWifi);
        assert(r.poll(s, 780000, 0).action == Action::RebuildWifi);
    }
    // 没有真正执行过普通恢复时，不能仅凭一个陈旧的离线时钟直接卸载驱动。
    {
        Recovery r; auto s = station();
        r.poll(s, 0, 0);
        assert(r.poll(s, 60000, 0).action == Action::RestartWifi);
        assert(r.poll(s, 180000, 0).action == Action::RestartWifi);
    }
    // 新关联是真实进展，给 DHCP 六十秒；等待期间既不重连也不重建驱动。
    {
        Recovery r; auto s = station();
        r.poll(s, 0, 0); r.poll(s, 60000, 0); ++s.wifi_restart_attempts;
        s.wifi_associated = true; ++s.wifi_associations;
        assert(r.poll(s, 179000, 0).action == Action::None);
        assert(r.poll(s, 238999, 0).action == Action::None);
        assert(r.poll(s, 239000, 0).action == Action::RebuildWifi);
    }
    // 获得 IP、OTA 和暂停分别阻止升级；MQTT 故障不能触发新的深度恢复。
    {
        for (unsigned protection = 0; protection < 3; ++protection) {
            Recovery r; auto s = station(); r.poll(s, 0, 0); r.poll(s, 60000, 0);
            ++s.wifi_restart_attempts;
            if (protection == 0) s.ip_ready = true;
            if (protection == 1) s.ota_busy = true;
            if (protection == 2) s.enabled = false;
            assert(r.poll(s, 180000, 0).action != Action::RebuildWifi);
        }
        Recovery r; auto s = station(); s.ip_ready = true; s.wifi_restart_attempts = 4;
        r.poll(s, 0, 0);
        for (uint64_t now = 180000; now < 86400000; now += 30000) {
            ++s.mqtt_failures;
            const auto a = r.poll(s, now, 0).action;
            assert(a != Action::RebuildWifi && a != Action::RestartWifi);
        }
    }
    // 失败的重建仍消耗预算；短暂上线和暂停也不能重置十分钟冷却。
    {
        Recovery r; auto s = station(); r.poll(s, 0, 0); r.poll(s, 60000, 0);
        ++s.wifi_restart_attempts;
        assert(r.poll(s, 180000, 0).action == Action::RebuildWifi);
        r.failed(Action::RebuildWifi, 180000, 0);
        s.ip_ready = true; r.poll(s, 181000, 0);
        s.ip_ready = false; r.poll(s, 182000, 0);
        s.enabled = false; r.poll(s, 183000, 0);
        s.enabled = true; r.poll(s, 184000, 0);
        ++s.wifi_restart_attempts;
        for (uint64_t now = 184250; now < 780000; now += 250)
            assert(r.poll(s, now, 0).action != Action::RebuildWifi);
    }
    // 恢复过程中旧 START、关联、IP 和 MQTT 回调不能重新启用业务。
    {
        ConnectionState state; state.signals = station();
        assert(state.begin_wifi_recovery(true));
        state.signals.wifi_started = true; // 即使迟到 START 误设标志，恢复门控仍阻止旧 IP。
        state.associated();
        assert(!state.got_ip() && !state.mqtt_connected());
        state.finish_wifi_recovery(false);
        assert(state.wifi_recovering && !acquire_ip(state));
        assert(state.begin_wifi_recovery(false));
        state.finish_wifi_recovery(true);
        assert(!state.wifi_recovering && acquire_ip(state));
        assert(state.signals.wifi_rebuild_attempts == 1 && state.signals.wifi_restart_attempts == 1);
    }
    // 决定过期或主任务已申请暂停时，不允许接管当前连接。
    {
        ConnectionState state; state.signals = station(); acquire_ip(state);
        const auto generation = state.wifi_generation;
        assert(!state.begin_wifi_recovery(true));
        assert(state.signals.ip_ready && state.wifi_generation == generation);
        state.lost_ip(); state.signals.enabled = false;
        assert(!state.begin_wifi_recovery(true));
    }
    // 已决定重连后短暂丢 IP 或进入配网，旧请求不能消耗新连接的机会。
    {
        ConnectionState s; s.signals = station(); assert(acquire_ip(s)); s.attach_mqtt();
        s.mqtt_disconnected();
        const auto old = s.wifi_generation;
        s.lost_ip();
        assert(!s.begin_reconnect(s.wifi_generation));
        assert(acquire_ip(s) && !s.begin_reconnect(old) && s.signals.mqtt_waiting);
        s.signals.enabled = false;
        assert(!s.begin_reconnect(s.wifi_generation));
        s.signals.enabled = true;
        assert(s.begin_reconnect(s.wifi_generation));
        assert(!s.begin_reconnect(s.wifi_generation));
        assert(s.mqtt_connected());
        s.subscriptions_requested(71, 72);
        assert(!s.subscription_acknowledged(71, 1));
        assert(s.subscription_acknowledged(72, 1));
        assert(!s.begin_reconnect(old) && s.signals.mqtt_ready);
    }
    // 启动等待到期后，原关联仍享有独立的 DHCP 预算，迟到的有效 IP 可以正常启动 MQTT。
    {
        Recovery recovery;
        ConnectionState s; s.signals = station();
        assert(recovery.poll(s.signals, 0, 0).action == Action::ConnectWifi);
        assert(s.associated());
        for (uint64_t now = 14900; now <= 65000; now += 100)
            assert(recovery.poll(s.signals, now, 0).action == Action::None);
        assert(s.got_ip());
        s.attach_mqtt();
        assert(s.mqtt_connected());
        assert(recovery.poll(s.signals, 65001, 0).action == Action::None);
    }
    // 冷启动和首次认证失败不算离线。一次无线掉线跨越多次连接失败，只保留最初证据。
    {
        net_diag_t d{};
        net_report_t r{};
        net_diag_lost(&d, 5, NET_LOSS_WIFI, 2);
        assert(net_diag_ready(&d, 30) && !net_diag_peek(&d, 30, &r));
        net_diag_lost(&d, 100, NET_LOSS_WIFI, 8);
        net_diag_lost(&d, 150, NET_LOSS_IP, 0);
        net_diag_lost(&d, 300, NET_LOSS_WIFI, 201);
        net_diag_error(&d, 330, 1, 104, 7, 0);
        net_diag_error(&d, 400, 2, 0, 0, 5);
        assert(!net_diag_peek(&d, 500, &r));
        assert(net_diag_ready(&d, 30100) && net_diag_ready(&d, 30101));
        assert(net_diag_peek(&d, 30101, &r));
        assert(r.offline_ms == 30000 && r.wifi_reason == 8 && r.cause == NET_LOSS_WIFI);
        assert(r.mqtt_error == 1 && r.socket_errno == 104 && r.tls_error == 7 && !r.connack);
        char json[384];
        assert(net_diag_json(&r, 42, 1790899200000ULL, json, sizeof(json)));
        assert(strstr(json, "\"eventId\":\"networkRecovered\"") && strstr(json, "\"offlineMs\":30000"));
        assert(!net_diag_json(&r, 42, 10, json, 20));
        assert(!net_diag_peek(&d, 32100, &r) && net_diag_peek(&d, 32101, &r));
        net_diag_sent(&d, r.sequence);
        assert(!net_diag_peek(&d, 35000, &r));
    }
    // TCP 错误可以先于断开，过期错误不得污染下一轮。起始时刻跨越 32 位毫秒回绕。
    {
        net_diag_t d{};
        net_report_t r{};
        const uint64_t t = UINT32_MAX;
        assert(net_diag_ready(&d, 0));
        net_diag_error(&d, t - 30, 1, 110, 0, 0);
        net_diag_lost(&d, t, NET_LOSS_MQTT, 0);
        assert(net_diag_ready(&d, t + 5800) && net_diag_peek(&d, t + 5800, &r));
        assert(r.socket_errno == 110 && r.offline_ms == 5800 && r.wifi_reason == 0);
        net_diag_error(&d, t + 6000, 1, 104, 0, 0);
        net_diag_lost(&d, t + 9000, NET_LOSS_IP, 0);
        assert(net_diag_ready(&d, t + 9100));
        net_diag_sent(&d, r.sequence);
        assert(net_diag_peek(&d, t + 9100, &r) && r.cause == NET_LOSS_IP && r.socket_errno == 0);
        assert(!r.mqtt_error && r.offline_ms == 100 && r.sequence == 2);
    }
    std::cout << "33 network recovery test groups passed\n";
}
