#pragma once

#include "dv_backend.h"
#include <dshow.h>
#include <atomic>
#include <mutex>

namespace dv {

// Genuine DirectShow IEEE 1394 (FireWire) backend supporting:
//  - Microsoft DV Camera and VCR (msdv.sys): DV, MiniDV, Digital8, DVCAM, DVCPRO25/50
//  - Microsoft AV/C Tape Subunit Device (mstape.sys): HDV & experimental MicroMV (MPEG-2 TS)
//  - Full AV/C Deck Control via IAMExtDevice, IAMExtTransport, IAMTimecodeReader
//  - Zero-dependency custom COM RawDvSinkFilter + live DV Video Decoder BGRA preview branch
//  - Bidirectional "Record to DV" (PC -> Camcorder DV-In) via custom RawDvSourceFilter
class DirectShowDvBackend : public IDvDeviceBackend {
public:
    DirectShowDvBackend();
    ~DirectShowDvBackend() override;

    static std::vector<DeviceInfo> EnumerateHardwareDevices();

    bool Connect(const std::wstring& deviceId) override;
    void Disconnect() override;
    bool IsConnected() const override { return captureFilter_ != nullptr; }
    DeviceInfo ActiveDevice() const override { return device_; }

    bool SendTransportCommand(TransportMode cmd) override;
    bool StepFrame(int delta) override;
    DeckStatus QueryDeckStatus() override;

    bool StartCaptureStream(RawFrameCallback onRawFrame, PreviewFrameCallback onPreview = nullptr) override;
    void StopCaptureStream() override;
    bool IsStreaming() const override { return streaming_.load(); }
    uint64_t HardwareDroppedFrames() const override;

    bool StartTransmitToDv(VideoStandard standard, TapeFormat format) override;
    bool PushTransmitFrame(const uint8_t* data, size_t size) override;
    void StopTransmitToDv() override;

    std::wstring LastError() const override { return lastError_; }

private:
    void ReleaseGraph();
    void ReleaseDeviceInterfaces();

    DeviceInfo device_;
    bool comInitialized_ = false;
    std::atomic<bool> streaming_{ false };
    std::atomic<bool> transmitting_{ false };
    mutable std::mutex mutex_;

    IBaseFilter* captureFilter_ = nullptr;
    IAMExtDevice* extDevice_ = nullptr;
    IAMExtTransport* extTransport_ = nullptr;
    IAMTimecodeReader* timecodeReader_ = nullptr;
    IAMDroppedFrames* droppedFrames_ = nullptr;

    IGraphBuilder* graph_ = nullptr;
    IMediaControl* mediaControl_ = nullptr;
    IBaseFilter* rawSinkFilter_ = nullptr;
    IBaseFilter* previewSinkFilter_ = nullptr;
    IBaseFilter* txSourceFilter_ = nullptr;

    std::wstring lastError_;
};

} // namespace dv
