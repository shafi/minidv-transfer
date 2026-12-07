#include "avi_reader.h"
#include "dv_parser.h"
#include <algorithm>
#include <cstring>

namespace dv {

namespace {

inline uint32_t ReadLE32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

inline bool MatchCC(const uint8_t* p, const char cc[4]) {
    return p[0] == static_cast<uint8_t>(cc[0]) &&
           p[1] == static_cast<uint8_t>(cc[1]) &&
           p[2] == static_cast<uint8_t>(cc[2]) &&
           p[3] == static_cast<uint8_t>(cc[3]);
}

} // namespace

DvMediaReader::~DvMediaReader() {
    Close();
}

void DvMediaReader::Close() {
    if (file_ != INVALID_HANDLE_VALUE) {
        CloseHandle(file_);
        file_ = INVALID_HANDLE_VALUE;
    }
    frames_.clear();
    fileSize_ = 0;
}

bool DvMediaReader::ReadAt(uint64_t offset, void* dst, size_t len) const {
    if (file_ == INVALID_HANDLE_VALUE || offset + len > fileSize_) return false;
    LARGE_INTEGER li{};
    li.QuadPart = static_cast<LONGLONG>(offset);
    if (!SetFilePointerEx(file_, li, nullptr, FILE_BEGIN)) return false;
    DWORD read = 0;
    return ReadFile(file_, dst, static_cast<DWORD>(len), &read, nullptr) && read == len;
}

bool DvMediaReader::Open(const std::wstring& path) {
    Close();

    file_ = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file_ == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(file_, &sz) || sz.QuadPart < 128) {
        Close();
        return false;
    }
    fileSize_ = static_cast<uint64_t>(sz.QuadPart);

    uint8_t magic[12]{};
    if (!ReadAt(0, magic, sizeof(magic))) {
        Close();
        return false;
    }

    bool ok = false;
    if (MatchCC(magic, "RIFF") && MatchCC(magic + 8, "AVI ")) {
        ok = IndexAviFile(fileSize_);
    } else {
        ok = IndexRawDvFile(fileSize_);
    }

    if (!ok || frames_.empty()) {
        Close();
        return false;
    }

    // Probe first frame for standard & format
    std::vector<uint8_t> first;
    if (ReadFrame(0, first)) {
        DvFrameMetadata m = DvParser::ParseFrame(first.data(), first.size(), 0);
        standard_ = m.standard;
        format_ = m.format;
    }
    return true;
}

bool DvMediaReader::IndexRawDvFile(uint64_t fileSize) {
    sourceContainer_ = ContainerFormat::RawDv;
    uint8_t hdr[80]{};
    if (!ReadAt(0, hdr, sizeof(hdr))) return false;

    size_t frameSize = DvParser::DetectDvFrameSize(hdr, sizeof(hdr));
    if (frameSize == 0) {
        // Fallback: infer from file size divisibility
        if (fileSize % kPalDvFrameBytes == 0) frameSize = kPalDvFrameBytes;
        else frameSize = kNtscDvFrameBytes;
    }

    uint64_t count = fileSize / frameSize;
    frames_.reserve(static_cast<size_t>(count));
    for (uint64_t i = 0; i < count; ++i) {
        frames_.push_back({ i * frameSize, static_cast<uint32_t>(frameSize) });
    }
    return !frames_.empty();
}

bool DvMediaReader::IndexAviFile(uint64_t fileSize) {
    sourceContainer_ = ContainerFormat::AviType2;
    bool sawAudioStream = false;
    uint64_t pos = 0;

    // Walk top-level RIFF chunks ('AVI ' and any subsequent OpenDML 'AVIX' chunks)
    while (pos + 12 <= fileSize) {
        uint8_t riffHdr[12]{};
        if (!ReadAt(pos, riffHdr, 12)) break;
        if (!MatchCC(riffHdr, "RIFF")) break;

        uint64_t riffSize = ReadLE32(riffHdr + 4);
        uint64_t riffEnd = std::min<uint64_t>(fileSize, pos + 8 + riffSize);
        if (!MatchCC(riffHdr + 8, "AVI ") && !MatchCC(riffHdr + 8, "AVIX")) {
            pos = riffEnd + (riffEnd & 1);
            continue;
        }

        uint64_t cur = pos + 12;
        while (cur + 8 <= riffEnd) {
            uint8_t ch[8]{};
            if (!ReadAt(cur, ch, 8)) break;
            uint64_t chSize = ReadLE32(ch + 4);
            uint64_t chDataStart = cur + 8;
            uint64_t nextChunk = chDataStart + chSize + (chSize & 1);

            if (MatchCC(ch, "LIST") && chSize >= 4) {
                uint8_t listType[4]{};
                if (!ReadAt(chDataStart, listType, 4)) break;

                if (MatchCC(listType, "movi")) {
                    // Scan chunks inside LIST 'movi'
                    uint64_t mPos = chDataStart + 4;
                    uint64_t mEnd = std::min<uint64_t>(riffEnd, chDataStart + chSize);
                    while (mPos + 8 <= mEnd) {
                        uint8_t mHdr[8]{};
                        if (!ReadAt(mPos, mHdr, 8)) break;
                        uint32_t mSize = ReadLE32(mHdr + 4);
                        uint64_t mData = mPos + 8;

                        if (MatchCC(mHdr, "LIST") && mSize >= 4) {
                            // 'rec ' nested list inside movi
                            uint8_t recType[4]{};
                            if (ReadAt(mData, recType, 4) && MatchCC(recType, "rec ")) {
                                mPos = mData + 4;
                                continue;
                            }
                        } else if ((mHdr[2] == 'd' && (mHdr[3] == 'c' || mHdr[3] == 'b')) && mSize >= kDifSequenceBytes) {
                            frames_.push_back({ mData, mSize });
                        } else if (mHdr[2] == 'w' && mHdr[3] == 'b') {
                            sawAudioStream = true;
                        }

                        if (mSize == 0 && !MatchCC(mHdr, "JUNK")) break;
                        mPos = mData + mSize + (mSize & 1);
                    }
                }
            }

            if (nextChunk <= cur) break;
            cur = nextChunk;
        }

        pos = riffEnd + (riffEnd & 1);
    }

    sourceContainer_ = sawAudioStream ? ContainerFormat::AviType2 : ContainerFormat::AviType1;
    return !frames_.empty();
}

bool DvMediaReader::ReadFrame(uint64_t idx, std::vector<uint8_t>& outBuffer) const {
    if (idx >= frames_.size()) return false;
    const auto& loc = frames_[static_cast<size_t>(idx)];
    outBuffer.resize(loc.byteSize);
    return ReadAt(loc.fileOffset, outBuffer.data(), loc.byteSize);
}

} // namespace dv
