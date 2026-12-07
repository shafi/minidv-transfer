#include "directshow_engine.h"
#include "dv_simulator.h"
#include <dvdmedia.h>
#include <xprtdefs.h>
#include <algorithm>
#include <cstring>

namespace dv {

namespace {

// Well-known DVCPRO50 / MPEG2_TRANSPORT GUIDs in case older headers omit them
static const GUID kMediaSubtypeDv50 =
    { 0x30357664, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 } }; // 'dv50'
static const GUID kMediaSubtypeDv25 =
    { 0x35327664, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 } }; // 'dv25'
static const GUID kMediaSubtypeMpeg2Ts =
    { 0xE06D8023, 0xDB46, 0x11CF, { 0xB4, 0xD1, 0x00, 0x80, 0x5F, 0x6C, 0xBB, 0xEA } };

void FreeMediaTypeLocal(AM_MEDIA_TYPE& mt) {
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

void CopyMediaTypeLocal(AM_MEDIA_TYPE* dst, const AM_MEDIA_TYPE* src) {
    *dst = *src;
    if (src->cbFormat != 0 && src->pbFormat != nullptr) {
        dst->pbFormat = static_cast<BYTE*>(CoTaskMemAlloc(src->cbFormat));
        if (dst->pbFormat) {
            std::memcpy(dst->pbFormat, src->pbFormat, src->cbFormat);
        } else {
            dst->cbFormat = 0;
        }
    }
    if (dst->pUnk) dst->pUnk->AddRef();
}

// Minimal IEnumMediaTypes implementation
class SimpleEnumMediaTypes : public IEnumMediaTypes {
public:
    explicit SimpleEnumMediaTypes(std::vector<AM_MEDIA_TYPE> types, size_t idx = 0)
        : types_(std::move(types)), index_(idx) {}
    ~SimpleEnumMediaTypes() {
        for (auto& mt : types_) FreeMediaTypeLocal(mt);
    }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IEnumMediaTypes) {
            *ppv = static_cast<IEnumMediaTypes*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ref_); }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG r = InterlockedDecrement(&ref_);
        if (r == 0) delete this;
        return r;
    }

    STDMETHODIMP Next(ULONG cMediaTypes, AM_MEDIA_TYPE** ppMediaTypes, ULONG* pcFetched) override {
        if (!ppMediaTypes) return E_POINTER;
        ULONG fetched = 0;
        while (fetched < cMediaTypes && index_ < types_.size()) {
            AM_MEDIA_TYPE* mt = static_cast<AM_MEDIA_TYPE*>(CoTaskMemAlloc(sizeof(AM_MEDIA_TYPE)));
            if (!mt) return E_OUTOFMEMORY;
            CopyMediaTypeLocal(mt, &types_[index_]);
            ppMediaTypes[fetched++] = mt;
            index_++;
        }
        if (pcFetched) *pcFetched = fetched;
        return (fetched == cMediaTypes) ? S_OK : S_FALSE;
    }
    STDMETHODIMP Skip(ULONG c) override {
        index_ += c;
        return (index_ <= types_.size()) ? S_OK : S_FALSE;
    }
    STDMETHODIMP Reset() override { index_ = 0; return S_OK; }
    STDMETHODIMP Clone(IEnumMediaTypes** ppEnum) override {
        if (!ppEnum) return E_POINTER;
        std::vector<AM_MEDIA_TYPE> copy(types_.size());
        for (size_t i = 0; i < types_.size(); ++i) CopyMediaTypeLocal(&copy[i], &types_[i]);
        *ppEnum = new SimpleEnumMediaTypes(std::move(copy), index_);
        return S_OK;
    }

private:
    LONG ref_ = 1;
    std::vector<AM_MEDIA_TYPE> types_;
    size_t index_ = 0;
};

// Minimal IEnumPins implementation for a single-pin custom filter
class SinglePinEnum : public IEnumPins {
public:
    explicit SinglePinEnum(IPin* pin, bool done = false) : pin_(pin), done_(done) {
        if (pin_) pin_->AddRef();
    }
    ~SinglePinEnum() { if (pin_) pin_->Release(); }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IEnumPins) {
            *ppv = static_cast<IEnumPins*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ref_); }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG r = InterlockedDecrement(&ref_);
        if (r == 0) delete this;
        return r;
    }

    STDMETHODIMP Next(ULONG cPins, IPin** ppPins, ULONG* pcFetched) override {
        if (!ppPins) return E_POINTER;
        ULONG fetched = 0;
        if (cPins > 0 && !done_ && pin_) {
            ppPins[0] = pin_;
            pin_->AddRef();
            done_ = true;
            fetched = 1;
        }
        if (pcFetched) *pcFetched = fetched;
        return (fetched == cPins) ? S_OK : S_FALSE;
    }
    STDMETHODIMP Skip(ULONG c) override { if (c > 0) done_ = true; return S_OK; }
    STDMETHODIMP Reset() override { done_ = false; return S_OK; }
    STDMETHODIMP Clone(IEnumPins** ppEnum) override {
        if (!ppEnum) return E_POINTER;
        *ppEnum = new SinglePinEnum(pin_, done_);
        return S_OK;
    }

private:
    LONG ref_ = 1;
    IPin* pin_ = nullptr;
    bool done_ = false;
};

// Custom DirectShow Sink Filter for receiving raw DV / HDV frames or RGB32 preview frames
class CallbackSinkFilter : public IBaseFilter, public IPin, public IMemInputPin {
public:
    enum class Mode { RawDvOrTs, PreviewRgb32 };

    CallbackSinkFilter(Mode mode,
        IDvDeviceBackend::RawFrameCallback rawCb,
        IDvDeviceBackend::PreviewFrameCallback prevCb)
        : mode_(mode), rawCb_(std::move(rawCb)), prevCb_(std::move(prevCb))
    {
        ZeroMemory(&connectedMt_, sizeof(connectedMt_));
    }

    ~CallbackSinkFilter() {
        FreeMediaTypeLocal(connectedMt_);
        if (connectedPin_) connectedPin_->Release();
        if (allocator_) allocator_->Release();
        if (clock_) clock_->Release();
    }

    // IUnknown
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IBaseFilter || riid == IID_IMediaFilter || riid == IID_IPersist) {
            *ppv = static_cast<IBaseFilter*>(this);
        } else if (riid == IID_IPin) {
            *ppv = static_cast<IPin*>(this);
        } else if (riid == IID_IMemInputPin) {
            *ppv = static_cast<IMemInputPin*>(this);
        } else {
            *ppv = nullptr;
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ref_); }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG r = InterlockedDecrement(&ref_);
        if (r == 0) delete this;
        return r;
    }

    // IPersist
    STDMETHODIMP GetClassID(CLSID* pClsID) override {
        if (!pClsID) return E_POINTER;
        *pClsID = GUID_NULL;
        return S_OK;
    }

    // IMediaFilter
    STDMETHODIMP Stop() override { state_ = State_Stopped; return S_OK; }
    STDMETHODIMP Pause() override { state_ = State_Paused; return S_OK; }
    STDMETHODIMP Run(REFERENCE_TIME) override { state_ = State_Running; return S_OK; }
    STDMETHODIMP GetState(DWORD, FILTER_STATE* State) override {
        if (!State) return E_POINTER;
        *State = state_;
        return S_OK;
    }
    STDMETHODIMP SetSyncSource(IReferenceClock* pClock) override {
        if (clock_) clock_->Release();
        clock_ = pClock;
        if (clock_) clock_->AddRef();
        return S_OK;
    }
    STDMETHODIMP GetSyncSource(IReferenceClock** pClock) override {
        if (!pClock) return E_POINTER;
        *pClock = clock_;
        if (clock_) clock_->AddRef();
        return S_OK;
    }

    // IBaseFilter
    STDMETHODIMP EnumPins(IEnumPins** ppEnum) override {
        if (!ppEnum) return E_POINTER;
        *ppEnum = new SinglePinEnum(static_cast<IPin*>(this));
        return S_OK;
    }
    STDMETHODIMP FindPin(LPCWSTR, IPin** ppPin) override {
        if (!ppPin) return E_POINTER;
        *ppPin = static_cast<IPin*>(this);
        AddRef();
        return S_OK;
    }
    STDMETHODIMP QueryFilterInfo(FILTER_INFO* pInfo) override {
        if (!pInfo) return E_POINTER;
        wcscpy_s(pInfo->achName, name_.c_str());
        pInfo->pGraph = graph_;
        if (graph_) graph_->AddRef();
        return S_OK;
    }
    STDMETHODIMP JoinFilterGraph(IFilterGraph* pGraph, LPCWSTR pName) override {
        graph_ = pGraph;
        name_ = pName ? pName : L"MiniDvSink";
        return S_OK;
    }
    STDMETHODIMP QueryVendorInfo(LPWSTR* pVendorInfo) override {
        if (pVendorInfo) *pVendorInfo = nullptr;
        return E_NOTIMPL;
    }

    // IPin
    STDMETHODIMP Connect(IPin*, const AM_MEDIA_TYPE*) override { return E_UNEXPECTED; }
    STDMETHODIMP ReceiveConnection(IPin* pConnector, const AM_MEDIA_TYPE* pmt) override {
        if (!pConnector || !pmt) return E_POINTER;
        if (QueryAccept(pmt) != S_OK) return VFW_E_TYPE_NOT_ACCEPTED;
        if (connectedPin_) connectedPin_->Release();
        connectedPin_ = pConnector;
        connectedPin_->AddRef();
        FreeMediaTypeLocal(connectedMt_);
        CopyMediaTypeLocal(&connectedMt_, pmt);
        isMpeg2Ts_ = (pmt->majortype == MEDIATYPE_Stream && pmt->subtype == kMediaSubtypeMpeg2Ts);
        return S_OK;
    }
    STDMETHODIMP Disconnect() override {
        if (connectedPin_) { connectedPin_->Release(); connectedPin_ = nullptr; }
        FreeMediaTypeLocal(connectedMt_);
        return S_OK;
    }
    STDMETHODIMP ConnectedTo(IPin** pPin) override {
        if (!pPin) return E_POINTER;
        *pPin = connectedPin_;
        if (connectedPin_) { connectedPin_->AddRef(); return S_OK; }
        return VFW_E_NOT_CONNECTED;
    }
    STDMETHODIMP ConnectionMediaType(AM_MEDIA_TYPE* pmt) override {
        if (!pmt) return E_POINTER;
        if (!connectedPin_) return VFW_E_NOT_CONNECTED;
        CopyMediaTypeLocal(pmt, &connectedMt_);
        return S_OK;
    }
    STDMETHODIMP QueryPinInfo(PIN_INFO* pInfo) override {
        if (!pInfo) return E_POINTER;
        pInfo->pFilter = static_cast<IBaseFilter*>(this);
        AddRef();
        pInfo->dir = PINDIR_INPUT;
        wcscpy_s(pInfo->achName, L"In");
        return S_OK;
    }
    STDMETHODIMP QueryDirection(PIN_DIRECTION* pPinDir) override {
        if (!pPinDir) return E_POINTER;
        *pPinDir = PINDIR_INPUT;
        return S_OK;
    }
    STDMETHODIMP QueryId(LPWSTR* Id) override {
        if (!Id) return E_POINTER;
        *Id = static_cast<LPWSTR>(CoTaskMemAlloc(sizeof(L"In")));
        wcscpy_s(*Id, 3, L"In");
        return S_OK;
    }
    STDMETHODIMP QueryAccept(const AM_MEDIA_TYPE* pmt) override {
        if (!pmt) return E_POINTER;
        if (mode_ == Mode::RawDvOrTs) {
            if (pmt->majortype == MEDIATYPE_Interleaved) return S_OK;
            if (pmt->majortype == MEDIATYPE_Video &&
                (pmt->subtype == MEDIASUBTYPE_dvsd || pmt->subtype == MEDIASUBTYPE_dvsl ||
                 pmt->subtype == MEDIASUBTYPE_dvhd || pmt->subtype == kMediaSubtypeDv25 ||
                 pmt->subtype == kMediaSubtypeDv50)) {
                return S_OK;
            }
            if (pmt->majortype == MEDIATYPE_Stream &&
                (pmt->subtype == kMediaSubtypeMpeg2Ts || pmt->subtype == MEDIASUBTYPE_None)) {
                return S_OK;
            }
            return S_FALSE;
        } else {
            if (pmt->majortype == MEDIATYPE_Video && pmt->subtype == MEDIASUBTYPE_RGB32 &&
                pmt->formattype == FORMAT_VideoInfo && pmt->cbFormat >= sizeof(VIDEOINFOHEADER)) {
                return S_OK;
            }
            return S_FALSE;
        }
    }
    STDMETHODIMP EnumMediaTypes(IEnumMediaTypes** ppEnum) override {
        if (!ppEnum) return E_POINTER;
        std::vector<AM_MEDIA_TYPE> types;
        if (mode_ == Mode::RawDvOrTs) {
            AM_MEDIA_TYPE mt1{};
            mt1.majortype = MEDIATYPE_Interleaved;
            mt1.subtype = MEDIASUBTYPE_dvsd;
            types.push_back(mt1);

            AM_MEDIA_TYPE mt2{};
            mt2.majortype = MEDIATYPE_Video;
            mt2.subtype = MEDIASUBTYPE_dvsd;
            types.push_back(mt2);

            AM_MEDIA_TYPE mt3{};
            mt3.majortype = MEDIATYPE_Stream;
            mt3.subtype = kMediaSubtypeMpeg2Ts;
            types.push_back(mt3);
        } else {
            AM_MEDIA_TYPE mt{};
            mt.majortype = MEDIATYPE_Video;
            mt.subtype = MEDIASUBTYPE_RGB32;
            types.push_back(mt);
        }
        *ppEnum = new SimpleEnumMediaTypes(std::move(types));
        return S_OK;
    }
    STDMETHODIMP QueryInternalConnections(IPin**, ULONG*) override { return E_NOTIMPL; }
    STDMETHODIMP EndOfStream() override { return S_OK; }
    STDMETHODIMP BeginFlush() override { return S_OK; }
    STDMETHODIMP EndFlush() override { return S_OK; }
    STDMETHODIMP NewSegment(REFERENCE_TIME, REFERENCE_TIME, double) override { return S_OK; }

    // IMemInputPin
    STDMETHODIMP GetAllocator(IMemAllocator** ppAllocator) override {
        if (!ppAllocator) return E_POINTER;
        *ppAllocator = allocator_;
        if (allocator_) { allocator_->AddRef(); return S_OK; }
        return VFW_E_NO_ALLOCATOR;
    }
    STDMETHODIMP NotifyAllocator(IMemAllocator* pAllocator, BOOL) override {
        if (allocator_) allocator_->Release();
        allocator_ = pAllocator;
        if (allocator_) allocator_->AddRef();
        return S_OK;
    }
    STDMETHODIMP GetAllocatorRequirements(ALLOCATOR_PROPERTIES*) override { return E_NOTIMPL; }
    STDMETHODIMP Receive(IMediaSample* pSample) override {
        if (!pSample) return E_POINTER;
        BYTE* ptr = nullptr;
        if (FAILED(pSample->GetPointer(&ptr)) || !ptr) return S_OK;
        long len = pSample->GetActualDataLength();
        if (len <= 0) return S_OK;

        if (mode_ == Mode::RawDvOrTs && rawCb_) {
            rawCb_(ptr, static_cast<size_t>(len), isMpeg2Ts_);
        } else if (mode_ == Mode::PreviewRgb32 && prevCb_ && connectedMt_.pbFormat) {
            auto* vih = reinterpret_cast<VIDEOINFOHEADER*>(connectedMt_.pbFormat);
            int w = vih->bmiHeader.biWidth;
            int h = std::abs(vih->bmiHeader.biHeight);
            bool bottomUp = (vih->bmiHeader.biHeight > 0);
            if (w > 0 && h > 0 && static_cast<size_t>(len) >= static_cast<size_t>(w) * h * 4) {
                PreviewImage img;
                img.width = w;
                img.height = h;
                img.bgra.resize(static_cast<size_t>(w) * h * 4);
                size_t stride = static_cast<size_t>(w) * 4;
                for (int y = 0; y < h; ++y) {
                    int srcY = bottomUp ? (h - 1 - y) : y;
                    std::memcpy(img.bgra.data() + y * stride, ptr + srcY * stride, stride);
                    // Ensure alpha = 255 for Direct2D premultiplied bitmap
                    for (int x = 0; x < w; ++x) img.bgra[y * stride + x * 4 + 3] = 255;
                }
                prevCb_(img);
            }
        }
        return S_OK;
    }
    STDMETHODIMP ReceiveMultiple(IMediaSample** pSamples, long nSamples, long* nProcessed) override {
        long count = 0;
        for (long i = 0; i < nSamples; ++i) {
            if (SUCCEEDED(Receive(pSamples[i]))) count++;
        }
        if (nProcessed) *nProcessed = count;
        return S_OK;
    }
    STDMETHODIMP ReceiveCanBlock() override { return S_FALSE; }

private:
    LONG ref_ = 1;
    Mode mode_;
    FILTER_STATE state_ = State_Stopped;
    IFilterGraph* graph_ = nullptr;
    IReferenceClock* clock_ = nullptr;
    std::wstring name_ = L"MiniDvSink";
    IPin* connectedPin_ = nullptr;
    IMemAllocator* allocator_ = nullptr;
    AM_MEDIA_TYPE connectedMt_{};
    bool isMpeg2Ts_ = false;
    IDvDeviceBackend::RawFrameCallback rawCb_;
    IDvDeviceBackend::PreviewFrameCallback prevCb_;
};

// Custom DirectShow Source Filter for "Record to DV" (pushing raw DV frames to MSDV DV-In pin)
class DvTransmitSourceFilter : public IBaseFilter, public IPin {
public:
    DvTransmitSourceFilter(VideoStandard std, TapeFormat fmt)
        : standard_(std), format_(fmt)
    {
        ZeroMemory(&mt_, sizeof(mt_));
        BuildMediaType();
    }
    ~DvTransmitSourceFilter() {
        Disconnect();
        FreeMediaTypeLocal(mt_);
        if (clock_) clock_->Release();
    }

    bool PushFrame(const uint8_t* data, size_t size) {
        if (!memInputPin_ || !allocator_ || !data || size == 0) return false;
        IMediaSample* sample = nullptr;
        if (FAILED(allocator_->GetBuffer(&sample, nullptr, nullptr, 0)) || !sample) return false;

        BYTE* dst = nullptr;
        if (FAILED(sample->GetPointer(&dst)) || !dst || static_cast<size_t>(sample->GetSize()) < size) {
            sample->Release();
            return false;
        }
        std::memcpy(dst, data, size);
        sample->SetActualDataLength(static_cast<long>(size));
        sample->SetSyncPoint(TRUE);

        REFERENCE_TIME dur = (standard_ == VideoStandard::PAL_625_50) ? 400000LL : 333667LL;
        REFERENCE_TIME tStart = frameCounter_ * dur;
        REFERENCE_TIME tEnd = tStart + dur;
        sample->SetTime(&tStart, &tEnd);
        frameCounter_++;

        HRESULT hr = memInputPin_->Receive(sample);
        sample->Release();
        return SUCCEEDED(hr);
    }

    // IUnknown
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IBaseFilter || riid == IID_IMediaFilter || riid == IID_IPersist) {
            *ppv = static_cast<IBaseFilter*>(this);
        } else if (riid == IID_IPin) {
            *ppv = static_cast<IPin*>(this);
        } else {
            *ppv = nullptr;
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ref_); }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG r = InterlockedDecrement(&ref_);
        if (r == 0) delete this;
        return r;
    }

    STDMETHODIMP GetClassID(CLSID* p) override { if (!p) return E_POINTER; *p = GUID_NULL; return S_OK; }
    STDMETHODIMP Stop() override {
        state_ = State_Stopped;
        if (allocator_) allocator_->Decommit();
        return S_OK;
    }
    STDMETHODIMP Pause() override {
        state_ = State_Paused;
        if (allocator_) allocator_->Commit();
        return S_OK;
    }
    STDMETHODIMP Run(REFERENCE_TIME) override {
        state_ = State_Running;
        if (allocator_) allocator_->Commit();
        return S_OK;
    }
    STDMETHODIMP GetState(DWORD, FILTER_STATE* s) override { if (!s) return E_POINTER; *s = state_; return S_OK; }
    STDMETHODIMP SetSyncSource(IReferenceClock* c) override {
        if (clock_) clock_->Release();
        clock_ = c;
        if (clock_) clock_->AddRef();
        return S_OK;
    }
    STDMETHODIMP GetSyncSource(IReferenceClock** c) override {
        if (!c) return E_POINTER;
        *c = clock_;
        if (clock_) clock_->AddRef();
        return S_OK;
    }

    STDMETHODIMP EnumPins(IEnumPins** ppEnum) override {
        if (!ppEnum) return E_POINTER;
        *ppEnum = new SinglePinEnum(static_cast<IPin*>(this));
        return S_OK;
    }
    STDMETHODIMP FindPin(LPCWSTR, IPin** ppPin) override {
        if (!ppPin) return E_POINTER;
        *ppPin = static_cast<IPin*>(this);
        AddRef();
        return S_OK;
    }
    STDMETHODIMP QueryFilterInfo(FILTER_INFO* pInfo) override {
        if (!pInfo) return E_POINTER;
        wcscpy_s(pInfo->achName, L"MiniDvTransmitSource");
        pInfo->pGraph = graph_;
        if (graph_) graph_->AddRef();
        return S_OK;
    }
    STDMETHODIMP JoinFilterGraph(IFilterGraph* g, LPCWSTR) override { graph_ = g; return S_OK; }
    STDMETHODIMP QueryVendorInfo(LPWSTR* p) override { if (p) *p = nullptr; return E_NOTIMPL; }

    // IPin (Output)
    STDMETHODIMP Connect(IPin* pReceivePin, const AM_MEDIA_TYPE*) override {
        if (!pReceivePin) return E_POINTER;
        HRESULT hr = pReceivePin->ReceiveConnection(static_cast<IPin*>(this), &mt_);
        if (FAILED(hr)) return hr;

        IMemInputPin* mip = nullptr;
        hr = pReceivePin->QueryInterface(IID_IMemInputPin, reinterpret_cast<void**>(&mip));
        if (FAILED(hr) || !mip) { pReceivePin->Disconnect(); return E_NOINTERFACE; }

        IMemAllocator* alloc = nullptr;
        if (FAILED(mip->GetAllocator(&alloc)) || !alloc) {
            CoCreateInstance(CLSID_MemoryAllocator, nullptr, CLSCTX_INPROC_SERVER,
                IID_IMemAllocator, reinterpret_cast<void**>(&alloc));
        }
        if (alloc) {
            ALLOCATOR_PROPERTIES req{}, actual{};
            req.cBuffers = 4;
            req.cbBuffer = (standard_ == VideoStandard::PAL_625_50)
                ? static_cast<long>(kPalDvFrameBytes)
                : static_cast<long>(kNtscDvFrameBytes);
            req.cbAlign = 1;
            alloc->SetProperties(&req, &actual);
            mip->NotifyAllocator(alloc, FALSE);
        }

        connectedPin_ = pReceivePin;
        connectedPin_->AddRef();
        memInputPin_ = mip;
        allocator_ = alloc;
        return S_OK;
    }
    STDMETHODIMP ReceiveConnection(IPin*, const AM_MEDIA_TYPE*) override { return E_UNEXPECTED; }
    STDMETHODIMP Disconnect() override {
        if (allocator_) { allocator_->Decommit(); allocator_->Release(); allocator_ = nullptr; }
        if (memInputPin_) { memInputPin_->Release(); memInputPin_ = nullptr; }
        if (connectedPin_) { connectedPin_->Release(); connectedPin_ = nullptr; }
        return S_OK;
    }
    STDMETHODIMP ConnectedTo(IPin** pPin) override {
        if (!pPin) return E_POINTER;
        *pPin = connectedPin_;
        if (connectedPin_) { connectedPin_->AddRef(); return S_OK; }
        return VFW_E_NOT_CONNECTED;
    }
    STDMETHODIMP ConnectionMediaType(AM_MEDIA_TYPE* pmt) override {
        if (!pmt) return E_POINTER;
        CopyMediaTypeLocal(pmt, &mt_);
        return S_OK;
    }
    STDMETHODIMP QueryPinInfo(PIN_INFO* pInfo) override {
        if (!pInfo) return E_POINTER;
        pInfo->pFilter = static_cast<IBaseFilter*>(this);
        AddRef();
        pInfo->dir = PINDIR_OUTPUT;
        wcscpy_s(pInfo->achName, L"DV Out");
        return S_OK;
    }
    STDMETHODIMP QueryDirection(PIN_DIRECTION* d) override { if (!d) return E_POINTER; *d = PINDIR_OUTPUT; return S_OK; }
    STDMETHODIMP QueryId(LPWSTR* Id) override {
        if (!Id) return E_POINTER;
        *Id = static_cast<LPWSTR>(CoTaskMemAlloc(sizeof(L"Out")));
        wcscpy_s(*Id, 4, L"Out");
        return S_OK;
    }
    STDMETHODIMP QueryAccept(const AM_MEDIA_TYPE* pmt) override {
        if (!pmt) return E_POINTER;
        return (pmt->majortype == MEDIATYPE_Interleaved && pmt->subtype == MEDIASUBTYPE_dvsd) ? S_OK : S_FALSE;
    }
    STDMETHODIMP EnumMediaTypes(IEnumMediaTypes** ppEnum) override {
        if (!ppEnum) return E_POINTER;
        AM_MEDIA_TYPE copy{};
        CopyMediaTypeLocal(&copy, &mt_);
        std::vector<AM_MEDIA_TYPE> v;
        v.push_back(copy);
        *ppEnum = new SimpleEnumMediaTypes(std::move(v));
        return S_OK;
    }
    STDMETHODIMP QueryInternalConnections(IPin**, ULONG*) override { return E_NOTIMPL; }
    STDMETHODIMP EndOfStream() override { return S_OK; }
    STDMETHODIMP BeginFlush() override { return S_OK; }
    STDMETHODIMP EndFlush() override { return S_OK; }
    STDMETHODIMP NewSegment(REFERENCE_TIME, REFERENCE_TIME, double) override { return S_OK; }

private:
    void BuildMediaType() {
        bool isPal = (standard_ == VideoStandard::PAL_625_50);
        mt_.majortype = MEDIATYPE_Interleaved;
        mt_.subtype = MEDIASUBTYPE_dvsd;
        mt_.bFixedSizeSamples = TRUE;
        mt_.lSampleSize = static_cast<ULONG>(isPal ? kPalDvFrameBytes : kNtscDvFrameBytes);
        mt_.formattype = FORMAT_DvInfo;
        mt_.cbFormat = sizeof(DVINFO);
        mt_.pbFormat = static_cast<BYTE*>(CoTaskMemAlloc(sizeof(DVINFO)));
        if (mt_.pbFormat) {
            ZeroMemory(mt_.pbFormat, sizeof(DVINFO));
            auto* dvi = reinterpret_cast<DVINFO*>(mt_.pbFormat);
            dvi->dwDVVAuxSrc = isPal ? 0x00200000 : 0x00000000;
        }
        (void)format_;
    }

    LONG ref_ = 1;
    VideoStandard standard_;
    TapeFormat format_;
    FILTER_STATE state_ = State_Stopped;
    IFilterGraph* graph_ = nullptr;
    IReferenceClock* clock_ = nullptr;
    IPin* connectedPin_ = nullptr;
    IMemInputPin* memInputPin_ = nullptr;
    IMemAllocator* allocator_ = nullptr;
    AM_MEDIA_TYPE mt_{};
    int64_t frameCounter_ = 0;
};

IPin* FindPinByDirection(IBaseFilter* filter, PIN_DIRECTION dir, bool preferInterleaved = false) {
    if (!filter) return nullptr;
    IEnumPins* enumPins = nullptr;
    if (FAILED(filter->EnumPins(&enumPins)) || !enumPins) return nullptr;

    IPin* best = nullptr;
    IPin* pin = nullptr;
    while (enumPins->Next(1, &pin, nullptr) == S_OK) {
        PIN_DIRECTION pd;
        if (SUCCEEDED(pin->QueryDirection(&pd)) && pd == dir) {
            if (!best) {
                best = pin;
                best->AddRef();
            }
            if (preferInterleaved) {
                IEnumMediaTypes* emt = nullptr;
                if (SUCCEEDED(pin->EnumMediaTypes(&emt)) && emt) {
                    AM_MEDIA_TYPE* mt = nullptr;
                    while (emt->Next(1, &mt, nullptr) == S_OK) {
                        bool isInterleaved = (mt->majortype == MEDIATYPE_Interleaved ||
                                              mt->majortype == MEDIATYPE_Stream);
                        FreeMediaTypeLocal(*mt);
                        CoTaskMemFree(mt);
                        if (isInterleaved) {
                            best->Release();
                            best = pin;
                            best->AddRef();
                            emt->Release();
                            pin->Release();
                            enumPins->Release();
                            return best;
                        }
                    }
                    emt->Release();
                }
            }
        }
        pin->Release();
    }
    enumPins->Release();
    return best;
}

bool IsLikelyDvOrFireWireDevice(const std::wstring& name, const std::wstring& devPath) {
    auto lower = [](std::wstring s) {
        std::transform(s.begin(), s.end(), s.begin(), ::towlower);
        return s;
    };
    std::wstring n = lower(name);
    std::wstring p = lower(devPath);
    return (n.find(L"dv") != std::wstring::npos ||
            n.find(L"1394") != std::wstring::npos ||
            n.find(L"av/c") != std::wstring::npos ||
            n.find(L"tape") != std::wstring::npos ||
            n.find(L"camcorder") != std::wstring::npos ||
            n.find(L"hdv") != std::wstring::npos ||
            p.find(L"61883") != std::wstring::npos ||
            p.find(L"avc") != std::wstring::npos ||
            p.find(L"1394") != std::wstring::npos);
}

} // namespace

DirectShowDvBackend::DirectShowDvBackend() {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (SUCCEEDED(hr)) comInitialized_ = true;
}

DirectShowDvBackend::~DirectShowDvBackend() {
    Disconnect();
    if (comInitialized_) CoUninitialize();
}

std::vector<DeviceInfo> DirectShowDvBackend::EnumerateHardwareDevices() {
    std::vector<DeviceInfo> result;
    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    ICreateDevEnum* devEnum = nullptr;
    IEnumMoniker* enumMoniker = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_SystemDeviceEnum, nullptr, CLSCTX_INPROC_SERVER,
                                   IID_ICreateDevEnum, reinterpret_cast<void**>(&devEnum))) && devEnum)
    {
        if (SUCCEEDED(devEnum->CreateClassEnumerator(CLSID_VideoInputDeviceCategory, &enumMoniker, 0)) && enumMoniker) {
            IMoniker* moniker = nullptr;
            while (enumMoniker->Next(1, &moniker, nullptr) == S_OK) {
                IPropertyBag* propBag = nullptr;
                if (SUCCEEDED(moniker->BindToStorage(nullptr, nullptr, IID_IPropertyBag,
                                                     reinterpret_cast<void**>(&propBag))) && propBag)
                {
                    VARIANT varName, varPath;
                    VariantInit(&varName);
                    VariantInit(&varPath);
                    std::wstring friendlyName, devPath;
                    if (SUCCEEDED(propBag->Read(L"FriendlyName", &varName, nullptr)) && varName.vt == VT_BSTR) {
                        friendlyName = varName.bstrVal;
                    }
                    if (SUCCEEDED(propBag->Read(L"DevicePath", &varPath, nullptr)) && varPath.vt == VT_BSTR) {
                        devPath = varPath.bstrVal;
                    }
                    VariantClear(&varName);
                    VariantClear(&varPath);

                    LPOLESTR displayName = nullptr;
                    moniker->GetDisplayName(nullptr, nullptr, &displayName);
                    std::wstring id = displayName ? displayName : friendlyName;
                    if (displayName) CoTaskMemFree(displayName);

                    if (!friendlyName.empty() && IsLikelyDvOrFireWireDevice(friendlyName, devPath)) {
                        DeviceInfo info;
                        info.id = id;
                        info.name = friendlyName;
                        bool isTapeSubunit = (friendlyName.find(L"AV/C") != std::wstring::npos ||
                                              friendlyName.find(L"Tape") != std::wstring::npos);
                        info.friendlySubtitle = isTapeSubunit
                            ? L"IEEE 1394 AV/C Tape Subunit  •  HDV / MicroMV / DV"
                            : L"IEEE 1394 MSDV Driver  •  MiniDV / Digital8 / DVCAM / DVCPRO";
                        info.isSimulator = false;
                        info.supportsAvcControl = true;
                        info.supportsDvIn = true;
                        info.isHdvCapable = isTapeSubunit;
                        result.push_back(std::move(info));
                    }
                    propBag->Release();
                }
                moniker->Release();
            }
            enumMoniker->Release();
        }
        devEnum->Release();
    }

    if (SUCCEEDED(hrCo)) CoUninitialize();
    return result;
}

void DirectShowDvBackend::ReleaseGraph() {
    if (mediaControl_) {
        mediaControl_->Stop();
        mediaControl_->Release();
        mediaControl_ = nullptr;
    }
    if (rawSinkFilter_) { rawSinkFilter_->Release(); rawSinkFilter_ = nullptr; }
    if (previewSinkFilter_) { previewSinkFilter_->Release(); previewSinkFilter_ = nullptr; }
    if (txSourceFilter_) { txSourceFilter_->Release(); txSourceFilter_ = nullptr; }
    if (graph_) { graph_->Release(); graph_ = nullptr; }
    streaming_.store(false);
    transmitting_.store(false);
}

void DirectShowDvBackend::ReleaseDeviceInterfaces() {
    if (droppedFrames_) { droppedFrames_->Release(); droppedFrames_ = nullptr; }
    if (timecodeReader_) { timecodeReader_->Release(); timecodeReader_ = nullptr; }
    if (extTransport_) { extTransport_->Release(); extTransport_ = nullptr; }
    if (extDevice_) { extDevice_->Release(); extDevice_ = nullptr; }
    if (captureFilter_) { captureFilter_->Release(); captureFilter_ = nullptr; }
}

bool DirectShowDvBackend::Connect(const std::wstring& deviceId) {
    Disconnect();
    std::lock_guard<std::mutex> lk(mutex_);

    IBindCtx* bindCtx = nullptr;
    IMoniker* moniker = nullptr;
    ULONG eaten = 0;

    if (FAILED(CreateBindCtx(0, &bindCtx)) || !bindCtx) {
        lastError_ = L"Failed to create COM bind context.";
        return false;
    }
    HRESULT hr = MkParseDisplayName(bindCtx, deviceId.c_str(), &eaten, &moniker);
    bindCtx->Release();
    if (FAILED(hr) || !moniker) {
        lastError_ = L"FireWire DV device is no longer connected.";
        return false;
    }

    hr = moniker->BindToObject(nullptr, nullptr, IID_IBaseFilter, reinterpret_cast<void**>(&captureFilter_));
    moniker->Release();
    if (FAILED(hr) || !captureFilter_) {
        lastError_ = L"Failed to open DirectShow DV capture filter (device may be in use).";
        return false;
    }

    // Query optional AV/C hardware deck control interfaces
    captureFilter_->QueryInterface(IID_IAMExtDevice, reinterpret_cast<void**>(&extDevice_));
    captureFilter_->QueryInterface(IID_IAMExtTransport, reinterpret_cast<void**>(&extTransport_));
    captureFilter_->QueryInterface(IID_IAMTimecodeReader, reinterpret_cast<void**>(&timecodeReader_));
    captureFilter_->QueryInterface(IID_IAMDroppedFrames, reinterpret_cast<void**>(&droppedFrames_));

    device_.id = deviceId;
    device_.name = L"IEEE 1394 DV Camcorder / Deck";
    device_.isSimulator = false;
    device_.supportsAvcControl = (extTransport_ != nullptr);
    device_.supportsDvIn = (FindPinByDirection(captureFilter_, PINDIR_INPUT, false) != nullptr);

    // Refresh friendly name from enumeration
    for (const auto& d : EnumerateHardwareDevices()) {
        if (d.id == deviceId) {
            device_.name = d.name;
            device_.friendlySubtitle = d.friendlySubtitle;
            device_.isHdvCapable = d.isHdvCapable;
            break;
        }
    }
    return true;
}

void DirectShowDvBackend::Disconnect() {
    std::lock_guard<std::mutex> lk(mutex_);
    ReleaseGraph();
    ReleaseDeviceInterfaces();
}

bool DirectShowDvBackend::SendTransportCommand(TransportMode cmd) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!extTransport_) return false;

    long edMode = ED_MODE_STOP;
    switch (cmd) {
    case TransportMode::Playing:     edMode = ED_MODE_PLAY; break;
    case TransportMode::Paused:      edMode = ED_MODE_FREEZE; break;
    case TransportMode::Stopped:     edMode = ED_MODE_STOP; break;
    case TransportMode::FastForward: edMode = ED_MODE_FF; break;
    case TransportMode::Rewind:      edMode = ED_MODE_REW; break;
    case TransportMode::Recording:   edMode = ED_MODE_RECORD; break;
    default: return false;
    }
    return SUCCEEDED(extTransport_->put_Mode(edMode));
}

bool DirectShowDvBackend::StepFrame(int delta) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!extTransport_) return false;
    return SUCCEEDED(extTransport_->put_Mode(delta >= 0 ? ED_MODE_STEP_FWD : ED_MODE_STEP_REV));
}

DeckStatus DirectShowDvBackend::QueryDeckStatus() {
    std::lock_guard<std::mutex> lk(mutex_);
    DeckStatus st;
    st.connected = (captureFilter_ != nullptr);
    if (!st.connected) return st;

    st.tapePresent = true;
    st.mode = TransportMode::Unknown;
    if (extTransport_) {
        long mode = 0;
        if (SUCCEEDED(extTransport_->get_Mode(&mode))) {
            switch (mode) {
            case ED_MODE_PLAY:
            case ED_MODE_THAW:
            case ED_MODE_PLAY_SLOW_FWD_6:
                st.mode = TransportMode::Playing;
                break;
            case ED_MODE_FREEZE:
            case ED_MODE_RECORD_FREEZE:
                st.mode = TransportMode::Paused;
                break;
            case ED_MODE_STOP:
                st.mode = TransportMode::Stopped;
                break;
            case ED_MODE_FF:
            case ED_MODE_PLAY_FASTEST_FWD:
            case ED_MODE_PLAY_SLOWEST_FWD:
                st.mode = TransportMode::FastForward;
                break;
            case ED_MODE_REW:
            case ED_MODE_REW_FASTEST:
            case ED_MODE_PLAY_FASTEST_REV:
            case ED_MODE_PLAY_SLOWEST_REV:
            case ED_MODE_REV_PLAY:
            case ED_MODE_WIND:
                st.mode = TransportMode::Rewind;
                break;
            case ED_MODE_RECORD:
            case ED_MODE_RECORD_STROBE:
                st.mode = TransportMode::Recording;
                break;
            default:
                st.mode = TransportMode::Unknown;
                break;
            }
        }
        long mediaPresent = OATRUE;
        if (SUCCEEDED(extTransport_->GetStatus(ED_MEDIA_PRESENT, &mediaPresent))) {
            if (mediaPresent == OAFALSE) {
                st.tapePresent = false;
                st.mode = TransportMode::NoTape;
            }
        }
        long wp = 0;
        if (SUCCEEDED(extTransport_->GetStatus(ED_RECORD_INHIBIT, &wp))) {
            st.writeProtected = (wp == OATRUE);
        }
    }

    if (timecodeReader_) {
        TIMECODE_SAMPLE tcSample{};
        tcSample.dwFlags = ED_DEVCAP_TIMECODE_READ;
        if (SUCCEEDED(timecodeReader_->GetTimecode(&tcSample))) {
            DWORD tcVal = tcSample.timecode.dwFrames;
            // DirectShow TIMECODE BCD format: 0xHHMMSSFF
            auto bcd = [](DWORD x) { return static_cast<int>(((x >> 4) & 0xF) * 10 + (x & 0xF)); };
            st.timecode.hours   = bcd((tcVal >> 24) & 0xFF);
            st.timecode.minutes = bcd((tcVal >> 16) & 0xFF);
            st.timecode.seconds = bcd((tcVal >> 8) & 0xFF);
            st.timecode.frames  = bcd(tcVal & 0xFF);
            st.timecode.valid   = (st.timecode.hours < 24 && st.timecode.minutes < 60 && st.timecode.seconds < 60);
        }
    }
    return st;
}

bool DirectShowDvBackend::StartCaptureStream(RawFrameCallback onRawFrame, PreviewFrameCallback onPreview) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!captureFilter_) {
        lastError_ = L"No FireWire DV device connected.";
        return false;
    }
    ReleaseGraph();

    HRESULT hr = CoCreateInstance(CLSID_FilterGraph, nullptr, CLSCTX_INPROC_SERVER,
        IID_IGraphBuilder, reinterpret_cast<void**>(&graph_));
    if (FAILED(hr) || !graph_) {
        lastError_ = L"Failed to create DirectShow FilterGraph.";
        return false;
    }

    graph_->QueryInterface(IID_IMediaControl, reinterpret_cast<void**>(&mediaControl_));
    graph_->AddFilter(captureFilter_, L"DV Source");

    auto* rawSink = new CallbackSinkFilter(CallbackSinkFilter::Mode::RawDvOrTs, std::move(onRawFrame), nullptr);
    rawSinkFilter_ = rawSink;
    graph_->AddFilter(rawSinkFilter_, L"Raw DV Sink");

    IPin* srcOut = FindPinByDirection(captureFilter_, PINDIR_OUTPUT, true);
    IPin* sinkIn = FindPinByDirection(rawSinkFilter_, PINDIR_INPUT, false);
    if (!srcOut || !sinkIn) {
        if (srcOut) srcOut->Release();
        if (sinkIn) sinkIn->Release();
        lastError_ = L"Could not locate DV output pin on FireWire device.";
        ReleaseGraph();
        return false;
    }

    // Try building an optional Infinite Pin Tee + DV Video Decoder preview branch if requested
    bool connectedViaTee = false;
    if (onPreview) {
        IBaseFilter* infTee = nullptr;
        IBaseFilter* dvDecoder = nullptr;
        if (SUCCEEDED(CoCreateInstance(CLSID_InfTee, nullptr, CLSCTX_INPROC_SERVER,
                                       IID_IBaseFilter, reinterpret_cast<void**>(&infTee))) && infTee)
        {
            graph_->AddFilter(infTee, L"Tee");
            IPin* teeIn = FindPinByDirection(infTee, PINDIR_INPUT, false);
            if (teeIn && SUCCEEDED(graph_->ConnectDirect(srcOut, teeIn, nullptr))) {
                IPin* teeOut1 = FindPinByDirection(infTee, PINDIR_OUTPUT, false);
                if (teeOut1 && SUCCEEDED(graph_->ConnectDirect(teeOut1, sinkIn, nullptr))) {
                    connectedViaTee = true;
                    // Attach second output pin -> DV Video Decoder -> RGB32 Preview Sink
                    if (SUCCEEDED(CoCreateInstance(CLSID_DVVideoCodec, nullptr, CLSCTX_INPROC_SERVER,
                                                   IID_IBaseFilter, reinterpret_cast<void**>(&dvDecoder))) && dvDecoder)
                    {
                        graph_->AddFilter(dvDecoder, L"DV Decoder");
                        auto* prevSink = new CallbackSinkFilter(CallbackSinkFilter::Mode::PreviewRgb32, nullptr, std::move(onPreview));
                        previewSinkFilter_ = prevSink;
                        graph_->AddFilter(previewSinkFilter_, L"Preview Sink");

                        // Find second free output pin on InfTee
                        IEnumPins* ep = nullptr;
                        if (SUCCEEDED(infTee->EnumPins(&ep)) && ep) {
                            IPin* p = nullptr;
                            while (ep->Next(1, &p, nullptr) == S_OK) {
                                PIN_DIRECTION d;
                                IPin* peer = nullptr;
                                if (SUCCEEDED(p->QueryDirection(&d)) && d == PINDIR_OUTPUT && FAILED(p->ConnectedTo(&peer))) {
                                    IPin* decIn = FindPinByDirection(dvDecoder, PINDIR_INPUT, false);
                                    IPin* decOut = FindPinByDirection(dvDecoder, PINDIR_OUTPUT, false);
                                    IPin* prevIn = FindPinByDirection(previewSinkFilter_, PINDIR_INPUT, false);
                                    if (decIn && decOut && prevIn) {
                                        if (SUCCEEDED(graph_->Connect(p, decIn))) {
                                            graph_->Connect(decOut, prevIn);
                                        }
                                    }
                                    if (decIn) decIn->Release();
                                    if (decOut) decOut->Release();
                                    if (prevIn) prevIn->Release();
                                    p->Release();
                                    break;
                                }
                                if (peer) peer->Release();
                                p->Release();
                            }
                            ep->Release();
                        }
                        dvDecoder->Release();
                    }
                }
                if (teeOut1) teeOut1->Release();
            }
            if (teeIn) teeIn->Release();
            infTee->Release();
        }
    }

    if (!connectedViaTee) {
        hr = graph_->ConnectDirect(srcOut, sinkIn, nullptr);
        if (FAILED(hr)) {
            hr = graph_->Connect(srcOut, sinkIn);
        }
    }

    srcOut->Release();
    sinkIn->Release();

    if (!connectedViaTee && FAILED(hr)) {
        lastError_ = L"Failed to connect DirectShow DV capture graph (check FireWire signal & driver).";
        ReleaseGraph();
        return false;
    }

    // Disable graph reference clock on raw capture so FireWire packets are never throttled!
    IMediaFilter* mf = nullptr;
    if (SUCCEEDED(graph_->QueryInterface(IID_IMediaFilter, reinterpret_cast<void**>(&mf))) && mf) {
        mf->SetSyncSource(nullptr);
        mf->Release();
    }

    hr = mediaControl_->Run();
    if (FAILED(hr)) {
        lastError_ = L"Failed to start DirectShow capture graph.";
        ReleaseGraph();
        return false;
    }

    streaming_.store(true);
    return true;
}

void DirectShowDvBackend::StopCaptureStream() {
    std::lock_guard<std::mutex> lk(mutex_);
    ReleaseGraph();
}

uint64_t DirectShowDvBackend::HardwareDroppedFrames() const {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!droppedFrames_) return 0;
    long dropped = 0;
    if (SUCCEEDED(droppedFrames_->GetNumDropped(&dropped)) && dropped > 0) {
        return static_cast<uint64_t>(dropped);
    }
    return 0;
}

bool DirectShowDvBackend::StartTransmitToDv(VideoStandard standard, TapeFormat format) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!captureFilter_) {
        lastError_ = L"No FireWire DV device connected.";
        return false;
    }
    ReleaseGraph();

    IPin* dvInPin = FindPinByDirection(captureFilter_, PINDIR_INPUT, false);
    if (!dvInPin) {
        lastError_ = L"This camcorder/deck does not expose a DV-In input pin over IEEE 1394.";
        return false;
    }

    if (FAILED(CoCreateInstance(CLSID_FilterGraph, nullptr, CLSCTX_INPROC_SERVER,
                                IID_IGraphBuilder, reinterpret_cast<void**>(&graph_))) || !graph_)
    {
        dvInPin->Release();
        lastError_ = L"Failed to create DirectShow transmit graph.";
        return false;
    }

    graph_->QueryInterface(IID_IMediaControl, reinterpret_cast<void**>(&mediaControl_));
    graph_->AddFilter(captureFilter_, L"DV Recorder");

    auto* txSrc = new DvTransmitSourceFilter(standard, format);
    txSourceFilter_ = txSrc;
    graph_->AddFilter(txSourceFilter_, L"DV Transmit Source");

    IPin* srcOut = FindPinByDirection(txSourceFilter_, PINDIR_OUTPUT, false);
    HRESULT hr = graph_->ConnectDirect(srcOut, dvInPin, nullptr);
    if (srcOut) srcOut->Release();
    dvInPin->Release();

    if (FAILED(hr)) {
        lastError_ = L"Could not connect DV Transmit graph to camcorder DV-In pin.";
        ReleaseGraph();
        return false;
    }

    if (FAILED(mediaControl_->Run())) {
        lastError_ = L"Failed to start DV Transmit graph.";
        ReleaseGraph();
        return false;
    }

    if (extTransport_) {
        extTransport_->put_Mode(ED_MODE_RECORD);
    }

    transmitting_.store(true);
    return true;
}

bool DirectShowDvBackend::PushTransmitFrame(const uint8_t* data, size_t size) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!transmitting_.load() || !txSourceFilter_) return false;
    auto* txSrc = static_cast<DvTransmitSourceFilter*>(txSourceFilter_);
    return txSrc->PushFrame(data, size);
}

void DirectShowDvBackend::StopTransmitToDv() {
    std::lock_guard<std::mutex> lk(mutex_);
    if (extTransport_) {
        extTransport_->put_Mode(ED_MODE_STOP);
    }
    ReleaseGraph();
}

std::vector<DeviceInfo> EnumerateAllDvDevices() {
    auto list = DirectShowDvBackend::EnumerateHardwareDevices();

    DeviceInfo sim;
    sim.id = L"SIMULATOR://VIRTUAL_MINIDV";
    sim.name = L"Virtual MiniDV Camcorder (Built-in Simulator)";
    sim.friendlySubtitle = L"IEEE 1394 Test Deck  •  3 Scenes + Blank Gap + Simulated Dropout";
    sim.isSimulator = true;
    sim.supportsAvcControl = true;
    sim.supportsDvIn = true;
    sim.isHdvCapable = false;
    list.push_back(std::move(sim));
    return list;
}

std::unique_ptr<IDvDeviceBackend> CreateDvBackend(const std::wstring& deviceId) {
    if (deviceId.rfind(L"SIMULATOR://", 0) == 0) {
        return std::make_unique<DvSimulatorBackend>();
    }
    return std::make_unique<DirectShowDvBackend>();
}

} // namespace dv
