#pragma once

#include "dv_types.h"
#include <string>
#include <vector>
#include <windows.h>

namespace dv {

// Reads raw DV frames from Type-1 AVI, Type-2 AVI (including OpenDML AVIX >4 GB), or raw .dv files.
class DvMediaReader {
public:
    DvMediaReader() = default;
    ~DvMediaReader();

    bool Open(const std::wstring& path);
    void Close();

    bool IsOpen() const { return file_ != INVALID_HANDLE_VALUE; }
    uint64_t TotalFrames() const { return frames_.size(); }
    VideoStandard Standard() const { return standard_; }
    TapeFormat Format() const { return format_; }
    ContainerFormat SourceContainer() const { return sourceContainer_; }

    // Read raw DV bytes for frame index `idx` (0-based).
    bool ReadFrame(uint64_t idx, std::vector<uint8_t>& outBuffer) const;

private:
    struct FrameLocation {
        uint64_t fileOffset = 0;
        uint32_t byteSize = 0;
    };

    bool IndexAviFile(uint64_t fileSize);
    bool IndexRawDvFile(uint64_t fileSize);
    bool ReadAt(uint64_t offset, void* dst, size_t len) const;

    HANDLE file_ = INVALID_HANDLE_VALUE;
    uint64_t fileSize_ = 0;
    ContainerFormat sourceContainer_ = ContainerFormat::RawDv;
    VideoStandard standard_ = VideoStandard::Unknown;
    TapeFormat format_ = TapeFormat::Unknown;
    std::vector<FrameLocation> frames_;
};

} // namespace dv
