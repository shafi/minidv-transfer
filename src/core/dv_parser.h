#pragma once

#include "dv_types.h"
#include <vector>
#include <cstdint>

namespace dv {

struct ExtractedPcmAudio {
    int sampleRate = 48000;
    int channels = 2; // 2 or 4
    int numSamplesPerChannel = 0;
    // Interleaved 16-bit signed little-endian PCM (length = numSamplesPerChannel * channels)
    std::vector<int16_t> samples;
    int errorSampleCount = 0;
    float peakDb[4] = { -60.0f, -60.0f, -60.0f, -60.0f };
};

struct PreviewImage {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> bgra; // width * height * 4 (B, G, R, A)
};

class DvParser {
public:
    // Parse a raw DV frame (120000 NTSC, 144000 PAL, 240000/288000 DVCPRO50) or MPEG-2 TS chunk.
    static DvFrameMetadata ParseFrame(const uint8_t* data, size_t size, uint64_t frameIndex);

    // Extract uncompressed 16-bit PCM audio from a raw DV frame for Type-2 AVI writing & VU meters.
    static ExtractedPcmAudio ExtractPcmAudio(
        const uint8_t* data,
        size_t size,
        const DvFrameMetadata& meta,
        bool prefer4Channel = false);

    // Lightweight built-in DV DC-coefficient software preview decoder (BGRA output).
    // Works with any standard IEC 61834 / SMPTE 314M DV frame (plus simulator frames) with zero codec dependencies.
    static PreviewImage DecodePreviewBgra(
        const uint8_t* data,
        size_t size,
        const DvFrameMetadata& meta,
        DeinterlaceMode deinterlace = DeinterlaceMode::Blend);

    // Convert 12-bit nonlinear DV audio sample to 16-bit linear signed PCM (IEC 61834-2).
    static int16_t Decode12BitAudioSample(uint16_t sample12);

    // Detect if buffer is an MPEG-2 Transport Stream (HDV / MicroMV) by checking 0x47 sync bytes.
    static bool IsMpeg2TransportStream(const uint8_t* data, size_t size);

    // Determine expected DV frame byte length from the first 80-byte DIF header block.
    static size_t DetectDvFrameSize(const uint8_t* header80, size_t availableBytes);
};

} // namespace dv
