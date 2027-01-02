#pragma once

#include "ring_buffer.h"
#include "resampler.h"
#include <atomic>
#include <cstdint>
#include <string>
#include <thread>

namespace bss {

class WasapiRenderStream {
public:
    WasapiRenderStream(const std::wstring& deviceId, int engineSampleRate);
    ~WasapiRenderStream();

    bool start();
    void stop();

    bool isRunning() const { return running_.load(std::memory_order_acquire); }
    bool hasFailed() const { return failed_.load(std::memory_order_acquire); }
    const std::wstring& deviceId() const { return deviceId_; }
    uint32_t xrunCount() const { return xruns_.load(std::memory_order_relaxed); }
    uint32_t enginePeriodFrames() const { return enginePeriodFrames_.load(std::memory_order_relaxed); }
    bool isRawMode() const { return rawMode_.load(std::memory_order_relaxed); }

    // Producer (mixer thread) pushes stereo float32 frames at engineSampleRate
    void pushFrames(const float* stereoFrames, size_t frames);

private:
    void threadMain();
    void signalDataReady();
    void writeToDeviceFormat(const float* stereoIn, size_t frames, uint8_t* rawOut, uint16_t channels, uint16_t bitsPerSample, bool isFloat);

    std::wstring deviceId_;
    int engineSampleRate_ = 48000;

    StereoRingBuffer ring_{16384};
    StereoResampler resampler_;

    void* dataEvent_ = nullptr; // Win32 HANDLE for instant producer-to-render wakeup (<50 us)
    std::atomic<bool> waitingForData_{false};
    std::atomic<bool> stopRequested_{false};
    std::atomic<bool> running_{false};
    std::atomic<bool> failed_{false};
    std::atomic<uint32_t> xruns_{0};
    std::atomic<uint32_t> enginePeriodFrames_{480};
    std::atomic<bool> rawMode_{false};
    std::thread worker_;
};

} // namespace bss
