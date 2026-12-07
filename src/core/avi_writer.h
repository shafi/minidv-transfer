#pragma once

#include "dv_types.h"
#include "dv_parser.h"
#include <string>
#include <vector>
#include <windows.h>

namespace dv {

// Sets Windows file CreationTime & LastWriteTime to the MiniDV recording date/time.
bool ApplyRecordingTimestamp(const std::wstring& filePath, const DvDateTime& recDateTime);

// Creates nested directories if they don't exist.
bool EnsureDirectoryExists(const std::wstring& dirPath);

// Queries free disk space in GB for a folder path.
double GetFreeDiskSpaceGB(const std::wstring& folderPath);

// Lossless OpenDML AVI 2.0 (Type-1 & Type-2, >4GB AVIX safe) and Raw .dv / .m2t writer.
class DvMediaWriter {
public:
    DvMediaWriter() = default;
    ~DvMediaWriter();

    DvMediaWriter(const DvMediaWriter&) = delete;
    DvMediaWriter& operator=(const DvMediaWriter&) = delete;

    bool Open(
        const std::wstring& path,
        ContainerFormat container,
        VideoStandard standard,
        TapeFormat tapeFormat,
        int audioSampleRate = 48000,
        int audioChannels = 2,
        const DvDateTime& recordingDate = {});

    // Write a raw DV frame (and optional extracted PCM audio for Type-2 AVI).
    bool WriteDvFrame(const uint8_t* dvData, size_t dvSize, const ExtractedPcmAudio* pcm = nullptr);

    // Write raw MPEG-2 TS bytes (HDV / MicroMV .m2t).
    bool WriteRawBytes(const uint8_t* data, size_t size);

    // Safely finalize OpenDML super-index, legacy idx1, RIFF headers, and close file.
    bool Close(bool stampRecordingDate = false, const DvDateTime& recDate = {});

    bool IsOpen() const { return file_ != INVALID_HANDLE_VALUE; }
    uint64_t FramesWritten() const { return totalFrames_; }
    uint64_t BytesWritten() const { return bytesWritten_; }
    const std::wstring& FilePath() const { return filePath_; }

private:
    struct LegacyIdxEntry {
        uint32_t ckid;
        uint32_t flags;
        uint32_t offset;
        uint32_t size;
    };

    struct StdIdxEntry {
        uint32_t offset; // relative to qwBaseOffset
        uint32_t size;   // bit 31 clear = keyframe
    };

    struct SuperIdxEntry {
        uint64_t qwOffset = 0;
        uint32_t dwSize = 0;
        uint32_t dwDuration = 0;
    };

    static constexpr uint32_t kMaxSuperIndexEntries = 64;
    static constexpr uint64_t kMaxRiffSegmentBytes = 900ULL * 1024ULL * 1024ULL; // Roll over to AVIX every ~900 MB

    bool WriteAll(const void* buf, size_t len);
    bool WriteU32(uint32_t v);
    bool WriteU16(uint16_t v);
    bool WriteU64(uint64_t v);
    bool WriteFourCC(const char cc[4]);
    uint64_t Tell() const;
    bool Seek(uint64_t pos);

    bool WriteAviHeaders();
    bool FlushCurrentRiffSegment(bool openNextAvix);
    bool WriteStandardIndexChunk(int streamIdx, const std::vector<StdIdxEntry>& entries, uint64_t baseOffset, uint32_t duration);
    bool PatchAviHeadersOnClose();

    HANDLE file_ = INVALID_HANDLE_VALUE;
    std::wstring filePath_;
    ContainerFormat container_ = ContainerFormat::AviType2;
    VideoStandard standard_ = VideoStandard::NTSC_525_60;
    TapeFormat tapeFormat_ = TapeFormat::DV_SP;
    int audioSampleRate_ = 48000;
    int audioChannels_ = 2;
    DvDateTime recDate_;

    uint64_t totalFrames_ = 0;
    uint64_t totalAudioSamples_ = 0;
    uint64_t bytesWritten_ = 0;
    uint32_t maxFrameSize_ = 0;

    // File offsets for AVI header patching
    uint64_t posRiffStart_ = 0;
    uint64_t posRiffSize_ = 0;
    uint64_t posMoviStart_ = 0;
    uint64_t posMoviSize_ = 0;
    uint64_t posAvih_ = 0;
    uint64_t posStrhVideo_ = 0;
    uint64_t posSuperIdxVideo_ = 0;
    uint64_t posStrhAudio_ = 0;
    uint64_t posSuperIdxAudio_ = 0;
    uint64_t posDmlh_ = 0;
    uint64_t posIcrdData_ = 0;
    uint64_t posIditData_ = 0;

    bool inFirstRiff_ = true;
    uint64_t currentSegmentBaseOffset_ = 0;
    uint32_t currentSegmentVideoFrames_ = 0;
    uint32_t currentSegmentAudioSamples_ = 0;

    std::vector<LegacyIdxEntry> legacyIdx_;
    std::vector<StdIdxEntry> segVideoIdx_;
    std::vector<StdIdxEntry> segAudioIdx_;
    std::vector<SuperIdxEntry> superVideoIdx_;
    std::vector<SuperIdxEntry> superAudioIdx_;
};

} // namespace dv
