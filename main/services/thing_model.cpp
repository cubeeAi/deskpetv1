#include "services/thing_model.h"
#include "services/mood_controller.h"

#include <cmath>
#include <cstring>

namespace thing_model {
namespace {
// 固件已实现的时区及其夏令时规则；不支持的 IANA 名称必须明确拒绝。
struct TimezoneAlias { const char *iana; const char *posix; };
constexpr TimezoneAlias kAliases[] = {
    {"Asia/Shanghai", "CST-8"}, {"Asia/Chongqing", "CST-8"}, {"Asia/Harbin", "CST-8"},
    {"Asia/Urumqi", "CST-6"}, {"PRC", "CST-8"}, {"Asia/Tokyo", "JST-9"},
    {"Asia/Seoul", "KST-9"}, {"Asia/Singapore", "SGT-8"}, {"Asia/Hong_Kong", "HKT-8"},
    {"Asia/Taipei", "CST-8"}, {"Asia/Kolkata", "IST-5:30"}, {"Asia/Calcutta", "IST-5:30"},
    {"Europe/London", "GMT0BST,M3.5.0/1,M10.5.0/2"},
    {"America/New_York", "EST5EDT,M3.2.0/2,M11.1.0/2"},
    {"America/Los_Angeles", "PST8PDT,M3.2.0/2,M11.1.0/2"}, {"UTC", "UTC0"}, {"Etc/UTC", "UTC0"},
};

// 检查 JSON 数字为有限值且在指定闭区间内，不将字符串自动转换为数字。
bool number(const cJSON *value, double minimum, double maximum)
{
    return cJSON_IsNumber(value) && std::isfinite(value->valuedouble) &&
           value->valuedouble >= minimum && value->valuedouble <= maximum;
}

// 按 Unicode 字符校验模型长度，同时拒绝非法 UTF-8；中文不按三个字节消耗三个字符。
bool text(const cJSON *value, size_t maximum, bool nonempty = false)
{
    if (!cJSON_IsString(value) || !value->valuestring || (nonempty && !value->valuestring[0])) return false;
    const auto *bytes = reinterpret_cast<const unsigned char *>(value->valuestring);
    size_t count = 0;
    while (*bytes) {
        unsigned code = *bytes++;
        size_t extra = 0;
        if (code >= 0xc2 && code <= 0xdf) { code &= 0x1f; extra = 1; }
        else if (code >= 0xe0 && code <= 0xef) { code &= 0x0f; extra = 2; }
        else if (code >= 0xf0 && code <= 0xf4) { code &= 0x07; extra = 3; }
        else if (code >= 0x80) return false;
        for (size_t i = 0; i < extra; ++i) {
            if ((*bytes & 0xc0) != 0x80) return false;
            code = (code << 6) | (*bytes++ & 0x3f);
        }
        if ((extra == 1 && code < 0x80) || (extra == 2 && code < 0x800) || (extra == 3 && code < 0x10000) ||
            (code >= 0xd800 && code <= 0xdfff) || code > 0x10ffff || ++count > maximum) return false;
    }
    return true;
}

// 校验天气共有字段，区分当前温度与预报的最高、最低温度。
bool weather_fields(const cJSON *value, bool forecast)
{
    const auto *humidity = cJSON_GetObjectItemCaseSensitive(value, "humidity");
    if (!cJSON_IsObject(value) || !text(cJSON_GetObjectItemCaseSensitive(value, "weatherMain"), 64, true) ||
        !text(cJSON_GetObjectItemCaseSensitive(value, "weatherDesc"), 256) ||
        !number(humidity, 0, 100) || std::floor(humidity->valuedouble) != humidity->valuedouble) return false;
    const char *first = forecast ? "tempMin" : "temperature";
    const char *second = forecast ? "tempMax" : "feelsLike";
    return number(cJSON_GetObjectItemCaseSensitive(value, first), -1000, 1000) &&
           number(cJSON_GetObjectItemCaseSensitive(value, second), -1000, 1000);
}
}

const char *posix_timezone(const std::string &iana)
{
    for (const auto &alias : kAliases) if (iana == alias.iana) return alias.posix;
    return nullptr;
}

bool read_mood(const cJSON *value, int *mood)
{
    if (!mood || !cJSON_IsString(value)) return false;
    // 顺序与本地 Mood 枚举一致，保持表情控制和状态上报共用同一组值。
    constexpr const char *moods[] = {"normal", "happy", "surprised", "sleepy", "angry", "sad", "excited", "love", "suspicious", "random"};
    static_assert(sizeof(moods) / sizeof(moods[0]) == MOOD_RANDOM + 1);
    for (int i = 0; i <= MOOD_RANDOM; ++i) if (std::strcmp(value->valuestring, moods[i]) == 0) { *mood = i; return true; }
    return false;
}

bool read_location(const cJSON *value, Location *location)
{
    if (!location || !cJSON_IsObject(value)) return false;
    for (const cJSON *field = value->child; field; field = field->next) {
        if (std::strcmp(field->string, "city") && std::strcmp(field->string, "latitude") &&
            std::strcmp(field->string, "longitude") && std::strcmp(field->string, "timezone")) return false;
    }
    const auto *city = cJSON_GetObjectItemCaseSensitive(value, "city");
    const auto *latitude = cJSON_GetObjectItemCaseSensitive(value, "latitude");
    const auto *longitude = cJSON_GetObjectItemCaseSensitive(value, "longitude");
    const auto *timezone = cJSON_GetObjectItemCaseSensitive(value, "timezone");
    if ((city && !text(city, 64)) || !number(latitude, -90, 90) || !number(longitude, -180, 180) ||
        !text(timezone, 64, true) || !posix_timezone(timezone->valuestring)) return false;
    *location = {city ? city->valuestring : "", latitude->valuedouble, longitude->valuedouble, timezone->valuestring};
    return true;
}

bool valid_weather(const cJSON *payload)
{
    if (!weather_fields(payload, false) || !text(cJSON_GetObjectItemCaseSensitive(payload, "city"), 64) ||
        !text(cJSON_GetObjectItemCaseSensitive(payload, "timezone"), 64, true)) return false;
    const auto *forecast = cJSON_GetObjectItemCaseSensitive(payload, "weatherForecast");
    const auto *days = cJSON_GetObjectItemCaseSensitive(forecast, "days");
    if (!cJSON_IsArray(days) || cJSON_GetArraySize(days) > 3) return false;
    for (const auto *day = days->child; day; day = day->next) {
        const auto *date = cJSON_GetObjectItemCaseSensitive(day, "date");
        if (!weather_fields(day, true) || !text(date, 10, true) || std::strlen(date->valuestring) != 10 ||
            date->valuestring[4] != '-' || date->valuestring[7] != '-') return false;
        for (size_t i = 0; i < 10; ++i) if (i != 4 && i != 7 && (date->valuestring[i] < '0' || date->valuestring[i] > '9')) return false;
    }
    return true;
}
}
