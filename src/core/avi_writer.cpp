#include "avi_writer.h"
#include <shlobj.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>

namespace dv {

namespace {

constexpr uint32_t MakeFourCC(char a, char b, char c, char d) {
    return static_cast<uint32_t>(static_cast<uint8_t>(a)) |
           (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 8) |
           (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(d)) << 24);
}

#pragma pack(push, 1)
struct AviMainHeader {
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

struct AviStreamHeader {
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
    int16_t  rcLeft;
    int16_t  rcTop;
    int16_t  rcRight;
    int16_t  rcBottom;
};

struct AviBitmapInfoHeader {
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

struct AviWaveFormatEx {
    uint16_t wFormatTag;
    uint16_t nChannels;
    uint32_t nSamplesPerSec;
    uint32_t nAvgBytesPerSec;
    uint16_t nBlockAlign;
    uint16_t wBitsPerSample;
    uint16_t cbSize;
};

struct DvInfoStruct {
    uint32_t dwDVAAuxSrc;
    uint32_t dwDVAAuxCtl;
    uint32_t dwDVAAuxSrc1;
    uint32_t dwDVAAuxCtl1;
    uint32_t dwDVVAuxSrc;
    uint32_t dwDVVAuxCtl;
    uint32_t dwDVReserved[2];
};

struct AviSuperIndexHeader {
    uint16_t wLongsPerEntry; // 4
    uint8_t  bIndexSubType;  // 0
    uint8_t  bIndexType;     // 0 = AVI_INDEX_OF_INDEXES
    uint32_t nEntriesInUse;
    uint32_t dwChunkId;
    uint32_t dwReserved[3];
};

struct AviStdIndexHeader {
    uint16_t wLongsPerEntry; // 2
    uint8_t  bIndexSubType;  // 0
    uint8_t  bIndexType;     // 1 = AVI_INDEX_OF_CHUNKS
    uint32_t nEntriesInUse;
    uint32_t dwChunkId;
    uint64_t qwBaseOffset;
    uint32_t dwReserved3;
};
#pragma pack(pop)

std::array<char, 20> FormatIcrdFixed20(const DvDateTime& dt) {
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

std::array<char, 26> FormatIditFixed26(const DvDateTime& dt) {
    std::array<char, 26> buf{};
    if (!dt.valid || dt.year < 1980 || dt.year > 2099) {
        return buf;
    }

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

bool EnsureDirectoryExists(const std::wstring& dirPath) {
    if (dirPath.empty()) return false;
    int res = SHCreateDirectoryExW(nullptr, dirPath.c_str(), nullptr);
    return res == ERROR_SUCCESS || res == ERROR_ALREADY_EXISTS || res == ERROR_FILE_EXISTS;
}

double GetFreeDiskSpaceGB(const std::wstring& folderPath) {
    std::wstring probe = folderPath;
    if (probe.empty()) probe = L"C:\\";
    // Walk up until an existing parent directory is found
    while (!probe.empty() && GetFileAttributesW(probe.c_str()) == INVALID_FILE_ATTRIBUTES) {
        auto slash = probe.find_last_of(L"\\/");
        if (slash == std::wstring::npos || slash < 2) break;
        probe = probe.substr(0, slash);
        if (probe.size() == 2 && probe[1] == L':') {
            probe += L"\\";
            break;
        }
    }
    ULARGE_INTEGER avail{}, total{}, freeBytes{};
    if (!GetDiskFreeSpaceExW(probe.c_str(), &avail, &total, &freeBytes)) {
        return 0.0;
    }
    return static_cast<double>(avail.QuadPart) / (1024.0 * 1024.0 * 1024.0);
}

bool ApplyRecordingTimestamp(const std::wstring& filePath, const DvDateTime& recDateTime) {
    FILETIME ft{};
    if (!recDateTime.ToFileTime(ft)) return false;
    HANDLE h = CreateFileW(filePath.c_str(), FILE_WRITE_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    BOOL ok = SetFileTime(h, &ft, nullptr, &ft);
    CloseHandle(h);
    return ok != FALSE;
}

DvMediaWriter::~DvMediaWriter() {
    if (IsOpen()) {
        Close(false, {});
    }
}

bool DvMediaWriter::WriteAll(const void* buf, size_t len) {
    if (file_ == INVALID_HANDLE_VALUE) return false;
    const uint8_t* ptr = static_cast<const uint8_t*>(buf);
    size_t remaining = len;
    while (remaining > 0) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(remaining, 16 * 1024 * 1024));
        DWORD written = 0;
        if (!WriteFile(file_, ptr, chunk, &written, nullptr) || written != chunk) {
            return false;
        }
        ptr += written;
        remaining -= written;
    }
    return true;
}

bool DvMediaWriter::WriteU32(uint32_t v) { return WriteAll(&v, 4); }
bool DvMediaWriter::WriteU16(uint16_t v) { return WriteAll(&v, 2); }
bool DvMediaWriter::WriteU64(uint64_t v) { return WriteAll(&v, 8); }
bool DvMediaWriter::WriteFourCC(const char cc[4]) { return WriteAll(cc, 4); }

uint64_t DvMediaWriter::Tell() const {
    LARGE_INTEGER zero{}, pos{};
    SetFilePointerEx(file_, zero, &pos, FILE_CURRENT);
    return static_cast<uint64_t>(pos.QuadPart);
}

bool DvMediaWriter::Seek(uint64_t pos) {
    LARGE_INTEGER li{};
    li.QuadPart = static_cast<LONGLONG>(pos);
    return SetFilePointerEx(file_, li, nullptr, FILE_BEGIN) != FALSE;
}

bool DvMediaWriter::Open(
    const std::wstring& path,
    ContainerFormat container,
    VideoStandard standard,
    TapeFormat tapeFormat,
    int audioSampleRate,
    int audioChannels,
    const DvDateTime& recordingDate)
{
    if (IsOpen()) Close(false, {});

    auto slash = path.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
        EnsureDirectoryExists(path.substr(0, slash));
    }

    file_ = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ,
        nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file_ == INVALID_HANDLE_VALUE) return false;

    filePath_ = path;
    container_ = container;
    standard_ = (standard == VideoStandard::Unknown) ? VideoStandard::NTSC_525_60 : standard;
    tapeFormat_ = tapeFormat;
    audioSampleRate_ = (audioSampleRate > 0) ? audioSampleRate : 48000;
    audioChannels_ = (audioChannels == 4) ? 4 : 2;
    recDate_ = recordingDate;

    totalFrames_ = 0;
    totalAudioSamples_ = 0;
    bytesWritten_ = 0;
    maxFrameSize_ = 0;
    inFirstRiff_ = true;
    posIcrdData_ = 0;
    posIditData_ = 0;
    currentSegmentVideoFrames_ = 0;
    currentSegmentAudioSamples_ = 0;
    legacyIdx_.clear();
    segVideoIdx_.clear();
    segAudioIdx_.clear();
    superVideoIdx_.clear();
    superAudioIdx_.clear();

    if (container_ == ContainerFormat::AviType1 || container_ == ContainerFormat::AviType2) {
        if (!WriteAviHeaders()) {
            CloseHandle(file_);
            file_ = INVALID_HANDLE_VALUE;
            return false;
        }
    }

    bytesWritten_ = Tell();
    return true;
}

bool DvMediaWriter::WriteAviHeaders() {
    const bool isPal = (standard_ == VideoStandard::PAL_625_50);
    const bool isType2 = (container_ == ContainerFormat::AviType2);
    const bool isDvcpro50 = (tapeFormat_ == TapeFormat::DVCPRO50);
    const uint32_t width = 720;
    const uint32_t height = isPal ? 576 : 480;
    const uint32_t frameBytes = isDvcpro50
        ? (isPal ? static_cast<uint32_t>(kPalDvcpro50FrameBytes) : static_cast<uint32_t>(kNtscDvcpro50FrameBytes))
        : (isPal ? static_cast<uint32_t>(kPalDvFrameBytes) : static_cast<uint32_t>(kNtscDvFrameBytes));
    const uint32_t scale = isPal ? 1 : 1001;
    const uint32_t rate  = isPal ? 25 : 30000;
    const uint32_t usPerFrame = isPal ? 40000 : 33367;
    const uint32_t handlerFourCC = isDvcpro50 ? MakeFourCC('d', 'v', '5', '0') : MakeFourCC('d', 'v', 's', 'd');

    // RIFF 'AVI '
    posRiffStart_ = Tell();
    WriteFourCC("RIFF");
    posRiffSize_ = Tell();
    WriteU32(0);
    WriteFourCC("AVI ");

    // LIST 'hdrl'
    WriteFourCC("LIST");
    uint64_t posHdrlSize = Tell();
    WriteU32(0);
    uint64_t hdrlBodyStart = Tell();
    WriteFourCC("hdrl");

    // 'avih'
    WriteFourCC("avih");
    WriteU32(sizeof(AviMainHeader));
    posAvih_ = Tell();
    AviMainHeader avih{};
    avih.dwMicroSecPerFrame = usPerFrame;
    avih.dwMaxBytesPerSec = frameBytes * (isPal ? 25 : 30) + (isType2 ? audioSampleRate_ * audioChannels_ * 2 : 0);
    avih.dwFlags = 0x00000810; // AVIF_HASINDEX | AVIF_ISINTERLEAVED
    avih.dwStreams = isType2 ? 2 : 1;
    avih.dwSuggestedBufferSize = frameBytes;
    avih.dwWidth = width;
    avih.dwHeight = height;
    WriteAll(&avih, sizeof(avih));

    // Stream 0: Video (Type-2 'vids') or Interleaved DV (Type-1 'ivas')
    WriteFourCC("LIST");
    uint64_t posStrl0Size = Tell();
    WriteU32(0);
    uint64_t strl0Start = Tell();
    WriteFourCC("strl");

    WriteFourCC("strh");
    WriteU32(sizeof(AviStreamHeader));
    posStrhVideo_ = Tell();
    AviStreamHeader strh0{};
    strh0.fccType = isType2 ? MakeFourCC('v', 'i', 'd', 's') : MakeFourCC('i', 'v', 'a', 's');
    strh0.fccHandler = handlerFourCC;
    strh0.dwScale = scale;
    strh0.dwRate = rate;
    strh0.dwSuggestedBufferSize = frameBytes;
    strh0.dwQuality = 0xFFFFFFFF;
    strh0.rcRight = static_cast<int16_t>(width);
    strh0.rcBottom = static_cast<int16_t>(height);
    WriteAll(&strh0, sizeof(strh0));

    // 'strf'
    if (isType2) {
        WriteFourCC("strf");
        WriteU32(sizeof(AviBitmapInfoHeader));
        AviBitmapInfoHeader bih{};
        bih.biSize = sizeof(AviBitmapInfoHeader);
        bih.biWidth = static_cast<int32_t>(width);
        bih.biHeight = static_cast<int32_t>(height);
        bih.biPlanes = 1;
        bih.biBitCount = 24;
        bih.biCompression = handlerFourCC;
        bih.biSizeImage = frameBytes;
        WriteAll(&bih, sizeof(bih));
    } else {
        WriteFourCC("strf");
        WriteU32(sizeof(DvInfoStruct));
        DvInfoStruct dvi{};
        // Standard DVINFO defaults (525-60 or 625-50)
        dvi.dwDVVAuxSrc = isPal ? 0x00200000 : 0x00000000;
        WriteAll(&dvi, sizeof(dvi));
    }

    // OpenDML Super Index placeholder 'indx' for stream 0
    uint32_t superIdxPayloadSize = sizeof(AviSuperIndexHeader) + kMaxSuperIndexEntries * 16;
    WriteFourCC("indx");
    WriteU32(superIdxPayloadSize);
    posSuperIdxVideo_ = Tell();
    {
        std::vector<uint8_t> zeros(superIdxPayloadSize, 0);
        AviSuperIndexHeader hdr{};
        hdr.wLongsPerEntry = 4;
        hdr.bIndexSubType = 0;
        hdr.bIndexType = 0; // AVI_INDEX_OF_INDEXES
        hdr.dwChunkId = MakeFourCC('0', '0', 'd', 'c');
        std::memcpy(zeros.data(), &hdr, sizeof(hdr));
        WriteAll(zeros.data(), zeros.size());
    }

    uint64_t strl0End = Tell();
    Seek(posStrl0Size);
    WriteU32(static_cast<uint32_t>(strl0End - strl0Start));
    Seek(strl0End);

    // Stream 1: Uncompressed PCM Audio (Type-2 only)
    if (isType2) {
        WriteFourCC("LIST");
        uint64_t posStrl1Size = Tell();
        WriteU32(0);
        uint64_t strl1Start = Tell();
        WriteFourCC("strl");

        uint16_t blockAlign = static_cast<uint16_t>(audioChannels_ * 2);
        WriteFourCC("strh");
        WriteU32(sizeof(AviStreamHeader));
        posStrhAudio_ = Tell();
        AviStreamHeader strh1{};
        strh1.fccType = MakeFourCC('a', 'u', 'd', 's');
        strh1.fccHandler = 0;
        strh1.dwScale = 1;
        strh1.dwRate = static_cast<uint32_t>(audioSampleRate_);
        strh1.dwSuggestedBufferSize = static_cast<uint32_t>(audioSampleRate_ * blockAlign / 25);
        strh1.dwQuality = 0xFFFFFFFF;
        strh1.dwSampleSize = blockAlign;
        WriteAll(&strh1, sizeof(strh1));

        WriteFourCC("strf");
        WriteU32(sizeof(AviWaveFormatEx));
        AviWaveFormatEx wfx{};
        wfx.wFormatTag = 1; // WAVE_FORMAT_PCM
        wfx.nChannels = static_cast<uint16_t>(audioChannels_);
        wfx.nSamplesPerSec = static_cast<uint32_t>(audioSampleRate_);
        wfx.wBitsPerSample = 16;
        wfx.nBlockAlign = blockAlign;
        wfx.nAvgBytesPerSec = static_cast<uint32_t>(audioSampleRate_) * blockAlign;
        wfx.cbSize = 0;
        WriteAll(&wfx, sizeof(wfx));

        WriteFourCC("indx");
        WriteU32(superIdxPayloadSize);
        posSuperIdxAudio_ = Tell();
        {
            std::vector<uint8_t> zeros(superIdxPayloadSize, 0);
            AviSuperIndexHeader hdr{};
            hdr.wLongsPerEntry = 4;
            hdr.bIndexSubType = 0;
            hdr.bIndexType = 0;
            hdr.dwChunkId = MakeFourCC('0', '1', 'w', 'b');
            std::memcpy(zeros.data(), &hdr, sizeof(hdr));
            WriteAll(zeros.data(), zeros.size());
        }

        uint64_t strl1End = Tell();
        Seek(posStrl1Size);
        WriteU32(static_cast<uint32_t>(strl1End - strl1Start));
        Seek(strl1End);
    }

    // OpenDML LIST 'odml' -> 'dmlh'
    WriteFourCC("LIST");
    WriteU32(4 + 8 + 248); // 'odml' + 'dmlh' chunk
    WriteFourCC("odml");
    WriteFourCC("dmlh");
    WriteU32(248);
    posDmlh_ = Tell();
    {
        std::vector<uint8_t> dmlh(248, 0);
        WriteAll(dmlh.data(), dmlh.size());
    }

    // Patch LIST 'hdrl' size
    uint64_t hdrlEnd = Tell();
    Seek(posHdrlSize);
    WriteU32(static_cast<uint32_t>(hdrlEnd - hdrlBodyStart));
    Seek(hdrlEnd);

    // Optional LIST 'INFO' with software name and fixed-size MiniDV recording date ('ICRD')
    {
        std::string soft = "MiniDV Transfer (Re-imagined WinDV)";
        auto icrd = FormatIcrdFixed20(recDate_);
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
        posIcrdData_ = Tell();
        WriteAll(icrd.data(), icrd.size());
    }

    // Top-level RIFF 'IDIT' chunk ("Media created" for Windows Explorer Details & MediaInfo)
    {
        auto idit = FormatIditFixed26(recDate_);
        WriteFourCC("IDIT");
        WriteU32(static_cast<uint32_t>(idit.size()));
        posIditData_ = Tell();
        WriteAll(idit.data(), idit.size());
    }

    // Begin LIST 'movi'
    WriteFourCC("LIST");
    posMoviSize_ = Tell();
    WriteU32(0);
    posMoviStart_ = Tell();
    WriteFourCC("movi");
    currentSegmentBaseOffset_ = posMoviStart_;

    return true;
}

bool DvMediaWriter::WriteStandardIndexChunk(
    int streamIdx,
    const std::vector<StdIdxEntry>& entries,
    uint64_t baseOffset,
    uint32_t duration)
{
    if (entries.empty()) return true;
    uint64_t chunkStart = Tell();
    char fcc[4] = { 'i', 'x', '0', static_cast<char>('0' + streamIdx) };
    uint32_t payloadSize = static_cast<uint32_t>(sizeof(AviStdIndexHeader) + entries.size() * sizeof(StdIdxEntry));

    WriteFourCC(fcc);
    WriteU32(payloadSize);

    AviStdIndexHeader hdr{};
    hdr.wLongsPerEntry = 2;
    hdr.bIndexSubType = 0;
    hdr.bIndexType = 1; // AVI_INDEX_OF_CHUNKS
    hdr.nEntriesInUse = static_cast<uint32_t>(entries.size());
    hdr.dwChunkId = (streamIdx == 0) ? MakeFourCC('0', '0', 'd', 'c') : MakeFourCC('0', '1', 'w', 'b');
    hdr.qwBaseOffset = baseOffset;
    WriteAll(&hdr, sizeof(hdr));
    WriteAll(entries.data(), entries.size() * sizeof(StdIdxEntry));

    SuperIdxEntry se{};
    se.qwOffset = chunkStart;
    se.dwSize = payloadSize + 8;
    se.dwDuration = duration;
    if (streamIdx == 0 && superVideoIdx_.size() < kMaxSuperIndexEntries) {
        superVideoIdx_.push_back(se);
    } else if (streamIdx == 1 && superAudioIdx_.size() < kMaxSuperIndexEntries) {
        superAudioIdx_.push_back(se);
    }
    return true;
}

bool DvMediaWriter::FlushCurrentRiffSegment(bool openNextAvix) {
    // Write OpenDML standard index chunks ('ix00', 'ix01') inside LIST 'movi'
    WriteStandardIndexChunk(0, segVideoIdx_, currentSegmentBaseOffset_, currentSegmentVideoFrames_);
    if (container_ == ContainerFormat::AviType2) {
        WriteStandardIndexChunk(1, segAudioIdx_, currentSegmentBaseOffset_, currentSegmentAudioSamples_);
    }

    uint64_t moviEnd = Tell();
    Seek(posMoviSize_);
    WriteU32(static_cast<uint32_t>(moviEnd - posMoviStart_));
    Seek(moviEnd);

    // Write legacy 'idx1' only at the end of the first RIFF 'AVI ' chunk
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

bool DvMediaWriter::WriteDvFrame(const uint8_t* dvData, size_t dvSize, const ExtractedPcmAudio* pcm) {
    if (!IsOpen() || !dvData || dvSize == 0) return false;

    if (container_ == ContainerFormat::RawDv || container_ == ContainerFormat::Mpeg2Ts) {
        if (!WriteAll(dvData, dvSize)) return false;
        totalFrames_++;
        bytesWritten_ += dvSize;
        return true;
    }

    // Check if we need to roll over to a new OpenDML RIFF 'AVIX' segment (~900 MB per segment)
    uint64_t currentPos = Tell();
    if (currentPos - posRiffStart_ >= kMaxRiffSegmentBytes && superVideoIdx_.size() + 1 < kMaxSuperIndexEntries) {
        if (!FlushCurrentRiffSegment(true)) return false;
    }

    // Write video/interleaved DV chunk '00dc'
    uint64_t chunkHdrPos = Tell();
    WriteFourCC("00dc");
    WriteU32(static_cast<uint32_t>(dvSize));
    uint64_t dataPos = Tell();
    if (!WriteAll(dvData, dvSize)) return false;
    if (dvSize & 1) { uint8_t pad = 0; WriteAll(&pad, 1); }

    if (dvSize > maxFrameSize_) maxFrameSize_ = static_cast<uint32_t>(dvSize);

    if (inFirstRiff_) {
        LegacyIdxEntry le{};
        le.ckid = MakeFourCC('0', '0', 'd', 'c');
        le.flags = 0x10; // AVIIF_KEYFRAME
        le.offset = static_cast<uint32_t>(chunkHdrPos - posMoviStart_);
        le.size = static_cast<uint32_t>(dvSize);
        legacyIdx_.push_back(le);
    }

    StdIdxEntry sv{};
    sv.offset = static_cast<uint32_t>(dataPos - currentSegmentBaseOffset_);
    sv.size = static_cast<uint32_t>(dvSize); // bit 31 = 0 -> keyframe
    segVideoIdx_.push_back(sv);
    currentSegmentVideoFrames_++;

    // Write PCM audio chunk '01wb' for Type-2 AVI
    if (container_ == ContainerFormat::AviType2) {
        const int16_t* audioPtr = nullptr;
        size_t audioBytes = 0;
        uint32_t sampleFrames = 0;
        std::vector<int16_t> fallbackSilence;

        if (pcm && !pcm->samples.empty()) {
            audioPtr = pcm->samples.data();
            audioBytes = pcm->samples.size() * sizeof(int16_t);
            sampleFrames = static_cast<uint32_t>(pcm->numSamplesPerChannel);
        } else {
            sampleFrames = (standard_ == VideoStandard::PAL_625_50) ? (audioSampleRate_ / 25) : (audioSampleRate_ / 30);
            fallbackSilence.assign(static_cast<size_t>(sampleFrames) * audioChannels_, 0);
            audioPtr = fallbackSilence.data();
            audioBytes = fallbackSilence.size() * sizeof(int16_t);
        }

        uint64_t aChunkHdrPos = Tell();
        WriteFourCC("01wb");
        WriteU32(static_cast<uint32_t>(audioBytes));
        uint64_t aDataPos = Tell();
        if (!WriteAll(audioPtr, audioBytes)) return false;
        if (audioBytes & 1) { uint8_t pad = 0; WriteAll(&pad, 1); }

        if (inFirstRiff_) {
            LegacyIdxEntry le{};
            le.ckid = MakeFourCC('0', '1', 'w', 'b');
            le.flags = 0x10;
            le.offset = static_cast<uint32_t>(aChunkHdrPos - posMoviStart_);
            le.size = static_cast<uint32_t>(audioBytes);
            legacyIdx_.push_back(le);
        }

        StdIdxEntry sa{};
        sa.offset = static_cast<uint32_t>(aDataPos - currentSegmentBaseOffset_);
        sa.size = static_cast<uint32_t>(audioBytes);
        segAudioIdx_.push_back(sa);
        currentSegmentAudioSamples_ += sampleFrames;
        totalAudioSamples_ += sampleFrames;
    }

    totalFrames_++;
    bytesWritten_ = Tell();
    return true;
}

bool DvMediaWriter::WriteRawBytes(const uint8_t* data, size_t size) {
    if (!IsOpen() || !data || size == 0) return false;
    if (!WriteAll(data, size)) return false;
    bytesWritten_ += size;
    totalFrames_++;
    return true;
}

bool DvMediaWriter::PatchAviHeadersOnClose() {
    uint32_t firstRiffFrames = 0;
    for (const auto& le : legacyIdx_) {
        if (le.ckid == MakeFourCC('0', '0', 'd', 'c')) firstRiffFrames++;
    }
    uint32_t clampedTotalFrames = static_cast<uint32_t>(std::min<uint64_t>(totalFrames_, 0xFFFFFFFFULL));

    // Patch avih.dwTotalFrames (offset +16 inside AviMainHeader) & dwSuggestedBufferSize (+28)
    Seek(posAvih_ + 16);
    WriteU32(firstRiffFrames > 0 ? firstRiffFrames : clampedTotalFrames);
    if (maxFrameSize_ > 0) {
        Seek(posAvih_ + 28);
        WriteU32(maxFrameSize_);
    }

    // Patch video strh.dwLength (offset +32 inside AviStreamHeader)
    Seek(posStrhVideo_ + 32);
    WriteU32(clampedTotalFrames);

    // Patch video Super Index 'indx'
    Seek(posSuperIdxVideo_);
    AviSuperIndexHeader vHdr{};
    vHdr.wLongsPerEntry = 4;
    vHdr.bIndexSubType = 0;
    vHdr.bIndexType = 0;
    vHdr.nEntriesInUse = static_cast<uint32_t>(superVideoIdx_.size());
    vHdr.dwChunkId = MakeFourCC('0', '0', 'd', 'c');
    WriteAll(&vHdr, sizeof(vHdr));
    for (const auto& e : superVideoIdx_) {
        WriteU64(e.qwOffset);
        WriteU32(e.dwSize);
        WriteU32(e.dwDuration);
    }

    // Patch audio strh & Super Index for Type-2 AVI
    if (container_ == ContainerFormat::AviType2) {
        Seek(posStrhAudio_ + 32);
        WriteU32(static_cast<uint32_t>(std::min<uint64_t>(totalAudioSamples_, 0xFFFFFFFFULL)));

        Seek(posSuperIdxAudio_);
        AviSuperIndexHeader aHdr{};
        aHdr.wLongsPerEntry = 4;
        aHdr.bIndexSubType = 0;
        aHdr.bIndexType = 0;
        aHdr.nEntriesInUse = static_cast<uint32_t>(superAudioIdx_.size());
        aHdr.dwChunkId = MakeFourCC('0', '1', 'w', 'b');
        WriteAll(&aHdr, sizeof(aHdr));
        for (const auto& e : superAudioIdx_) {
            WriteU64(e.qwOffset);
            WriteU32(e.dwSize);
            WriteU32(e.dwDuration);
        }
    }

    // Patch OpenDML dmlh.dwTotalFrames
    Seek(posDmlh_);
    WriteU32(clampedTotalFrames);

    // Backfill ICRD & IDIT with earliest valid MiniDV recording date (handles tapes starting with blank leader)
    if (recDate_.valid) {
        if (posIcrdData_ != 0) {
            auto icrd = FormatIcrdFixed20(recDate_);
            Seek(posIcrdData_);
            WriteAll(icrd.data(), icrd.size());
        }
        if (posIditData_ != 0) {
            auto idit = FormatIditFixed26(recDate_);
            Seek(posIditData_);
            WriteAll(idit.data(), idit.size());
        }
    }

    return true;
}

bool DvMediaWriter::Close(bool stampRecordingDate, const DvDateTime& recDate) {
    if (!IsOpen()) return true;
    bool ok = true;

    if (recDate.valid) {
        recDate_ = recDate;
    }

    if (container_ == ContainerFormat::AviType1 || container_ == ContainerFormat::AviType2) {
        ok = FlushCurrentRiffSegment(false);
        if (ok) ok = PatchAviHeadersOnClose();
    }

    FlushFileBuffers(file_);
    CloseHandle(file_);
    file_ = INVALID_HANDLE_VALUE;

    if (ok && stampRecordingDate && recDate.valid) {
        ApplyRecordingTimestamp(filePath_, recDate);
    }
    return ok;
}

} // namespace dv
