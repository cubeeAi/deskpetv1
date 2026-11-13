#include "services/mood_controller.h"

#include <array>
#include <iostream>
#include <limits>
#include <stdexcept>

// 断言生产状态机的外部行为，失败时终止测试并报告具体原因。
static void require(bool condition, const char *message)
{
    if (!condition) throw std::runtime_error(message);
}

// 每种当前表情都能跳到其余八种表情，且遥测仍保持随心模式。
static void test_choices()
{
    for (int initial = MOOD_NORMAL; initial <= MOOD_SUSPICIOUS; ++initial) {
        std::array<bool, MOOD_RANDOM> seen{};
        for (uint32_t choice = 0; choice < MOOD_SUSPICIOUS; ++choice) {
            MoodController mood;
            require(mood.select(initial, 0, 0, 0), "fixed mood accepted");
            require(mood.select(MOOD_RANDOM, 100, choice, 0), "random mode accepted");
            require(mood.selected() == MOOD_RANDOM, "telemetry reports random mode");
            const int actual = mood.displayed();
            require(actual >= MOOD_NORMAL && actual <= MOOD_SUSPICIOUS && actual != initial,
                    "random starts with a different drawable mood");
            require(!seen[actual], "each alternative is selectable");
            seen[actual] = true;
        }
        for (int actual = MOOD_NORMAL; actual <= MOOD_SUSPICIOUS; ++actual) {
            require(seen[actual] == (actual != initial), "all eight alternatives covered");
        }
    }
}

// 覆盖整个 5～10 秒闭区间：到期前不切换，到期后按新时间间隔重新计时。
static void test_intervals()
{
    for (uint32_t interval = 0; interval <= 5000; ++interval) {
        MoodController mood;
        mood.select(MOOD_RANDOM, 123, 0, interval);
        const int initial = mood.displayed();
        const uint32_t expiry = 123 + 5000 + interval;
        require(!mood.tick(expiry - 1, 7, 5000) && mood.displayed() == initial, "no early switch");
        require(mood.tick(expiry, 7, 5000) && mood.displayed() != initial, "switch exactly when due");
        require(mood.selected() == MOOD_RANDOM, "switch keeps configured random mode");
        require(!mood.due(expiry + 9999) && mood.due(expiry + 10000), "each switch reschedules independently");
    }
    MoodController mood;
    mood.select(MOOD_RANDOM, 0, 0, 0);
    require(mood.tick(15000, std::numeric_limits<uint32_t>::max(), 5001), "late loop switches once");
    require(!mood.due(19999) && mood.due(20000), "late switch starts a fresh five-second interval");
}

// 毫秒计数回绕时仍按实际经过的时间更新，避免设备长期运行后停在同一表情。
static void test_timer_wrap()
{
    const uint32_t start = std::numeric_limits<uint32_t>::max() - 2000;
    MoodController mood;
    mood.select(MOOD_RANDOM, start, 0, 5000);
    require(!mood.due(start + uint32_t{9999}), "wrap does not trigger early");
    const int initial = mood.displayed();
    require(mood.tick(start + uint32_t{10000}, 1, 0) && mood.displayed() != initial,
            "random switches across timer wrap");
}

// 任一固定情绪都立即退出随心；错误枚举不能取消既有模式或污染绘图状态。
static void test_exit_and_validation()
{
    for (int fixed = MOOD_NORMAL; fixed <= MOOD_SUSPICIOUS; ++fixed) {
        MoodController mood;
        mood.select(MOOD_RANDOM, 0, 0, 0);
        require(mood.select(fixed, 4999, 7, 5000), "all fixed moods accepted");
        require(mood.selected() == fixed && mood.displayed() == fixed, "fixed selection applies immediately");
        require(!mood.tick(100000, 1, 0) && mood.displayed() == fixed, "fixed selection cancels timer");
    }
    MoodController mood;
    mood.select(MOOD_RANDOM, 0, 0, 0);
    const int actual = mood.displayed();
    require(!mood.select(-1, 1, 7, 5000) && !mood.select(MOOD_RANDOM + 1, 2, 7, 5000), "invalid moods rejected");
    require(mood.selected() == MOOD_RANDOM && mood.displayed() == actual && mood.due(5000),
            "invalid input preserves mood and original timer");
}

// 执行无需硬件的生产情绪状态机回归；异常返回非零状态供构建脚本判断。
int main()
{
    try {
        test_choices();
        test_intervals();
        test_timer_wrap();
        test_exit_and_validation();
        std::cout << "PASS: 4 mood controller groups\n";
        return 0;
    } catch (const std::exception &error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
