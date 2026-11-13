#pragma once

#include <string>
#include <cstdint>

// 一次性配网请求的来源；保存到普通配置 NVS，独立于 Wi-Fi 和只读出厂身份。
enum class ConfigModeRequest : uint8_t { None = 0, TouchHold = 1, RemoteCommand = 2 };

// 保存 Wi-Fi 与终端下发的业务配置；本地配网仅更新联网凭据，不清除位置和天气设置。
struct DeviceConfig {
    std::string ssid;
    std::string pass;
    std::string city = "北京";
    std::string latitude = "39.90469";
    std::string longitude = "116.40717";
    std::string tz = "Asia/Shanghai";
    std::string weather_theme = "classic";
};

// 校验并更新候选配置的 Wi-Fi；失败时配置不变，空密码明确表示开放网络。
bool set_wifi_credentials(DeviceConfig *config, const std::string &ssid, const std::string &password, std::string *error);

// 为旧版缺失位置或时区的配置补上北京默认值，已配置的完整位置保持不变。
void apply_config_defaults(DeviceConfig *config);

// 将扫描或已连接网络的 RSSI 映射为 1～5 档，断开连接由独立连接状态表示。
int wifi_signal_level(int rssi);

// 将 IANA 时区映射为系统规则；未配置时采用北京时间，保留旧版显式 POSIX 配置。
std::string resolve_posix_timezone(const std::string &timezone);
