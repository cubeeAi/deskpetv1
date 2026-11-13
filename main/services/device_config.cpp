#include "services/device_config.h"
#include "services/thing_model.h"

#include <algorithm>

// 先完成所有校验，再替换联网信息，避免失败请求修改已保存的业务设置。
bool set_wifi_credentials(DeviceConfig *config, const std::string &ssid, const std::string &password, std::string *error)
{
    if (error) error->clear();
    if (!config || ssid.empty() || ssid.size() > 32 || ssid.find('\0') != std::string::npos) {
        if (error) *error = "Wi-Fi 名称需为 1～32 字节。";
        return false;
    }
    const bool hex_psk = password.size() == 64 && std::all_of(password.begin(), password.end(), [](unsigned char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    });
    if (password.find('\0') != std::string::npos ||
        (!password.empty() && !hex_psk && (password.size() < 8 || password.size() > 63))) {
        if (error) *error = "Wi-Fi 密码需为 8～63 字节或 64 位十六进制密钥；开放网络留空。";
        return false;
    }
    config->ssid = ssid;
    config->pass = password;
    apply_config_defaults(config);
    return true;
}

// 默认坐标作为缺失位置的整组替代，避免旧城市名称与北京经纬度混合。
void apply_config_defaults(DeviceConfig *config)
{
    if (!config) return;
    if (config->latitude.empty() || config->longitude.empty()) {
        config->city = "北京";
        config->latitude = "39.90469";
        config->longitude = "116.40717";
    }
    if (config->tz.empty()) config->tz = "Asia/Shanghai";
}

// 五档统一边界供设备扫描结果使用，手机直接显示档位，避免两端阈值漂移。
int wifi_signal_level(int rssi)
{
    if (rssi >= -50) return 5;
    if (rssi >= -60) return 4;
    if (rssi >= -70) return 3;
    if (rssi >= -80) return 2;
    return 1;
}

// 系统 TZ 使用 POSIX 格式；北京时间的负号表示本地时间比 UTC 快八小时。
std::string resolve_posix_timezone(const std::string &timezone)
{
    if (timezone.empty()) return "CST-8";
    if (const char *rule = thing_model::posix_timezone(timezone)) return rule;
    return timezone;
}
