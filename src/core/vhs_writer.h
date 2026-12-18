#pragma once

#include "dv_types.h"
#include "vhs_types.h"
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>
#include <windows.h>

struct IMFSinkWriter;

namespace dv {

// Parse "YYYY-MM-DD" (or "YYYY-MM-DD HH:MM:SS") into DvDateTime (returns invalid if empty/malformed).
DvDateTime ParseManualDateString(const std::wstring& text);

// Adds signed deltaSeconds to a valid DvDateTime (used to offset split VHS clips chronologically).
DvDateTime AddSecondsToDvDateTime(const DvDateTime& base, int64_t deltaSeconds);

// Converts local DvDateTime (respecting historical DST) to QuickTime/MP4 UTC seconds since 1904-01-01.
uint64_t DvDateTimeToQuickTimeUtcSeconds(const DvDateTime& dt);

// Stamps MP4 container mvhd / tkhd / mdhd creation_time & modification_time atoms in-place
// so Google Photos and media players read the historical recording date directly from the MP4.
bool PatchMp4CreationDate(const std::wstring& mp4Path, const DvDateTime& dt);

// Reads moov/mvhd creation_time (QuickTime UTC seconds since 1904-01-01) from an MP4 file.
bool ReadMp4CreationTimeQuickTimeUtc(const std::wstring& mp4Path, uint64_t& outQtSeconds);

// Converts top-down BGRA32 image to packed 4:2:2 YUY2 (BT.601).
void BgraTopDownToYuy2(const uint8_t* bgra, int width, int height, std::vector<uint8_t>& outYuy2);

// Writes VHS captures as either H.264/AAC MP4 (Windows Media Foundation IMFSinkWriter)
// or Lossless 4:2:2 YUY2 + 48kHz Stereo PCM OpenDML AVI 2.0 (>4 GB safe).
class VhsMediaWriter {
public:
    VhsMediaWriter() = default;
    ~VhsMediaWriter();

    VhsMediaWriter(const VhsMediaWriter&) = delete;
    VhsMediaWriter& operator=(const VhsMediaWriter&) = delete;

    bool Open(
        const std::wstring& path,
        VhsOutputFormat format,
        int width,
        int height,
        int fpsNum,
        int fpsDen,
        VhsQualityPreset quality,
        const DvDateTime& manualDate,
        std::wstring& outError);

    // Thread-safe video & audio write methods (called from video & waveIn threads)
    bool WriteVideoFrame(
        const uint8_t* bgraTopDown,
        int width,
        int height,
        int64_t timestamp100ns,
        int64_t duration100ns);

    bool WriteAudioPcm(
        const int16_t* stereoSamples,
        size_t sampleFrames,
        int64_t timestamp100ns);

    bool Close(bool stampManualDate = true);

    bool IsOpen() const;
    uint64_t FramesWritten() const { return totalFrames_; }
    uint64_t BytesWritten() const { return bytesWritten_; }
    const std::wstring& FilePath() const { return filePath_; }

private:
    bool InitMp4Writer(bool enableHardware, std::wstring& outError);
    void ReleaseMp4Writer();

    // OpenDML AVI helpers
    struct LegacyIdxEntry { uint32_t ckid, flags, offset, size; };
    struct StdIdxEntry { uint32_t offset, size; };
    struct SuperIdxEntry { uint64_t qwOffset = 0; uint32_t dwSize = 0; uint32_t dwDuration = 0; };
    static constexpr uint32_t kMaxSuperIndexEntries = 64;
    static constexpr uint64_t kMaxRiffSegmentBytes = 900ULL * 1024ULL * 1024ULL;

    bool InitAviWriter(std::wstring& outError);
    bool WriteAll(const void* buf, size_t len);
    bool WriteU32(uint32_t v);
    bool WriteU64(uint64_t v);
    bool WriteFourCC(const char cc[4]);
    uint64_t Tell() const;
    bool Seek(uint64_t pos);
    bool FlushCurrentAviSegment(bool openNextAvix);
    bool WriteStdIdx(int streamIdx, const std::vector<StdIdxEntry>& entries, uint64_t baseOffset, uint32_t duration);
    bool PatchAviHeadersOnClose();

    mutable std::mutex writeMutex_;
    bool isOpen_ = false;
    std::wstring filePath_;
    VhsOutputFormat format_ = VhsOutputFormat::Mp4H264;
    int width_ = 720;
    int height_ = 480;
    int fpsNum_ = 30000;
    int fpsDen_ = 1001;
    VhsQualityPreset quality_ = VhsQualityPreset::Standard6Mbps;
    DvDateTime manualDate_;

    uint64_t totalFrames_ = 0;
    uint64_t totalAudioSamples_ = 0;
    uint64_t bytesWritten_ = 0;

    // Media Foundation MP4 state
    bool mfStarted_ = false;
    IMFSinkWriter* sinkWriter_ = nullptr;
    unsigned long videoStreamIndex_ = 0;
    unsigned long audioStreamIndex_ = 1;
    std::vector<uint8_t> rgb32BottomUpScratch_;

    // OpenDML YUY2 AVI state
    HANDLE aviFile_ = INVALID_HANDLE_VALUE;
    std::vector<uint8_t> yuy2Scratch_;
    bool inFirstRiff_ = true;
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
