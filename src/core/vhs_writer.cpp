#include "vhs_writer.h"
#include "avi_writer.h"
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>

namespace dv {

namespace {

constexpr uint32_t MakeFourCCVhs(char a, char b, char c, char d) {
    return static_cast<uint32_t>(static_cast<uint8_t>(a)) |
           (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 8) |
           (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(d)) << 24);
}

inline uint8_t ClampU8Vhs(int v) {
    if (v < 0) return 0;
    if (v > 255) return 255;
    return static_cast<uint8_t>(v);
}

#pragma pack(push, 1)
struct VhsAviMainHeader {
    uint32_t dwMicroSecPerFrame;
    uint32_t dwMaxBytesPerSec;
    uint32_t dwPaddingGranularity;
    uint32_t dwFlags;
    uint32_t dwTotalFrames;
    uint32_t dwInitialFrames;
    uint32_t dwStreams;
    uint32_t dwSuggestedBufferSize;
    uint32_t dwWidth;
    uint32_t dwHeight;
    uint32_t dwReserved[4];
};
struct VhsAviStreamHeader {
    uint32_t fccType;
    uint32_t fccHandler;
    uint32_t dwFlags;
    uint16_t wPriority;
    uint16_t wLanguage;
    uint32_t dwInitialFrames;
    uint32_t dwScale;
    uint32_t dwRate;
    uint32_t dwStart;
    uint32_t dwLength;
    uint32_t dwSuggestedBufferSize;
    uint32_t dwQuality;
    uint32_t dwSampleSize;
    int16_t  rcLeft, rcTop, rcRight, rcBottom;
};
struct VhsAviBitmapInfoHeader {
    uint32_t biSize;
    int32_t  biWidth;
    int32_t  biHeight;
    uint16_t biPlanes;
    uint16_t biBitCount;
    uint32_t biCompression;
    uint32_t biSizeImage;
    int32_t  biXPelsPerMeter;
    int32_t  biYPelsPerMeter;
    uint32_t biClrUsed;
    uint32_t biClrImportant;
};
struct VhsAviWaveFormatEx {
    uint16_t wFormatTag;
    uint16_t nChannels;
    uint32_t nSamplesPerSec;
    uint32_t nAvgBytesPerSec;
    uint16_t nBlockAlign;
    uint16_t wBitsPerSample;
    uint16_t cbSize;
};
struct VhsAviSuperIndexHeader {
    uint16_t wLongsPerEntry;
    uint8_t  bIndexSubType;
    uint8_t  bIndexType;
    uint32_t nEntriesInUse;
    uint32_t dwChunkId;
    uint32_t dwReserved[3];
};
struct VhsAviStdIndexHeader {
    uint16_t wLongsPerEntry;
    uint8_t  bIndexSubType;
    uint8_t  bIndexType;
    uint32_t nEntriesInUse;
    uint32_t dwChunkId;
    uint64_t qwBaseOffset;
    uint32_t dwReserved3;
};
#pragma pack(pop)

std::array<char, 20> FormatVhsIcrdFixed20(const DvDateTime& dt) {
    std::array<char, 20> buf{};
    if (dt.valid && dt.year >= 1980 && dt.year <= 2099) {
        std::snprintf(buf.data(), buf.size(), "%04d-%02d-%02d %02d:%02d:%02d",
            dt.year, dt.month, dt.day, dt.hour, dt.minute, dt.second);
    } else {
        std::memset(buf.data(), ' ', 19);
        buf[19] = '\0';
    }
    return buf;
}

std::array<char, 26> FormatVhsIditFixed26(const DvDateTime& dt) {
    std::array<char, 26> buf{};
    if (!dt.valid || dt.year < 1980 || dt.year > 2099) return buf;
    SYSTEMTIME st{};
    st.wYear = static_cast<WORD>(dt.year);
    st.wMonth = static_cast<WORD>(dt.month);
    st.wDay = static_cast<WORD>(dt.day);
    st.wHour = static_cast<WORD>(dt.hour);
    st.wMinute = static_cast<WORD>(dt.minute);
    st.wSecond = static_cast<WORD>(dt.second);
    FILETIME ft{};
    SYSTEMTIME resolved{};
    int dow = 0;
    if (SystemTimeToFileTime(&st, &ft) && FileTimeToSystemTime(&ft, &resolved)) {
        dow = std::clamp<int>(resolved.wDayOfWeek, 0, 6);
    }
    static const char* kDays[7] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
    static const char* kMonths[12] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                       "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    int monIdx = std::clamp(dt.month - 1, 0, 11);
    std::snprintf(buf.data(), buf.size(), "%s %s %2d %02d:%02d:%02d %04d\n",
        kDays[dow], kMonths[monIdx], dt.day, dt.hour, dt.minute, dt.second, dt.year);
    return buf;
}

} // namespace

DvDateTime ParseManualDateString(const std::wstring& text) {
    DvDateTime dt;
    if (text.empty()) return dt;
    int y = 0, m = 0, d = 0, hh = 12, mm = 0, ss = 0;
    int parsed = swscanf_s(text.c_str(), L"%d-%d-%d %d:%d:%d", &y, &m, &d, &hh, &mm, &ss);
    if (parsed < 3) {
        parsed = swscanf_s(text.c_str(), L"%d/%d/%d", &y, &m, &d);
    }
    if (parsed >= 3 && y >= 1980 && y <= 2099 && m >= 1 && m <= 12 && d >= 1 && d <= 31) {
        dt.valid = true;
        dt.year = y;
        dt.month = m;
        dt.day = d;
        dt.hour = std::clamp(hh, 0, 23);
        dt.minute = std::clamp(mm, 0, 59);
        dt.second = std::clamp(ss, 0, 59);
    }
    return dt;
}

DvDateTime AddSecondsToDvDateTime(const DvDateTime& base, int64_t deltaSeconds) {
    if (!base.valid || deltaSeconds == 0) return base;
    SYSTEMTIME st{};
    st.wYear = static_cast<WORD>(std::clamp(base.year, 1601, 3000));
    st.wMonth = static_cast<WORD>(std::clamp(base.month, 1, 12));
    st.wDay = static_cast<WORD>(std::clamp(base.day, 1, 31));
    st.wHour = static_cast<WORD>(std::clamp(base.hour, 0, 23));
    st.wMinute = static_cast<WORD>(std::clamp(base.minute, 0, 59));
    st.wSecond = static_cast<WORD>(std::clamp(base.second, 0, 59));

    FILETIME ft{};
    if (!SystemTimeToFileTime(&st, &ft)) return base;

    ULARGE_INTEGER uli{};
    uli.LowPart = ft.dwLowDateTime;
    uli.HighPart = ft.dwHighDateTime;
    int64_t signedTicks = static_cast<int64_t>(uli.QuadPart) + deltaSeconds * 10000000LL;
    if (signedTicks < 0) signedTicks = 0;
    uli.QuadPart = static_cast<ULONGLONG>(signedTicks);
    ft.dwLowDateTime = uli.LowPart;
    ft.dwHighDateTime = uli.HighPart;

    SYSTEMTIME outSt{};
    if (!FileTimeToSystemTime(&ft, &outSt)) return base;

    DvDateTime out;
    out.valid = true;
    out.year = outSt.wYear;
    out.month = outSt.wMonth;
    out.day = outSt.wDay;
    out.hour = outSt.wHour;
    out.minute = outSt.wMinute;
    out.second = outSt.wSecond;
    return out;
}

uint64_t DvDateTimeToQuickTimeUtcSeconds(const DvDateTime& dt) {
    if (!dt.valid || dt.year < 1904 || dt.year > 2099) return 0;
    SYSTEMTIME localSt{};
    localSt.wYear = static_cast<WORD>(dt.year);
    localSt.wMonth = static_cast<WORD>(std::clamp(dt.month, 1, 12));
    localSt.wDay = static_cast<WORD>(std::clamp(dt.day, 1, 31));
    localSt.wHour = static_cast<WORD>(std::clamp(dt.hour, 0, 23));
    localSt.wMinute = static_cast<WORD>(std::clamp(dt.minute, 0, 59));
    localSt.wSecond = static_cast<WORD>(std::clamp(dt.second, 0, 59));

    SYSTEMTIME utcSt{};
    if (!TzSpecificLocalTimeToSystemTime(nullptr, &localSt, &utcSt)) {
        utcSt = localSt;
    }
    FILETIME utcFt{};
    if (!SystemTimeToFileTime(&utcSt, &utcFt)) return 0;

    ULARGE_INTEGER uli{};
    uli.LowPart = utcFt.dwLowDateTime;
    uli.HighPart = utcFt.dwHighDateTime;
    const uint64_t secsSince1601 = uli.QuadPart / 10000000ULL;
    constexpr uint64_t kSecs1601To1904 = 9561628800ULL; // 11644473600 - 2082844800
    if (secsSince1601 < kSecs1601To1904) return 0;
    return secsSince1601 - kSecs1601To1904;
}

namespace {

bool Mp4Seek(HANDLE hFile, uint64_t pos) {
    LARGE_INTEGER li{};
    li.QuadPart = static_cast<LONGLONG>(pos);
    return SetFilePointerEx(hFile, li, nullptr, FILE_BEGIN) != FALSE;
}

bool Mp4ReadAt(HANDLE hFile, uint64_t pos, void* dst, DWORD len) {
    if (!Mp4Seek(hFile, pos)) return false;
    DWORD rd = 0;
    return ReadFile(hFile, dst, len, &rd, nullptr) && rd == len;
}

bool Mp4WriteAt(HANDLE hFile, uint64_t pos, const void* src, DWORD len) {
    if (!Mp4Seek(hFile, pos)) return false;
    DWORD wr = 0;
    return WriteFile(hFile, src, len, &wr, nullptr) && wr == len;
}

uint32_t ReadU32BE(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

uint64_t ReadU64BE(const uint8_t* p) {
    return (static_cast<uint64_t>(ReadU32BE(p)) << 32) | ReadU32BE(p + 4);
}

void WriteU32BE(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>((v >> 24) & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[3] = static_cast<uint8_t>(v & 0xFF);
}

void WriteU64BE(uint8_t* p, uint64_t v) {
    WriteU32BE(p, static_cast<uint32_t>(v >> 32));
    WriteU32BE(p + 4, static_cast<uint32_t>(v & 0xFFFFFFFFULL));
}

bool WalkAndPatchMp4Boxes(
    HANDLE hFile,
    uint64_t startPos,
    uint64_t endPos,
    uint64_t qtSec,
    int& patchedCount,
    int depth)
{
    if (depth > 8) return true;
    uint64_t pos = startPos;
    while (pos + 8 <= endPos) {
        uint8_t hdr[8]{};
        if (!Mp4ReadAt(hFile, pos, hdr, 8)) break;

        uint64_t headerSize = 8;
        uint64_t boxSize = ReadU32BE(hdr);
        const char* type = reinterpret_cast<const char*>(hdr + 4);

        if (boxSize == 1) {
            if (pos + 16 > endPos) break;
            uint8_t ext[8]{};
            if (!Mp4ReadAt(hFile, pos + 8, ext, 8)) break;
            boxSize = ReadU64BE(ext);
            headerSize = 16;
        } else if (boxSize == 0) {
            boxSize = endPos - pos;
        }

        if (boxSize < headerSize || pos + boxSize > endPos) break;

        uint64_t payloadPos = pos + headerSize;
        uint64_t payloadSize = boxSize - headerSize;

        if (std::memcmp(type, "moov", 4) == 0 ||
            std::memcmp(type, "trak", 4) == 0 ||
            std::memcmp(type, "mdia", 4) == 0)
        {
            WalkAndPatchMp4Boxes(hFile, payloadPos, pos + boxSize, qtSec, patchedCount, depth + 1);
        } else if (std::memcmp(type, "mvhd", 4) == 0 ||
                   std::memcmp(type, "tkhd", 4) == 0 ||
                   std::memcmp(type, "mdhd", 4) == 0)
        {
            if (payloadSize >= 12) {
                uint8_t verFlags[4]{};
                if (Mp4ReadAt(hFile, payloadPos, verFlags, 4)) {
                    if (verFlags[0] == 0) {
                        uint8_t tsBuf[8]{};
                        uint32_t val32 = static_cast<uint32_t>(std::min<uint64_t>(qtSec, 0xFFFFFFFFULL));
                        WriteU32BE(tsBuf, val32);
                        WriteU32BE(tsBuf + 4, val32);
                        if (Mp4WriteAt(hFile, payloadPos + 4, tsBuf, 8)) patchedCount++;
                    } else if (verFlags[0] == 1 && payloadSize >= 20) {
                        uint8_t tsBuf[16]{};
                        WriteU64BE(tsBuf, qtSec);
                        WriteU64BE(tsBuf + 8, qtSec);
                        if (Mp4WriteAt(hFile, payloadPos + 4, tsBuf, 16)) patchedCount++;
                    }
                }
            }
        }
        pos += boxSize;
    }
    return true;
}

bool WalkAndReadMvhdTime(
    HANDLE hFile,
    uint64_t startPos,
    uint64_t endPos,
    uint64_t& outQtSeconds,
    int depth)
{
    if (depth > 8) return false;
    uint64_t pos = startPos;
    while (pos + 8 <= endPos) {
        uint8_t hdr[8]{};
        if (!Mp4ReadAt(hFile, pos, hdr, 8)) break;

        uint64_t headerSize = 8;
        uint64_t boxSize = ReadU32BE(hdr);
        const char* type = reinterpret_cast<const char*>(hdr + 4);

        if (boxSize == 1) {
            if (pos + 16 > endPos) break;
            uint8_t ext[8]{};
            if (!Mp4ReadAt(hFile, pos + 8, ext, 8)) break;
            boxSize = ReadU64BE(ext);
            headerSize = 16;
        } else if (boxSize == 0) {
            boxSize = endPos - pos;
        }

        if (boxSize < headerSize || pos + boxSize > endPos) break;
        uint64_t payloadPos = pos + headerSize;
        uint64_t payloadSize = boxSize - headerSize;

        if (std::memcmp(type, "moov", 4) == 0) {
            if (WalkAndReadMvhdTime(hFile, payloadPos, pos + boxSize, outQtSeconds, depth + 1)) return true;
        } else if (std::memcmp(type, "mvhd", 4) == 0 && payloadSize >= 12) {
            uint8_t verFlags[4]{};
            if (Mp4ReadAt(hFile, payloadPos, verFlags, 4)) {
                if (verFlags[0] == 0) {
                    uint8_t tsBuf[4]{};
                    if (Mp4ReadAt(hFile, payloadPos + 4, tsBuf, 4)) {
                        outQtSeconds = ReadU32BE(tsBuf);
                        return true;
                    }
                } else if (verFlags[0] == 1 && payloadSize >= 20) {
                    uint8_t tsBuf[8]{};
                    if (Mp4ReadAt(hFile, payloadPos + 4, tsBuf, 8)) {
                        outQtSeconds = ReadU64BE(tsBuf);
                        return true;
                    }
                }
            }
        }
        pos += boxSize;
    }
    return false;
}

} // namespace

bool PatchMp4CreationDate(const std::wstring& mp4Path, const DvDateTime& dt) {
    uint64_t qtSec = DvDateTimeToQuickTimeUtcSeconds(dt);
    if (qtSec == 0) return false;

    HANDLE hFile = CreateFileW(mp4Path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER sz{};
    int patchedCount = 0;
    if (GetFileSizeEx(hFile, &sz) && sz.QuadPart > 8) {
        WalkAndPatchMp4Boxes(hFile, 0, static_cast<uint64_t>(sz.QuadPart), qtSec, patchedCount, 0);
        FlushFileBuffers(hFile);
    }
    CloseHandle(hFile);
    return patchedCount > 0;
}

bool ReadMp4CreationTimeQuickTimeUtc(const std::wstring& mp4Path, uint64_t& outQtSeconds) {
    outQtSeconds = 0;
    HANDLE hFile = CreateFileW(mp4Path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER sz{};
    bool ok = false;
    if (GetFileSizeEx(hFile, &sz) && sz.QuadPart > 8) {
        ok = WalkAndReadMvhdTime(hFile, 0, static_cast<uint64_t>(sz.QuadPart), outQtSeconds, 0);
    }
    CloseHandle(hFile);
    return ok;
}

void BgraTopDownToYuy2(const uint8_t* bgra, int width, int height, std::vector<uint8_t>& outYuy2) {
    if (!bgra || width <= 0 || height <= 0) return;
    int alignedW = width & ~1;
    outYuy2.resize(static_cast<size_t>(alignedW) * height * 2);

    for (int y = 0; y < height; ++y) {
        const uint8_t* srcRow = bgra + static_cast<size_t>(y) * width * 4;
        uint8_t* dstRow = outYuy2.data() + static_cast<size_t>(y) * alignedW * 2;
        for (int x = 0; x < alignedW; x += 2) {
            int b0 = srcRow[x * 4 + 0], g0 = srcRow[x * 4 + 1], r0 = srcRow[x * 4 + 2];
            int b1 = srcRow[(x + 1) * 4 + 0], g1 = srcRow[(x + 1) * 4 + 1], r1 = srcRow[(x + 1) * 4 + 2];

            int y0 = ((66 * r0 + 129 * g0 + 25 * b0 + 128) >> 8) + 16;
            int y1 = ((66 * r1 + 129 * g1 + 25 * b1 + 128) >> 8) + 16;
            int rAvg = (r0 + r1) >> 1;
            int gAvg = (g0 + g1) >> 1;
            int bAvg = (b0 + b1) >> 1;
            int u = ((-38 * rAvg - 74 * gAvg + 112 * bAvg + 128) >> 8) + 128;
            int v = ((112 * rAvg - 94 * gAvg - 18 * bAvg + 128) >> 8) + 128;

            dstRow[x * 2 + 0] = ClampU8Vhs(y0);
            dstRow[x * 2 + 1] = ClampU8Vhs(u);
            dstRow[x * 2 + 2] = ClampU8Vhs(y1);
            dstRow[x * 2 + 3] = ClampU8Vhs(v);
        }
    }
}

VhsMediaWriter::~VhsMediaWriter() {
    Close(false);
}

bool VhsMediaWriter::IsOpen() const {
    std::lock_guard<std::mutex> lk(writeMutex_);
    return isOpen_;
}

bool VhsMediaWriter::Open(
    const std::wstring& path,
    VhsOutputFormat format,
    int width,
    int height,
    int fpsNum,
    int fpsDen,
    VhsQualityPreset quality,
    const DvDateTime& manualDate,
    std::wstring& outError)
{
    Close(false);

    std::lock_guard<std::mutex> lk(writeMutex_);
    auto slash = path.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
        EnsureDirectoryExists(path.substr(0, slash));
    }

    filePath_ = path;
    format_ = format;
    width_ = (width > 0) ? (width & ~1) : 720;
    height_ = (height > 0) ? (height & ~1) : 480;
    fpsNum_ = (fpsNum > 0) ? fpsNum : 30000;
    fpsDen_ = (fpsDen > 0) ? fpsDen : 1001;
    quality_ = quality;
    manualDate_ = manualDate;

    totalFrames_ = 0;
    totalAudioSamples_ = 0;
    bytesWritten_ = 0;

    bool ok = false;
    if (format_ == VhsOutputFormat::Mp4H264) {
        HRESULT hrMf = MFStartup(MF_VERSION);
        if (FAILED(hrMf)) {
            outError = L"Media Foundation MFStartup failed.";
            return false;
        }
        mfStarted_ = true;
        // Prefer hardware MFT, fall back to software MFT if hardware path fails
        ok = InitMp4Writer(true, outError);
        if (!ok) {
            ReleaseMp4Writer();
            ok = InitMp4Writer(false, outError);
        }
        if (!ok) {
            ReleaseMp4Writer();
            MFShutdown();
            mfStarted_ = false;
            return false;
        }
    } else {
        ok = InitAviWriter(outError);
        if (!ok) return false;
    }

    isOpen_ = true;
    return true;
}

bool VhsMediaWriter::InitMp4Writer(bool enableHardware, std::wstring& outError) {
    IMFAttributes* attrs = nullptr;
    MFCreateAttributes(&attrs, 2);
    if (attrs) {
        attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, enableHardware ? TRUE : FALSE);
        attrs->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);
    }

    HRESULT hr = MFCreateSinkWriterFromURL(filePath_.c_str(), nullptr, attrs, &sinkWriter_);
    if (attrs) attrs->Release();
    if (FAILED(hr) || !sinkWriter_) {
        outError = L"MFCreateSinkWriterFromURL failed (0x" + std::to_wstring(static_cast<uint32_t>(hr)) + L").";
        return false;
    }

    uint32_t bitrate = 6000000;
    if (quality_ == VhsQualityPreset::High10Mbps) bitrate = 10000000;
    else if (quality_ == VhsQualityPreset::Compact3_5Mbps) bitrate = 3500000;

    // 1. Output Video Stream: H.264
    IMFMediaType* outVideo = nullptr;
    hr = MFCreateMediaType(&outVideo);
    if (SUCCEEDED(hr)) {
        outVideo->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        outVideo->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        outVideo->SetUINT32(MF_MT_AVG_BITRATE, bitrate);
        outVideo->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        MFSetAttributeSize(outVideo, MF_MT_FRAME_SIZE, static_cast<UINT32>(width_), static_cast<UINT32>(height_));
        MFSetAttributeRatio(outVideo, MF_MT_FRAME_RATE, static_cast<UINT32>(fpsNum_), static_cast<UINT32>(fpsDen_));
        MFSetAttributeRatio(outVideo, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        hr = sinkWriter_->AddStream(outVideo, &videoStreamIndex_);
        outVideo->Release();
    }
    if (FAILED(hr)) {
        outError = L"Failed to add H.264 video stream to MP4 writer.";
        return false;
    }

    // 2. Input Video Stream: RGB32 (bottom-up positive stride for universal MFT compatibility)
    IMFMediaType* inVideo = nullptr;
    hr = MFCreateMediaType(&inVideo);
    if (SUCCEEDED(hr)) {
        inVideo->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        inVideo->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
        inVideo->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        MFSetAttributeSize(inVideo, MF_MT_FRAME_SIZE, static_cast<UINT32>(width_), static_cast<UINT32>(height_));
        MFSetAttributeRatio(inVideo, MF_MT_FRAME_RATE, static_cast<UINT32>(fpsNum_), static_cast<UINT32>(fpsDen_));
        MFSetAttributeRatio(inVideo, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        hr = sinkWriter_->SetInputMediaType(videoStreamIndex_, inVideo, nullptr);
        inVideo->Release();
    }
    if (FAILED(hr)) {
        outError = L"Failed to set RGB32 input media type on MP4 writer.";
        return false;
    }

    // 3. Output Audio Stream: AAC 48kHz Stereo 192 kbps
    IMFMediaType* outAudio = nullptr;
    hr = MFCreateMediaType(&outAudio);
    if (SUCCEEDED(hr)) {
        outAudio->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        outAudio->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
        outAudio->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        outAudio->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
        outAudio->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
        outAudio->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 24000); // 192 kbps
        hr = sinkWriter_->AddStream(outAudio, &audioStreamIndex_);
        outAudio->Release();
    }
    if (FAILED(hr)) {
        outError = L"Failed to add AAC audio stream to MP4 writer.";
        return false;
    }

    // 4. Input Audio Stream: PCM 48kHz 16-bit Stereo
    IMFMediaType* inAudio = nullptr;
    hr = MFCreateMediaType(&inAudio);
    if (SUCCEEDED(hr)) {
        inAudio->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        inAudio->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
        inAudio->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        inAudio->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
        inAudio->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
        inAudio->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
        inAudio->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 48000 * 4);
        hr = sinkWriter_->SetInputMediaType(audioStreamIndex_, inAudio, nullptr);
        inAudio->Release();
    }
    if (FAILED(hr)) {
        outError = L"Failed to set PCM input media type on MP4 writer.";
        return false;
    }

    hr = sinkWriter_->BeginWriting();
    if (FAILED(hr)) {
        outError = L"IMFSinkWriter::BeginWriting failed.";
        return false;
    }
    return true;
}

void VhsMediaWriter::ReleaseMp4Writer() {
    if (sinkWriter_) {
        sinkWriter_->Release();
        sinkWriter_ = nullptr;
    }
}

bool VhsMediaWriter::WriteAll(const void* buf, size_t len) {
    if (aviFile_ == INVALID_HANDLE_VALUE) return false;
    const uint8_t* ptr = static_cast<const uint8_t*>(buf);
    size_t remaining = len;
    while (remaining > 0) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(remaining, 16 * 1024 * 1024));
        DWORD written = 0;
        if (!WriteFile(aviFile_, ptr, chunk, &written, nullptr) || written != chunk) return false;
        ptr += written;
        remaining -= written;
    }
    return true;
}

bool VhsMediaWriter::WriteU32(uint32_t v) { return WriteAll(&v, 4); }
bool VhsMediaWriter::WriteU64(uint64_t v) { return WriteAll(&v, 8); }
bool VhsMediaWriter::WriteFourCC(const char cc[4]) { return WriteAll(cc, 4); }

uint64_t VhsMediaWriter::Tell() const {
    LARGE_INTEGER zero{}, pos{};
    SetFilePointerEx(aviFile_, zero, &pos, FILE_CURRENT);
    return static_cast<uint64_t>(pos.QuadPart);
}

bool VhsMediaWriter::Seek(uint64_t pos) {
    LARGE_INTEGER li{};
    li.QuadPart = static_cast<LONGLONG>(pos);
    return SetFilePointerEx(aviFile_, li, nullptr, FILE_BEGIN) != FALSE;
}

bool VhsMediaWriter::InitAviWriter(std::wstring& outError) {
    aviFile_ = CreateFileW(filePath_.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ,
        nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (aviFile_ == INVALID_HANDLE_VALUE) {
        outError = L"Failed to create VHS AVI file: " + filePath_;
        return false;
    }

    inFirstRiff_ = true;
    currentSegmentVideoFrames_ = 0;
    currentSegmentAudioSamples_ = 0;
    legacyIdx_.clear();
    segVideoIdx_.clear();
    segAudioIdx_.clear();
    superVideoIdx_.clear();
    superAudioIdx_.clear();

    const uint32_t frameBytes = static_cast<uint32_t>(width_) * static_cast<uint32_t>(height_) * 2;
    const double fpsDouble = static_cast<double>(fpsNum_) / static_cast<double>(fpsDen_);
    const uint32_t usPerFrame = static_cast<uint32_t>(1000000.0 / std::max(1.0, fpsDouble));

    posRiffStart_ = Tell();
    WriteFourCC("RIFF");
    posRiffSize_ = Tell();
    WriteU32(0);
    WriteFourCC("AVI ");

    WriteFourCC("LIST");
    uint64_t posHdrlSize = Tell();
    WriteU32(0);
    uint64_t hdrlBodyStart = Tell();
    WriteFourCC("hdrl");

    WriteFourCC("avih");
    WriteU32(sizeof(VhsAviMainHeader));
    posAvih_ = Tell();
    VhsAviMainHeader avih{};
    avih.dwMicroSecPerFrame = usPerFrame;
    avih.dwMaxBytesPerSec = static_cast<uint32_t>(frameBytes * fpsDouble + 48000.0 * 4.0);
    avih.dwFlags = 0x00000810; // AVIF_HASINDEX | AVIF_ISINTERLEAVED
    avih.dwStreams = 2;
    avih.dwSuggestedBufferSize = frameBytes;
    avih.dwWidth = static_cast<uint32_t>(width_);
    avih.dwHeight = static_cast<uint32_t>(height_);
    WriteAll(&avih, sizeof(avih));

    // Stream 0: YUY2 Video
    WriteFourCC("LIST");
    uint64_t posStrl0Size = Tell();
    WriteU32(0);
    uint64_t strl0Start = Tell();
    WriteFourCC("strl");

    WriteFourCC("strh");
    WriteU32(sizeof(VhsAviStreamHeader));
    posStrhVideo_ = Tell();
    VhsAviStreamHeader strh0{};
    strh0.fccType = MakeFourCCVhs('v', 'i', 'd', 's');
    strh0.fccHandler = MakeFourCCVhs('Y', 'U', 'Y', '2');
    strh0.dwScale = static_cast<uint32_t>(fpsDen_);
    strh0.dwRate = static_cast<uint32_t>(fpsNum_);
    strh0.dwSuggestedBufferSize = frameBytes;
    strh0.dwQuality = 0xFFFFFFFF;
    strh0.rcRight = static_cast<int16_t>(width_);
    strh0.rcBottom = static_cast<int16_t>(height_);
    WriteAll(&strh0, sizeof(strh0));

    WriteFourCC("strf");
    WriteU32(sizeof(VhsAviBitmapInfoHeader));
    VhsAviBitmapInfoHeader bih{};
    bih.biSize = sizeof(VhsAviBitmapInfoHeader);
    bih.biWidth = width_;
    bih.biHeight = height_;
    bih.biPlanes = 1;
    bih.biBitCount = 16;
    bih.biCompression = MakeFourCCVhs('Y', 'U', 'Y', '2');
    bih.biSizeImage = frameBytes;
    WriteAll(&bih, sizeof(bih));

    uint32_t superIdxPayloadSize = sizeof(VhsAviSuperIndexHeader) + kMaxSuperIndexEntries * 16;
    WriteFourCC("indx");
    WriteU32(superIdxPayloadSize);
    posSuperIdxVideo_ = Tell();
    {
        std::vector<uint8_t> zeros(superIdxPayloadSize, 0);
        VhsAviSuperIndexHeader hdr{};
        hdr.wLongsPerEntry = 4;
        hdr.bIndexType = 0;
        hdr.dwChunkId = MakeFourCCVhs('0', '0', 'd', 'c');
        std::memcpy(zeros.data(), &hdr, sizeof(hdr));
        WriteAll(zeros.data(), zeros.size());
    }

    uint64_t strl0End = Tell();
    Seek(posStrl0Size);
    WriteU32(static_cast<uint32_t>(strl0End - strl0Start));
    Seek(strl0End);

    // Stream 1: 48kHz 16-bit Stereo PCM
    WriteFourCC("LIST");
    uint64_t posStrl1Size = Tell();
    WriteU32(0);
    uint64_t strl1Start = Tell();
    WriteFourCC("strl");

    WriteFourCC("strh");
    WriteU32(sizeof(VhsAviStreamHeader));
    posStrhAudio_ = Tell();
    VhsAviStreamHeader strh1{};
    strh1.fccType = MakeFourCCVhs('a', 'u', 'd', 's');
    strh1.dwScale = 1;
    strh1.dwRate = 48000;
    strh1.dwSuggestedBufferSize = 48000 * 4 / 10;
    strh1.dwQuality = 0xFFFFFFFF;
    strh1.dwSampleSize = 4;
    WriteAll(&strh1, sizeof(strh1));

    WriteFourCC("strf");
    WriteU32(sizeof(VhsAviWaveFormatEx));
    VhsAviWaveFormatEx wfx{};
    wfx.wFormatTag = 1;
    wfx.nChannels = 2;
    wfx.nSamplesPerSec = 48000;
    wfx.wBitsPerSample = 16;
    wfx.nBlockAlign = 4;
    wfx.nAvgBytesPerSec = 48000 * 4;
    WriteAll(&wfx, sizeof(wfx));

    WriteFourCC("indx");
    WriteU32(superIdxPayloadSize);
    posSuperIdxAudio_ = Tell();
    {
        std::vector<uint8_t> zeros(superIdxPayloadSize, 0);
        VhsAviSuperIndexHeader hdr{};
        hdr.wLongsPerEntry = 4;
        hdr.bIndexType = 0;
        hdr.dwChunkId = MakeFourCCVhs('0', '1', 'w', 'b');
        std::memcpy(zeros.data(), &hdr, sizeof(hdr));
        WriteAll(zeros.data(), zeros.size());
    }

    uint64_t strl1End = Tell();
    Seek(posStrl1Size);
    WriteU32(static_cast<uint32_t>(strl1End - strl1Start));
    Seek(strl1End);

    // OpenDML dmlh
    WriteFourCC("LIST");
    WriteU32(4 + 8 + 248);
    WriteFourCC("odml");
    WriteFourCC("dmlh");
    WriteU32(248);
    posDmlh_ = Tell();
    {
        std::vector<uint8_t> dmlh(248, 0);
        WriteAll(dmlh.data(), dmlh.size());
    }

    uint64_t hdrlEnd = Tell();
    Seek(posHdrlSize);
    WriteU32(static_cast<uint32_t>(hdrlEnd - hdrlBodyStart));
    Seek(hdrlEnd);

    // LIST INFO + top-level IDIT
    {
        std::string soft = "MiniDV Transfer VHS Capture";
        auto icrd = FormatVhsIcrdFixed20(manualDate_);
        auto padEven = [](size_t n) { return (n + 1) & ~size_t(1); };
        size_t sLen = soft.size() + 1;
        constexpr size_t dLen = 20;

        WriteFourCC("LIST");
        WriteU32(static_cast<uint32_t>(4 + 8 + padEven(sLen) + 8 + dLen));
        WriteFourCC("INFO");
        WriteFourCC("ISFT");
        WriteU32(static_cast<uint32_t>(sLen));
        WriteAll(soft.c_str(), sLen);
        if (sLen & 1) { uint8_t z = 0; WriteAll(&z, 1); }
        WriteFourCC("ICRD");
        WriteU32(static_cast<uint32_t>(dLen));
        WriteAll(icrd.data(), icrd.size());
    }
    {
        auto idit = FormatVhsIditFixed26(manualDate_);
        WriteFourCC("IDIT");
        WriteU32(static_cast<uint32_t>(idit.size()));
        WriteAll(idit.data(), idit.size());
    }

    WriteFourCC("LIST");
    posMoviSize_ = Tell();
    WriteU32(0);
    posMoviStart_ = Tell();
    WriteFourCC("movi");
    currentSegmentBaseOffset_ = posMoviStart_;
    bytesWritten_ = Tell();
    return true;
}

bool VhsMediaWriter::WriteStdIdx(
    int streamIdx,
    const std::vector<StdIdxEntry>& entries,
    uint64_t baseOffset,
    uint32_t duration)
{
    if (entries.empty()) return true;
    uint64_t chunkStart = Tell();
    char fcc[4] = { 'i', 'x', '0', static_cast<char>('0' + streamIdx) };
    uint32_t payloadSize = static_cast<uint32_t>(sizeof(VhsAviStdIndexHeader) + entries.size() * sizeof(StdIdxEntry));
    WriteFourCC(fcc);
    WriteU32(payloadSize);

    VhsAviStdIndexHeader hdr{};
    hdr.wLongsPerEntry = 2;
    hdr.bIndexType = 1;
    hdr.nEntriesInUse = static_cast<uint32_t>(entries.size());
    hdr.dwChunkId = (streamIdx == 0) ? MakeFourCCVhs('0', '0', 'd', 'c') : MakeFourCCVhs('0', '1', 'w', 'b');
    hdr.qwBaseOffset = baseOffset;
    WriteAll(&hdr, sizeof(hdr));
    WriteAll(entries.data(), entries.size() * sizeof(StdIdxEntry));

    SuperIdxEntry se{ chunkStart, payloadSize + 8, duration };
    if (streamIdx == 0 && superVideoIdx_.size() < kMaxSuperIndexEntries) superVideoIdx_.push_back(se);
    else if (streamIdx == 1 && superAudioIdx_.size() < kMaxSuperIndexEntries) superAudioIdx_.push_back(se);
    return true;
}

bool VhsMediaWriter::FlushCurrentAviSegment(bool openNextAvix) {
    WriteStdIdx(0, segVideoIdx_, currentSegmentBaseOffset_, currentSegmentVideoFrames_);
    WriteStdIdx(1, segAudioIdx_, currentSegmentBaseOffset_, currentSegmentAudioSamples_);

    uint64_t moviEnd = Tell();
    Seek(posMoviSize_);
    WriteU32(static_cast<uint32_t>(moviEnd - posMoviStart_));
    Seek(moviEnd);

    if (inFirstRiff_ && !legacyIdx_.empty()) {
        WriteFourCC("idx1");
        WriteU32(static_cast<uint32_t>(legacyIdx_.size() * sizeof(LegacyIdxEntry)));
        WriteAll(legacyIdx_.data(), legacyIdx_.size() * sizeof(LegacyIdxEntry));
    }

    uint64_t riffEnd = Tell();
    Seek(posRiffSize_);
    WriteU32(static_cast<uint32_t>(riffEnd - (posRiffStart_ + 8)));
    Seek(riffEnd);

    inFirstRiff_ = false;
    segVideoIdx_.clear();
    segAudioIdx_.clear();
    currentSegmentVideoFrames_ = 0;
    currentSegmentAudioSamples_ = 0;

    if (openNextAvix) {
        posRiffStart_ = Tell();
        WriteFourCC("RIFF");
        posRiffSize_ = Tell();
        WriteU32(0);
        WriteFourCC("AVIX");

        WriteFourCC("LIST");
        posMoviSize_ = Tell();
        WriteU32(0);
        posMoviStart_ = Tell();
        WriteFourCC("movi");
        currentSegmentBaseOffset_ = posMoviStart_;
    }

    bytesWritten_ = Tell();
    return true;
}

bool VhsMediaWriter::PatchAviHeadersOnClose() {
    uint32_t firstRiffFrames = 0;
    for (const auto& le : legacyIdx_) {
        if (le.ckid == MakeFourCCVhs('0', '0', 'd', 'c')) firstRiffFrames++;
    }
    uint32_t clampedFrames = static_cast<uint32_t>(std::min<uint64_t>(totalFrames_, 0xFFFFFFFFULL));

    Seek(posAvih_ + 16);
    WriteU32(firstRiffFrames > 0 ? firstRiffFrames : clampedFrames);

    Seek(posStrhVideo_ + 32);
    WriteU32(clampedFrames);

    Seek(posSuperIdxVideo_);
    VhsAviSuperIndexHeader vHdr{};
    vHdr.wLongsPerEntry = 4;
    vHdr.nEntriesInUse = static_cast<uint32_t>(superVideoIdx_.size());
    vHdr.dwChunkId = MakeFourCCVhs('0', '0', 'd', 'c');
    WriteAll(&vHdr, sizeof(vHdr));
    for (const auto& e : superVideoIdx_) {
        WriteU64(e.qwOffset);
        WriteU32(e.dwSize);
        WriteU32(e.dwDuration);
    }

    Seek(posStrhAudio_ + 32);
    WriteU32(static_cast<uint32_t>(std::min<uint64_t>(totalAudioSamples_, 0xFFFFFFFFULL)));

    Seek(posSuperIdxAudio_);
    VhsAviSuperIndexHeader aHdr{};
    aHdr.wLongsPerEntry = 4;
    aHdr.nEntriesInUse = static_cast<uint32_t>(superAudioIdx_.size());
    aHdr.dwChunkId = MakeFourCCVhs('0', '1', 'w', 'b');
    WriteAll(&aHdr, sizeof(aHdr));
    for (const auto& e : superAudioIdx_) {
        WriteU64(e.qwOffset);
        WriteU32(e.dwSize);
        WriteU32(e.dwDuration);
    }

    Seek(posDmlh_);
    WriteU32(clampedFrames);
    return true;
}

bool VhsMediaWriter::WriteVideoFrame(
    const uint8_t* bgraTopDown,
    int width,
    int height,
    int64_t timestamp100ns,
    int64_t duration100ns)
{
    std::lock_guard<std::mutex> lk(writeMutex_);
    if (!isOpen_ || !bgraTopDown || width != width_ || height != height_) return false;

    if (format_ == VhsOutputFormat::Mp4H264) {
        if (!sinkWriter_) return false;
        const size_t stride = static_cast<size_t>(width_) * 4;
        const size_t bufBytes = stride * height_;
        rgb32BottomUpScratch_.resize(bufBytes);
        for (int y = 0; y < height_; ++y) {
            std::memcpy(rgb32BottomUpScratch_.data() + static_cast<size_t>(height_ - 1 - y) * stride,
                        bgraTopDown + static_cast<size_t>(y) * stride, stride);
        }

        IMFMediaBuffer* buf = nullptr;
        if (FAILED(MFCreateMemoryBuffer(static_cast<DWORD>(bufBytes), &buf)) || !buf) return false;
        BYTE* dst = nullptr;
        if (SUCCEEDED(buf->Lock(&dst, nullptr, nullptr)) && dst) {
            std::memcpy(dst, rgb32BottomUpScratch_.data(), bufBytes);
            buf->Unlock();
            buf->SetCurrentLength(static_cast<DWORD>(bufBytes));
        }

        IMFSample* sample = nullptr;
        HRESULT hr = MFCreateSample(&sample);
        if (SUCCEEDED(hr) && sample) {
            sample->AddBuffer(buf);
            sample->SetSampleTime(timestamp100ns);
            sample->SetSampleDuration(duration100ns);
            hr = sinkWriter_->WriteSample(videoStreamIndex_, sample);
            sample->Release();
        }
        buf->Release();
        if (FAILED(hr)) return false;

        totalFrames_++;
        // Approximate written file size cleanly while MP4 is still open (exact on Close)
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (GetFileAttributesExW(filePath_.c_str(), GetFileExInfoStandard, &fad)) {
            ULARGE_INTEGER uli{};
            uli.LowPart = fad.nFileSizeLow;
            uli.HighPart = fad.nFileSizeHigh;
            bytesWritten_ = uli.QuadPart;
        }
        return true;
    }

    // OpenDML YUY2 AVI
    if (Tell() - posRiffStart_ >= kMaxRiffSegmentBytes && superVideoIdx_.size() + 1 < kMaxSuperIndexEntries) {
        if (!FlushCurrentAviSegment(true)) return false;
    }

    BgraTopDownToYuy2(bgraTopDown, width_, height_, yuy2Scratch_);
    uint32_t frameBytes = static_cast<uint32_t>(yuy2Scratch_.size());
    uint64_t hdrPos = Tell();
    WriteFourCC("00dc");
    WriteU32(frameBytes);
    uint64_t dataPos = Tell();
    if (!WriteAll(yuy2Scratch_.data(), frameBytes)) return false;
    if (frameBytes & 1) { uint8_t z = 0; WriteAll(&z, 1); }

    if (inFirstRiff_) {
        legacyIdx_.push_back({ MakeFourCCVhs('0', '0', 'd', 'c'), 0x10,
            static_cast<uint32_t>(hdrPos - posMoviStart_), frameBytes });
    }
    segVideoIdx_.push_back({ static_cast<uint32_t>(dataPos - currentSegmentBaseOffset_), frameBytes });
    currentSegmentVideoFrames_++;
    totalFrames_++;
    bytesWritten_ = Tell();
    return true;
}

bool VhsMediaWriter::WriteAudioPcm(
    const int16_t* stereoSamples,
    size_t sampleFrames,
    int64_t timestamp100ns)
{
    std::lock_guard<std::mutex> lk(writeMutex_);
    if (!isOpen_ || !stereoSamples || sampleFrames == 0) return false;

    const size_t audioBytes = sampleFrames * 2 * sizeof(int16_t);
    if (format_ == VhsOutputFormat::Mp4H264) {
        if (!sinkWriter_) return false;
        IMFMediaBuffer* buf = nullptr;
        if (FAILED(MFCreateMemoryBuffer(static_cast<DWORD>(audioBytes), &buf)) || !buf) return false;
        BYTE* dst = nullptr;
        if (SUCCEEDED(buf->Lock(&dst, nullptr, nullptr)) && dst) {
            std::memcpy(dst, stereoSamples, audioBytes);
            buf->Unlock();
            buf->SetCurrentLength(static_cast<DWORD>(audioBytes));
        }

        IMFSample* sample = nullptr;
        HRESULT hr = MFCreateSample(&sample);
        if (SUCCEEDED(hr) && sample) {
            sample->AddBuffer(buf);
            sample->SetSampleTime(timestamp100ns);
            sample->SetSampleDuration(static_cast<int64_t>(sampleFrames) * 10000000LL / 48000LL);
            hr = sinkWriter_->WriteSample(audioStreamIndex_, sample);
            sample->Release();
        }
        buf->Release();
        if (SUCCEEDED(hr)) totalAudioSamples_ += sampleFrames;
        return SUCCEEDED(hr);
    }

    if (Tell() - posRiffStart_ >= kMaxRiffSegmentBytes && superVideoIdx_.size() + 1 < kMaxSuperIndexEntries) {
        if (!FlushCurrentAviSegment(true)) return false;
    }

    uint64_t hdrPos = Tell();
    WriteFourCC("01wb");
    WriteU32(static_cast<uint32_t>(audioBytes));
    uint64_t dataPos = Tell();
    if (!WriteAll(stereoSamples, audioBytes)) return false;
    if (audioBytes & 1) { uint8_t z = 0; WriteAll(&z, 1); }

    if (inFirstRiff_) {
        legacyIdx_.push_back({ MakeFourCCVhs('0', '1', 'w', 'b'), 0x10,
            static_cast<uint32_t>(hdrPos - posMoviStart_), static_cast<uint32_t>(audioBytes) });
    }
    segAudioIdx_.push_back({ static_cast<uint32_t>(dataPos - currentSegmentBaseOffset_), static_cast<uint32_t>(audioBytes) });
    currentSegmentAudioSamples_ += static_cast<uint32_t>(sampleFrames);
    totalAudioSamples_ += sampleFrames;
    bytesWritten_ = Tell();
    return true;
}

bool VhsMediaWriter::Close(bool stampManualDate) {
    bool ok = true;
    {
        std::lock_guard<std::mutex> lk(writeMutex_);
        if (!isOpen_) return true;

        if (format_ == VhsOutputFormat::Mp4H264) {
            if (sinkWriter_) {
                HRESULT hr = sinkWriter_->Finalize();
                ok = SUCCEEDED(hr);
                ReleaseMp4Writer();
            }
            if (mfStarted_) {
                MFShutdown();
                mfStarted_ = false;
            }
            WIN32_FILE_ATTRIBUTE_DATA fad{};
            if (GetFileAttributesExW(filePath_.c_str(), GetFileExInfoStandard, &fad)) {
                ULARGE_INTEGER uli{};
                uli.LowPart = fad.nFileSizeLow;
                uli.HighPart = fad.nFileSizeHigh;
                bytesWritten_ = uli.QuadPart;
            }
        } else {
            if (aviFile_ != INVALID_HANDLE_VALUE) {
                ok = FlushCurrentAviSegment(false);
                if (ok) ok = PatchAviHeadersOnClose();
                FlushFileBuffers(aviFile_);
                CloseHandle(aviFile_);
                aviFile_ = INVALID_HANDLE_VALUE;
            }
        }
        isOpen_ = false;
    }

    if (ok && stampManualDate && manualDate_.valid) {
        if (format_ == VhsOutputFormat::Mp4H264) {
            PatchMp4CreationDate(filePath_, manualDate_);
        }
        ApplyRecordingTimestamp(filePath_, manualDate_);
    }
    return ok;
}

} // namespace dv
