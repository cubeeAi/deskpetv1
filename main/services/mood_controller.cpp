#include "services/mood_controller.h"

bool MoodController::select(int mood, uint32_t now_ms, uint32_t choice, uint32_t interval)
{
    if (mood < MOOD_NORMAL || mood > MOOD_RANDOM) return false;
    selected_ = mood;
    if (mood == MOOD_RANDOM) {
        randomize(now_ms, choice, interval);
    } else {
        displayed_ = mood;
    }
    return true;
}

bool MoodController::due(uint32_t now_ms) const
{
    return selected_ == MOOD_RANDOM && uint32_t(now_ms - changed_at_ms_) >= interval_ms_;
}

bool MoodController::tick(uint32_t now_ms, uint32_t choice, uint32_t interval)
{
    if (!due(now_ms)) return false;
    randomize(now_ms, choice, interval);
    return true;
}

void MoodController::randomize(uint32_t now_ms, uint32_t choice, uint32_t interval)
{
    const int candidate = static_cast<int>(choice % MOOD_SUSPICIOUS);
    displayed_ = candidate >= displayed_ ? candidate + 1 : candidate;
    changed_at_ms_ = now_ms;
    interval_ms_ = 5000 + interval % 5001;
}
