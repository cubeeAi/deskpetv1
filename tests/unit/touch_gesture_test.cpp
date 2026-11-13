#include "ui/touch_gesture.h"

#include <iostream>
#include <limits>
#include <stdexcept>

// 根据手势对外输出断言边界行为，不依赖设备 GPIO 或页面实现。
static void require(bool condition, const char *message)
{
    if (!condition) throw std::runtime_error(message);
}

// 页面长按只在松手时触发，临界值不会提前执行页面或配网动作。
static void test_release_boundaries()
{
    for (uint32_t duration : {0U, 799U, 2999U, 3000U, 4999U, 5000U, 9999U, 10000U, 15000U}) {
        TouchGesture touch;
        require(touch.update(true, 100) == TouchAction::None, "press does not trigger actions");
        const TouchAction expected = duration < 3000 ? TouchAction::Tap :
            duration < 10000 ? TouchAction::PageLongPress : TouchAction::EnterConfig;
        require(touch.update(false, 100 + duration) == expected, "release classifies exact duration");
        require(touch.last_duration() == duration && !touch.pressed(), "duration excludes debounce wait");
        require(touch.update(false, 20000) == TouchAction::None, "release fires only once");
    }
}

// 十秒持续触摸不执行页面长按，阈值到达时仅配网一次，松手不会再切换页面。
static void test_held_config_once()
{
    TouchGesture touch;
    touch.update(true, 1000);
    require(!touch.showing_hold(1800) && !touch.showing_hold(4000) &&
            !touch.showing_hold(5999) && touch.showing_hold(6000), "keep normal page until five seconds, after page-hold threshold");
    for (uint32_t duration = 20; duration < 10000; duration += 20) {
        require(touch.update(true, 1000 + duration) == TouchAction::None, "held key does not execute page operation");
    }
    require(touch.update(true, 11000) == TouchAction::EnterConfig, "config fires while held at ten seconds");
    require(!touch.showing_hold(11000), "countdown stops after config fires");
    require(touch.update(true, 12000) == TouchAction::None, "holding longer does not request again");
    require(touch.update(false, 12010) == TouchAction::None, "release cannot execute a second action");
    require(touch.update(true, 13000) == TouchAction::None &&
            touch.update(false, 13100) == TouchAction::Tap, "new gesture still works after failed or completed config attempt");
}

// 稀疏采样与毫秒计数回绕时仍保持十秒阈值，避免设备长时间运行后无法配网。
static void test_sparse_and_wrap()
{
    const uint32_t start = std::numeric_limits<uint32_t>::max() - 5000;
    TouchGesture touch;
    touch.update(true, start);
    require(touch.elapsed(start + 9999) == 9999, "hold duration works across timer wrap");
    require(touch.update(true, start + 9999) == TouchAction::None, "wrap does not trigger early");
    require(touch.update(false, start + 10000) == TouchAction::EnterConfig, "release after skipped sample still enters config");
    TouchGesture sparse;
    sparse.update(true, 0);
    require(sparse.update(true, 25000) == TouchAction::EnterConfig, "late main loop triggers once");
    require(sparse.update(false, 25001) == TouchAction::None, "late release cannot trigger page operation");
}

// 运行真实触摸状态机的边界、一次性与回绕用例，任一失败返回非零退出码。
int main()
{
    try {
        test_release_boundaries();
        test_held_config_once();
        test_sparse_and_wrap();
        std::cout << "PASS: 3 touch gesture test groups\n";
        return 0;
    } catch (const std::exception &error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
