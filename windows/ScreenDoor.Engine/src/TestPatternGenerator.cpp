#include "TestPatternGenerator.h"
#include "D3D12Renderer.h"
#include <mmsystem.h>

namespace sd {

TestPatternGenerator::TestPatternGenerator(D3D12Renderer* renderer)
    : m_renderer(renderer) {}

TestPatternGenerator::~TestPatternGenerator() {
    Stop();
}

void TestPatternGenerator::Start(SD_TestPatternCadence cadence) {
    m_cadence.store(static_cast<int32_t>(cadence));
    if (m_running.load()) return;

    m_running.store(true);
    m_thread = std::thread(&TestPatternGenerator::ThreadProc, this);
}

void TestPatternGenerator::Stop() {
    m_running.store(false);
    if (m_thread.joinable()) {
        m_thread.join();
    }
}

void TestPatternGenerator::SetCadence(SD_TestPatternCadence cadence) {
    m_cadence.store(static_cast<int32_t>(cadence));
}

void TestPatternGenerator::ThreadProc() {
    timeBeginPeriod(1);
    HANDLE timer = CreateWaitableTimerExW(
        nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);

    uint64_t frameCounter = 0;
    double nextTickSec = NowSeconds();
    constexpr double kFrameInterval = 1.0 / 60.0;

    while (m_running.load()) {
        double now = NowSeconds();
        double waitSec = nextTickSec - now;
        if (waitSec > 0.0005) {
            LARGE_INTEGER due{};
            due.QuadPart = -static_cast<LONGLONG>(waitSec * 10000000.0);
            if (timer) {
                SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
                WaitForSingleObject(timer, 25);
            } else {
                Sleep(static_cast<DWORD>(waitSec * 1000.0));
            }
        }
        if (!m_running.load()) break;

        double arrival = NowSeconds();
        nextTickSec += kFrameInterval;
        if (arrival - nextTickSec > 0.05) {
            nextTickSec = arrival + kFrameInterval;
        }

        const bool is30In60 = (m_cadence.load() == SD_CADENCE_30FPS_IN_60HZ);
        const bool isDuplicateSlot = is30In60 && ((frameCounter % 2ull) == 1ull);
        const uint64_t motionStep = is30In60 ? (frameCounter / 2ull) : frameCounter;
        const float timeSec = static_cast<float>(
            static_cast<double>(motionStep) / (is30In60 ? 30.0 : 60.0));
        frameCounter++;

        if (m_renderer) {
            m_renderer->IngestTestPatternFrame(timeSec, isDuplicateSlot, arrival);
        }
    }

    if (timer) CloseHandle(timer);
    timeEndPeriod(1);
}

} // namespace sd
