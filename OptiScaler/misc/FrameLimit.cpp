#include "pch.h"
#include "FrameLimit.h"

#include "Config.h"
#include "State.h"
#include <framegen/IFGFeature.h>

#include <mutex>
// #include "hooks/D3D11Hooks.h"

// https://learn.microsoft.com/en-us/windows/win32/sync/using-waitable-timer-objects
inline int FrameLimit::timer_sleep(int64_t hundred_ns)
{
    static HANDLE timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    LARGE_INTEGER due_time;

    due_time.QuadPart = -hundred_ns;

    if (!timer)
        return 1;

    if (!SetWaitableTimerEx(timer, &due_time, 0, NULL, NULL, NULL, 0))
        return 2;

    if (WaitForSingleObject(timer, 1000) != WAIT_OBJECT_0)
        return 3;

    return 0;
};

inline int FrameLimit::busywait_sleep(int64_t ns)
{
    auto current_time = Util::GetTimestamp();
    auto wait_until = current_time + ns;
    while (current_time < wait_until)
    {
        current_time = Util::GetTimestamp();
    }
    return 0;
}

inline int FrameLimit::combined_sleep(int64_t ns)
{
    constexpr int64_t busywait_threshold = 2'000'000; // 2ms
    int status {};
    auto current_time = Util::GetTimestamp();
    if (ns <= busywait_threshold)
        status = busywait_sleep(ns);
    else
        status = timer_sleep((ns - busywait_threshold) / 100);

    // Busy wait also covers a failed timer
    if (int64_t sleep_deviation = ns - (Util::GetTimestamp() - current_time); sleep_deviation > 0)
        busywait_sleep(sleep_deviation);

    return status;
}

float FrameLimit::targetFps()
{
    auto& state = State::Instance();
    auto fpsLimit = Config::Instance()->FramerateLimit.value_or_default();

    if (auto fg = state.currentFG; fg != nullptr && fg->IsActive() && !fg->IsPaused() &&
                                   state.activeFgOutput == FGOutput::XeFG && state.xefgDynamicCapFps > 0.0f &&
                                   (fpsLimit <= 0.0f || state.xefgDynamicCapFps < fpsLimit))
    {
        return state.xefgDynamicCapFps;
    }

    return fpsLimit;
}

void FrameLimit::sleep(bool fgActive)
{
    if (auto fpsCap = targetFps(); fpsCap > 0.0f)
    {
        uint64_t min_interval_us = std::clamp((uint64_t) (1'000'000 / fpsCap), 0ULL, 100'000'000ULL);

        // The limit counts presented frames, the real frames come once per batch
        if (fgActive)
        {
            auto fg = State::Instance().CurrentFG();
            min_interval_us *= fg != nullptr ? fg->GetInterpolatedFrameCount() + 1 : 2;
        }

        static uint64_t previous_frame_time = 0;
        uint64_t current_time = Util::GetTimestamp();
        uint64_t frame_time = current_time - previous_frame_time;
        if (frame_time < 1000 * min_interval_us)
        {
            static bool errorLogged = false;

            if (auto res = combined_sleep(min_interval_us * 1000 - frame_time); res && !errorLogged)
            {
                LOG_ERROR("Sleep command failed: {}", res);
                errorLogged = true;
            }
        }
        previous_frame_time = Util::GetTimestamp();
    }
}

void FrameLimit::pace_present(uint32_t interval_us)
{
    static std::mutex paceMutex;
    static uint64_t next_present_ns = 0;
    static uint32_t last_interval_us = 0;

    std::scoped_lock lock(paceMutex);

    if (interval_us == 0)
    {
        next_present_ns = 0;
        last_interval_us = 0;
        return;
    }

    const uint64_t interval_ns = 1000ULL * interval_us;
    const uint64_t now = Util::GetTimestamp();

    // New limit, or far behind / ahead of schedule (hitch, FG or menu change): re-anchor from now, never catch up
    if (std::exchange(last_interval_us, interval_us) != interval_us || next_present_ns == 0 ||
        now > next_present_ns + interval_ns || next_present_ns - now > interval_ns)
    {
        next_present_ns = now + interval_ns;
        return;
    }

    if (now < next_present_ns)
    {
        static bool errorLogged = false;

        if (auto res = combined_sleep(static_cast<int64_t>(next_present_ns - now)); res && !errorLogged)
        {
            LOG_ERROR("Present pacing sleep failed: {}", res);
            errorLogged = true;
        }
    }

    next_present_ns += interval_ns;
}
