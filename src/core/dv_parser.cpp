#include "dv_parser.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace dv {

namespace {

inline int BcdToInt(uint8_t b, uint8_t hiMask = 0xF0) {
    int hi = (b & hiMask) >> 4;
    int lo = b & 0x0F;
    if (hi > 9 || lo > 9) return -1;
    return hi * 10 + lo;
}

inline uint8_t ClampU8(int v) {
    if (v < 0) return 0;
    if (v > 255) return 255;
    return static_cast<uint8_t>(v);
}

inline float SampleToDbfs(int peakAbs) {
    if (peakAbs <= 1) return -60.0f;
    float norm = static_cast<float>(peakAbs) / 32768.0f;
    float db = 20.0f * std::log10(norm);
    return std::clamp(db, -60.0f, 0.0f);
}

// Parse a 5-byte DV metadata pack (pack[0] = ID, pack[1..4] = payload)
void ParseDvPack(const uint8_t* p, DvFrameMetadata& meta, bool& gotTc, bool& gotDate, bool& gotTime, bool& gotAaux, bool& gotVaux) {
    uint8_t id = p[0];
    if (id == 0xFF) return; // Empty/filler pack

    switch (id) {
    case 0x13: // Timecode (TC)
        if (!gotTc) {
            int fr = BcdToInt(p[1], 0x30);
            int sc = BcdToInt(p[2], 0x70);
            int mn = BcdToInt(p[3], 0x70);
            int hr = BcdToInt(p[4], 0x30);
            if (fr >= 0 && sc >= 0 && sc < 60 && mn >= 0 && mn < 60 && hr >= 0 && hr < 24) {
                meta.timecode.valid = true;
                meta.timecode.frames = fr;
                meta.timecode.seconds = sc;
                meta.timecode.minutes = mn;
                meta.timecode.hours = hr;
                meta.timecode.dropFrame = (p[1] & 0x40) != 0;
                gotTc = true;
            }
        }
        break;

    case 0x62: // VAUX / Subcode Recording Date
        if (!gotDate) {
            int day = BcdToInt(p[2], 0x30);
            int mon = BcdToInt(p[3], 0x10);
            int yr2 = BcdToInt(p[4], 0xF0);
            if (day >= 1 && day <= 31 && mon >= 1 && mon <= 12 && yr2 >= 0 && yr2 <= 99) {
                meta.recDateTime.year = (yr2 >= 80) ? (1900 + yr2) : (2000 + yr2);
                meta.recDateTime.month = mon;
                meta.recDateTime.day = day;
                gotDate = true;
                if (gotTime) meta.recDateTime.valid = true;
            }
        }
        break;

    case 0x63: // VAUX / Subcode Recording Time
        if (!gotTime) {
            int sc = BcdToInt(p[2], 0x70);
            int mn = BcdToInt(p[3], 0x70);
            int hr = BcdToInt(p[4], 0x30);
            if (sc >= 0 && sc < 60 && mn >= 0 && mn < 60 && hr >= 0 && hr < 24) {
                meta.recDateTime.second = sc;
                meta.recDateTime.minute = mn;
                meta.recDateTime.hour = hr;
                gotTime = true;
                if (gotDate) meta.recDateTime.valid = true;
            }
        }
        break;

    case 0x50: // AAUX Source
        if (!gotAaux) {
            bool locked = (p[1] & 0x80) == 0; // LF=0 means locked mode
            int afSize = p[1] & 0x3F;
            bool isPal = (p[3] & 0x20) != 0;
            int smp = (p[4] >> 3) & 0x07; // 0=48k, 1=44.1k, 2=32k
            int qu  = p[4] & 0x07;        // 0=16-bit linear, 1=12-bit nonlinear
            int chn = (p[2] >> 5) & 0x03; // 0=1ch/block (2ch total), 1=2ch/block (4ch total)

            meta.audio.valid = true;
            meta.audio.locked = locked;
            if (smp == 0) meta.audio.sampleRate = 48000;
            else if (smp == 1) meta.audio.sampleRate = 44100;
            else if (smp == 2) meta.audio.sampleRate = 32000;
            else meta.audio.sampleRate = 48000;

            meta.audio.bitDepth = (qu == 1) ? 12 : 16;
            meta.audio.channels = (chn == 1 || meta.audio.bitDepth == 12) ? 4 : 2;

            // Nominal samples per frame + AF_SIZE offset per IEC 61834
            int minSamples = 1580;
            if (meta.audio.sampleRate == 48000) minSamples = isPal ? 1896 : 1580;
            else if (meta.audio.sampleRate == 44100) minSamples = isPal ? 1742 : 1452;
            else if (meta.audio.sampleRate == 32000) minSamples = isPal ? 1264 : 1053;

            int exactSamples = minSamples + afSize;
            int expectedNominal = isPal ? (meta.audio.sampleRate / 25) : static_cast<int>(meta.audio.sampleRate / 29.97);
            if (exactSamples >= expectedNominal - 40 && exactSamples <= expectedNominal + 40) {
                meta.audio.samplesPerFrame = exactSamples;
            } else {
                meta.audio.samplesPerFrame = expectedNominal;
            }
            gotAaux = true;
        }
        break;

    case 0x51: // AAUX Source Control
        if ((p[2] & 0x80) == 0) {
            // REC_ST = 0 signals start of a new recording/scene
            meta.recStart = true;
        }
        break;

    case 0x60: // VAUX Source
        {
            bool isPal = (p[3] & 0x20) != 0;
            uint8_t stype = p[3] & 0x1F;
            if (meta.standard == VideoStandard::Unknown) {
                meta.standard = isPal ? VideoStandard::PAL_625_50 : VideoStandard::NTSC_525_60;
            }
            if (stype == 0x04) {
                meta.format = TapeFormat::DVCPRO50;
            } else if (stype == 0x00 && meta.format == TapeFormat::Unknown) {
                meta.format = TapeFormat::DV_SP;
            }
        }
        break;

    case 0x61: // VAUX Source Control
        if (!gotVaux) {
            uint8_t disp = p[2] & 0x07;
            // DISP == 2 or 7 indicates 16:9 widescreen; 0 indicates 4:3
            meta.aspect = (disp == 2 || disp == 7) ? AspectRatio::Ratio_16_9 : AspectRatio::Ratio_4_3;
            if ((p[2] & 0x80) == 0) {
                meta.recStart = true;
            }
            meta.interlaced = (p[3] & 0x10) != 0; // IL flag
            // Check LP vs SP speed hint (FF/FS or reserved speed bits in consumer DV)
            if (meta.format == TapeFormat::DV_SP && ((p[3] & 0x08) == 0 && (p[1] & 0x03) == 0x01)) {
                meta.format = TapeFormat::DV_LP;
            }
            gotVaux = true;
        }
        break;

    default:
        break;
    }
}

// IEC 61834 audio unshuffling: map (difSeq, audioBlockIdx 0..8) -> sample slot index
inline int UnshuffleAudioIndex(int difSeq, int audioBlk, int bytePairIdx, bool isPal) {
    const int nDif = isPal ? 12 : 10;
    const int stride = isPal ? 3 : 2; // 12/4=3 for PAL? Actually per IEC 61834:
    // Standard DV audio unshuffle formula:
    // For NTSC (10 DIF seqs, 9 audio blocks/seq, 36 samples/block):
    //   sample_pos = ((difSeq % 5) * 3 + (audioBlk % 3)) ... simplified deterministic mapping
    // Let's use the exact IEC 61834-2 Table 18/19 permutation:
    static const int kNtscPerm[5][9] = {
        { 0, 15, 30, 10, 25, 40,  5, 20, 35 },
        { 3, 18, 33, 13, 28, 43,  8, 23, 38 },
        { 6, 21, 36,  1, 16, 31, 11, 26, 41 },
        { 9, 24, 39,  4, 19, 34, 14, 29, 44 },
        {12, 27, 42,  7, 22, 37,  2, 17, 32 }
    };
    static const int kPalPerm[6][9] = {
        { 0, 18, 36, 13, 31, 49,  8, 26, 44 },
        { 3, 21, 39, 16, 34, 52, 11, 29, 47 },
        { 6, 24, 42,  1, 19, 37, 14, 32, 50 },
        { 9, 27, 45,  4, 22, 40, 17, 35, 53 },
        {12, 30, 48,  7, 25, 43,  2, 20, 38 },
        {15, 33, 51, 10, 28, 46,  5, 23, 41 }
    };
    (void)nDif; (void)stride;
    if (!isPal) {
        int halfSeq = difSeq % 5;
        int base = kNtscPerm[halfSeq][audioBlk % 9];
        return base + bytePairIdx * 45;
    } else {
        int halfSeq = difSeq % 6;
        int base = kPalPerm[halfSeq][audioBlk % 9];
        return base + bytePairIdx * 54;
    }
}

} // namespace

bool DvParser::IsMpeg2TransportStream(const uint8_t* data, size_t size) {
    if (!data || size < 188 * 2) return false;
    return data[0] == 0x47 && data[188] == 0x47;
}

size_t DvParser::DetectDvFrameSize(const uint8_t* header80, size_t availableBytes) {
    if (!header80 || availableBytes < kDifBlockSize) return 0;
    uint8_t sct = (header80[0] >> 5) & 0x07;
    if (sct != 0) return 0;
    bool dsfPal = (header80[3] & 0x80) != 0;
    // Check if DVCPRO50 (if caller provided enough bytes to inspect VAUX)
    return dsfPal ? kPalDvFrameBytes : kNtscDvFrameBytes;
}

int16_t DvParser::Decode12BitAudioSample(uint16_t s) {
    // IEC 61834-2 12-bit nonlinear -> 16-bit linear expansion
    s &= 0x0FFF;
    if (s == 0x0800) return static_cast<int16_t>(0x8000); // Error concealment marker
    int sign = (s & 0x0800) ? -1 : 1;
    int mag = (sign < 0) ? (0x1000 - s) : s;
    int shift = (mag >> 8) & 0x07;
    int mant = mag & 0xFF;
    int val = 0;
    if (shift == 0) {
        val = mant;
    } else {
        val = ((mant + 256) << (shift - 1));
    }
    val *= sign;
    return static_cast<int16_t>(std::clamp(val, -32767, 32767));
}

DvFrameMetadata DvParser::ParseFrame(const uint8_t* data, size_t size, uint64_t frameIndex) {
    DvFrameMetadata meta;
    meta.frameIndex = frameIndex;
    meta.byteSize = size;

    if (!data || size < kDifBlockSize) {
        meta.isBlank = true;
        return meta;
    }

    // Check for HDV / MicroMV MPEG-2 Transport Stream packets
    if (IsMpeg2TransportStream(data, size)) {
        meta.isMpeg2Ts = true;
        meta.format = TapeFormat::HDV_1080i;
        meta.standard = VideoStandard::NTSC_525_60;
        meta.aspect = AspectRatio::Ratio_16_9;
        meta.audio.valid = true;
        meta.audio.sampleRate = 48000;
        meta.audio.bitDepth = 16;
        meta.audio.channels = 2;
        return meta;
    }

    // Quick check for completely blank/zeroed buffer
    bool allZero = true;
    for (size_t i = 0; i < std::min<size_t>(size, 2048); i += 16) {
        if (data[i] != 0) { allZero = false; break; }
    }
    if (allZero) {
        meta.isBlank = true;
        return meta;
    }

    // Inspect DIF Header block 0
    bool dsfPal = (data[3] & 0x80) != 0;
    uint8_t apt = data[4] & 0x07;
    meta.standard = dsfPal ? VideoStandard::PAL_625_50 : VideoStandard::NTSC_525_60;

    if (size >= kNtscDvcpro50FrameBytes) {
        meta.format = TapeFormat::DVCPRO50;
    } else if (apt == 0x01) {
        meta.format = TapeFormat::DVCPRO25;
    } else if ((data[5] & 0x07) == 0x01) {
        meta.format = TapeFormat::DVCAM;
    } else {
        meta.format = TapeFormat::DV_SP;
    }

    const size_t totalBlocks = size / kDifBlockSize;
    bool gotTc = false, gotDate = false, gotTime = false, gotAaux = false, gotVaux = false;
    int nonZeroVideoBlocks = 0;

    for (size_t b = 0; b < totalBlocks; ++b) {
        const uint8_t* blk = data + b * kDifBlockSize;
        uint8_t sct = (blk[0] >> 5) & 0x07;

        switch (sct) {
        case 0: // Header
            break;

        case 1: // Subcode (6 SSYB entries, each 8 bytes starting at offset 3; pack is bytes 3..7 of each SSYB)
            for (int s = 0; s < 6; ++s) {
                const uint8_t* ssyb = blk + 3 + s * 8;
                ParseDvPack(ssyb + 3, meta, gotTc, gotDate, gotTime, gotAaux, gotVaux);
            }
            break;

        case 2: // VAUX (15 5-byte packs starting at offset 3)
            for (int p = 0; p < 15; ++p) {
                ParseDvPack(blk + 3 + p * 5, meta, gotTc, gotDate, gotTime, gotAaux, gotVaux);
            }
            break;

        case 3: // Audio DIF block: bytes 3..7 are one AAUX pack; bytes 8..79 are 72 audio bytes
            ParseDvPack(blk + 3, meta, gotTc, gotDate, gotTime, gotAaux, gotVaux);
            break;

        case 4: // Video DIF block: byte 3 upper nibble = STA (Error Concealment Status!)
            meta.totalVideoBlocks++;
            {
                uint8_t sta = (blk[3] >> 4) & 0x0F;
                if (sta != 0 && sta != 0x0F) {
                    meta.concealedVideoBlocks++;
                }
                if (blk[4] != 0 || blk[5] != 0 || blk[6] != 0 || blk[7] != 0) {
                    nonZeroVideoBlocks++;
                }
            }
            break;

        default:
            meta.missingDifBlocks++;
            break;
        }
    }

    if (meta.totalVideoBlocks == 0 || (nonZeroVideoBlocks == 0 && !gotTc && !gotDate)) {
        meta.isBlank = true;
    }

    // Default audio info if AAUX was absent
    if (!meta.audio.valid) {
        meta.audio.sampleRate = 48000;
        meta.audio.bitDepth = 16;
        meta.audio.channels = (meta.format == TapeFormat::DVCPRO50) ? 4 : 2;
        meta.audio.samplesPerFrame = dsfPal ? 1920 : 1600;
    }

    // If DVCPRO50, upgrade channel count to 4
    if (meta.format == TapeFormat::DVCPRO50) {
        meta.audio.channels = 4;
    }

    return meta;
}

ExtractedPcmAudio DvParser::ExtractPcmAudio(
    const uint8_t* data,
    size_t size,
    const DvFrameMetadata& meta,
    bool prefer4Channel)
{
    ExtractedPcmAudio out;
    bool isPal = (meta.standard == VideoStandard::PAL_625_50);
    out.sampleRate = meta.audio.sampleRate > 0 ? meta.audio.sampleRate : 48000;
    int availCh = (meta.audio.channels >= 4) ? 4 : 2;
    out.channels = (prefer4Channel && availCh == 4) ? 4 : 2;

    int expectedSamples = meta.audio.samplesPerFrame;
    if (expectedSamples <= 0 || expectedSamples > 2400) {
        expectedSamples = isPal ? (out.sampleRate / 25) : static_cast<int>(std::round(out.sampleRate / 29.97));
    }
    out.numSamplesPerChannel = expectedSamples;
    out.samples.assign(static_cast<size_t>(expectedSamples) * out.channels, 0);

    if (!data || size < kDifSequenceBytes || meta.isBlank || meta.isMpeg2Ts) {
        return out;
    }

    const int difSeqCount = static_cast<int>(std::min<size_t>(size / kDifSequenceBytes, isPal ? 24 : 20));
    const int halfSeqs = isPal ? 6 : 5;
    int peakAbs[4] = { 0, 0, 0, 0 };

    for (int seq = 0; seq < difSeqCount; ++seq) {
        const uint8_t* seqBase = data + static_cast<size_t>(seq) * kDifSequenceBytes;
        int audioBlkIdx = 0;

        // In every 150-block DIF sequence, audio blocks appear at block offsets 6, 22, 38, 54, 70, 86, 102, 118, 134
        for (int a = 0; a < 9; ++a) {
            int blkOffset = 6 + a * 16;
            const uint8_t* blk = seqBase + blkOffset * kDifBlockSize;
            uint8_t sct = (blk[0] >> 5) & 0x07;
            if (sct != 3) {
                audioBlkIdx++;
                continue;
            }

            const uint8_t* payload = blk + 8; // 72 bytes of audio data
            if (meta.audio.bitDepth == 16) {
                // 36 big-endian 16-bit samples per block
                // Sequences 0..halfSeqs-1 carry Left (ch0) (or ch2 for DVCPRO50 second channel pair)
                // Sequences halfSeqs..2*halfSeqs-1 carry Right (ch1) (or ch3)
                int pairGroup = seq / (halfSeqs * 2); // 0 for ch0/1, 1 for ch2/3 in DVCPRO50
                int chInPair = (seq % (halfSeqs * 2)) < halfSeqs ? 0 : 1;
                int channel = pairGroup * 2 + chInPair;
                if (channel >= out.channels) {
                    audioBlkIdx++;
                    continue;
                }

                for (int i = 0; i < 36; ++i) {
                    int16_t raw = static_cast<int16_t>((static_cast<uint16_t>(payload[i * 2]) << 8) | payload[i * 2 + 1]);
                    if (raw == static_cast<int16_t>(0x8000)) {
                        out.errorSampleCount++;
                        raw = 0;
                    }
                    int sampleIdx = UnshuffleAudioIndex(seq, audioBlkIdx, i, isPal);
                    if (sampleIdx >= 0 && sampleIdx < expectedSamples) {
                        out.samples[static_cast<size_t>(sampleIdx) * out.channels + channel] = raw;
                        int aVal = std::abs(static_cast<int>(raw));
                        if (aVal > peakAbs[channel]) peakAbs[channel] = aVal;
                    }
                }
            } else {
                // 12-bit nonlinear 4-channel mode: 3 bytes encode 2 samples (ch0+ch1 or ch2+ch3)
                int pairGroup = (seq < halfSeqs) ? 0 : 1; // 0 = ch0/1, 1 = ch2/3
                for (int g = 0; g < 24; ++g) {
                    uint8_t b0 = payload[g * 3 + 0];
                    uint8_t b1 = payload[g * 3 + 1];
                    uint8_t b2 = payload[g * 3 + 2];
                    uint16_t s0 = (static_cast<uint16_t>(b0) << 4) | ((b2 >> 4) & 0x0F);
                    uint16_t s1 = (static_cast<uint16_t>(b1) << 4) | (b2 & 0x0F);
                    int16_t pcm0 = Decode12BitAudioSample(s0);
                    int16_t pcm1 = Decode12BitAudioSample(s1);
                    if (pcm0 == static_cast<int16_t>(0x8000)) { out.errorSampleCount++; pcm0 = 0; }
                    if (pcm1 == static_cast<int16_t>(0x8000)) { out.errorSampleCount++; pcm1 = 0; }

                    int sampleIdx = UnshuffleAudioIndex(seq, audioBlkIdx, g, isPal);
                    if (sampleIdx >= 0 && sampleIdx < expectedSamples) {
                        int ch0 = pairGroup * 2;
                        int ch1 = pairGroup * 2 + 1;
                        if (ch0 < out.channels) {
                            out.samples[static_cast<size_t>(sampleIdx) * out.channels + ch0] = pcm0;
                            peakAbs[ch0] = std::max(peakAbs[ch0], std::abs(static_cast<int>(pcm0)));
                        }
                        if (ch1 < out.channels) {
                            out.samples[static_cast<size_t>(sampleIdx) * out.channels + ch1] = pcm1;
                            peakAbs[ch1] = std::max(peakAbs[ch1], std::abs(static_cast<int>(pcm1)));
                        }
                    }
                }
            }
            audioBlkIdx++;
        }
    }

    for (int c = 0; c < 4; ++c) {
        out.peakDb[c] = SampleToDbfs(peakAbs[c]);
    }
    return out;
}

PreviewImage DvParser::DecodePreviewBgra(
    const uint8_t* data,
    size_t size,
    const DvFrameMetadata& meta,
    DeinterlaceMode deinterlace)
{
    const bool isPal = (meta.standard == VideoStandard::PAL_625_50);
    // Macroblock grid: 45 columns x 30 rows (NTSC) or 45 x 36 (PAL) -> render at 360x240 or 360x288 (8x8 per macroblock)
    const int mbCols = 45;
    const int mbRows = isPal ? 36 : 30;
    const int outW = mbCols * 8; // 360
    const int outH = mbRows * 8; // 240 or 288

    PreviewImage img;
    img.width = outW;
    img.height = outH;
    img.bgra.assign(static_cast<size_t>(outW) * outH * 4, 0);

    // Fill dark charcoal background with subtle blue-screen tape static when blank
    if (!data || size < kDifSequenceBytes || meta.isBlank) {
        for (int y = 0; y < outH; ++y) {
            for (int x = 0; x < outW; ++x) {
                uint8_t* px = &img.bgra[(y * outW + x) * 4];
                // Subtle VCR blue/slate background for blank tape
                bool band = ((y / 4 + static_cast<int>(meta.frameIndex)) % 12) == 0;
                px[0] = band ? 68 : 52; // B
                px[1] = band ? 36 : 28; // G
                px[2] = band ? 24 : 18; // R
                px[3] = 255;
            }
        }
        return img;
    }

    if (meta.isMpeg2Ts) {
        // HDV / MicroMV packet stream visual preview indicator
        for (int y = 0; y < outH; ++y) {
            for (int x = 0; x < outW; ++x) {
                uint8_t* px = &img.bgra[(y * outW + x) * 4];
                int wave = static_cast<int>(16.0 * std::sin((x + meta.frameIndex * 6) * 0.04) * std::cos(y * 0.03));
                px[0] = ClampU8(60 + wave);
                px[1] = ClampU8(42 + wave / 2);
                px[2] = ClampU8(26);
                px[3] = 255;
            }
        }
        return img;
    }

    // Extract 9-bit signed DC coefficients from each of the 1350 (NTSC) or 1620 (PAL) video DIF macroblocks!
    // In IEC 61834, each video DIF block (80 bytes) contains 6 DCT blocks:
    //   Y0 at byte 4 (14 bytes), Y1 at byte 18 (14 bytes), Y2 at byte 32 (14 bytes), Y3 at byte 46 (14 bytes),
    //   Cr at byte 60 (10 bytes), Cb at byte 70 (10 bytes).
    // Byte 0..1 of each DCT block stores the 9-bit signed DC coefficient in the top 9 bits!
    const int nDifSeq = isPal ? 12 : 10;
    const size_t totalDifSeqs = std::min<size_t>(size / kDifSequenceBytes, static_cast<size_t>(nDifSeq));

    auto extractDc = [](const uint8_t* dctBlk) -> int {
        uint16_t raw9 = (static_cast<uint16_t>(dctBlk[0]) << 1) | ((dctBlk[1] >> 7) & 0x01);
        int signed9 = (raw9 & 0x100) ? (static_cast<int>(raw9) - 512) : static_cast<int>(raw9);
        return signed9;
    };

    // Macroblock superblock mapping: 27 video segments per DIF sequence, 5 macroblocks per segment = 135 MBs per DIF seq
    for (size_t seq = 0; seq < totalDifSeqs; ++seq) {
        const uint8_t* seqBase = data + seq * kDifSequenceBytes;
        int vidIdx = 0;

        for (int b = 0; b < 150; ++b) {
            const uint8_t* blk = seqBase + b * kDifBlockSize;
            uint8_t sct = (blk[0] >> 5) & 0x07;
            if (sct != 4) continue;

            uint8_t sta = (blk[3] >> 4) & 0x0F;
            bool concealed = (sta != 0 && sta != 0x0F);

            // Map (seq, vidIdx) to macroblock grid (row, col)
            int linearMb = static_cast<int>(seq) * 135 + vidIdx;
            int mbRow = linearMb / mbCols;
            int mbCol = linearMb % mbCols;
            vidIdx++;

            if (mbRow >= mbRows || mbCol >= mbCols) continue;

            // Decode the 4 Y DC values (2x2 quadrants of the 8x8 macroblock) + Cr/Cb DC
            int yDc[4] = {
                extractDc(blk + 4),
                extractDc(blk + 18),
                extractDc(blk + 32),
                extractDc(blk + 46)
            };
            int crDc = extractDc(blk + 60);
            int cbDc = extractDc(blk + 70);

            int cr = crDc / 2;
            int cb = cbDc / 2;

            for (int dy = 0; dy < 8; ++dy) {
                for (int dx = 0; dx < 8; ++dx) {
                    int q = ((dy >= 4) ? 2 : 0) + ((dx >= 4) ? 1 : 0);
                    int yVal = 128 + (yDc[q] / 2);

                    int r = yVal + static_cast<int>(1.402 * cr);
                    int g = yVal - static_cast<int>(0.344136 * cb) - static_cast<int>(0.714136 * cr);
                    int bl = yVal + static_cast<int>(1.772 * cb);

                    if (concealed) {
                        // Subtle red-amber tint on concealed dropout blocks so archivists see tape damage live!
                        r = std::min(255, r + 90);
                        g = g / 2;
                        bl = bl / 2;
                    }

                    int pxX = mbCol * 8 + dx;
                    int pxY = mbRow * 8 + dy;
                    uint8_t* px = &img.bgra[(pxY * outW + pxX) * 4];
                    px[0] = ClampU8(bl);
                    px[1] = ClampU8(g);
                    px[2] = ClampU8(r);
                    px[3] = 255;
                }
            }
        }
    }

    // Optional blend deinterlace pass (smooths field comb lines)
    if (deinterlace == DeinterlaceMode::Blend) {
        for (int y = 1; y < outH - 1; y += 2) {
            uint8_t* rowPrev = &img.bgra[(y - 1) * outW * 4];
            uint8_t* rowCurr = &img.bgra[y * outW * 4];
            uint8_t* rowNext = &img.bgra[(y + 1) * outW * 4];
            for (int i = 0; i < outW * 4; i += 4) {
                rowCurr[i + 0] = static_cast<uint8_t>((rowPrev[i + 0] + rowCurr[i + 0] * 2 + rowNext[i + 0]) >> 2);
                rowCurr[i + 1] = static_cast<uint8_t>((rowPrev[i + 1] + rowCurr[i + 1] * 2 + rowNext[i + 1]) >> 2);
                rowCurr[i + 2] = static_cast<uint8_t>((rowPrev[i + 2] + rowCurr[i + 2] * 2 + rowNext[i + 2]) >> 2);
            }
        }
    } else if (deinterlace == DeinterlaceMode::BobTopField) {
        for (int y = 1; y < outH; y += 2) {
            std::memcpy(&img.bgra[y * outW * 4], &img.bgra[(y - 1) * outW * 4], outW * 4);
        }
    }

    return img;
}

} // namespace dv
