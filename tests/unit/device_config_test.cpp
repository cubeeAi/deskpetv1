#include "services/device_config.h"

#include <cstdlib>
#include <iostream>
#include <stdexcept>

// 验证真实配置更新结果；失败时输出原因并终止当前测试组。
static void require(bool condition, const char *message)
{
    if (!condition) throw std::runtime_error(message);
}

// Wi-Fi 保存必须保留终端已下发的位置、时区和天气主题；切换开放网络不可继承旧密码。
static void test_wifi_only_update()
{
    DeviceConfig config;
    config.city = "东京"; config.latitude = "35.68"; config.longitude = "139.76";
    config.tz = "Asia/Tokyo"; config.weather_theme = "modern";
    config.ssid = "old-network"; config.pass = "old-password";
    std::string error;
    require(set_wifi_credentials(&config, "新的网络", "new-password", &error), "valid Wi-Fi accepted");
    require(config.ssid == "新的网络" && config.pass == "new-password", "Wi-Fi credentials updated");
    require(config.city == "东京" && config.latitude == "35.68" && config.longitude == "139.76" &&
            config.tz == "Asia/Tokyo" && config.weather_theme == "modern", "business settings preserved");
    require(set_wifi_credentials(&config, "open-network", "", &error) && config.pass.empty(), "open network clears previous password");
}

// 校验 ESP32 的字节长度和密码边界，非法输入不得产生部分更新。
static void test_wifi_validation()
{
    DeviceConfig config;
    config.ssid = "prior"; config.pass = "prior-password";
    config.tz.clear();
    std::string error;
    for (const auto &ssid : {std::string(), std::string(33, 'x'), std::string("a\0b", 3)}) {
        require(!set_wifi_credentials(&config, ssid, "password", &error), "invalid SSID rejected");
        require(config.ssid == "prior" && config.pass == "prior-password" && config.tz.empty(), "invalid SSID preserves prior state");
    }
    for (const auto &password : {std::string("short"), std::string(64, 'z'), std::string("abcd\0efgh", 9)}) {
        require(!set_wifi_credentials(&config, "network", password, &error), "invalid password rejected");
        require(config.ssid == "prior" && config.pass == "prior-password", "invalid password preserves prior credentials");
    }
    require(set_wifi_credentials(&config, std::string(32, 'n'), std::string(63, 'p'), &error), "maximum SSID and passphrase accepted");
    require(config.tz == "Asia/Shanghai", "empty timezone defaults to Beijing on save");
    require(set_wifi_credentials(&config, "network", std::string(64, 'a'), &error), "64-digit hexadecimal PSK accepted");
}

// 缺省时区必须为 UTC+8，并继续尊重显式 UTC、境外时区及旧 POSIX 规则。
static void test_timezone_defaults()
{
    require(DeviceConfig{}.tz == "Asia/Shanghai", "fresh configuration uses Beijing timezone");
    require(DeviceConfig{}.city == "北京" && DeviceConfig{}.latitude == "39.90469" &&
            DeviceConfig{}.longitude == "116.40717", "fresh configuration uses Beijing location");
    DeviceConfig legacy;
    legacy.city = "旧位置"; legacy.latitude.clear(); legacy.longitude.clear(); legacy.tz.clear();
    apply_config_defaults(&legacy);
    require(legacy.city == "北京" && legacy.latitude == "39.90469" && legacy.longitude == "116.40717" &&
            legacy.tz == "Asia/Shanghai", "legacy missing location migrates to Beijing defaults");
    legacy.city = "东京"; legacy.latitude = "35.68"; legacy.longitude = "139.76"; legacy.tz = "Asia/Tokyo";
    apply_config_defaults(&legacy);
    require(legacy.city == "东京" && legacy.latitude == "35.68" && legacy.longitude == "139.76" &&
            legacy.tz == "Asia/Tokyo", "complete terminal location remains unchanged");
    require(resolve_posix_timezone("") == "CST-8", "unset timezone uses UTC+8");
    require(resolve_posix_timezone("Asia/Shanghai") == "CST-8", "Shanghai timezone maps to UTC+8");
    require(resolve_posix_timezone("UTC") == "UTC0", "explicit UTC remains UTC");
    require(resolve_posix_timezone("Asia/Tokyo") == "JST-9", "explicit Tokyo timezone preserved");
    require(resolve_posix_timezone("EST5EDT,M3.2.0/2,M11.1.0/2") == "EST5EDT,M3.2.0/2,M11.1.0/2", "legacy POSIX rules preserved");
}

// 验证五档全部阈值及相邻边界，不将原始 RSSI 误当成连接状态。
static void test_wifi_signal_levels()
{
    require(wifi_signal_level(-30) == 5 && wifi_signal_level(-50) == 5, "five bars at -50 dBm and stronger");
    require(wifi_signal_level(-51) == 4 && wifi_signal_level(-60) == 4, "four bars range");
    require(wifi_signal_level(-61) == 3 && wifi_signal_level(-70) == 3, "three bars range");
    require(wifi_signal_level(-71) == 2 && wifi_signal_level(-80) == 2, "two bars range");
    require(wifi_signal_level(-81) == 1 && wifi_signal_level(-100) == 1, "one bar range");
}

// 运行配置更新、时区与信号档位回归，无需设备、真实凭据或网络。
int main()
{
    try {
        test_wifi_only_update(); test_wifi_validation(); test_timezone_defaults(); test_wifi_signal_levels();
        std::cout << "4 device configuration test groups passed\n";
        return EXIT_SUCCESS;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return EXIT_FAILURE;
    }
}
