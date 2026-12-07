#include "dv_simulator.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

namespace dv {

namespace {

inline uint8_t IntToBcd(int v) {
    v = std::clamp(v, 0, 99);
    return static_cast<uint8_t>(((v / 10) << 4) | (v % 10));
}

inline void EncodeDcIntoDctBlock(uint8_t* dctBlk, int signed9) {
    int clamped = std::clamp(signed9, -255, 255);
    uint16_t raw9 = (clamped < 0) ? static_cast<uint16_t>(clamped + 512) : static_cast<uint16_t>(clamped);
    dctBlk[0] = static_cast<uint8_t>((raw9 >> 1) & 0xFF);
    dctBlk[1] = static_cast<uint8_t>(((raw9 & 0x01) << 7) | 0x06);
}

inline int UnshuffleAudioIdxSim(int difSeq, int audioBlk, int bytePairIdx, bool isPal) {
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
    if (!isPal) {
        return kNtscPerm[difSeq % 5][audioBlk % 9] + bytePairIdx * 45;
    } else {
        return kPalPerm[difSeq % 6][audioBlk % 9] + bytePairIdx * 54;
    }
}

void WritePack5(uint8_t* dst, uint8_t id, uint8_t b1, uint8_t b2, uint8_t b3, uint8_t b4) {
    dst[0] = id;
    dst[1] = b1;
    dst[2] = b2;
    dst[3] = b3;
    dst[4] = b4;
}

} // namespace

DvSimulatorBackend::DvSimulatorBackend() {
    device_.id = L"SIMULATOR://VIRTUAL_MINIDV";
    device_.name = L"Virtual MiniDV Camcorder (Built-in Simulator)";
    device_.friendlySubtitle = L"IEEE 1394 Test Deck  •  3 Scenes + Blank Gap + Simulated Dropout";
    device_.isSimulator = true;
    device_.supportsAvcControl = true;
    device_.supportsDvIn = true;
    device_.isHdvCapable = false;
    ConfigureTape(false, TapeFormat::DV_SP, 18);
}

DvSimulatorBackend::~DvSimulatorBackend() {
    StopCaptureStream();
    Disconnect();
}

void DvSimulatorBackend::ConfigureTape(bool isPal, TapeFormat format, int durationSec) {
    std::lock_guard<std::mutex> lk(mutex_);
    isPal_ = isPal;
    format_ = format;
    durationSec_ = std::clamp(durationSec, 6, 300);
    int fps = isPal_ ? 25 : 30;
    totalTapeFrames_ = durationSec_ * fps;
    if (currentFrame_ > totalTapeFrames_) currentFrame_ = 0;
}

bool DvSimulatorBackend::Connect(const std::wstring&) {
    std::lock_guard<std::mutex> lk(mutex_);
    connected_.store(true);
    mode_ = TransportMode::Stopped;
    currentFrame_ = 0;
    return true;
}

void DvSimulatorBackend::Disconnect() {
    StopCaptureStream();
    connected_.store(false);
}

bool DvSimulatorBackend::SendTransportCommand(TransportMode cmd) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!connected_.load()) return false;
    mode_ = cmd;
    return true;
}

bool DvSimulatorBackend::StepFrame(int delta) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!connected_.load()) return false;
    mode_ = TransportMode::Paused;
    currentFrame_ = std::clamp(currentFrame_ + delta, 0, std::max(0, totalTapeFrames_ - 1));
    return true;
}

DeckStatus DvSimulatorBackend::QueryDeckStatus() {
    std::lock_guard<std::mutex> lk(mutex_);
    DeckStatus st;
    st.connected = connected_.load();
    st.tapePresent = true;
    st.writeProtected = false;
    st.mode = mode_;
    int fps = isPal_ ? 25 : 30;
    st.tapePositionSec = static_cast<double>(currentFrame_) / fps;
    st.tapeDurationSec = static_cast<double>(totalTapeFrames_) / fps;
    st.atBeginningOfTape = (currentFrame_ <= 0);
    st.atEndOfTape = (currentFrame_ >= totalTapeFrames_);

    int f = std::clamp(currentFrame_, 0, totalTapeFrames_);
    st.timecode.valid = true;
    st.timecode.frames = f % fps;
    int totalSec = f / fps;
    st.timecode.seconds = totalSec % 60;
    st.timecode.minutes = (totalSec / 60) % 60;
    st.timecode.hours = totalSec / 3600;
    st.timecode.dropFrame = !isPal_;
    return st;
}

std::vector<uint8_t> DvSimulatorBackend::SynthesizeDvFrame(
    uint64_t frameIndex,
    bool isPal,
    TapeFormat format,
    const DvTimecode& tc,
    const DvDateTime& dt,
    bool recStart,
    bool isBlank,
    int injectConcealedBlocks,
    int injectAudioErrors,
    int sceneVisualStyle,
    AspectRatio aspect)
{
    const bool isDvcpro50 = (format == TapeFormat::DVCPRO50);
    const int baseSeqs = isPal ? 12 : 10;
    const int nDifSeq = isDvcpro50 ? (baseSeqs * 2) : baseSeqs;
    const size_t frameBytes = static_cast<size_t>(nDifSeq) * kDifSequenceBytes;
    std::vector<uint8_t> buf(frameBytes, 0);

    if (isBlank) {
        return buf; // Pure blank unrecorded tape frame
    }

    const int fps = isPal ? 25 : 30;
    const int samplesPerFrame = isPal ? 1920 : 1600;
    const int mbCols = 45;
    const int mbRows = isPal ? 36 : 30;

    // Precompute stereo sine tone for this frame (different pitch per scene)
    const double freqL = (sceneVisualStyle == 0) ? 440.0 : (sceneVisualStyle == 1 ? 523.25 : 659.25);
    const double freqR = freqL * 1.25;
    std::vector<int16_t> pcmL(samplesPerFrame, 0);
    std::vector<int16_t> pcmR(samplesPerFrame, 0);
    double tBase = static_cast<double>(frameIndex) / static_cast<double>(fps);
    for (int i = 0; i < samplesPerFrame; ++i) {
        double t = tBase + static_cast<double>(i) / 48000.0;
        double env = 0.35 + 0.15 * std::sin(t * 3.14159 * 2.0);
        pcmL[i] = static_cast<int16_t>(std::sin(2.0 * 3.14159265 * freqL * t) * 14000.0 * env);
        pcmR[i] = static_cast<int16_t>(std::sin(2.0 * 3.14159265 * freqR * t) * 12000.0 * env);
    }

    int remainingConceal = injectConcealedBlocks;
    int remainingAudErr = injectAudioErrors;

    for (int seq = 0; seq < nDifSeq; ++seq) {
        uint8_t* seqBase = buf.data() + static_cast<size_t>(seq) * kDifSequenceBytes;

        // Block 0: Header DIF block (SCT = 0)
        {
            uint8_t* hdr = seqBase;
            hdr[0] = 0x1F; // SCT=0, Arb=1111
            hdr[1] = static_cast<uint8_t>((seq & 0x0F) << 4) | 0x07;
            hdr[2] = 0x00;
            hdr[3] = isPal ? 0xBF : 0x3F; // DSF bit 7 = 1 for PAL, 0 for NTSC
            uint8_t apt = (format == TapeFormat::DVCPRO25 || isDvcpro50) ? 0x01 : 0x00;
            hdr[4] = apt;
            hdr[5] = (format == TapeFormat::DVCAM) ? 0x01 : 0x00;
            hdr[6] = 0x00;
            hdr[7] = 0x00;
            std::memset(hdr + 8, 0xFF, 72);
        }

        // Blocks 1..2: Subcode DIF blocks (SCT = 1)
        for (int sc = 0; sc < 2; ++sc) {
            uint8_t* blk = seqBase + (1 + sc) * kDifBlockSize;
            blk[0] = (1 << 5) | 0x1F;
            blk[1] = static_cast<uint8_t>((seq & 0x0F) << 4) | 0x07;
            blk[2] = static_cast<uint8_t>(sc);
            std::memset(blk + 3, 0xFF, 77);

            // SSYB 0: Timecode 0x13
            if (tc.valid) {
                uint8_t* p = blk + 3 + 0 * 8 + 3;
                uint8_t b1 = IntToBcd(tc.frames) | (tc.dropFrame ? 0x40 : 0x00);
                WritePack5(p, 0x13, b1, IntToBcd(tc.seconds), IntToBcd(tc.minutes), IntToBcd(tc.hours));
            }
            // SSYB 1: Recording Date 0x62
            if (dt.valid) {
                uint8_t* p = blk + 3 + 1 * 8 + 3;
                WritePack5(p, 0x62, 0xFF, IntToBcd(dt.day), IntToBcd(dt.month), IntToBcd(dt.year % 100));
            }
            // SSYB 2: Recording Time 0x63
            if (dt.valid) {
                uint8_t* p = blk + 3 + 2 * 8 + 3;
                WritePack5(p, 0x63, 0xFF, IntToBcd(dt.second), IntToBcd(dt.minute), IntToBcd(dt.hour));
            }
        }

        // Blocks 3..5: VAUX DIF blocks (SCT = 2)
        for (int vx = 0; vx < 3; ++vx) {
            uint8_t* blk = seqBase + (3 + vx) * kDifBlockSize;
            blk[0] = (2 << 5) | 0x1F;
            blk[1] = static_cast<uint8_t>((seq & 0x0F) << 4) | 0x07;
            blk[2] = static_cast<uint8_t>(vx);
            std::memset(blk + 3, 0xFF, 77);

            // Pack 0: 0x60 Video Source
            uint8_t stype = isDvcpro50 ? 0x04 : 0x00;
            WritePack5(blk + 3 + 0 * 5, 0x60, 0xFF, 0xFF, (isPal ? 0x20 : 0x00) | stype, 0xFF);

            // Pack 1: 0x61 Video Source Control (DISP + REC_ST + IL)
            uint8_t disp = (aspect == AspectRatio::Ratio_16_9) ? 0x02 : 0x00;
            uint8_t recStBit = recStart ? 0x00 : 0x80; // 0 = recording start!
            uint8_t speedByte = (format == TapeFormat::DV_LP) ? 0x01 : 0x00;
            WritePack5(blk + 3 + 1 * 5, 0x61, speedByte, recStBit | disp, 0x10 /*IL=1*/, 0xFF);

            // Pack 2 & 3: Rec Date & Rec Time
            if (dt.valid) {
                WritePack5(blk + 3 + 2 * 5, 0x62, 0xFF, IntToBcd(dt.day), IntToBcd(dt.month), IntToBcd(dt.year % 100));
                WritePack5(blk + 3 + 3 * 5, 0x63, 0xFF, IntToBcd(dt.second), IntToBcd(dt.minute), IntToBcd(dt.hour));
            }
        }

        // Blocks 6..149: 9 groups of (1 Audio block + 15 Video blocks)
        int vidIdx = 0;
        const int halfSeqs = isPal ? 6 : 5;
        for (int grp = 0; grp < 9; ++grp) {
            int baseBlk = 6 + grp * 16;

            // Audio DIF block (SCT = 3)
            {
                uint8_t* ablk = seqBase + baseBlk * kDifBlockSize;
                ablk[0] = (3 << 5) | 0x1F;
                ablk[1] = static_cast<uint8_t>((seq & 0x0F) << 4) | 0x07;
                ablk[2] = static_cast<uint8_t>(grp);

                // AAUX pack 0x50 (48kHz, 16-bit, locked)
                int afOffset = std::clamp(samplesPerFrame - (isPal ? 1896 : 1580), 0, 63);
                uint8_t chnByte = isDvcpro50 ? 0x20 : 0x00;
                WritePack5(ablk + 3, 0x50, static_cast<uint8_t>(afOffset & 0x3F), chnByte, isPal ? 0x20 : 0x00, 0x00);

                // Fill 36 shuffled big-endian 16-bit PCM samples
                int chInPair = (seq % (halfSeqs * 2)) < halfSeqs ? 0 : 1;
                const auto& pcmSrc = (chInPair == 0) ? pcmL : pcmR;
                uint8_t* payload = ablk + 8;
                for (int s = 0; s < 36; ++s) {
                    int sampleIdx = UnshuffleAudioIdxSim(seq, grp, s, isPal);
                    int16_t val = (sampleIdx >= 0 && sampleIdx < samplesPerFrame) ? pcmSrc[sampleIdx] : 0;
                    if (remainingAudErr > 0 && (s % 4 == 0)) {
                        val = static_cast<int16_t>(0x8000); // Inject IEC 61834 audio concealment marker
                        remainingAudErr--;
                    }
                    payload[s * 2 + 0] = static_cast<uint8_t>((static_cast<uint16_t>(val) >> 8) & 0xFF);
                    payload[s * 2 + 1] = static_cast<uint8_t>(static_cast<uint16_t>(val) & 0xFF);
                }
            }

            // 15 Video DIF blocks (SCT = 4)
            for (int v = 0; v < 15; ++v) {
                uint8_t* vblk = seqBase + (baseBlk + 1 + v) * kDifBlockSize;
                vblk[0] = (4 << 5) | 0x1F;
                vblk[1] = static_cast<uint8_t>((seq & 0x0F) << 4) | 0x07;
                vblk[2] = static_cast<uint8_t>(vidIdx & 0xFF);

                int linearMb = (seq % baseSeqs) * 135 + vidIdx;
                int mbRow = linearMb / mbCols;
                int mbCol = linearMb % mbCols;
                vidIdx++;

                // Inject STA error concealment nibble in middle rows if requested
                bool doConceal = (remainingConceal > 0 && mbRow >= 10 && mbRow <= 16 && mbCol >= 8 && mbCol <= 36);
                uint8_t sta = doConceal ? 0x06 : 0x00;
                if (doConceal) remainingConceal--;
                vblk[3] = static_cast<uint8_t>((sta << 4) | 0x07); // STA + QNO

                // Generate distinct, visually pleasing animated Y/Cr/Cb DC values per scene!
                double u = static_cast<double>(mbCol) / static_cast<double>(mbCols);
                double vv = static_cast<double>(mbRow) / static_cast<double>(mbRows);
                double phase = static_cast<double>(frameIndex) * 0.08;

                int yDc = 0, crDc = 0, cbDc = 0;
                if (sceneVisualStyle == 0) {
                    // Scene 1: Warm Summer Beach / Ocean sky gradient with drifting sun highlight
                    double sunX = 0.25 + 0.5 * (0.5 + 0.5 * std::sin(phase * 0.5));
                    double dist = std::hypot(u - sunX, (vv - 0.30) * 1.4);
                    double sun = std::exp(-dist * dist * 14.0);
                    if (vv < 0.55) {
                        yDc = static_cast<int>((0.15 + 0.55 * sun) * 220.0);
                        cbDc = static_cast<int>((0.45 - 0.5 * sun) * 180.0);
                        crDc = static_cast<int>((-0.25 + 0.6 * sun) * 180.0);
                    } else {
                        double wave = 0.12 * std::sin(u * 18.0 + phase * 2.0);
                        yDc = static_cast<int>((-0.15 + wave + 0.25 * sun) * 200.0);
                        cbDc = static_cast<int>((0.55 - 0.2 * vv) * 180.0);
                        crDc = static_cast<int>((-0.35 + 0.2 * sun) * 160.0);
                    }
                } else if (sceneVisualStyle == 1) {
                    // Scene 2: Classic SMPTE-inspired broadcast color bars with moving scan bar
                    int bar = std::clamp(static_cast<int>(u * 7.0), 0, 6);
                    static const int kBarY[7]  = {  160,  130,   90,   60,   20,  -40,  -95 };
                    static const int kBarCr[7] = {    0,   30, -140, -110,  150,  160,  -30 };
                    static const int kBarCb[7] = {    0, -150,   50, -100,  110,  -40,  160 };
                    yDc = kBarY[bar];
                    crDc = kBarCr[bar];
                    cbDc = kBarCb[bar];
                    double scan = std::fmod(phase * 0.15, 1.0);
                    if (std::fabs(vv - scan) < 0.06) yDc = std::min(220, yDc + 70);
                } else {
                    // Scene 3: Evening Sunset / Warm Golden Hour with rolling hills
                    double hill = 0.58 + 0.08 * std::sin(u * 9.0 + phase * 0.4);
                    if (vv < hill) {
                        yDc = static_cast<int>((0.35 - 0.55 * vv) * 220.0);
                        crDc = static_cast<int>((0.25 + 0.45 * vv) * 190.0);
                        cbDc = static_cast<int>((-0.15 - 0.35 * vv) * 160.0);
                    } else {
                        yDc = static_cast<int>((-0.55 - 0.15 * (vv - hill)) * 210.0);
                        crDc = -20;
                        cbDc = 25;
                    }
                }

                EncodeDcIntoDctBlock(vblk + 4,  yDc);
                EncodeDcIntoDctBlock(vblk + 18, yDc + 6);
                EncodeDcIntoDctBlock(vblk + 32, yDc - 6);
                EncodeDcIntoDctBlock(vblk + 46, yDc);
                EncodeDcIntoDctBlock(vblk + 60, crDc);
                EncodeDcIntoDctBlock(vblk + 70, cbDc);
            }
        }
    }

    return buf;
}

bool DvSimulatorBackend::StartCaptureStream(RawFrameCallback onRawFrame, PreviewFrameCallback onPreview) {
    StopCaptureStream();
    if (!connected_.load()) return false;

    {
        std::lock_guard<std::mutex> lk(mutex_);
        onRawFrame_ = std::move(onRawFrame);
        onPreview_ = std::move(onPreview);
    }

    stopThread_.store(false);
    streaming_.store(true);
    worker_ = std::thread(&DvSimulatorBackend::StreamLoop, this);
    return true;
}

void DvSimulatorBackend::StopCaptureStream() {
    stopThread_.store(true);
    if (worker_.joinable()) {
        worker_.join();
    }
    streaming_.store(false);
}

void DvSimulatorBackend::StreamLoop() {
    uint64_t emittedIdx = 0;

    while (!stopThread_.load()) {
        TransportMode curMode;
        bool isPal;
        TapeFormat fmt;
        int curFrame;
        int totalFrames;
        RawFrameCallback cbRaw;

        {
            std::lock_guard<std::mutex> lk(mutex_);
            curMode = mode_;
            isPal = isPal_;
            fmt = format_;
            totalFrames = totalTapeFrames_;
            cbRaw = onRawFrame_;

            if (curMode == TransportMode::Rewind) {
                currentFrame_ = std::max(0, currentFrame_ - 18);
                if (currentFrame_ == 0) mode_ = TransportMode::Stopped;
                curFrame = currentFrame_;
            } else if (curMode == TransportMode::FastForward) {
                currentFrame_ = std::min(totalFrames, currentFrame_ + 18);
                if (currentFrame_ >= totalFrames) mode_ = TransportMode::EndOfTape;
                curFrame = currentFrame_;
            } else if (curMode == TransportMode::Playing) {
                curFrame = currentFrame_;
                currentFrame_++;
                if (currentFrame_ >= totalFrames) {
                    currentFrame_ = totalFrames;
                    mode_ = TransportMode::EndOfTape;
                }
            } else {
                curFrame = currentFrame_;
            }
        }

        const int fps = isPal ? 25 : 30;
        const auto framePeriod = std::chrono::microseconds(isPal ? 40000 : 33367);

        if (curMode == TransportMode::Playing && curFrame < totalFrames && cbRaw) {
            // Virtual tape timeline layout (scales cleanly with totalFrames):
            //   [0%..33%)  Scene 1: 2004-07-18 14:22:10, 4:3, clean
            //   [33%..42%) Blank unrecorded tape section! (tests Smart Blank Handling)
            //   [42%..72%) Scene 2: 2004-12-25 09:15:42, 16:9, brief head-clog dropout in middle
            //   [72%..100%)Scene 3: 2005-05-03 18:40:00, 4:3, clean
            int b1 = totalFrames / 3;
            int b2 = (totalFrames * 42) / 100;
            int b3 = (totalFrames * 72) / 100;

            bool isBlank = (curFrame >= b1 && curFrame < b2);
            bool recStart = (curFrame == 0 || curFrame == b2 || curFrame == b3);
            int sceneStyle = (curFrame < b1) ? 0 : (curFrame < b3 ? 1 : 2);
            AspectRatio aspect = (sceneStyle == 1) ? AspectRatio::Ratio_16_9 : AspectRatio::Ratio_4_3;

            DvTimecode tc{};
            DvDateTime dt{};
            int injectConcealed = 0;
            int injectAudioErr = 0;

            if (!isBlank) {
                int localSec = 0;
                if (sceneStyle == 0) {
                    localSec = curFrame / fps;
                    dt = { true, 2004, 7, 18, 14, 22, 10 + localSec };
                } else if (sceneStyle == 1) {
                    localSec = (curFrame - b2) / fps;
                    dt = { true, 2004, 12, 25, 9, 15, 42 + localSec };
                    // Inject a realistic 10-frame head-clog burst midway through Scene 2!
                    int mid = (b2 + b3) / 2;
                    if (curFrame >= mid && curFrame < mid + 10) {
                        injectConcealed = 26;
                        injectAudioErr = 14;
                    }
                } else {
                    localSec = (curFrame - b3) / fps;
                    dt = { true, 2005, 5, 3, 18, 40, 0 + localSec };
                }
                while (dt.second >= 60) { dt.second -= 60; dt.minute++; }
                while (dt.minute >= 60) { dt.minute -= 60; dt.hour++; }

                // Timecode jumps cleanly on Scene 3 to simulate re-recording over tape
                int tcFrameBase = (sceneStyle == 2) ? (curFrame + 3600) : curFrame;
                tc.valid = true;
                tc.frames = tcFrameBase % fps;
                int s = tcFrameBase / fps;
                tc.seconds = s % 60;
                tc.minutes = (s / 60) % 60;
                tc.hours = s / 3600;
                tc.dropFrame = !isPal;
            }

            auto raw = SynthesizeDvFrame(
                emittedIdx++, isPal, fmt, tc, dt, recStart, isBlank,
                injectConcealed, injectAudioErr, sceneStyle, aspect);
            cbRaw(raw.data(), raw.size(), false);
        }

        std::this_thread::sleep_for(framePeriod);
    }
}

bool DvSimulatorBackend::StartTransmitToDv(VideoStandard, TapeFormat) {
    if (!connected_.load()) return false;
    std::lock_guard<std::mutex> lk(mutex_);
    transmitting_.store(true);
    transmitFramesReceived_.store(0);
    mode_ = TransportMode::Recording;
    return true;
}

bool DvSimulatorBackend::PushTransmitFrame(const uint8_t* data, size_t size) {
    if (!transmitting_.load() || !data || size == 0) return false;
    transmitFramesReceived_.fetch_add(1);
    std::this_thread::sleep_for(std::chrono::milliseconds(8)); // Smooth paced virtual transmit
    return true;
}

void DvSimulatorBackend::StopTransmitToDv() {
    std::lock_guard<std::mutex> lk(mutex_);
    transmitting_.store(false);
    mode_ = TransportMode::Stopped;
}

} // namespace dv
