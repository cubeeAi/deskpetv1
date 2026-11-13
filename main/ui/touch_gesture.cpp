#include "ui/touch_gesture.h"

// 按压只产生一个动作；释放时补判十秒阈值，防止忙碌的主循环漏过临界采样。
TouchAction TouchGesture::update(bool pressed, uint32_t now)
{
    if (pressed && !pressed_) {
        pressed_ = true;
        config_emitted_ = false;
        started_at_ = now;
        return TouchAction::None;
    }
    if (!pressed_) return TouchAction::None;
    const uint32_t duration = now - started_at_;
    if (pressed) {
        if (!config_emitted_ && duration >= kConfigTouchHoldMs) {
            config_emitted_ = true;
            last_duration_ = duration;
            return TouchAction::EnterConfig;
        }
        return TouchAction::None;
    }
    pressed_ = false;
    last_duration_ = duration;
    if (config_emitted_) return TouchAction::None;
    if (duration >= kConfigTouchHoldMs) return TouchAction::EnterConfig;
    if (duration >= kPageHoldMs) return TouchAction::PageLongPress;
    return TouchAction::Tap;
}
