#pragma once

#include <cstdint>

// 前九项是可绘制的表情；随心是控制模式，不能作为绘图枚举使用。
enum Mood : int {
    MOOD_NORMAL = 0,
    MOOD_HAPPY,
    MOOD_SURPRISED,
    MOOD_SLEEPY,
    MOOD_ANGRY,
    MOOD_SAD,
    MOOD_EXCITED,
    MOOD_LOVE,
    MOOD_SUSPICIOUS,
    MOOD_RANDOM,
};

// 管理终端选定的情绪和屏幕实际表情；随心计时独立于页面与天气刷新。
class MoodController {
public:
    // 应用固定情绪或立即开启随心；随机输入来自设备 RNG，无效枚举不改变状态。
    bool select(int mood, uint32_t now_ms, uint32_t choice, uint32_t interval);

    // 返回用于遥测和触摸循环的情绪，随心运行期间始终返回 MOOD_RANDOM。
    int selected() const { return selected_; }

    // 返回 OLED 绘制的实际表情，始终是前九个固定枚举之一。
    int displayed() const { return displayed_; }

    // 判断随心是否到期；无符号时间差保证毫秒计数回绕后仍能切换。
    bool due(uint32_t now_ms) const;

    // 到期时选择不同表情并重新随机等待 5～10 秒；未到期或固定模式返回 false。
    bool tick(uint32_t now_ms, uint32_t choice, uint32_t interval);

private:
    // 排除正在显示的表情，并用两个独立随机输入决定下一表情和闭区间等待时间。
    void randomize(uint32_t now_ms, uint32_t choice, uint32_t interval);

    int selected_ = MOOD_NORMAL;
    int displayed_ = MOOD_NORMAL;
    uint32_t changed_at_ms_ = 0;
    uint32_t interval_ms_ = 5000;
};
