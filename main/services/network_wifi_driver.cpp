#include "services/network_wifi_driver.h"

extern "C" {
#include "esp_wifi.h"
#include "sdkconfig.h"
}

#ifndef CONFIG_DESKPET_WIFI_TX_POWER_QDBM
#define CONFIG_DESKPET_WIFI_TX_POWER_QDBM 0
#endif
#if CONFIG_DESKPET_WIFI_TX_POWER_QDBM != 0 && CONFIG_DESKPET_WIFI_TX_POWER_QDBM < 8
#error "Wi-Fi TX power must be 0 (unchanged) or 8..84 quarter-dBm"
#endif

namespace {
// 私有 RAM 快照含联网口令，只复制给 SDK，不输出或持久化。
// 正常运行时重新采样；恢复中途失败则保留快照，避免读取空的驱动默认配置。
struct StationParameters {
    wifi_config_t config{};
    wifi_country_t country{};
    wifi_ps_type_t ps = WIFI_PS_MIN_MODEM;
    wifi_bandwidth_t bandwidth = WIFI_BW_HT20;
    uint8_t protocol = 0;
    int8_t tx_power = 0;
};
StationParameters s_saved;
bool s_restore_pending = false;

// 所有参数读取成功后才替换快照，读取失败不能破坏当前驱动。
esp_err_t capture_parameters(StationParameters &p)
{
    wifi_mode_t mode = WIFI_MODE_NULL;
    esp_err_t e = esp_wifi_get_mode(&mode);
    if (e != ESP_OK) return e;
    if (mode != WIFI_MODE_STA) return ESP_ERR_INVALID_STATE;
    e = esp_wifi_get_config(WIFI_IF_STA, &p.config);
    if (e != ESP_OK) return e;
    if (p.config.sta.ssid[0] == 0) return ESP_ERR_INVALID_STATE;
    if ((e = esp_wifi_get_country(&p.country)) != ESP_OK) return e;
    if ((e = esp_wifi_get_protocol(WIFI_IF_STA, &p.protocol)) != ESP_OK) return e;
    if ((e = esp_wifi_get_bandwidth(WIFI_IF_STA, &p.bandwidth)) != ESP_OK) return e;
    if ((e = esp_wifi_get_ps(&p.ps)) != ESP_OK) return e;
    e = esp_wifi_get_max_tx_power(&p.tx_power);
    // 接口已停止时 SDK 不公开功率值；保留未知标记，不能因此阻止重新启动。
    if (e == ESP_ERR_WIFI_NOT_STARTED) { p.tx_power = -1; return ESP_OK; }
    return e;
}
} // namespace

// 功率单位沿用 SDK 的 0.25 dBm；实际生效值由 health 单独读取，不能用配置代替。
esp_err_t apply_station_tx_power()
{
#if CONFIG_DESKPET_WIFI_TX_POWER_QDBM > 0
    return esp_wifi_set_max_tx_power(CONFIG_DESKPET_WIFI_TX_POWER_QDBM);
#else
    return ESP_OK;
#endif
}

// 同一执行路径覆盖普通 stop/start 和深度重建，统一处理部分失败后的修复。
// 不创建 netif、事件循环或回调；这些对象继续由应用初始化路径拥有。
WifiDriverResult recover_station_driver(bool rebuild, bool (*fence)(WifiDriverStep, bool), bool (*claim)(bool))
{
    using S = WifiDriverStep;
    if (!fence || !claim) return {ESP_ERR_INVALID_ARG, S::None, false};
    if (!fence(S::FenceBefore, false)) return {ESP_ERR_TIMEOUT, S::FenceBefore, false};
    if (!s_restore_pending) {
        StationParameters candidate{};
        const esp_err_t e = capture_parameters(candidate);
        if (e != ESP_OK) return {e, S::Capture, false};
        s_saved = candidate;
    }
    // claim 在参数读取之后执行，取消已经过期的恢复决定或新到达的暂停请求。
    if (!claim(rebuild)) return {ESP_ERR_INVALID_STATE, S::Claim, false};
    s_restore_pending = true;

    // 部分失败后 mailbox 可能仍被隔离，必须从 SDK 核实接口是否实际已启动。
    int8_t probe_power = 0;
    const esp_err_t probe = esp_wifi_get_max_tx_power(&probe_power);
    const bool was_started = probe != ESP_ERR_WIFI_NOT_INIT && probe != ESP_ERR_WIFI_NOT_STARTED;
    esp_err_t e = esp_wifi_stop();
    if (e != ESP_OK && e != ESP_ERR_WIFI_NOT_STARTED && e != ESP_ERR_WIFI_NOT_INIT)
        return {e, S::Stop, false};
    if (!fence(S::FenceStopped, was_started && e == ESP_OK)) return {ESP_ERR_TIMEOUT, S::FenceStopped, false};
    if (rebuild) {
        e = esp_wifi_deinit();
        if (e != ESP_OK && e != ESP_ERR_WIFI_NOT_INIT) return {e, S::Deinit, false};
    }
    // 固定 SDK 的 init 对已初始化驱动幂等；普通恢复也能修复上次 init 失败。
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    if ((e = esp_wifi_init(&init)) != ESP_OK) return {e, S::Init, false};
    if ((e = esp_wifi_set_storage(WIFI_STORAGE_RAM)) != ESP_OK) return {e, S::Storage, false};
    if ((e = esp_wifi_set_mode(WIFI_MODE_STA)) != ESP_OK) return {e, S::Mode, false};
    if ((e = esp_wifi_set_config(WIFI_IF_STA, &s_saved.config)) != ESP_OK) return {e, S::Config, false};
    if ((e = esp_wifi_set_country(&s_saved.country)) != ESP_OK) return {e, S::Country, false};
    if ((e = esp_wifi_set_protocol(WIFI_IF_STA, s_saved.protocol)) != ESP_OK) return {e, S::Protocol, false};
    if ((e = esp_wifi_set_bandwidth(WIFI_IF_STA, s_saved.bandwidth)) != ESP_OK) return {e, S::Bandwidth, false};
    if ((e = esp_wifi_set_ps(s_saved.ps)) != ESP_OK) return {e, S::PowerSave, false};
    if ((e = esp_wifi_start()) != ESP_OK) return {e, S::Start, false};
    // max_tx_power 只能在 start 后设置；基线恢复采样值，对照版使用唯一覆盖项。
#if CONFIG_DESKPET_WIFI_TX_POWER_QDBM > 0
    const esp_err_t power_error = apply_station_tx_power();
#else
    const esp_err_t power_error = s_saved.tx_power >= 8 ? esp_wifi_set_max_tx_power(s_saved.tx_power) : ESP_OK;
#endif
    if (!fence(S::FenceStarted, true)) return {ESP_ERR_TIMEOUT, S::FenceStarted, false};
    s_restore_pending = false;
    if (power_error != ESP_OK) return {power_error, S::TxPower, true};
    return {ESP_OK, S::Complete, true};
}

// 日志和持久化使用同一阶段名称；越界数据只输出 unknown。
const char *wifi_driver_step_name(WifiDriverStep step)
{
    static const char *const names[] = {
        "none", "fence_before", "capture", "claim", "stop", "fence_stopped", "deinit", "init",
        "storage", "mode", "config", "country", "protocol", "bandwidth", "power_save", "start",
        "tx_power", "fence_started", "complete"
    };
    const unsigned n = static_cast<unsigned>(step);
    return n < sizeof(names) / sizeof(names[0]) ? names[n] : "unknown";
}
