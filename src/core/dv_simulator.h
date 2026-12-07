#pragma once

#include "dv_backend.h"
#include <atomic>
#include <mutex>
#include <thread>

namespace dv {

// Generates genuine, spec-compliant IEC 61834 PAL/NTSC DV DIF frames (and optional DVCPRO50 4-ch frames)
// with valid headers, VAUX recording date/time, SMPTE timecodes, REC_ST scene cuts, blank tape gap,
// simulated head-clog STA concealment errors, and 48 kHz stereo/4-ch PCM audio.
class DvSimulatorBackend : public IDvDeviceBackend {
public:
    DvSimulatorBackend();
    ~DvSimulatorBackend() override;

    void ConfigureTape(bool isPal, TapeFormat format, int durationSec);

    bool Connect(const std::wstring& deviceId) override;
    void Disconnect() override;
    bool IsConnected() const override { return connected_.load(); }
    DeviceInfo ActiveDevice() const override { return device_; }

    bool SendTransportCommand(TransportMode cmd) override;
    bool StepFrame(int delta) override;
    DeckStatus QueryDeckStatus() override;

    bool StartCaptureStream(RawFrameCallback onRawFrame, PreviewFrameCallback onPreview = nullptr) override;
    void StopCaptureStream() override;
    bool IsStreaming() const override { return streaming_.load(); }
    uint64_t HardwareDroppedFrames() const override { return 0; }

    bool StartTransmitToDv(VideoStandard standard, TapeFormat format) override;
    bool PushTransmitFrame(const uint8_t* data, size_t size) override;
    void StopTransmitToDv() override;

    std::wstring LastError() const override { return lastError_; }

    // Helper exposed for unit tests to synthesize a single spec-compliant raw DV frame.
    static std::vector<uint8_t> SynthesizeDvFrame(
        uint64_t frameIndex,
        bool isPal,
        TapeFormat format,
        const DvTimecode& tc,
        const DvDateTime& dt,
        bool recStart,
        bool isBlank,
        int injectConcealedBlocks,
        int injectAudioErrors,
        int sceneVisualStyle,
        AspectRatio aspect);

    uint64_t ReceivedTransmitFrames() const { return transmitFramesReceived_.load(); }

private:
    void StreamLoop();

    DeviceInfo device_;
    std::atomic<bool> connected_{ false };
    std::atomic<bool> streaming_{ false };
    std::atomic<bool> transmitting_{ false };
    std::atomic<bool> stopThread_{ false };
    std::atomic<uint64_t> transmitFramesReceived_{ 0 };

    mutable std::mutex mutex_;
    TransportMode mode_ = TransportMode::Stopped;
    bool isPal_ = false;
    TapeFormat format_ = TapeFormat::DV_SP;
    int durationSec_ = 18;
    int currentFrame_ = 0;
    int totalTapeFrames_ = 540;

    RawFrameCallback onRawFrame_;
    PreviewFrameCallback onPreview_;
    std::thread worker_;
    std::wstring lastError_;
};

} // namespace dv
