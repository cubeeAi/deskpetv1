#pragma once

#include <cstdint>

constexpr uint32_t kPageHoldMs = 3000;
constexpr uint32_t kConfigPromptDelayMs = 5000;
constexpr uint32_t kConfigTouchHoldMs = 10000;

enum class TouchAction { None, Tap, PageLongPress, EnterConfig };

// 将触摸电平转换为页面或配网手势；页面长按在松手时执行，避免抢先消费十秒配网操作。
class TouchGesture {
public:
    // 接收采样电平和毫秒计数，返回一次性手势；持续按住满十秒可直接触发配网。
    TouchAction update(bool pressed, uint32_t now);
    // 返回是否仍按住，用于暂停单击处理及显示长按提示。
    bool pressed() const { return pressed_; }
    // 返回当前按压已持续的毫秒数，支持系统毫秒计数回绕。
    uint32_t elapsed(uint32_t now) const { return pressed_ ? now - started_at_ : 0; }
    // 返回最近手势的实际按压时长，不含单击/双击识别的等待时间。
    uint32_t last_duration() const { return last_duration_; }
    // 五秒前保持业务画面，避开三秒页面长按；配网触发后停止计时，等待重启。
    bool showing_hold(uint32_t now) const { return pressed_ && !config_emitted_ && elapsed(now) >= kConfigPromptDelayMs; }

private:
    bool pressed_ = false;
    bool config_emitted_ = false;
    uint32_t started_at_ = 0;
    uint32_t last_duration_ = 0;
};
