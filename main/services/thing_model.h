#pragma once

#include <string>
#include "cJSON.h"

namespace thing_model {
// 保存整组位置校验结果；与本地 DeviceConfig 分离，便于先验证再一次持久化。
struct Location {
    std::string city;
    double latitude = 0;
    double longitude = 0;
    std::string timezone;
};

// 将受支持的 IANA 时区映射为 libc 的 POSIX 规则；未知值返回 nullptr，避免静默显示 UTC。
const char *posix_timezone(const std::string &iana);
// 按新版读写枚举解析情绪，成功返回本地 Mood 值；不接受旧 idle/confused 别名。
bool read_mood(const cJSON *value, int *mood);
// 验证完整 location 对象；失败不修改输出，省略 city 时使用空名称，拒绝局部或子字段写入。
bool read_location(const cJSON *value, Location *location);
// 验证天气成功响应及 0～3 天预报；非法数值、超限文字和缺字段均返回 false。
bool valid_weather(const cJSON *payload);
}
