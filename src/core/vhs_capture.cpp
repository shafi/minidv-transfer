#include "vhs_capture.h"
#include "vhs_writer.h"
#include "avi_writer.h"
#include "google_photos.h"
#include <dshow.h>
#include <dvdmedia.h>
#include <mmsystem.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace dv {

namespace {

static const GUID kVhsSubtypeNv12 =
    { 0x3231564E, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 } }; // 'NV12'

std::wstring CurrentVhsClock() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t buf[32];
    swprintf_s(buf, L"%02u:%02u:%02u", st.wHour, st.wMinute, st.wSecond);
    return buf;
}

inline uint8_t ClampU8Cap(int v) {
    if (v < 0) return 0;
    if (v > 255) return 255;
    return static_cast<uint8_t>(v);
}

inline float PcmPeakToDbfs(int peakAbs) {
    if (peakAbs <= 1) return -60.0f;
    float db = 20.0f * std::log10(static_cast<float>(peakAbs) / 32768.0f);
    return std::clamp(db, -60.0f, 0.0f);
}

void FreeMtVhs(AM_MEDIA_TYPE& mt) {
    if (mt.cbFormat != 0 && mt.pbFormat != nullptr) {
        CoTaskMemFree(mt.pbFormat);
        mt.cbFormat = 0;
        mt.pbFormat = nullptr;
    }
    if (mt.pUnk != nullptr) {
        mt.pUnk->Release();
        mt.pUnk = nullptr;
    }
}

void CopyMtVhs(AM_MEDIA_TYPE* dst, const AM_MEDIA_TYPE* src) {
    *dst = *src;
    if (src->cbFormat != 0 && src->pbFormat != nullptr) {
        dst->pbFormat = static_cast<BYTE*>(CoTaskMemAlloc(src->cbFormat));
        if (dst->pbFormat) std::memcpy(dst->pbFormat, src->pbFormat, src->cbFormat);
        else dst->cbFormat = 0;
    }
    if (dst->pUnk) dst->pUnk->AddRef();
}

std::wstring ToLowerW(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(), ::towlower);
    return s;
}

bool IsLikelyDvFirewireOnly(const std::wstring& name, const std::wstring& devPath) {
    std::wstring n = ToLowerW(name);
    std::wstring p = ToLowerW(devPath);
    return (n.find(L"microsoft dv") != std::wstring::npos ||
            n.find(L"av/c tape") != std::wstring::npos ||
            p.find(L"61883") != std::wstring::npos);
}

bool IsLikelyUsbCaptureName(const std::wstring& name) {
    std::wstring n = ToLowerW(name);
    return (n.find(L"usb") != std::wstring::npos ||
            n.find(L"av ") != std::wstring::npos ||
            n.find(L"capture") != std::wstring::npos ||
            n.find(L"easycap") != std::wstring::npos ||
            n.find(L"elgato") != std::wstring::npos ||
            n.find(L"hauppauge") != std::wstring::npos ||
            n.find(L"gv-usb") != std::wstring::npos ||
            n.find(L"macrosilicon") != std::wstring::npos ||
            n.find(L"video") != std::wstring::npos ||
            n.find(L"avermedia") != std::wstring::npos ||
            n.find(L"stk1160") != std::wstring::npos ||
            n.find(L"em28") != std::wstring::npos);
}

// Convert YUY2 / UYVY / NV12 / RGB24 / RGB32 into top-down BGRA32
bool ConvertFrameToBgraTopDown(
    const uint8_t* src,
    size_t srcBytes,
    const GUID& subtype,
    int w,
    int h,
    bool bottomUpRgb,
    bool fullRangeYuv,
    std::vector<uint8_t>& outBgra,
    std::wstring& outPixName)
{
    if (!src || w <= 0 || h <= 0) return false;
    outBgra.resize(static_cast<size_t>(w) * h * 4);

    auto yuvToBgra = [fullRangeYuv](int y, int u, int v, uint8_t* dst) {
        int d = u - 128;
        int e = v - 128;
        int r, g, b;
        if (fullRangeYuv) {
            // Full-range (0..255) BT.601 — standard for most USB RCA/AV capture converters
            r = (256 * y + 359 * e + 128) >> 8;
            g = (256 * y - 88 * d - 183 * e + 128) >> 8;
            b = (256 * y + 454 * d + 128) >> 8;
        } else {
            // Limited TV-range (16..235) BT.601
            int c = y - 16;
            r = (298 * c + 409 * e + 128) >> 8;
            g = (298 * c - 100 * d - 208 * e + 128) >> 8;
            b = (298 * c + 516 * d + 128) >> 8;
        }
        dst[0] = ClampU8Cap(b);
        dst[1] = ClampU8Cap(g);
        dst[2] = ClampU8Cap(r);
        dst[3] = 255;
    };

    if (subtype == MEDIASUBTYPE_YUY2 || subtype == MEDIASUBTYPE_UYVY) {
        bool isUyvy = (subtype == MEDIASUBTYPE_UYVY);
        outPixName = isUyvy ? L"UYVY" : L"YUY2";
        size_t need = static_cast<size_t>(w) * h * 2;
        if (srcBytes < need) return false;
        for (int y = 0; y < h; ++y) {
            const uint8_t* row = src + static_cast<size_t>(y) * w * 2;
            uint8_t* dst = outBgra.data() + static_cast<size_t>(y) * w * 4;
            for (int x = 0; x + 1 < w; x += 2) {
                int y0, u, y1, v;
                if (!isUyvy) {
                    y0 = row[x * 2 + 0]; u = row[x * 2 + 1]; y1 = row[x * 2 + 2]; v = row[x * 2 + 3];
                } else {
                    u = row[x * 2 + 0]; y0 = row[x * 2 + 1]; v = row[x * 2 + 2]; y1 = row[x * 2 + 3];
                }
                yuvToBgra(y0, u, v, dst + x * 4);
                yuvToBgra(y1, u, v, dst + (x + 1) * 4);
            }
        }
        return true;
    }

    if (subtype == kVhsSubtypeNv12) {
        outPixName = L"NV12";
        size_t ySize = static_cast<size_t>(w) * h;
        if (srcBytes < ySize + ySize / 2) return false;
        const uint8_t* yPlane = src;
        const uint8_t* uvPlane = src + ySize;
        for (int y = 0; y < h; ++y) {
            uint8_t* dst = outBgra.data() + static_cast<size_t>(y) * w * 4;
            for (int x = 0; x < w; ++x) {
                int yy = yPlane[static_cast<size_t>(y) * w + x];
                size_t uvIdx = static_cast<size_t>(y / 2) * w + (x & ~1);
                yuvToBgra(yy, uvPlane[uvIdx], uvPlane[uvIdx + 1], dst + x * 4);
            }
        }
        return true;
    }

    if (subtype == MEDIASUBTYPE_RGB24) {
        outPixName = L"RGB24";
        size_t srcStride = ((static_cast<size_t>(w) * 3 + 3) & ~size_t(3));
        if (srcBytes < srcStride * h) return false;
        for (int y = 0; y < h; ++y) {
            int sy = bottomUpRgb ? (h - 1 - y) : y;
            const uint8_t* row = src + static_cast<size_t>(sy) * srcStride;
            uint8_t* dst = outBgra.data() + static_cast<size_t>(y) * w * 4;
            for (int x = 0; x < w; ++x) {
                dst[x * 4 + 0] = row[x * 3 + 0];
                dst[x * 4 + 1] = row[x * 3 + 1];
                dst[x * 4 + 2] = row[x * 3 + 2];
                dst[x * 4 + 3] = 255;
            }
        }
        return true;
    }

    if (subtype == MEDIASUBTYPE_RGB32) {
        outPixName = L"RGB32";
        size_t stride = static_cast<size_t>(w) * 4;
        if (srcBytes < stride * h) return false;
        for (int y = 0; y < h; ++y) {
            int sy = bottomUpRgb ? (h - 1 - y) : y;
            const uint8_t* row = src + static_cast<size_t>(sy) * stride;
            uint8_t* dst = outBgra.data() + static_cast<size_t>(y) * stride;
            std::memcpy(dst, row, stride);
            for (int x = 0; x < w; ++x) dst[x * 4 + 3] = 255;
        }
        return true;
    }

    return false;
}

void ApplyBlendDeinterlaceBgra(uint8_t* bgra, int w, int h) {
    if (!bgra || w <= 0 || h < 3) return;
    const size_t stride = static_cast<size_t>(w) * 4;
    for (int y = 1; y < h - 1; y += 2) {
        uint8_t* prev = bgra + (y - 1) * stride;
        uint8_t* curr = bgra + y * stride;
        uint8_t* next = bgra + (y + 1) * stride;
        for (size_t i = 0; i < stride; i += 4) {
            curr[i + 0] = static_cast<uint8_t>((prev[i + 0] + curr[i + 0] * 2 + next[i + 0]) >> 2);
            curr[i + 1] = static_cast<uint8_t>((prev[i + 1] + curr[i + 1] * 2 + next[i + 1]) >> 2);
            curr[i + 2] = static_cast<uint8_t>((prev[i + 2] + curr[i + 2] * 2 + next[i + 2]) >> 2);
        }
    }
}

void ApplySoftwareColorAdjustBgra(uint8_t* bgra, int w, int h, int bright, int contr, int sat, int hue) {
    if (!bgra || w <= 0 || h <= 0) return;
    if (bright == 0 && contr == 0 && sat == 0 && hue == 0) return;

    const int bOff = bright * 2;                    // -100 .. +100
    const int cScale256 = 256 + (contr * 154) / 50; // ~0.4x .. 1.6x
    const int sScale256 = 256 + (sat * 256) / 50;   // 0.0x .. 2.0x
    const double hueRad = (static_cast<double>(hue) * 0.6) * (3.14159265358979 / 180.0);
    const int cosH = static_cast<int>(std::round(std::cos(hueRad) * 256.0));
    const int sinH = static_cast<int>(std::round(std::sin(hueRad) * 256.0));
    const size_t nPix = static_cast<size_t>(w) * static_cast<size_t>(h);

    for (size_t i = 0; i < nPix; ++i) {
        uint8_t* px = bgra + i * 4;
        int b = (((static_cast<int>(px[0]) - 128) * cScale256) >> 8) + 128 + bOff;
        int g = (((static_cast<int>(px[1]) - 128) * cScale256) >> 8) + 128 + bOff;
        int r = (((static_cast<int>(px[2]) - 128) * cScale256) >> 8) + 128 + bOff;

        b = ClampU8Cap(b);
        g = ClampU8Cap(g);
        r = ClampU8Cap(r);

        if (sat != 0) {
            int luma = (77 * r + 150 * g + 29 * b) >> 8;
            r = ClampU8Cap(luma + (((r - luma) * sScale256) >> 8));
            g = ClampU8Cap(luma + (((g - luma) * sScale256) >> 8));
            b = ClampU8Cap(luma + (((b - luma) * sScale256) >> 8));
        }

        if (hue != 0) {
            int yy = (77 * r + 150 * g + 29 * b) >> 8;
            int cb = (-43 * r - 85 * g + 128 * b) >> 8;
            int cr = (128 * r - 107 * g - 21 * b) >> 8;
            int ncb = (cb * cosH - cr * sinH) >> 8;
            int ncr = (cb * sinH + cr * cosH) >> 8;
            r = ClampU8Cap(yy + ((359 * ncr) >> 8));
            g = ClampU8Cap(yy - ((88 * ncb + 183 * ncr) >> 8));
            b = ClampU8Cap(yy + ((454 * ncb) >> 8));
        }

        px[0] = static_cast<uint8_t>(b);
        px[1] = static_cast<uint8_t>(g);
        px[2] = static_cast<uint8_t>(r);
    }
}

void ApplyVhsOverscanMaskBgra(uint8_t* bgra, int w, int h) {
    if (!bgra || w <= 24 || h <= 24) return;
    const size_t stride = static_cast<size_t>(w) * 4;
    const int bottomMask = 10;
    const int sideMask = 8;
    // Mask bottom head-switching noise bar
    for (int y = h - bottomMask; y < h; ++y) {
        uint8_t* row = bgra + y * stride;
        for (int x = 0; x < w; ++x) {
            row[x * 4 + 0] = 0;
            row[x * 4 + 1] = 0;
            row[x * 4 + 2] = 0;
            row[x * 4 + 3] = 255;
        }
    }
    // Mask left & right analog blanking edges
    for (int y = 0; y < h - bottomMask; ++y) {
        uint8_t* row = bgra + y * stride;
        for (int x = 0; x < sideMask; ++x) {
            row[x * 4 + 0] = row[x * 4 + 1] = row[x * 4 + 2] = 0;
            row[x * 4 + 3] = 255;
            int rx = w - 1 - x;
            row[rx * 4 + 0] = row[rx * 4 + 1] = row[rx * 4 + 2] = 0;
            row[rx * 4 + 3] = 255;
        }
    }
}

bool DetectUniformBlueOrBlankFrame(const uint8_t* bgra, int w, int h) {
    if (!bgra || w < 64 || h < 64) return false;
    int sumR = 0, sumG = 0, sumB = 0, count = 0;
    int minB = 255, maxB = 0, minR = 255, maxR = 0;
    // Sample central 60% of frame to ignore overscan bars
    for (int y = h / 5; y < (h * 4) / 5; y += 16) {
        for (int x = w / 5; x < (w * 4) / 5; x += 16) {
            const uint8_t* px = bgra + (static_cast<size_t>(y) * w + x) * 4;
            int b = px[0], g = px[1], r = px[2];
            sumB += b; sumG += g; sumR += r;
            minB = std::min(minB, b); maxB = std::max(maxB, b);
            minR = std::min(minR, r); maxR = std::max(maxR, r);
            count++;
        }
    }
    if (count == 0) return false;
    int avgB = sumB / count, avgG = sumG / count, avgR = sumR / count;
    bool uniform = (maxB - minB < 18) && (maxR - minR < 18);
    bool isBlue = (avgB > avgR + 40) && (avgB > avgG + 20);
    bool isBlack = (avgB < 22 && avgG < 22 && avgR < 22);
    return uniform && (isBlue || isBlack);
}

// Fast visual scene-change detector combining color/luma histograms, 16x12 spatial grid,
// VHS blank/blue-screen gap boundaries, and 2-frame anti-flash confirmation.
struct VhsVisualSceneDetector {
    struct Signature {
        std::array<float, 16> histY{};
        std::array<float, 8> histCb{};
        std::array<float, 8> histCr{};
        std::array<uint8_t, 16 * 12 * 3> gridRgb{};
        bool valid = false;
    };

    Signature prevSig;
    Signature anchorSig;
    bool pendingCut = false;
    int pendingFrames = 0;
    bool inBlankGap = false;
    int blankGapFrames = 0;

    static Signature ComputeSignature(const uint8_t* bgra, int w, int h) {
        Signature sig{};
        if (!bgra || w < 64 || h < 64) return sig;

        // Ignore outer 10% borders so VHS bottom head-switching static and side edges never cause false splits
        const int x0 = w / 10;
        const int x1 = (w * 9) / 10;
        const int y0 = h / 10;
        const int y1 = (h * 9) / 10;
        const int rw = std::max(1, x1 - x0);
        const int rh = std::max(1, y1 - y0);

        std::array<uint32_t, 16> cntY{};
        std::array<uint32_t, 8> cntCb{};
        std::array<uint32_t, 8> cntCr{};
        std::array<uint32_t, 16 * 12 * 3> gridSum{};
        std::array<uint32_t, 16 * 12> gridCnt{};
        uint32_t total = 0;

        for (int y = y0; y < y1; y += 4) {
            int gy = std::min(11, ((y - y0) * 12) / rh);
            const uint8_t* row = bgra + static_cast<size_t>(y) * w * 4;
            for (int x = x0; x < x1; x += 4) {
                int gx = std::min(15, ((x - x0) * 16) / rw);
                int b = row[x * 4 + 0];
                int g = row[x * 4 + 1];
                int r = row[x * 4 + 2];

                int luma = (77 * r + 150 * g + 29 * b) >> 8;
                int cb = std::clamp(((-43 * r - 85 * g + 128 * b) >> 8) + 128, 0, 255);
                int cr = std::clamp(((128 * r - 107 * g - 21 * b) >> 8) + 128, 0, 255);

                cntY[std::clamp(luma >> 4, 0, 15)]++;
                cntCb[std::clamp(cb >> 5, 0, 7)]++;
                cntCr[std::clamp(cr >> 5, 0, 7)]++;

                size_t cell = static_cast<size_t>(gy) * 16 + gx;
                gridSum[cell * 3 + 0] += static_cast<uint32_t>(r);
                gridSum[cell * 3 + 1] += static_cast<uint32_t>(g);
                gridSum[cell * 3 + 2] += static_cast<uint32_t>(b);
                gridCnt[cell]++;
                total++;
            }
        }

        if (total == 0) return sig;
        float invTot = 1.0f / static_cast<float>(total);
        for (size_t i = 0; i < 16; ++i) sig.histY[i] = static_cast<float>(cntY[i]) * invTot;
        for (size_t i = 0; i < 8; ++i) {
            sig.histCb[i] = static_cast<float>(cntCb[i]) * invTot;
            sig.histCr[i] = static_cast<float>(cntCr[i]) * invTot;
        }
        for (size_t c = 0; c < 16 * 12; ++c) {
            uint32_t n = std::max<uint32_t>(1, gridCnt[c]);
            sig.gridRgb[c * 3 + 0] = static_cast<uint8_t>(gridSum[c * 3 + 0] / n);
            sig.gridRgb[c * 3 + 1] = static_cast<uint8_t>(gridSum[c * 3 + 1] / n);
            sig.gridRgb[c * 3 + 2] = static_cast<uint8_t>(gridSum[c * 3 + 2] / n);
        }
        sig.valid = true;
        return sig;
    }

    static float CompareSignatures(const Signature& a, const Signature& b) {
        if (!a.valid || !b.valid) return 0.0f;
        float l1Y = 0.0f, l1Cb = 0.0f, l1Cr = 0.0f;
        for (size_t i = 0; i < 16; ++i) l1Y += std::fabs(a.histY[i] - b.histY[i]);
        for (size_t i = 0; i < 8; ++i) {
            l1Cb += std::fabs(a.histCb[i] - b.histCb[i]);
            l1Cr += std::fabs(a.histCr[i] - b.histCr[i]);
        }
        float histDist = (0.50f * l1Y + 0.25f * l1Cb + 0.25f * l1Cr) * 0.5f;

        uint32_t gridDiff = 0;
        for (size_t i = 0; i < a.gridRgb.size(); ++i) {
            gridDiff += static_cast<uint32_t>(std::abs(static_cast<int>(a.gridRgb[i]) - static_cast<int>(b.gridRgb[i])));
        }
        float gridDist = static_cast<float>(gridDiff) / (static_cast<float>(a.gridRgb.size()) * 255.0f);
        return std::clamp(0.60f * histDist + 0.40f * gridDist, 0.0f, 1.0f);
    }

    bool Evaluate(
        const uint8_t* bgra,
        int w,
        int h,
        bool isBlueOrBlank,
        double currentClipSeconds,
        int minSceneSeconds,
        int sensitivity,
        float& outScore)
    {
        outScore = 0.0f;
        Signature curr = ComputeSignature(bgra, w, h);
        if (!curr.valid) return false;

        if (!prevSig.valid) {
            prevSig = curr;
            return false;
        }

        float threshold = 0.30f; // Medium
        if (sensitivity <= 0) threshold = 0.42f;      // Low
        else if (sensitivity >= 2) threshold = 0.20f; // High

        if (isBlueOrBlank) {
            blankGapFrames++;
            if (blankGapFrames >= 12) inBlankGap = true;
            pendingCut = false;
            pendingFrames = 0;
            return false;
        }

        if (inBlankGap) {
            inBlankGap = false;
            blankGapFrames = 0;
            pendingCut = false;
            pendingFrames = 0;
            prevSig = curr;
            if (currentClipSeconds >= static_cast<double>(minSceneSeconds)) {
                outScore = 1.0f;
                return true;
            }
            return false;
        }
        blankGapFrames = 0;

        float score = CompareSignatures(prevSig, curr);
        outScore = score;

        if (currentClipSeconds < static_cast<double>(minSceneSeconds)) {
            prevSig = curr;
            pendingCut = false;
            pendingFrames = 0;
            return false;
        }

        if (!pendingCut) {
            if (score >= threshold) {
                anchorSig = prevSig;
                pendingCut = true;
                pendingFrames = 1;
            }
            prevSig = curr;
            return false;
        }

        pendingFrames++;
        float confirmScore = CompareSignatures(anchorSig, curr);
        outScore = confirmScore;
        prevSig = curr;

        if (confirmScore >= threshold * 0.85f) {
            if (pendingFrames >= 2) {
                pendingCut = false;
                pendingFrames = 0;
                return true;
            }
            return false;
        }

        pendingCut = false;
        pendingFrames = 0;
        return false;
    }
};

// Minimal COM pin/media enumerators + DirectShow Analog Video Sink Filter
class VhsEnumMediaTypes : public IEnumMediaTypes {
public:
    explicit VhsEnumMediaTypes(std::vector<AM_MEDIA_TYPE> types, size_t idx = 0)
        : types_(std::move(types)), index_(idx) {}
    ~VhsEnumMediaTypes() { for (auto& mt : types_) FreeMtVhs(mt); }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IEnumMediaTypes) { *ppv = static_cast<IEnumMediaTypes*>(this); AddRef(); return S_OK; }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ref_); }
    STDMETHODIMP_(ULONG) Release() override { ULONG r = InterlockedDecrement(&ref_); if (r == 0) delete this; return r; }
    STDMETHODIMP Next(ULONG c, AM_MEDIA_TYPE** pp, ULONG* pf) override {
        if (!pp) return E_POINTER;
        ULONG f = 0;
        while (f < c && index_ < types_.size()) {
            AM_MEDIA_TYPE* mt = static_cast<AM_MEDIA_TYPE*>(CoTaskMemAlloc(sizeof(AM_MEDIA_TYPE)));
            if (!mt) return E_OUTOFMEMORY;
            CopyMtVhs(mt, &types_[index_++]);
            pp[f++] = mt;
        }
        if (pf) *pf = f;
        return (f == c) ? S_OK : S_FALSE;
    }
    STDMETHODIMP Skip(ULONG c) override { index_ += c; return (index_ <= types_.size()) ? S_OK : S_FALSE; }
    STDMETHODIMP Reset() override { index_ = 0; return S_OK; }
    STDMETHODIMP Clone(IEnumMediaTypes** pp) override {
        if (!pp) return E_POINTER;
        std::vector<AM_MEDIA_TYPE> copy(types_.size());
        for (size_t i = 0; i < types_.size(); ++i) CopyMtVhs(&copy[i], &types_[i]);
        *pp = new VhsEnumMediaTypes(std::move(copy), index_);
        return S_OK;
    }
private:
    LONG ref_ = 1;
    std::vector<AM_MEDIA_TYPE> types_;
    size_t index_ = 0;
};

class VhsSinglePinEnum : public IEnumPins {
public:
    explicit VhsSinglePinEnum(IPin* pin, bool done = false) : pin_(pin), done_(done) { if (pin_) pin_->AddRef(); }
    ~VhsSinglePinEnum() { if (pin_) pin_->Release(); }
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IEnumPins) { *ppv = static_cast<IEnumPins*>(this); AddRef(); return S_OK; }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ref_); }
    STDMETHODIMP_(ULONG) Release() override { ULONG r = InterlockedDecrement(&ref_); if (r == 0) delete this; return r; }
    STDMETHODIMP Next(ULONG c, IPin** pp, ULONG* pf) override {
        if (!pp) return E_POINTER;
        ULONG f = 0;
        if (c > 0 && !done_ && pin_) { pp[0] = pin_; pin_->AddRef(); done_ = true; f = 1; }
        if (pf) *pf = f;
        return (f == c) ? S_OK : S_FALSE;
    }
    STDMETHODIMP Skip(ULONG c) override { if (c > 0) done_ = true; return S_OK; }
    STDMETHODIMP Reset() override { done_ = false; return S_OK; }
    STDMETHODIMP Clone(IEnumPins** pp) override { if (!pp) return E_POINTER; *pp = new VhsSinglePinEnum(pin_, done_); return S_OK; }
private:
    LONG ref_ = 1;
    IPin* pin_ = nullptr;
    bool done_ = false;
};

class AnalogVideoSinkFilter : public IBaseFilter, public IPin, public IMemInputPin {
public:
    using FrameCb = std::function<void(std::vector<uint8_t>&& bgra, int w, int h, const std::wstring& pixFmt)>;

    AnalogVideoSinkFilter(FrameCb cb, const std::atomic<bool>* fullRangeFlag)
        : cb_(std::move(cb)), fullRangeFlag_(fullRangeFlag) {
        ZeroMemory(&mt_, sizeof(mt_));
    }
    ~AnalogVideoSinkFilter() {
        FreeMtVhs(mt_);
        if (connectedPin_) connectedPin_->Release();
        if (allocator_) allocator_->Release();
        if (clock_) clock_->Release();
    }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IBaseFilter || riid == IID_IMediaFilter || riid == IID_IPersist)
            *ppv = static_cast<IBaseFilter*>(this);
        else if (riid == IID_IPin) *ppv = static_cast<IPin*>(this);
        else if (riid == IID_IMemInputPin) *ppv = static_cast<IMemInputPin*>(this);
        else { *ppv = nullptr; return E_NOINTERFACE; }
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ref_); }
    STDMETHODIMP_(ULONG) Release() override { ULONG r = InterlockedDecrement(&ref_); if (r == 0) delete this; return r; }

    STDMETHODIMP GetClassID(CLSID* p) override { if (!p) return E_POINTER; *p = GUID_NULL; return S_OK; }
    STDMETHODIMP Stop() override { state_ = State_Stopped; return S_OK; }
    STDMETHODIMP Pause() override { state_ = State_Paused; return S_OK; }
    STDMETHODIMP Run(REFERENCE_TIME) override { state_ = State_Running; return S_OK; }
    STDMETHODIMP GetState(DWORD, FILTER_STATE* s) override { if (!s) return E_POINTER; *s = state_; return S_OK; }
    STDMETHODIMP SetSyncSource(IReferenceClock* c) override { if (clock_) clock_->Release(); clock_ = c; if (clock_) clock_->AddRef(); return S_OK; }
    STDMETHODIMP GetSyncSource(IReferenceClock** c) override { if (!c) return E_POINTER; *c = clock_; if (clock_) clock_->AddRef(); return S_OK; }

    STDMETHODIMP EnumPins(IEnumPins** pp) override { if (!pp) return E_POINTER; *pp = new VhsSinglePinEnum(static_cast<IPin*>(this)); return S_OK; }
    STDMETHODIMP FindPin(LPCWSTR, IPin** pp) override { if (!pp) return E_POINTER; *pp = static_cast<IPin*>(this); AddRef(); return S_OK; }
    STDMETHODIMP QueryFilterInfo(FILTER_INFO* pInfo) override {
        if (!pInfo) return E_POINTER;
        wcscpy_s(pInfo->achName, L"VhsAnalogSink");
        pInfo->pGraph = graph_;
        if (graph_) graph_->AddRef();
        return S_OK;
    }
    STDMETHODIMP JoinFilterGraph(IFilterGraph* g, LPCWSTR) override { graph_ = g; return S_OK; }
    STDMETHODIMP QueryVendorInfo(LPWSTR* p) override { if (p) *p = nullptr; return E_NOTIMPL; }

    STDMETHODIMP Connect(IPin*, const AM_MEDIA_TYPE*) override { return E_UNEXPECTED; }
    STDMETHODIMP ReceiveConnection(IPin* pConn, const AM_MEDIA_TYPE* pmt) override {
        if (!pConn || !pmt) return E_POINTER;
        if (QueryAccept(pmt) != S_OK) return VFW_E_TYPE_NOT_ACCEPTED;
        if (connectedPin_) connectedPin_->Release();
        connectedPin_ = pConn;
        connectedPin_->AddRef();
        FreeMtVhs(mt_);
        CopyMtVhs(&mt_, pmt);
        ExtractVideoDims();
        return S_OK;
    }
    STDMETHODIMP Disconnect() override {
        if (connectedPin_) { connectedPin_->Release(); connectedPin_ = nullptr; }
        FreeMtVhs(mt_);
        return S_OK;
    }
    STDMETHODIMP ConnectedTo(IPin** p) override { if (!p) return E_POINTER; *p = connectedPin_; if (connectedPin_) { connectedPin_->AddRef(); return S_OK; } return VFW_E_NOT_CONNECTED; }
    STDMETHODIMP ConnectionMediaType(AM_MEDIA_TYPE* pmt) override { if (!pmt) return E_POINTER; if (!connectedPin_) return VFW_E_NOT_CONNECTED; CopyMtVhs(pmt, &mt_); return S_OK; }
    STDMETHODIMP QueryPinInfo(PIN_INFO* p) override {
        if (!p) return E_POINTER;
        p->pFilter = static_cast<IBaseFilter*>(this);
        AddRef();
        p->dir = PINDIR_INPUT;
        wcscpy_s(p->achName, L"In");
        return S_OK;
    }
    STDMETHODIMP QueryDirection(PIN_DIRECTION* d) override { if (!d) return E_POINTER; *d = PINDIR_INPUT; return S_OK; }
    STDMETHODIMP QueryId(LPWSTR* Id) override { if (!Id) return E_POINTER; *Id = static_cast<LPWSTR>(CoTaskMemAlloc(sizeof(L"In"))); wcscpy_s(*Id, 3, L"In"); return S_OK; }
    STDMETHODIMP QueryAccept(const AM_MEDIA_TYPE* pmt) override {
        if (!pmt || pmt->majortype != MEDIATYPE_Video) return S_FALSE;
        if (pmt->formattype != FORMAT_VideoInfo && pmt->formattype != FORMAT_VideoInfo2) return S_FALSE;
        if (pmt->subtype == MEDIASUBTYPE_YUY2 || pmt->subtype == MEDIASUBTYPE_UYVY ||
            pmt->subtype == kVhsSubtypeNv12 || pmt->subtype == MEDIASUBTYPE_RGB24 ||
            pmt->subtype == MEDIASUBTYPE_RGB32) {
            return S_OK;
        }
        return S_FALSE;
    }
    STDMETHODIMP EnumMediaTypes(IEnumMediaTypes** pp) override {
        if (!pp) return E_POINTER;
        std::vector<AM_MEDIA_TYPE> v;
        const GUID subs[5] = { MEDIASUBTYPE_YUY2, MEDIASUBTYPE_UYVY, kVhsSubtypeNv12, MEDIASUBTYPE_RGB32, MEDIASUBTYPE_RGB24 };
        for (const auto& s : subs) {
            AM_MEDIA_TYPE mt{};
            mt.majortype = MEDIATYPE_Video;
            mt.subtype = s;
            v.push_back(mt);
        }
        *pp = new VhsEnumMediaTypes(std::move(v));
        return S_OK;
    }
    STDMETHODIMP QueryInternalConnections(IPin**, ULONG*) override { return E_NOTIMPL; }
    STDMETHODIMP EndOfStream() override { return S_OK; }
    STDMETHODIMP BeginFlush() override { return S_OK; }
    STDMETHODIMP EndFlush() override { return S_OK; }
    STDMETHODIMP NewSegment(REFERENCE_TIME, REFERENCE_TIME, double) override { return S_OK; }

    STDMETHODIMP GetAllocator(IMemAllocator** pp) override { if (!pp) return E_POINTER; *pp = allocator_; if (allocator_) { allocator_->AddRef(); return S_OK; } return VFW_E_NO_ALLOCATOR; }
    STDMETHODIMP NotifyAllocator(IMemAllocator* p, BOOL) override { if (allocator_) allocator_->Release(); allocator_ = p; if (allocator_) allocator_->AddRef(); return S_OK; }
    STDMETHODIMP GetAllocatorRequirements(ALLOCATOR_PROPERTIES*) override { return E_NOTIMPL; }
    STDMETHODIMP Receive(IMediaSample* pSample) override {
        if (!pSample || !cb_) return S_OK;
        BYTE* ptr = nullptr;
        if (FAILED(pSample->GetPointer(&ptr)) || !ptr) return S_OK;
        long len = pSample->GetActualDataLength();
        if (len <= 0 || width_ <= 0 || height_ <= 0) return S_OK;

        std::vector<uint8_t> bgra;
        std::wstring pixName;
        bool fullRange = fullRangeFlag_ ? fullRangeFlag_->load() : true;
        if (ConvertFrameToBgraTopDown(ptr, static_cast<size_t>(len), mt_.subtype, width_, height_, bottomUpRgb_, fullRange, bgra, pixName)) {
            cb_(std::move(bgra), width_, height_, pixName);
        }
        return S_OK;
    }
    STDMETHODIMP ReceiveMultiple(IMediaSample** pp, long n, long* proc) override {
        long c = 0;
        for (long i = 0; i < n; ++i) if (SUCCEEDED(Receive(pp[i]))) c++;
        if (proc) *proc = c;
        return S_OK;
    }
    STDMETHODIMP ReceiveCanBlock() override { return S_FALSE; }

private:
    void ExtractVideoDims() {
        width_ = 720;
        height_ = 480;
        bottomUpRgb_ = true;
        if (mt_.formattype == FORMAT_VideoInfo && mt_.cbFormat >= sizeof(VIDEOINFOHEADER) && mt_.pbFormat) {
            auto* vih = reinterpret_cast<VIDEOINFOHEADER*>(mt_.pbFormat);
            width_ = vih->bmiHeader.biWidth;
            bottomUpRgb_ = (vih->bmiHeader.biHeight > 0);
            height_ = std::abs(vih->bmiHeader.biHeight);
        } else if (mt_.formattype == FORMAT_VideoInfo2 && mt_.cbFormat >= sizeof(VIDEOINFOHEADER2) && mt_.pbFormat) {
            auto* vih2 = reinterpret_cast<VIDEOINFOHEADER2*>(mt_.pbFormat);
            width_ = vih2->bmiHeader.biWidth;
            bottomUpRgb_ = (vih2->bmiHeader.biHeight > 0);
            height_ = std::abs(vih2->bmiHeader.biHeight);
        }
    }

    LONG ref_ = 1;
    FILTER_STATE state_ = State_Stopped;
    IFilterGraph* graph_ = nullptr;
    IReferenceClock* clock_ = nullptr;
    IPin* connectedPin_ = nullptr;
    IMemAllocator* allocator_ = nullptr;
    AM_MEDIA_TYPE mt_{};
    int width_ = 720;
    int height_ = 480;
    bool bottomUpRgb_ = true;
    FrameCb cb_;
    const std::atomic<bool>* fullRangeFlag_ = nullptr;
};

IPin* FindVhsPin(IBaseFilter* filter, PIN_DIRECTION dir) {
    if (!filter) return nullptr;
    IEnumPins* ep = nullptr;
    if (FAILED(filter->EnumPins(&ep)) || !ep) return nullptr;
    IPin* pin = nullptr;
    while (ep->Next(1, &pin, nullptr) == S_OK) {
        PIN_DIRECTION pd;
        if (SUCCEEDED(pin->QueryDirection(&pd)) && pd == dir) {
            ep->Release();
            return pin;
        }
        pin->Release();
    }
    ep->Release();
    return nullptr;
}

void ConfigureVhsStreamFormat(IPin* outPin, int desiredStandard) {
    if (!outPin) return;
    IAMStreamConfig* sc = nullptr;
    if (FAILED(outPin->QueryInterface(IID_IAMStreamConfig, reinterpret_cast<void**>(&sc))) || !sc) return;

    int count = 0, size = 0;
    if (SUCCEEDED(sc->GetNumberOfCapabilities(&count, &size)) && count > 0 && size > 0) {
        int targetW = 720;
        int targetH = (desiredStandard == 2) ? 576 : 480;
        int bestScore = -1;
        AM_MEDIA_TYPE* bestMt = nullptr;
        std::vector<uint8_t> scc(static_cast<size_t>(size));

        for (int i = 0; i < count; ++i) {
            AM_MEDIA_TYPE* mt = nullptr;
            if (SUCCEEDED(sc->GetStreamCaps(i, &mt, scc.data())) && mt) {
                int w = 0, h = 0;
                if (mt->formattype == FORMAT_VideoInfo && mt->cbFormat >= sizeof(VIDEOINFOHEADER) && mt->pbFormat) {
                    auto* vih = reinterpret_cast<VIDEOINFOHEADER*>(mt->pbFormat);
                    w = vih->bmiHeader.biWidth;
                    h = std::abs(vih->bmiHeader.biHeight);
                } else if (mt->formattype == FORMAT_VideoInfo2 && mt->cbFormat >= sizeof(VIDEOINFOHEADER2) && mt->pbFormat) {
                    auto* vih2 = reinterpret_cast<VIDEOINFOHEADER2*>(mt->pbFormat);
                    w = vih2->bmiHeader.biWidth;
                    h = std::abs(vih2->bmiHeader.biHeight);
                }

                int score = 0;
                if (w == targetW && h == targetH) score += 100;
                else if (w == 720 && (h == 480 || h == 576)) score += 80;
                else if (w == 640 && h == 480) score += 60;
                else if (w >= 640) score += 30;

                if (mt->subtype == MEDIASUBTYPE_YUY2) score += 40;
                else if (mt->subtype == MEDIASUBTYPE_UYVY) score += 35;
                else if (mt->subtype == kVhsSubtypeNv12) score += 30;
                else if (mt->subtype == MEDIASUBTYPE_RGB32 || mt->subtype == MEDIASUBTYPE_RGB24) score += 25;
                else if (mt->subtype == MEDIASUBTYPE_MJPG) score += 15;

                if (score > bestScore) {
                    if (bestMt) { FreeMtVhs(*bestMt); CoTaskMemFree(bestMt); }
                    bestMt = mt;
                    bestScore = score;
                } else {
                    FreeMtVhs(*mt);
                    CoTaskMemFree(mt);
                }
            }
        }
        if (bestMt) {
            sc->SetFormat(bestMt);
            FreeMtVhs(*bestMt);
            CoTaskMemFree(bestMt);
        }
    }
    sc->Release();
}

void ApplyCrossbarAndTvStandard(IBaseFilter* srcFilter, IGraphBuilder* graph, int desiredStd, int desiredInput) {
    if (!srcFilter) return;

    // 1. Optional TV Standard (NTSC / PAL) via IAMAnalogVideoDecoder
    IAMAnalogVideoDecoder* dec = nullptr;
    if (SUCCEEDED(srcFilter->QueryInterface(IID_IAMAnalogVideoDecoder, reinterpret_cast<void**>(&dec))) && dec) {
        if (desiredStd == 1) dec->put_TVFormat(AnalogVideo_NTSC_M);
        else if (desiredStd == 2) dec->put_TVFormat(AnalogVideo_PAL_B);
        dec->Release();
    }

    // 2. Optional Composite RCA vs S-Video routing via IAMCrossbar (on filter or upstream via ICaptureGraphBuilder2)
    auto routeXbar = [&](IAMCrossbar* xb) {
        if (!xb) return;
        long outPins = 0, inPins = 0;
        if (FAILED(xb->get_PinCounts(&outPins, &inPins))) return;
        long videoOutIdx = -1;
        for (long o = 0; o < outPins; ++o) {
            long rel = 0, phys = 0;
            if (SUCCEEDED(xb->get_CrossbarPinInfo(FALSE, o, &rel, &phys)) && phys == PhysConn_Video_VideoDecoder) {
                videoOutIdx = o;
                break;
            }
        }
        if (videoOutIdx < 0) return;

        long targetPhys = (desiredInput == 1) ? PhysConn_Video_SVideo : PhysConn_Video_Composite;
        for (long i = 0; i < inPins; ++i) {
            long rel = 0, phys = 0;
            if (SUCCEEDED(xb->get_CrossbarPinInfo(TRUE, i, &rel, &phys)) && phys == targetPhys) {
                if (xb->CanRoute(videoOutIdx, i) == S_OK) {
                    xb->Route(videoOutIdx, i);
                }
                break;
            }
        }
    };

    IAMCrossbar* xbDirect = nullptr;
    if (SUCCEEDED(srcFilter->QueryInterface(IID_IAMCrossbar, reinterpret_cast<void**>(&xbDirect))) && xbDirect) {
        routeXbar(xbDirect);
        xbDirect->Release();
    } else if (graph) {
        ICaptureGraphBuilder2* cgb = nullptr;
        if (SUCCEEDED(CoCreateInstance(CLSID_CaptureGraphBuilder2, nullptr, CLSCTX_INPROC_SERVER,
                                       IID_ICaptureGraphBuilder2, reinterpret_cast<void**>(&cgb))) && cgb) {
            cgb->SetFiltergraph(graph);
            IAMCrossbar* xbUp = nullptr;
            if (SUCCEEDED(cgb->FindInterface(&LOOK_UPSTREAM_ONLY, nullptr, srcFilter,
                                             IID_IAMCrossbar, reinterpret_cast<void**>(&xbUp))) && xbUp) {
                routeXbar(xbUp);
                xbUp->Release();
            }
            cgb->Release();
        }
    }
}

} // namespace

VhsCaptureController::VhsCaptureController(CaptureConfig& sharedConfig)
    : config_(sharedConfig)
{
    fullRangeYuv_.store(config_.vhsColorRange == 0);
    RefreshDevices();
}

VhsCaptureController::~VhsCaptureController() {
    StopRecording();
    StopMonitor();
    if (monitorWatcherThread_.joinable()) monitorWatcherThread_.join();
}

void VhsCaptureController::PushLog(const std::wstring& msg, LogEntry::Level level) {
    std::lock_guard<std::mutex> lk(stateMutex_);
    logs_.push_back({ CurrentVhsClock(), msg, level });
    while (logs_.size() > 120) logs_.pop_front();
}

void VhsCaptureController::RefreshDevices() {
    std::vector<VhsVideoDevice> vDevs;
    std::vector<VhsAudioDevice> aDevs;

    // 1. Enumerate DirectShow Video Input Devices (RGB/RCA-to-USB dongles, webcams, etc.)
    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ICreateDevEnum* devEnum = nullptr;
    IEnumMoniker* enumMoniker = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_SystemDeviceEnum, nullptr, CLSCTX_INPROC_SERVER,
                                   IID_ICreateDevEnum, reinterpret_cast<void**>(&devEnum))) && devEnum)
    {
        if (SUCCEEDED(devEnum->CreateClassEnumerator(CLSID_VideoInputDeviceCategory, &enumMoniker, 0)) && enumMoniker) {
            IMoniker* moniker = nullptr;
            while (enumMoniker->Next(1, &moniker, nullptr) == S_OK) {
                IPropertyBag* pb = nullptr;
                if (SUCCEEDED(moniker->BindToStorage(nullptr, nullptr, IID_IPropertyBag, reinterpret_cast<void**>(&pb))) && pb) {
                    VARIANT vn, vp;
                    VariantInit(&vn); VariantInit(&vp);
                    std::wstring fname, devPath;
                    if (SUCCEEDED(pb->Read(L"FriendlyName", &vn, nullptr)) && vn.vt == VT_BSTR) fname = vn.bstrVal;
                    if (SUCCEEDED(pb->Read(L"DevicePath", &vp, nullptr)) && vp.vt == VT_BSTR) devPath = vp.bstrVal;
                    VariantClear(&vn); VariantClear(&vp);

                    LPOLESTR disp = nullptr;
                    moniker->GetDisplayName(nullptr, nullptr, &disp);
                    std::wstring id = disp ? disp : fname;
                    if (disp) CoTaskMemFree(disp);

                    if (!fname.empty() && !IsLikelyDvFirewireOnly(fname, devPath)) {
                        VhsVideoDevice d;
                        d.id = id;
                        d.name = fname;
                        d.subtitle = IsLikelyUsbCaptureName(fname)
                            ? L"USB Analog Video Capture (RCA / S-Video)"
                            : L"Windows DirectShow Video Input";
                        d.isSimulator = false;
                        vDevs.push_back(std::move(d));
                    }
                    pb->Release();
                }
                moniker->Release();
            }
            enumMoniker->Release();
        }
        devEnum->Release();
    }
    if (SUCCEEDED(hrCo)) CoUninitialize();

    VhsVideoDevice simVid;
    simVid.id = L"SIMULATOR://VIRTUAL_VCR";
    simVid.name = L"Virtual VCR / VHS Deck (Built-in Simulator)";
    simVid.subtitle = L"Simulated RGB/RCA-to-USB Capture  •  Head-Switching Noise + Audio";
    simVid.isSimulator = true;
    vDevs.push_back(simVid);

    // 2. Enumerate WinMM Audio Input Devices
    UINT numWaveIn = waveInGetNumDevs();
    for (UINT i = 0; i < numWaveIn; ++i) {
        WAVEINCAPSW caps{};
        if (waveInGetDevCapsW(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR) {
            VhsAudioDevice ad;
            ad.waveInId = static_cast<int>(i);
            ad.name = caps.szPname;
            ad.isSimulator = false;
            aDevs.push_back(std::move(ad));
        }
    }

    VhsAudioDevice simAud;
    simAud.waveInId = -2;
    simAud.name = L"Virtual VCR Stereo Audio (Simulator)";
    simAud.isSimulator = true;
    aDevs.push_back(simAud);

    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        videoDevices_ = std::move(vDevs);
        audioDevices_ = std::move(aDevs);

        // Preserve selection if still present, otherwise pick first real USB capture device (or simulator)
        bool vidFound = false;
        for (const auto& d : videoDevices_) {
            if (d.id == activeVideo_.id) { activeVideo_ = d; vidFound = true; break; }
        }
        if (!vidFound && !videoDevices_.empty()) {
            activeVideo_ = videoDevices_.front();
            for (const auto& d : videoDevices_) {
                if (!d.isSimulator && IsLikelyUsbCaptureName(d.name)) { activeVideo_ = d; break; }
            }
        }

        bool audFound = false;
        for (const auto& a : audioDevices_) {
            if (a.waveInId == activeAudio_.waveInId && !activeAudio_.name.empty()) { activeAudio_ = a; audFound = true; break; }
        }
        if (!audFound && !audioDevices_.empty()) {
            if (activeVideo_.isSimulator) {
                activeAudio_ = audioDevices_.back();
            } else {
                activeAudio_ = audioDevices_.front();
                for (const auto& a : audioDevices_) {
                    if (!a.isSimulator && IsLikelyUsbCaptureName(a.name)) { activeAudio_ = a; break; }
                }
            }
        }
    }
}

std::vector<VhsVideoDevice> VhsCaptureController::VideoDevices() const {
    std::lock_guard<std::mutex> lk(stateMutex_);
    return videoDevices_;
}

std::vector<VhsAudioDevice> VhsCaptureController::AudioDevices() const {
    std::lock_guard<std::mutex> lk(stateMutex_);
    return audioDevices_;
}

VhsVideoDevice VhsCaptureController::ActiveVideoDevice() const {
    std::lock_guard<std::mutex> lk(stateMutex_);
    return activeVideo_;
}

VhsAudioDevice VhsCaptureController::ActiveAudioDevice() const {
    std::lock_guard<std::mutex> lk(stateMutex_);
    return activeAudio_;
}

bool VhsCaptureController::SelectVideoDevice(const std::wstring& deviceId) {
    bool wasMonitoring = isMonitoring_.load();
    StopRecording();
    StopMonitor();

    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        bool found = false;
        for (const auto& d : videoDevices_) {
            if (d.id == deviceId) { activeVideo_ = d; found = true; break; }
        }
        if (!found) return false;
        if (activeVideo_.isSimulator) {
            for (const auto& a : audioDevices_) if (a.isSimulator) activeAudio_ = a;
        } else if (activeAudio_.isSimulator) {
            for (const auto& a : audioDevices_) {
                if (!a.isSimulator) { activeAudio_ = a; break; }
            }
        }
    }

    PushLog(L"Selected VHS Video: " + ActiveVideoDevice().name, LogEntry::Level::Info);
    if (wasMonitoring) return StartMonitor();
    return true;
}

bool VhsCaptureController::SelectAudioDevice(int waveInId) {
    bool wasMonitoring = isMonitoring_.load();
    StopRecording();
    StopMonitor();

    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        bool found = false;
        for (const auto& a : audioDevices_) {
            if (a.waveInId == waveInId) { activeAudio_ = a; found = true; break; }
        }
        if (!found) return false;
    }

    PushLog(L"Selected VHS Audio: " + ActiveAudioDevice().name, LogEntry::Level::Info);
    if (wasMonitoring) return StartMonitor();
    return true;
}

void VhsCaptureController::ApplyLiveSettings() {
    fullRangeYuv_.store(config_.vhsColorRange == 0);
    ApplyHardwareProcAmp();
    if (!config_.vhsMonitorAudio) {
        std::lock_guard<std::mutex> alk(audioMutex_);
        if (hWaveOut_) {
            HWAVEOUT hwo = reinterpret_cast<HWAVEOUT>(hWaveOut_);
            waveOutReset(hwo);
        }
    }
}

void VhsCaptureController::ResetPictureAdjustments() {
    config_.vhsBrightness = 0;
    config_.vhsContrast = 0;
    config_.vhsSaturation = 0;
    config_.vhsHue = 0;
    ApplyLiveSettings();
}

void VhsCaptureController::ApplyHardwareProcAmpLocked() {
    if (!dsSource_) {
        hwBrightSupported_.store(false);
        hwContrSupported_.store(false);
        hwSatSupported_.store(false);
        hwHueSupported_.store(false);
        std::lock_guard<std::mutex> slk(stateMutex_);
        stats_.hwProcAmpAvailable = false;
        procAmpSnapshot_ = VhsProcAmpSnapshot{};
        return;
    }

    IAMVideoProcAmp* proc = nullptr;
    if (FAILED(dsSource_->QueryInterface(IID_IAMVideoProcAmp, reinterpret_cast<void**>(&proc))) || !proc) {
        hwBrightSupported_.store(false);
        hwContrSupported_.store(false);
        hwSatSupported_.store(false);
        hwHueSupported_.store(false);
        std::lock_guard<std::mutex> slk(stateMutex_);
        stats_.hwProcAmpAvailable = false;
        procAmpSnapshot_ = VhsProcAmpSnapshot{};
        return;
    }

    auto applyProp = [proc](long prop, int pct, std::atomic<bool>& flag, VhsProcAmpInfo& info) {
        info = VhsProcAmpInfo{};
        long minV = 0, maxV = 0, stepV = 1, defV = 0, caps = 0;
        if (FAILED(proc->GetRange(prop, &minV, &maxV, &stepV, &defV, &caps)) || maxV <= minV) {
            flag.store(false);
            return;
        }
        long target = defV;
        if (pct < 0) {
            target = defV + static_cast<long>((static_cast<double>(pct) / 50.0) * static_cast<double>(defV - minV));
        } else if (pct > 0) {
            target = defV + static_cast<long>((static_cast<double>(pct) / 50.0) * static_cast<double>(maxV - defV));
        }
        target = std::clamp(target, minV, maxV);
        if (stepV > 1) {
            target = minV + ((target - minV) / stepV) * stepV;
        }

        HRESULT hr = proc->Set(prop, target, VideoProcAmp_Flags_Manual);
        if (FAILED(hr) && pct == 0 && (caps & VideoProcAmp_Flags_Auto)) {
            hr = proc->Set(prop, defV, VideoProcAmp_Flags_Auto);
        }
        bool ok = SUCCEEDED(hr);
        flag.store(ok);
        if (ok) {
            info.supported = true;
            info.minVal = minV;
            info.maxVal = maxV;
            info.stepVal = stepV;
            info.defaultVal = defV;
            long curVal = target, curFlags = 0;
            if (SUCCEEDED(proc->Get(prop, &curVal, &curFlags))) {
                info.currentVal = curVal;
            } else {
                info.currentVal = target;
            }
        }
    };

    VhsProcAmpSnapshot snap{};
    applyProp(VideoProcAmp_Brightness, config_.vhsBrightness, hwBrightSupported_, snap.brightness);
    applyProp(VideoProcAmp_Contrast,   config_.vhsContrast,   hwContrSupported_,  snap.contrast);
    applyProp(VideoProcAmp_Saturation, config_.vhsSaturation, hwSatSupported_,    snap.saturation);
    applyProp(VideoProcAmp_Hue,        config_.vhsHue,        hwHueSupported_,    snap.hue);
    proc->Release();

    bool anyHw = hwBrightSupported_.load() || hwContrSupported_.load() ||
                 hwSatSupported_.load() || hwHueSupported_.load();
    std::lock_guard<std::mutex> slk(stateMutex_);
    stats_.hwProcAmpAvailable = anyHw;
    procAmpSnapshot_ = snap;
}

void VhsCaptureController::ApplyHardwareProcAmp() {
    std::lock_guard<std::mutex> lk(dsMutex_);
    ApplyHardwareProcAmpLocked();
}

void VhsCaptureController::RestartMonitorIfActive() {
    if (isMonitoring_.load() && !isRecording_.load()) {
        StopMonitor();
        StartMonitor();
    }
}

bool VhsCaptureController::StartMonitor() {
    if (isMonitoring_.load()) return true;
    fullRangeYuv_.store(config_.vhsColorRange == 0);

    VhsVideoDevice vd = ActiveVideoDevice();
    VhsAudioDevice ad = ActiveAudioDevice();

    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        stats_.lastError.clear();
        stats_.statusMessage = L"Starting analog preview...";
        stats_.freeDiskSpaceGB = GetFreeDiskSpaceGB(config_.outputFolder);
    }

    if (vd.isSimulator) {
        StartSimulator();
        isMonitoring_.store(true);
        {
            std::lock_guard<std::mutex> lk(stateMutex_);
            stats_.isMonitoring = true;
            stats_.signalLocked = true;
            stats_.statusMessage = L"Virtual VCR preview active";
        }
        PushLog(L"Started Virtual VCR live preview.", LogEntry::Level::Success);
        return true;
    }

    if (!StartHardwareVideo()) {
        return false;
    }
    if (!ad.isSimulator && ad.waveInId >= 0) {
        if (!StartHardwareAudio()) {
            PushLog(L"Audio capture device unavailable — video preview only.", LogEntry::Level::Warn);
        }
    }

    isMonitoring_.store(true);
    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        stats_.isMonitoring = true;
        stats_.statusMessage = L"Live USB analog preview active";
    }
    PushLog(L"Connected USB capture: " + vd.name, LogEntry::Level::Success);
    return true;
}

void VhsCaptureController::StopMonitor() {
    if (isRecording_.load()) StopRecording();
    StopSimulator();
    StopHardwareAudio();
    StopHardwareVideo();
    isMonitoring_.store(false);
    std::lock_guard<std::mutex> lk(stateMutex_);
    stats_.isMonitoring = false;
    stats_.signalLocked = false;
    stats_.peakDb[0] = -60.0f;
    stats_.peakDb[1] = -60.0f;
}

bool VhsCaptureController::StartHardwareVideo() {
    std::lock_guard<std::mutex> lk(dsMutex_);
    StopHardwareVideo();

    VhsVideoDevice vd = ActiveVideoDevice();
    IBindCtx* bindCtx = nullptr;
    IMoniker* moniker = nullptr;
    ULONG eaten = 0;
    if (FAILED(CreateBindCtx(0, &bindCtx)) || !bindCtx) return false;
    HRESULT hr = MkParseDisplayName(bindCtx, vd.id.c_str(), &eaten, &moniker);
    bindCtx->Release();
    if (FAILED(hr) || !moniker) {
        std::wstring err = L"USB video device is no longer connected.";
        {
            std::lock_guard<std::mutex> slk(stateMutex_);
            stats_.lastError = err;
        }
        PushLog(err, LogEntry::Level::Error);
        return false;
    }

    hr = moniker->BindToObject(nullptr, nullptr, IID_IBaseFilter, reinterpret_cast<void**>(&dsSource_));
    moniker->Release();
    if (FAILED(hr) || !dsSource_) {
        std::wstring err = L"Could not open USB video capture filter (may be in use).";
        {
            std::lock_guard<std::mutex> slk(stateMutex_);
            stats_.lastError = err;
        }
        PushLog(err, LogEntry::Level::Error);
        return false;
    }

    if (FAILED(CoCreateInstance(CLSID_FilterGraph, nullptr, CLSCTX_INPROC_SERVER,
                                IID_IGraphBuilder, reinterpret_cast<void**>(&dsGraph_))) || !dsGraph_) {
        dsSource_->Release(); dsSource_ = nullptr;
        return false;
    }

    dsGraph_->QueryInterface(IID_IMediaControl, reinterpret_cast<void**>(&dsControl_));
    dsGraph_->AddFilter(dsSource_, L"USB Analog Source");

    ApplyCrossbarAndTvStandard(dsSource_, dsGraph_, config_.vhsVideoStandard, config_.vhsInputType);

    auto* sink = new AnalogVideoSinkFilter([this](std::vector<uint8_t>&& bgra, int w, int h, const std::wstring& pixFmt) {
        this->HandleIncomingVideoBgra(std::move(bgra), w, h, pixFmt);
    }, &fullRangeYuv_);
    dsSink_ = sink;
    dsGraph_->AddFilter(dsSink_, L"VHS Sink");

    IPin* srcOut = FindVhsPin(dsSource_, PINDIR_OUTPUT);
    IPin* sinkIn = FindVhsPin(dsSink_, PINDIR_INPUT);
    if (!srcOut || !sinkIn) {
        if (srcOut) srcOut->Release();
        if (sinkIn) sinkIn->Release();
        StopHardwareVideo();
        return false;
    }

    ConfigureVhsStreamFormat(srcOut, config_.vhsVideoStandard);

    // 1. Try direct connect (YUY2 / UYVY / NV12 / RGB24 / RGB32)
    hr = dsGraph_->ConnectDirect(srcOut, sinkIn, nullptr);
    if (FAILED(hr)) {
        // 2. Fallback: insert MJPEG Decompressor (many USB RCA/HDMI capture dongles output MJPG at 720x480)
        IBaseFilter* mjpgDec = nullptr;
        if (SUCCEEDED(CoCreateInstance(CLSID_MjpegDec, nullptr, CLSCTX_INPROC_SERVER,
                                       IID_IBaseFilter, reinterpret_cast<void**>(&mjpgDec))) && mjpgDec) {
            dsGraph_->AddFilter(mjpgDec, L"MJPEG Decoder");
            IPin* decIn = FindVhsPin(mjpgDec, PINDIR_INPUT);
            IPin* decOut = FindVhsPin(mjpgDec, PINDIR_OUTPUT);
            if (decIn && decOut && SUCCEEDED(dsGraph_->ConnectDirect(srcOut, decIn, nullptr))) {
                hr = dsGraph_->Connect(decOut, sinkIn);
            }
            if (decIn) decIn->Release();
            if (decOut) decOut->Release();
            mjpgDec->Release();
        }
    }
    if (FAILED(hr)) {
        hr = dsGraph_->Connect(srcOut, sinkIn);
    }

    srcOut->Release();
    sinkIn->Release();

    if (FAILED(hr)) {
        std::wstring err = L"Could not connect USB video graph (unsupported pixel format).";
        {
            std::lock_guard<std::mutex> slk(stateMutex_);
            stats_.lastError = err;
        }
        PushLog(err, LogEntry::Level::Error);
        StopHardwareVideo();
        return false;
    }

    if (!dsControl_ || FAILED(dsControl_->Run())) {
        std::wstring err = L"Failed to start USB video capture stream.";
        {
            std::lock_guard<std::mutex> slk(stateMutex_);
            stats_.lastError = err;
        }
        PushLog(err, LogEntry::Level::Error);
        StopHardwareVideo();
        return false;
    }

    ApplyHardwareProcAmpLocked();
    return true;
}

void VhsCaptureController::StopHardwareVideo() {
    hwBrightSupported_.store(false);
    hwContrSupported_.store(false);
    hwSatSupported_.store(false);
    hwHueSupported_.store(false);
    {
        std::lock_guard<std::mutex> slk(stateMutex_);
        stats_.hwProcAmpAvailable = false;
        procAmpSnapshot_ = VhsProcAmpSnapshot{};
    }
    if (dsControl_) { dsControl_->Stop(); dsControl_->Release(); dsControl_ = nullptr; }
    if (dsSink_) { dsSink_->Release(); dsSink_ = nullptr; }
    if (dsSource_) { dsSource_->Release(); dsSource_ = nullptr; }
    if (dsGraph_) { dsGraph_->Release(); dsGraph_ = nullptr; }
}

bool VhsCaptureController::StartHardwareAudio() {
    std::lock_guard<std::mutex> lk(audioMutex_);
    if (hWaveIn_) return true;

    VhsAudioDevice ad = ActiveAudioDevice();
    if (ad.waveInId < 0) return false;

    audioClosing_.store(false);

    WAVEFORMATEX wfx{};
    wfx.wFormatTag = WAVE_FORMAT_PCM;
    wfx.nChannels = 2;
    wfx.nSamplesPerSec = 48000;
    wfx.wBitsPerSample = 16;
    wfx.nBlockAlign = 4;
    wfx.nAvgBytesPerSec = 48000 * 4;

    HWAVEIN hwi = nullptr;
    MMRESULT mm = waveInOpen(&hwi, static_cast<UINT>(ad.waveInId), &wfx,
        reinterpret_cast<DWORD_PTR>(&VhsCaptureController::WaveInProc),
        reinterpret_cast<DWORD_PTR>(this), CALLBACK_FUNCTION);
    if (mm != MMSYSERR_NOERROR || !hwi) return false;

    HWAVEOUT hwo = nullptr;
    waveOutOpen(&hwo, WAVE_MAPPER, &wfx, 0, 0, CALLBACK_NULL);

    hWaveIn_ = hwi;
    hWaveOut_ = hwo;

    constexpr int kNumBufs = 6;
    constexpr size_t kBufBytes = 960 * 4; // 20ms of 48kHz stereo 16-bit PCM
    waveInBuffers_.assign(kNumBufs, std::vector<uint8_t>(kBufBytes, 0));
    waveInHeaders_.resize(kNumBufs);

    for (int i = 0; i < kNumBufs; ++i) {
        auto* hdr = new WAVEHDR{};
        hdr->lpData = reinterpret_cast<LPSTR>(waveInBuffers_[i].data());
        hdr->dwBufferLength = static_cast<DWORD>(kBufBytes);
        waveInPrepareHeader(hwi, hdr, sizeof(WAVEHDR));
        waveInAddBuffer(hwi, hdr, sizeof(WAVEHDR));
        waveInHeaders_[i] = hdr;
    }

    if (hwo) {
        constexpr int kNumOutBufs = 12;
        waveOutBuffers_.assign(kNumOutBufs, std::vector<uint8_t>(kBufBytes, 0));
        waveOutHeaders_.resize(kNumOutBufs);
        waveOutNextIdx_ = 0;
        for (int i = 0; i < kNumOutBufs; ++i) {
            auto* ohdr = new WAVEHDR{};
            ohdr->lpData = reinterpret_cast<LPSTR>(waveOutBuffers_[i].data());
            ohdr->dwBufferLength = static_cast<DWORD>(kBufBytes);
            waveOutPrepareHeader(hwo, ohdr, sizeof(WAVEHDR));
            ohdr->dwFlags |= WHDR_DONE;
            waveOutHeaders_[i] = ohdr;
        }
    }

    waveInStart(hwi);
    return true;
}

void VhsCaptureController::StopHardwareAudio() {
    audioClosing_.store(true);
    std::lock_guard<std::mutex> lk(audioMutex_);
    if (hWaveIn_) {
        HWAVEIN hwi = reinterpret_cast<HWAVEIN>(hWaveIn_);
        waveInStop(hwi);
        waveInReset(hwi);
        for (void* p : waveInHeaders_) {
            auto* hdr = reinterpret_cast<WAVEHDR*>(p);
            if (hdr) {
                waveInUnprepareHeader(hwi, hdr, sizeof(WAVEHDR));
                delete hdr;
            }
        }
        waveInHeaders_.clear();
        waveInBuffers_.clear();
        waveInClose(hwi);
        hWaveIn_ = nullptr;
    }
    if (hWaveOut_) {
        HWAVEOUT hwo = reinterpret_cast<HWAVEOUT>(hWaveOut_);
        waveOutReset(hwo);
        for (void* p : waveOutHeaders_) {
            auto* hdr = reinterpret_cast<WAVEHDR*>(p);
            if (hdr) {
                waveOutUnprepareHeader(hwo, hdr, sizeof(WAVEHDR));
                delete hdr;
            }
        }
        waveOutHeaders_.clear();
        waveOutBuffers_.clear();
        waveOutClose(hwo);
        hWaveOut_ = nullptr;
    }
}

void CALLBACK VhsCaptureController::WaveInProc(
    void* hwi, UINT uMsg, DWORD_PTR dwInstance, DWORD_PTR dwParam1, DWORD_PTR)
{
    if (uMsg != WIM_DATA) return;
    auto* self = reinterpret_cast<VhsCaptureController*>(dwInstance);
    auto* hdr = reinterpret_cast<WAVEHDR*>(dwParam1);
    if (!self || !hdr || self->audioClosing_.load()) return;

    if (hdr->dwBytesRecorded >= 4) {
        const int16_t* pcm = reinterpret_cast<const int16_t*>(hdr->lpData);
        size_t frames = hdr->dwBytesRecorded / 4;
        self->HandleIncomingAudioPcm(pcm, frames);

        // Live Speaker Monitoring (fixed pre-prepared ring buffer — zero per-packet heap allocs)
        if (self->config_.vhsMonitorAudio && self->hWaveOut_ && !self->waveOutHeaders_.empty()) {
            HWAVEOUT hwo = reinterpret_cast<HWAVEOUT>(self->hWaveOut_);
            size_t idx = self->waveOutNextIdx_ % self->waveOutHeaders_.size();
            auto* ohdr = reinterpret_cast<WAVEHDR*>(self->waveOutHeaders_[idx]);
            if (ohdr && (ohdr->dwFlags & WHDR_DONE)) {
                DWORD bytes = std::min<DWORD>(hdr->dwBytesRecorded, static_cast<DWORD>(self->waveOutBuffers_[idx].size()));
                std::memcpy(self->waveOutBuffers_[idx].data(), hdr->lpData, bytes);
                ohdr->dwBufferLength = bytes;
                ohdr->dwFlags &= ~WHDR_DONE;
                waveOutWrite(hwo, ohdr, sizeof(WAVEHDR));
                self->waveOutNextIdx_ = (idx + 1) % self->waveOutHeaders_.size();
            }
        }
    }

    if (!self->audioClosing_.load()) {
        waveInAddBuffer(reinterpret_cast<HWAVEIN>(hwi), hdr, sizeof(WAVEHDR));
    }
}

void VhsCaptureController::HandleIncomingAudioPcm(const int16_t* stereoSamples, size_t sampleFrames) {
    if (!stereoSamples || sampleFrames == 0) return;

    int peakL = 0, peakR = 0;
    for (size_t i = 0; i < sampleFrames; ++i) {
        int l = std::abs(static_cast<int>(stereoSamples[i * 2 + 0]));
        int r = std::abs(static_cast<int>(stereoSamples[i * 2 + 1]));
        if (l > peakL) peakL = l;
        if (r > peakR) peakR = r;
    }
    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        stats_.peakDb[0] = PcmPeakToDbfs(peakL);
        stats_.peakDb[1] = PcmPeakToDbfs(peakR);
    }

    if (isRecording_.load()) {
        auto now = std::chrono::steady_clock::now();
        int64_t ts100ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now - recordStartClock_).count() / 100;
        if (ts100ns < 0) ts100ns = 0;

        PendingSample ps;
        ps.isVideo = false;
        ps.timestamp100ns = ts100ns;
        ps.audioPcm.assign(stereoSamples, stereoSamples + sampleFrames * 2);

        std::lock_guard<std::mutex> qlk(queueMutex_);
        if (writeQueue_.size() < 240) {
            writeQueue_.push_back(std::move(ps));
            queueCv_.notify_one();
        }
    }
}

void VhsCaptureController::HandleIncomingVideoBgra(
    std::vector<uint8_t>&& bgraTopDown,
    int w,
    int h,
    const std::wstring& pixFmtName)
{
    if (bgraTopDown.empty() || w <= 0 || h <= 0) return;

    if (config_.vhsDeinterlace) {
        ApplyBlendDeinterlaceBgra(bgraTopDown.data(), w, h);
    }

    int swB = hwBrightSupported_.load() ? 0 : config_.vhsBrightness;
    int swC = hwContrSupported_.load() ? 0 : config_.vhsContrast;
    int swS = hwSatSupported_.load() ? 0 : config_.vhsSaturation;
    int swH = hwHueSupported_.load() ? 0 : config_.vhsHue;
    if (swB != 0 || swC != 0 || swS != 0 || swH != 0) {
        ApplySoftwareColorAdjustBgra(bgraTopDown.data(), w, h, swB, swC, swS, swH);
    }

    if (config_.vhsOverscanMask) {
        ApplyVhsOverscanMaskBgra(bgraTopDown.data(), w, h);
    }

    bool blue = DetectUniformBlueOrBlankFrame(bgraTopDown.data(), w, h);
    if (blue) consecutiveBlueFrames_++;
    else consecutiveBlueFrames_ = 0;

    double fps = (h >= 576 || config_.vhsVideoStandard == 2) ? 25.0 : 29.97;
    {
        std::lock_guard<std::mutex> slk(stateMutex_);
        stats_.signalLocked = !blue;
        stats_.blueScreenDetected = blue;
        stats_.width = w;
        stats_.height = h;
        stats_.fps = fps;
        stats_.pixelFormat = pixFmtName;
    }

    {
        std::lock_guard<std::mutex> plk(previewMutex_);
        latestPreview_.width = w;
        latestPreview_.height = h;
        latestPreview_.bgra = bgraTopDown; // copy so recording can move bgraTopDown if needed
        previewVersion_++;
    }

    if (isRecording_.load()) {
        auto now = std::chrono::steady_clock::now();
        int64_t ts100ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now - recordStartClock_).count() / 100;
        if (ts100ns <= lastVideoTimestamp100ns_) ts100ns = lastVideoTimestamp100ns_ + 333667LL;
        lastVideoTimestamp100ns_ = ts100ns;
        int64_t dur100ns = (h >= 576) ? 400000LL : 333667LL;

        PendingSample ps;
        ps.isVideo = true;
        ps.isBlueOrBlank = blue;
        ps.timestamp100ns = ts100ns;
        ps.duration100ns = dur100ns;
        ps.width = w;
        ps.height = h;
        ps.videoBgra = std::move(bgraTopDown);

        std::lock_guard<std::mutex> qlk(queueMutex_);
        if (writeQueue_.size() < 90) {
            writeQueue_.push_back(std::move(ps));
            queueCv_.notify_one();
        } else {
            std::lock_guard<std::mutex> slk(stateMutex_);
            stats_.droppedFrames++;
        }
    }
}

void VhsCaptureController::StartSimulator() {
    StopSimulator();
    hwBrightSupported_.store(false);
    hwContrSupported_.store(false);
    hwSatSupported_.store(false);
    hwHueSupported_.store(false);
    {
        std::lock_guard<std::mutex> slk(stateMutex_);
        stats_.hwProcAmpAvailable = false;
        procAmpSnapshot_ = VhsProcAmpSnapshot{};
    }
    simStop_.store(false);
    simThread_ = std::thread(&VhsCaptureController::SimulatorLoop, this);
}

void VhsCaptureController::StopSimulator() {
    simStop_.store(true);
    if (simThread_.joinable()) simThread_.join();
}

void VhsCaptureController::SimulatorLoop() {
    uint64_t frameNum = 0;
    const int samplesPerFrame = (config_.vhsVideoStandard == 2) ? 1920 : 1600;
    std::vector<int16_t> pcmBuf(static_cast<size_t>(samplesPerFrame) * 2);

    while (!simStop_.load()) {
        bool isPal = (config_.vhsVideoStandard == 2);
        int w = 720;
        int h = isPal ? 576 : 480;
        int fps = isPal ? 25 : 30;
        auto period = std::chrono::microseconds(isPal ? 40000 : 33367);

        std::vector<uint8_t> bgra(static_cast<size_t>(w) * h * 4, 255);
        double t = static_cast<double>(frameNum) / fps;
        // Cycle through 3 distinct visual scenes every 3.0s so live scene-change splitting is testable
        int sceneIdx = static_cast<int>(t / 3.0) % 3;

        for (int y = 0; y < h; ++y) {
            uint8_t* row = bgra.data() + static_cast<size_t>(y) * w * 4;
            bool headNoise = (y >= h - 10);
            for (int x = 0; x < w; ++x) {
                if (headNoise) {
                    uint8_t noise = static_cast<uint8_t>(((x * 73 + y * 139 + static_cast<int>(frameNum) * 29) & 0x7F) + 90);
                    row[x * 4 + 0] = noise;
                    row[x * 4 + 1] = noise;
                    row[x * 4 + 2] = noise;
                    row[x * 4 + 3] = 255;
                } else {
                    double u = static_cast<double>(x) / w;
                    double v = static_cast<double>(y) / h;
                    int wave = static_cast<int>(26.0 * std::sin(u * 8.0 + t * 2.2) * std::cos(v * 5.0 - t));
                    int scan = (y % 2 == 0) ? 6 : -6;
                    int r = 0, g = 0, b = 0;
                    if (sceneIdx == 0) {
                        // Scene 0: Warm sunset orange/red/gold
                        r = 205 + static_cast<int>(40.0 * (1.0 - v)) + wave + scan;
                        g = 110 + static_cast<int>(45.0 * u) + wave / 2 + scan;
                        b = 38 + static_cast<int>(25.0 * v) - wave / 2 + scan;
                    } else if (sceneIdx == 1) {
                        // Scene 1: Deep ocean navy/teal/cyan
                        r = 20 + static_cast<int>(20.0 * u) + wave / 2 + scan;
                        g = 85 + static_cast<int>(65.0 * (1.0 - v)) + wave + scan;
                        b = 195 + static_cast<int>(45.0 * v) - wave + scan;
                    } else {
                        // Scene 2: Bright sunny green/lime meadow
                        r = 145 + static_cast<int>(55.0 * (1.0 - u)) + wave / 2 + scan;
                        g = 215 + static_cast<int>(30.0 * v) + wave + scan;
                        b = 55 + static_cast<int>(30.0 * u) - wave / 2 + scan;
                    }
                    row[x * 4 + 0] = ClampU8Cap(b);
                    row[x * 4 + 1] = ClampU8Cap(g);
                    row[x * 4 + 2] = ClampU8Cap(r);
                    row[x * 4 + 3] = 255;
                }
            }
        }

        // Synthesize stereo 48 kHz audio (pitch shifts gently per scene)
        const double baseHz = (sceneIdx == 0) ? 330.0 : (sceneIdx == 1 ? 220.0 : 523.25);
        for (int i = 0; i < samplesPerFrame; ++i) {
            double st = t + static_cast<double>(i) / 48000.0;
            pcmBuf[i * 2 + 0] = static_cast<int16_t>(std::sin(2.0 * 3.14159265 * baseHz * st) * 9000.0);
            pcmBuf[i * 2 + 1] = static_cast<int16_t>(std::sin(2.0 * 3.14159265 * (baseHz * 1.25) * st) * 8500.0);
        }

        HandleIncomingAudioPcm(pcmBuf.data(), samplesPerFrame);
        HandleIncomingVideoBgra(std::move(bgra), w, h, L"SIM-YUY2");

        frameNum++;
        std::this_thread::sleep_for(period);
    }
}

std::wstring VhsCaptureController::BuildVhsOutputPath(int sceneIndex, bool isMultiScene) const {
    std::wstring ext = (config_.vhsOutputFormat == 0) ? L".mp4" : L".avi";
    std::wstring filename = sessionSafeBase_;
    if (sessionBaseManualDate_.valid) {
        std::string fd = sessionBaseManualDate_.ToFilenameDate();
        int sz = MultiByteToWideChar(CP_UTF8, 0, fd.c_str(), static_cast<int>(fd.size()), nullptr, 0);
        std::wstring dStr(sz > 0 ? sz : 0, L'\0');
        if (sz > 0) MultiByteToWideChar(CP_UTF8, 0, fd.c_str(), static_cast<int>(fd.size()), &dStr[0], sz);
        filename += L"_" + dStr;
    }
    if (isMultiScene) {
        wchar_t sBuf[24];
        swprintf_s(sBuf, L"_Scene%03d", sceneIndex);
        filename += sBuf;
    }
    std::wstring fullPath = sessionFolder_ + L"\\" + filename + ext;
    int dupIdx = 2;
    while (GetFileAttributesW(fullPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
        fullPath = sessionFolder_ + L"\\" + filename + L"_" + std::to_wstring(dupIdx++) + ext;
    }
    return fullPath;
}

bool VhsCaptureController::OpenNextSceneWriter(
    int sceneIndex,
    int64_t clipOffsetSec,
    std::wstring& outPath,
    std::wstring& outErr)
{
    bool isMultiScene = config_.vhsAutoSplitScenes;
    outPath = BuildVhsOutputPath(sceneIndex, isMultiScene);

    DvDateTime clipDate = AddSecondsToDvDateTime(sessionBaseManualDate_, clipOffsetSec);
    VhsOutputFormat fmt = (config_.vhsOutputFormat == 0) ? VhsOutputFormat::Mp4H264 : VhsOutputFormat::AviYuy2Lossless;
    VhsQualityPreset qual = static_cast<VhsQualityPreset>(std::clamp(config_.vhsQualityPreset, 0, 2));

    auto nextWriter = std::make_unique<VhsMediaWriter>();
    if (!nextWriter->Open(outPath, fmt, activeRecWidth_, activeRecHeight_,
                          activeRecFpsNum_, activeRecFpsDen_, qual, clipDate, outErr)) {
        return false;
    }
    writer_ = std::move(nextWriter);
    return true;
}

void VhsCaptureController::WriterLoop() {
    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    VhsVisualSceneDetector detector;
    float lastScore = 0.0f;

    while (true) {
        PendingSample ps;
        {
            std::unique_lock<std::mutex> lk(queueMutex_);
            queueCv_.wait(lk, [&]() { return !writeQueue_.empty() || writerStop_.load(); });
            if (writeQueue_.empty() && writerStop_.load()) break;
            ps = std::move(writeQueue_.front());
            writeQueue_.pop_front();
        }

        if (!writer_ || !writer_->IsOpen()) continue;

        if (!ps.isVideo && clipStartTs100ns_ < 0) {
            // Drop pre-roll audio packets arriving before first video frame so MP4 timestamps start cleanly at 0
            continue;
        }
        if (ps.isVideo && clipStartTs100ns_ < 0) {
            clipStartTs100ns_ = ps.timestamp100ns;
        }

        // Seamless live scene-change auto-split
        if (ps.isVideo && config_.vhsAutoSplitScenes) {
            double clipElapsedSec = static_cast<double>(ps.timestamp100ns - clipStartTs100ns_) / 10000000.0;
            bool splitNow = detector.Evaluate(
                ps.videoBgra.data(),
                ps.width,
                ps.height,
                ps.isBlueOrBlank,
                clipElapsedSec,
                config_.vhsSceneMinSeconds,
                config_.vhsSceneSensitivity,
                lastScore);

            if (splitNow) {
                std::wstring oldPath = writer_->FilePath();
                int64_t oldOffsetSec = clipStartTs100ns_ / 10000000LL;
                writer_->Close(true);
                sessionCompletedBytes_ += writer_->BytesWritten();
                writer_.reset();

                SceneSegment seg;
                seg.sceneIndex = currentSceneIndex_;
                seg.outputPath = oldPath;
                seg.recDateTime = AddSecondsToDvDateTime(sessionBaseManualDate_, oldOffsetSec);
                recordedScenes_.push_back(seg);
                {
                    std::lock_guard<std::mutex> slk(stateMutex_);
                    completedSceneFiles_.push_back(oldPath);
                }

                int nextIdx = currentSceneIndex_ + 1;
                int64_t newOffsetSec = ps.timestamp100ns / 10000000LL;
                std::wstring newPath, openErr;
                if (OpenNextSceneWriter(nextIdx, newOffsetSec, newPath, openErr)) {
                    currentSceneIndex_ = nextIdx;
                    clipStartTs100ns_ = ps.timestamp100ns;
                    lastClipVideoTs100ns_ = -1;
                    lastClipAudioTs100ns_ = -1;
                    {
                        std::lock_guard<std::mutex> slk(stateMutex_);
                        stats_.scenesCreated = currentSceneIndex_;
                        stats_.activeOutputFile = newPath;
                        stats_.statusMessage = L"Scene " + std::to_wstring(currentSceneIndex_) + L" -> " + newPath;
                    }
                    PushLog(L"Scene change detected — started clip #" + std::to_wstring(currentSceneIndex_) + L": " + newPath,
                            LogEntry::Level::Info);
                } else {
                    {
                        std::lock_guard<std::mutex> slk(stateMutex_);
                        stats_.lastError = openErr;
                    }
                    PushLog(L"Failed to open next VHS scene file: " + openErr, LogEntry::Level::Error);
                    cancelRecording_.store(true);
                    continue;
                }
            }
        }

        int64_t relTs = std::max<int64_t>(0, ps.timestamp100ns - clipStartTs100ns_);
        bool ok = false;
        if (ps.isVideo) {
            if (relTs <= lastClipVideoTs100ns_) {
                relTs = lastClipVideoTs100ns_ + std::max<int64_t>(1, ps.duration100ns);
            }
            lastClipVideoTs100ns_ = relTs;
            ok = writer_->WriteVideoFrame(ps.videoBgra.data(), ps.width, ps.height, relTs, ps.duration100ns);
            if (ok) sessionTotalFrames_++;
        } else {
            if (relTs < lastClipAudioTs100ns_) {
                relTs = lastClipAudioTs100ns_;
            }
            int64_t audDur = static_cast<int64_t>(ps.audioPcm.size() / 2) * 10000000LL / 48000LL;
            lastClipAudioTs100ns_ = relTs + audDur;
            ok = writer_->WriteAudioPcm(ps.audioPcm.data(), ps.audioPcm.size() / 2, relTs);
        }

        if (!ok) {
            std::lock_guard<std::mutex> slk(stateMutex_);
            stats_.lastError = L"Disk write / encoder error during VHS capture.";
            cancelRecording_.store(true);
        } else {
            double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - recordStartClock_).count();
            std::lock_guard<std::mutex> slk(stateMutex_);
            stats_.capturedFrames = sessionTotalFrames_;
            stats_.bytesWritten = sessionCompletedBytes_ + writer_->BytesWritten();
            stats_.elapsedSeconds = elapsed;
            stats_.scenesCreated = currentSceneIndex_;
            stats_.lastSceneChangeScore = lastScore;
            stats_.freeDiskSpaceGB = GetFreeDiskSpaceGB(config_.outputFolder);
        }
    }

    if (SUCCEEDED(hrCo)) CoUninitialize();
}

void VhsCaptureController::FinalizeRecordingAndUpload() {
    if (finalizing_.exchange(true)) return;

    std::wstring lastSavedPath;
    uint64_t lastClipBytes = 0;
    if (writer_) {
        lastSavedPath = writer_->FilePath();
        writer_->Close(true);
        lastClipBytes = writer_->BytesWritten();
        writer_.reset();

        if (!lastSavedPath.empty()) {
            int64_t offsetSec = (clipStartTs100ns_ > 0) ? (clipStartTs100ns_ / 10000000LL) : 0;
            SceneSegment seg;
            seg.sceneIndex = currentSceneIndex_;
            seg.outputPath = lastSavedPath;
            seg.recDateTime = AddSecondsToDvDateTime(sessionBaseManualDate_, offsetSec);
            recordedScenes_.push_back(seg);
            {
                std::lock_guard<std::mutex> slk(stateMutex_);
                completedSceneFiles_.push_back(lastSavedPath);
            }
        }
    }

    uint64_t totalBytes = sessionCompletedBytes_ + lastClipBytes;
    std::vector<SceneSegment> scenesToUpload = recordedScenes_;

    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        stats_.isRunning = false;
        stats_.capturedFrames = sessionTotalFrames_;
        stats_.bytesWritten = totalBytes;
        stats_.scenesCreated = static_cast<int>(scenesToUpload.size());
        stats_.autoStopRemainingSec = -1;
        if (!lastSavedPath.empty()) {
            stats_.activeOutputFile = lastSavedPath;
            if (scenesToUpload.size() > 1) {
                stats_.statusMessage = L"Saved " + std::to_wstring(scenesToUpload.size()) +
                                       L" VHS scenes (" + std::to_wstring(sessionTotalFrames_) + L" frames)";
            } else {
                stats_.statusMessage = L"VHS recording saved (" + std::to_wstring(sessionTotalFrames_) + L" frames)";
            }
        }
    }

    if (!lastSavedPath.empty()) {
        if (scenesToUpload.size() > 1) {
            PushLog(L"Finalized " + std::to_wstring(scenesToUpload.size()) + L" VHS scene clips.", LogEntry::Level::Success);
        } else {
            PushLog(L"Finalized VHS file: " + lastSavedPath, LogEntry::Level::Success);
        }

        if (config_.vhsUploadToGooglePhotos && GooglePhotosClient::HasSavedCredentials() && !config_.googleClientId.empty()) {
            std::wstring album = !config_.googlePhotosAlbumName.empty()
                ? config_.googlePhotosAlbumName
                : (config_.vhsTapeName.empty() ? L"VHS Transfers" : config_.vhsTapeName);

            std::atomic<bool> noCancel{ false };
            PushLog(L"Uploading " + std::to_wstring(scenesToUpload.size()) + L" VHS clip(s) to Google Photos...", LogEntry::Level::Info);
            auto res = GooglePhotosClient::UploadScenes(
                config_,
                album,
                scenesToUpload,
                [this](double p, const std::wstring& msg) {
                    std::lock_guard<std::mutex> lk(stateMutex_);
                    stats_.progressRatio = p;
                    stats_.statusMessage = msg;
                },
                [this](const std::wstring& msg, bool isErr) {
                    PushLog(msg, isErr ? LogEntry::Level::Warn : LogEntry::Level::Info);
                },
                noCancel);
            if (res.uploadedCount > 0) {
                PushLog(L"Uploaded " + std::to_wstring(res.uploadedCount) + L" VHS clip(s) to Google Photos!",
                        LogEntry::Level::Success);
            } else if (!res.errorMessage.empty()) {
                PushLog(L"Google Photos upload warning: " + res.errorMessage, LogEntry::Level::Warn);
            }
        }
    }
}

bool VhsCaptureController::StartRecording() {
    if (isRecording_.load()) return false;
    if (!StartMonitor()) return false;

    // Wait briefly up to 1.2s for first video frame dimensions to settle
    int w = 720, h = (config_.vhsVideoStandard == 2) ? 576 : 480;
    {
        auto wait0 = std::chrono::steady_clock::now();
        while (std::chrono::duration<double>(std::chrono::steady_clock::now() - wait0).count() < 1.2) {
            std::lock_guard<std::mutex> lk(previewMutex_);
            if (latestPreview_.width > 0 && latestPreview_.height > 0) {
                w = latestPreview_.width;
                h = latestPreview_.height;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
        }
    }
    int fpsNum = (h >= 576 || config_.vhsVideoStandard == 2) ? 25 : 30000;
    int fpsDen = (h >= 576 || config_.vhsVideoStandard == 2) ? 1 : 1001;
    double fps = static_cast<double>(fpsNum) / fpsDen;

    std::wstring folder = config_.outputFolder;
    EnsureDirectoryExists(folder);

    std::wstring safeBase = config_.vhsTapeName.empty() ? L"VHS_Tape01" : config_.vhsTapeName;
    for (wchar_t& c : safeBase) {
        if (c == L'<' || c == L'>' || c == L':' || c == L'"' || c == L'/' ||
            c == L'\\' || c == L'|' || c == L'?' || c == L'*') c = L'_';
    }

    activeRecWidth_ = w;
    activeRecHeight_ = h;
    activeRecFpsNum_ = fpsNum;
    activeRecFpsDen_ = fpsDen;
    sessionFolder_ = folder;
    sessionSafeBase_ = safeBase;
    sessionBaseManualDate_ = ParseManualDateString(config_.vhsManualDate);
    currentSceneIndex_ = 1;
    clipStartTs100ns_ = -1;
    lastClipVideoTs100ns_ = -1;
    lastClipAudioTs100ns_ = -1;
    sessionTotalFrames_ = 0;
    sessionCompletedBytes_ = 0;
    recordedScenes_.clear();
    {
        std::lock_guard<std::mutex> slk(stateMutex_);
        completedSceneFiles_.clear();
    }
    finalizing_.store(false);

    std::wstring fullPath, err;
    if (!OpenNextSceneWriter(1, 0, fullPath, err)) {
        PushLog(L"Failed to start VHS recording: " + err, LogEntry::Level::Error);
        std::lock_guard<std::mutex> lk(stateMutex_);
        stats_.lastError = err;
        writer_.reset();
        return false;
    }

    {
        std::lock_guard<std::mutex> qlk(queueMutex_);
        writeQueue_.clear();
    }
    writerStop_.store(false);
    cancelRecording_.store(false);
    consecutiveBlueFrames_ = 0;
    lastVideoTimestamp100ns_ = -333667LL;
    recordStartClock_ = std::chrono::steady_clock::now();

    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        stats_.isRunning = true;
        stats_.capturedFrames = 0;
        stats_.droppedFrames = 0;
        stats_.bytesWritten = 0;
        stats_.elapsedSeconds = 0.0;
        stats_.scenesCreated = 1;
        stats_.lastSceneChangeScore = 0.0f;
        stats_.width = w;
        stats_.height = h;
        stats_.fps = fps;
        stats_.activeOutputFile = fullPath;
        stats_.lastError.clear();
        stats_.statusMessage = L"Recording VHS -> " + fullPath;
        stats_.autoStopRemainingSec = (config_.vhsAutoStopMinutes > 0) ? (config_.vhsAutoStopMinutes * 60) : -1;
    }

    writerThread_ = std::thread(&VhsCaptureController::WriterLoop, this);
    isRecording_.store(true);

    if (monitorWatcherThread_.joinable()) monitorWatcherThread_.join();
    monitorWatcherThread_ = std::thread([this]() {
        while (isRecording_.load() && !cancelRecording_.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - recordStartClock_).count();

            if (config_.vhsAutoStopMinutes > 0) {
                int rem = std::max(0, config_.vhsAutoStopMinutes * 60 - static_cast<int>(elapsed));
                {
                    std::lock_guard<std::mutex> lk(stateMutex_);
                    stats_.autoStopRemainingSec = rem;
                }
                if (rem <= 0) {
                    PushLog(L"VHS Auto-Stop timer reached — finalizing recording.", LogEntry::Level::Success);
                    cancelRecording_.store(true);
                    break;
                }
            }

            if (config_.vhsAutoStopBlueScreen && elapsed >= 5.0) {
                double fpsLocal = 29.97;
                {
                    std::lock_guard<std::mutex> lk(stateMutex_);
                    fpsLocal = std::max(15.0, stats_.fps);
                }
                if (consecutiveBlueFrames_ >= static_cast<int>(fpsLocal * 15.0)) {
                    PushLog(L"VCR Blue Screen / No-Signal detected for 15s — stopping recording.", LogEntry::Level::Success);
                    cancelRecording_.store(true);
                    break;
                }
            }
        }
        if (cancelRecording_.load() && isRecording_.load()) {
            isRecording_.store(false);
            {
                std::lock_guard<std::mutex> qlk(queueMutex_);
                writerStop_.store(true);
            }
            queueCv_.notify_all();
            if (writerThread_.joinable()) writerThread_.join();
            FinalizeRecordingAndUpload();
        }
    });

    PushLog(L"Recording VHS (" + std::to_wstring(w) + L"x" + std::to_wstring(h) + L") -> " + fullPath, LogEntry::Level::Success);
    return true;
}

void VhsCaptureController::StopRecording() {
    cancelRecording_.store(true);
    bool wasRecording = isRecording_.exchange(false);

    if (monitorWatcherThread_.joinable() &&
        monitorWatcherThread_.get_id() != std::this_thread::get_id()) {
        monitorWatcherThread_.join();
    }

    {
        std::lock_guard<std::mutex> qlk(queueMutex_);
        writerStop_.store(true);
    }
    queueCv_.notify_all();
    if (writerThread_.joinable()) writerThread_.join();

    if (wasRecording || writer_) {
        FinalizeRecordingAndUpload();
    }
}

std::vector<std::wstring> VhsCaptureController::CompletedSceneFiles() const {
    std::lock_guard<std::mutex> lk(stateMutex_);
    return completedSceneFiles_;
}

VhsStats VhsCaptureController::GetStatsSnapshot() const {
    std::lock_guard<std::mutex> lk(stateMutex_);
    return stats_;
}

VhsProcAmpSnapshot VhsCaptureController::GetProcAmpSnapshot() const {
    std::lock_guard<std::mutex> lk(stateMutex_);
    return procAmpSnapshot_;
}

std::vector<LogEntry> VhsCaptureController::GetLogSnapshot(size_t maxEntries) const {
    std::lock_guard<std::mutex> lk(stateMutex_);
    std::vector<LogEntry> out;
    size_t start = (logs_.size() > maxEntries) ? (logs_.size() - maxEntries) : 0;
    for (size_t i = start; i < logs_.size(); ++i) out.push_back(logs_[i]);
    return out;
}

bool VhsCaptureController::CopyLatestPreview(PreviewImage& outImg, uint64_t& inOutVersion) const {
    std::lock_guard<std::mutex> lk(previewMutex_);
    if (previewVersion_ == inOutVersion || latestPreview_.bgra.empty()) return false;
    outImg = latestPreview_;
    inOutVersion = previewVersion_;
    return true;
}

} // namespace dv
