#pragma once

#include "Common.h"

namespace sd {

class D3D12Renderer;

class TestPatternGenerator {
public:
    explicit TestPatternGenerator(D3D12Renderer* renderer);
    ~TestPatternGenerator();

    void Start(SD_TestPatternCadence cadence);
    void Stop();
    void SetCadence(SD_TestPatternCadence cadence);
    bool IsRunning() const { return m_running.load(); }

private:
    void ThreadProc();

    D3D12Renderer* m_renderer = nullptr;
    std::atomic<bool> m_running{false};
    std::atomic<int32_t> m_cadence{SD_CADENCE_60FPS};
    std::thread m_thread;
};

} // namespace sd
