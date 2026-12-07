#pragma once

#include "dv_types.h"
#include "dv_parser.h"
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace dv {

struct DeckStatus {
    bool connected = false;
    bool tapePresent = false;
    bool writeProtected = false;
    bool atBeginningOfTape = false;
    bool atEndOfTape = false;
    TransportMode mode = TransportMode::Stopped;
    DvTimecode timecode;
    double tapePositionSec = 0.0;
    double tapeDurationSec = 0.0;
};

class IDvDeviceBackend {
public:
    using RawFrameCallback = std::function<void(const uint8_t* data, size_t size, bool isMpeg2Ts)>;
    using PreviewFrameCallback = std::function<void(const PreviewImage& bgra)>;

    virtual ~IDvDeviceBackend() = default;

    virtual bool Connect(const std::wstring& deviceId) = 0;
    virtual void Disconnect() = 0;
    virtual bool IsConnected() const = 0;
    virtual DeviceInfo ActiveDevice() const = 0;

    // AV/C Deck Control
    virtual bool SendTransportCommand(TransportMode cmd) = 0;
    virtual bool StepFrame(int delta) = 0;
    virtual DeckStatus QueryDeckStatus() = 0;

    // Live capture stream (DV / HDV / MicroMV -> PC)
    virtual bool StartCaptureStream(RawFrameCallback onRawFrame, PreviewFrameCallback onPreview = nullptr) = 0;
    virtual void StopCaptureStream() = 0;
    virtual bool IsStreaming() const = 0;
    virtual uint64_t HardwareDroppedFrames() const = 0;

    // Record to DV (PC -> Camcorder DV-In)
    virtual bool StartTransmitToDv(VideoStandard standard, TapeFormat format) = 0;
    virtual bool PushTransmitFrame(const uint8_t* data, size_t size) = 0;
    virtual void StopTransmitToDv() = 0;

    virtual std::wstring LastError() const = 0;
};

// Enumerates real DirectShow FireWire (IEEE 1394) DV/HDV devices PLUS the built-in Virtual DV Simulator.
std::vector<DeviceInfo> EnumerateAllDvDevices();

// Factory creating either DirectShowDvBackend or DvSimulatorBackend depending on deviceId.
std::unique_ptr<IDvDeviceBackend> CreateDvBackend(const std::wstring& deviceId);

} // namespace dv
